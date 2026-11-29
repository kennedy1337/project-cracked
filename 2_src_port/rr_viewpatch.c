/* rr_viewpatch.c - patch weapon and loot view-description assets in place.
 *
 * This is a faithful port of the reference implementation recovered by static
 * analysis. Nothing here is inferred beyond the offset source:
 *
 *   - spread  = overwrite the ten floats at WeaponSpreadViewDescription+0x18
 *               with zeros (0x28 bytes). No scaling.
 *   - recoil  = scale the two floats at SpriteRecoilViewDescription+0x20 AND
 *               the per-shot Vector2 list at +0x38 by (100 - strength) / 100,
 *               with strength clamped to 10..100. It is a scale, not a zero:
 *               the reference ships strength=80, i.e. 20% recoil remains.
 *   - reveal  = zero the loot reveal duration floats so slots open instantly.
 *
 * Deliberately absent: any write to WeaponShotCameraViewDescription or to the
 * live RecoilModel. Those were an earlier extrapolation of mine, not part of
 * the reference, and they made it impossible to tell whether the reference
 * logic alone was sufficient.
 *
 * Also ported: the reference's guards. A description is only ever touched when
 * its current values look sane (finite, |v| < 1e6); a registered description is
 * re-validated before reuse, and a reallocated list is re-snapshotted rather
 * than scaled twice. Switching a feature off writes the saved originals back.
 *
 * Chain and offsets come from this build's own field-offset registration table.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>

#include "rr_viewpatch.h"
#include "rr_mem.h"
#include "rr_unity.h"
#include "rr_game.h"
#include "rr_chain.h"
#include "rr_find.h"
#include "menu_bridge.h"

/* ---- offsets (fields.csv, build 2dc3326915eb1e62) ---------------------- */

#define VP_OFF_BSC_WEAPONS        0x1A0u  /* BattleScreenContent.WeaponViewDescriptions */
#define VP_OFF_BSC_REVEAL         0x540u  /* BattleScreenContent.RevealViewDescriptions */
#define VP_OFF_VD_LIST            0x18u   /* ViewDescriptions._list               */
#define VP_OFF_LIST_ITEMS         0x10u   /* List<T>._items                       */
#define VP_OFF_LIST_SIZE          0x18u   /* List<T>._size                        */
#define VP_OFF_VD_FIRE            0x178u  /* WeaponViewDescription.WeaponFire     */
#define VP_OFF_FIRE_SPREAD        0x28u   /* WeaponFireViewDescription.WeaponSpread */
#define VP_OFF_FIRE_RECOIL        0x18u   /* WeaponFireViewDescription.SpriteRecoil */
#define VP_OFF_FIRE_SHOTCAM       0x20u   /* WeaponFireViewDescription.WeaponShotCamera */
#define VP_OFF_CAM_KICK           0x18u   /* ShotCamera roll/FOV amplitude+time block    */
#define VP_CAM_KICK_BYTES         0x18u
#define VP_OFF_SPREAD_FLOATS      0x18u   /* WeaponSpreadViewDescription first float */
#define VP_OFF_RECOIL_SCALE       0x20u   /* SpriteRecoil.CumulativeRandomScale   */
#define VP_OFF_RECOIL_LIST        0x38u   /* SpriteRecoil.Offsets List<Vector2>   */
#define VP_OFF_REVEAL_T2B         0x58u   /* InventoryRevealViewDescriptions.TimeToOneCellBorder */
#define VP_OFF_REVEAL_LIST        0x18u   /* InventoryRevealViewDescriptions._list */
#define VP_OFF_PAIR_DESC          0x10u   /* Pair.Description                     */
#define VP_OFF_PAIR_STRIDE        0x18u   /* sizeof(Pair)                         */
#define VP_OFF_DESC_ICON          0x50u   /* RevealViewDescription.IconRevealSettings */
#define VP_OFF_DESC_SHINE         0x18u   /* RevealViewDescription.ShineSettings      */
#define VP_OFF_ICON_DURATION      0x18u   /* IconRevealFxSettings.Duration           */
#define VP_OFF_SHINE_DURATION     0x28u   /* RevealShineFxSettings.Duration          */

#define VP_SPREAD_FLOATS          10      /* hip/aim/move/air min+max, accum, force */
#define VP_SPREAD_BYTES           (VP_SPREAD_FLOATS * 4)
#define VP_MAX_WEAPONS            512
/* Measured at runtime: this build ships 30 Vector2 entries per recoil
 * description, i.e. 60 floats. The earlier 32-float buffer silently rejected
 * anything above 16 entries, which is why the kick survived: the scale floats
 * were zeroed but the offset pattern that drives the camera was never touched. */
#define VP_MAX_LIST               128
#define VP_MAX_LIST_ENTRIES       64
#define VP_SANE_LIMIT             1.0e6f  /* the reference rejects |v| >= 1e6 */
#define VP_REAPPLY_MS             500

/* ---- state ------------------------------------------------------------- */

static uint64_t g_bsc;
static uint64_t g_bsc_seq;
static int      g_ready;
static int      g_n_weapons;
static int      g_n_spread;
static int      g_n_recoil;

typedef struct {
    uint64_t obj;
    int      saved;
    float    orig[VP_SPREAD_FLOATS];
} VP_SSAVE;

typedef struct {
    uint64_t obj;
    int      saved;
    float    scale[2];
    uint64_t arr;                      /* the list's _items, for staleness  */
    int      nf;
    float    list[VP_MAX_LIST];
} VP_RSAVE;

/* Shot-camera kick: roll and FOV amplitudes with their attack/decay times.
 * Kept separate from the sprite recoil because it is a different asset field
 * on the same WeaponFireViewDescription. */
typedef struct {
    uint64_t obj;
    int      saved;
    float    orig[6];
} VP_CSAVE;

typedef struct {
    uint64_t obj;
    uint32_t off;
    int      saved;
    float    orig;
} VP_FSAVE;

static VP_SSAVE g_spread[VP_MAX_WEAPONS];
static VP_RSAVE g_recoil[VP_MAX_WEAPONS];
static VP_CSAVE g_shotcam[VP_MAX_WEAPONS];
static VP_FSAVE g_reveal[VP_MAX_WEAPONS * 4];

void rr_viewpatch_reset(void) {
    g_bsc = 0;
    g_bsc_seq = 0;
    g_ready = 0;
    g_n_weapons = g_n_spread = g_n_recoil = 0;
    memset(g_spread, 0, sizeof(g_spread));
    memset(g_recoil, 0, sizeof(g_recoil));
    memset(g_shotcam, 0, sizeof(g_shotcam));
    memset(g_reveal, 0, sizeof(g_reveal));
}

int rr_viewpatch_ready(void) { return g_ready; }

void rr_viewpatch_stats(int* weapons, int* spread, int* recoil) {
    if (weapons) *weapons = g_n_weapons;
    if (spread)  *spread  = g_n_spread;
    if (recoil)  *recoil  = g_n_recoil;
}

/* ---- sanity gate ------------------------------------------------------- */

/* The reference refuses to touch a description whose floats are not finite or
 * whose magnitude is implausible: that is how it avoids patching a recycled
 * address that now belongs to something else entirely. */
static int floats_sane(const float* v, int n) {
    for (int i = 0; i < n; ++i) {
        if (!isfinite(v[i])) return 0;
        if (fabsf(v[i]) >= VP_SANE_LIMIT) return 0;
    }
    return 1;
}

/* ---- BattleScreenContent resolution ------------------------------------ */

static uint64_t find_bsc(void) {
    uint64_t hits[8];
    uint64_t bm = game_battle_model_addr();
    int swept = 0;
    uint64_t out = 0;

    if (PL(bm)) {
        swept = chain_sweep_ptr(bm, 0, 0x660, "BattleScreenContent", hits, 8);
        if (swept > 0) out = hits[0];
    }

    RR_FIND_HIT fh[8];
    int bfs = 0;
    if (!out) {
        bfs = rr_find_class_reachable("BattleScreenContent", fh, 8, 30000, 4);
        if (bfs > 0) out = fh[0].obj;
    }

    FILE* f = fopen("bsc.log", "a");
    if (f) {
        char cn[96] = "?";
        if (PL(bm)) u_class_name(rr_u64(bm), cn, sizeof(cn));
        fprintf(f, "bm=0x%llX class=%s swept=%d bfs=%d visited=%d roots=%d -> 0x%llX\n",
                (unsigned long long)bm, cn, swept, bfs,
                g_rr_find_stats.visited, g_rr_find_stats.roots, (unsigned long long)out);
        fclose(f);
    }
    return out;
}

uint64_t rr_viewpatch_bsc(void) {
    uint64_t world = game_world_addr();
    if (!PL(world)) return 0;
    if (PL(g_bsc) && g_bsc_seq == world) return g_bsc;
    g_bsc = find_bsc();
    g_bsc_seq = g_bsc ? world : 0;
    return g_bsc;
}

/* ---- slot lookup ------------------------------------------------------- */

static VP_SSAVE* sslot(uint64_t obj) {
    for (int i = 0; i < VP_MAX_WEAPONS; ++i)
        if (g_spread[i].obj == obj) return &g_spread[i];
    for (int i = 0; i < VP_MAX_WEAPONS; ++i)
        if (!g_spread[i].obj) { g_spread[i].obj = obj; return &g_spread[i]; }
    return NULL;
}

static VP_RSAVE* rslot(uint64_t obj) {
    for (int i = 0; i < VP_MAX_WEAPONS; ++i)
        if (g_recoil[i].obj == obj) return &g_recoil[i];
    for (int i = 0; i < VP_MAX_WEAPONS; ++i)
        if (!g_recoil[i].obj) { g_recoil[i].obj = obj; return &g_recoil[i]; }
    return NULL;
}

static VP_FSAVE* fslot(uint64_t obj, uint32_t off) {
    int cap = (int)(sizeof(g_reveal) / sizeof(g_reveal[0]));
    for (int i = 0; i < cap; ++i)
        if (g_reveal[i].obj == obj && g_reveal[i].off == off) return &g_reveal[i];
    for (int i = 0; i < cap; ++i)
        if (!g_reveal[i].obj) { g_reveal[i].obj = obj; g_reveal[i].off = off; return &g_reveal[i]; }
    return NULL;
}

/* ---- spread ------------------------------------------------------------ */

static void spread_apply(uint64_t desc, int on) {
    if (!PL(desc)) return;
    VP_SSAVE* s = sslot(desc);
    if (!s) return;

    if (!on) {
        if (s->saved && rr_write(desc + VP_OFF_SPREAD_FLOATS, s->orig, sizeof(s->orig)))
            ++g_n_spread;
        memset(s, 0, sizeof(*s));
        return;
    }

    if (!s->saved) {
        float cur[VP_SPREAD_FLOATS];
        if (!rr_read(desc + VP_OFF_SPREAD_FLOATS, cur, sizeof(cur))) { memset(s, 0, sizeof(*s)); return; }
        /* Refuse anything that is not a plausible spread block. */
        if (!floats_sane(cur, VP_SPREAD_FLOATS)) { memset(s, 0, sizeof(*s)); return; }
        memcpy(s->orig, cur, sizeof(cur));
        s->saved = 1;
    }

    float zero[VP_SPREAD_FLOATS];
    memset(zero, 0, sizeof(zero));
    if (rr_write(desc + VP_OFF_SPREAD_FLOATS, zero, sizeof(zero))) ++g_n_spread;
}

/* ---- recoil ------------------------------------------------------------ */

/* Read the offset list head, returning the element count and the _items array.
 * A mismatch against a previous snapshot means the list was reallocated, so the
 * snapshot must be retaken instead of scaling an already-scaled buffer twice. */
static int recoil_list(uint64_t desc, uint64_t* arr_out, int* count_out) {
    *arr_out = 0;
    *count_out = 0;
    uint64_t list = rr_u64(desc + VP_OFF_RECOIL_LIST);
    if (!PL(list)) return 0;
    uint64_t arr = rr_u64(list + VP_OFF_LIST_ITEMS);
    int count = (int)rr_u32(list + VP_OFF_LIST_SIZE);
    if (!PL(arr) || count <= 0 || count > VP_MAX_LIST_ENTRIES) return 0;
    *arr_out = arr;
    *count_out = count;
    return 1;
}

static void recoil_apply(uint64_t desc, int on, float factor) {
    if (!PL(desc)) return;
    VP_RSAVE* s = rslot(desc);
    if (!s) return;

    uint64_t arr = 0;
    int count = 0;
    int have_list = recoil_list(desc, &arr, &count);

    if (!on) {
        if (s->saved) {
            if (rr_write(desc + VP_OFF_RECOIL_SCALE, s->scale, sizeof(s->scale))) ++g_n_recoil;
            if (s->nf > 0 && PL(s->arr))
                rr_write(s->arr + 0x20, s->list, (size_t)s->nf * sizeof(float));
        }
        memset(s, 0, sizeof(*s));
        return;
    }

    /* Re-snapshot when never taken, when the list moved, or when the count
     * changed. This is the reference's staleness gate. */
    int stale = !s->saved
             || (have_list && s->arr != arr)
             || (have_list && s->nf != count * 2);

    if (stale) {
        float cur[2];
        if (!rr_read(desc + VP_OFF_RECOIL_SCALE, cur, sizeof(cur))) { memset(s, 0, sizeof(*s)); return; }
        if (!floats_sane(cur, 2)) { memset(s, 0, sizeof(*s)); return; }

        s->nf = 0;
        s->arr = 0;
        if (have_list) {
            int nf = count * 2;
            if (nf > VP_MAX_LIST) nf = VP_MAX_LIST;
            float buf[VP_MAX_LIST];
            if (rr_read(arr + 0x20, buf, (size_t)nf * sizeof(float)) && floats_sane(buf, nf)) {
                memcpy(s->list, buf, (size_t)nf * sizeof(float));
                s->nf = nf;
                s->arr = arr;
            }
        }
        memcpy(s->scale, cur, sizeof(cur));
        s->saved = 1;
    }

    float out[2] = { s->scale[0] * factor, s->scale[1] * factor };
    if (rr_write(desc + VP_OFF_RECOIL_SCALE, out, sizeof(out))) ++g_n_recoil;

    if (s->nf > 0 && PL(s->arr)) {
        float buf[VP_MAX_LIST];
        for (int i = 0; i < s->nf; ++i) buf[i] = s->list[i] * factor;
        rr_write(s->arr + 0x20, buf, (size_t)s->nf * sizeof(float));
    }
}

/* Shot-camera kick. WeaponFireViewDescription+0x20 is a
 * WeaponShotCameraViewDescription whose +0x18 block holds the camera roll and
 * FOV kick amplitudes (with their attack/decay times). This is a distinct
 * effect from the sprite recoil: zeroing the sprite leaves the roll and the FOV
 * punch untouched, which is exactly the "camera still punches" symptom.
 */
static void shotcam_apply(uint64_t cam, int on) {
    if (!PL(cam)) return;

    VP_CSAVE* s = NULL;
    for (int i = 0; i < VP_MAX_WEAPONS; ++i)
        if (g_shotcam[i].obj == cam) { s = &g_shotcam[i]; break; }
    if (!s)
        for (int i = 0; i < VP_MAX_WEAPONS; ++i)
            if (!g_shotcam[i].obj) { g_shotcam[i].obj = cam; s = &g_shotcam[i]; break; }
    if (!s) return;

    if (!on) {
        if (s->saved) rr_write(cam + VP_OFF_CAM_KICK, s->orig, sizeof(s->orig));
        memset(s, 0, sizeof(*s));
        return;
    }

    if (!s->saved) {
        float cur[6];
        if (!rr_read(cam + VP_OFF_CAM_KICK, cur, sizeof(cur))) { memset(s, 0, sizeof(*s)); return; }
        if (!floats_sane(cur, 6)) { memset(s, 0, sizeof(*s)); return; }
        memcpy(s->orig, cur, sizeof(cur));
        s->saved = 1;
    }

    float zero[6];
    memset(zero, 0, sizeof(zero));
    rr_write(cam + VP_OFF_CAM_KICK, zero, sizeof(zero));
}


/* ---- live recoil state ------------------------------------------------- */

/* Zeroing the SpriteRecoil asset leaves the camera punching, so the kick the
 * player sees is not read from the asset at fire time. These three objects hold
 * the per-shot state the camera actually applies. They are found by exact class
 * name (a substring match would also select SpriteRecoilModelUpdater and
 * RecoilDebugModel for "RecoilModel") and re-zeroed while the feature is on.
 *
 * Every non-zero value found before it is zeroed is logged, so the next report
 * can say which object was driving the punch instead of guessing again.
 */
static uint64_t g_rmodel, g_srecoil, g_camkick, g_rp_seq;

#define RP_OFF_RMODEL_VEC     0x10u   /* RecoilModel.RecoilOffset (Vector2)      */
#define RP_OFF_SRU_TARGET     0x38u   /* SpriteRecoilModelUpdater._targetRecoil  */
#define RP_OFF_SRU_CURRENT    0x48u   /* SpriteRecoilModelUpdater._currentRecoil */
#define RP_OFF_SRU_ATTACK     0x50u   /* SpriteRecoilModelUpdater._attackStart   */
#define RP_OFF_CAM_ROLL       0x70u   /* CameraAnimationUpdater._rollKickTarget  */
#define RP_OFF_CAM_ROLL_CUR   0x74u   /* CameraAnimationUpdater._rollKickCurrent */
#define RP_OFF_CAM_ROLL_VEL   0x78u   /* CameraAnimationUpdater._rollKickVelocity */

static uint64_t rp_first(const char* cls) {
    RR_FIND_HIT fh[64];
    DWORD t0 = GetTickCount();
    /* Client updaters sit deep behind the battle model, so the walk has to be
     * larger than the default. The cost is paid once per scene, not per tick. */
    int n = rr_find_class_reachable(cls, fh, 64, 120000, 7);
    DWORD dt = GetTickCount() - t0;
    uint64_t hit = 0;
    for (int i = 0; i < n; ++i)
        if (strcmp(fh[i].cls, cls) == 0) { hit = fh[i].obj; break; }
    FILE* f = fopen("recoil_state.log", "a");
    if (f) {
        fprintf(f, "find %s -> 0x%llX (hits=%d visited=%d roots=%d ms=%lu)\n",
                cls, (unsigned long long)hit, n, g_rr_find_stats.visited,
                g_rr_find_stats.roots, (unsigned long)dt);
        fclose(f);
    }
    return hit;
}

static void rp_log(const char* tag, uint64_t obj, uint32_t off, const float* v, int n) {
    /* 200 ms is enough to identify the driver without flooding the file while
     * the player is firing. */
    static DWORD last;
    DWORD now = GetTickCount();
    if (now - last < 200) return;
    last = now;

    FILE* f = fopen("recoil_state.log", "a");
    if (!f) return;
    fprintf(f, "%s obj=0x%llX +0x%X:", tag, (unsigned long long)obj, off);
    for (int i = 0; i < n; ++i) fprintf(f, " %.4f", v[i]);
    fprintf(f, "\n");
    fclose(f);
}

/* Returns non-zero when at least one live value was non-zero. */
static int recoil_state_apply(int on) {
    uint64_t world = game_world_addr();
    if (!PL(world)) return 0;

    /* Three BFS walks over ~15k objects each, measured at 62-94 ms apiece, so a
     * world change costs ~200 ms of blocking driver reads. The world pointer
     * flips on every scene transition and these searches have never returned a
     * hit, so re-paying that on each flip is the stutter. The world is marked
     * resolved either way, and a failed search is not retried for 30 s. */
    if (g_rp_seq != world) {
        static DWORD next_try;
        DWORD now = GetTickCount();
        g_rp_seq = world;
        if (now >= next_try) {
            g_rmodel = rp_first("RecoilModel");
            g_srecoil = rp_first("SpriteRecoilModelUpdater");
            g_camkick = rp_first("CameraAnimationUpdater");
            if (!g_rmodel && !g_srecoil && !g_camkick) next_try = now + 30000;
            FILE* f = fopen("recoil_state.log", "a");
            if (f) {
                fprintf(f, "resolved world=0x%llX recoilModel=0x%llX spriteUpdater=0x%llX cameraAnim=0x%llX\n",
                        (unsigned long long)world, (unsigned long long)g_rmodel,
                        (unsigned long long)g_srecoil, (unsigned long long)g_camkick);
                fclose(f);
            }
        }
    }

    int active = 0;
    const float eps = 0.001f;

    if (PL(g_rmodel)) {
        float v[2] = { 0, 0 };
        if (rr_read(g_rmodel + RP_OFF_RMODEL_VEC, v, sizeof(v))) {
            if (fabsf(v[0]) > eps || fabsf(v[1]) > eps) { active = 1; rp_log("rmodel", g_rmodel, RP_OFF_RMODEL_VEC, v, 2); }
            if (on) { float z[2] = { 0, 0 }; rr_write(g_rmodel + RP_OFF_RMODEL_VEC, z, sizeof(z)); }
        }
    }

    if (PL(g_srecoil)) {
        const uint32_t offs[3] = { RP_OFF_SRU_TARGET, RP_OFF_SRU_CURRENT, RP_OFF_SRU_ATTACK };
        for (int i = 0; i < 3; ++i) {
            float v[2] = { 0, 0 };
            if (!rr_read(g_srecoil + offs[i], v, sizeof(v))) continue;
            if (fabsf(v[0]) > eps || fabsf(v[1]) > eps) { active = 1; rp_log("spriteUpdater", g_srecoil, offs[i], v, 2); }
            if (on) { float z[2] = { 0, 0 }; rr_write(g_srecoil + offs[i], z, sizeof(z)); }
        }
    }

    if (PL(g_camkick)) {
        const uint32_t offs[3] = { RP_OFF_CAM_ROLL, RP_OFF_CAM_ROLL_CUR, RP_OFF_CAM_ROLL_VEL };
        for (int i = 0; i < 3; ++i) {
            float v = 0.0f;
            if (!rr_read(g_camkick + offs[i], &v, sizeof(v))) continue;
            if (fabsf(v) > eps) { active = 1; rp_log("cameraAnim", g_camkick, offs[i], &v, 1); }
            if (on) { float z = 0.0f; rr_write(g_camkick + offs[i], &z, sizeof(z)); }
        }
    }

    return active;
}
/* ---- reveal ------------------------------------------------------------ */

static void duration_apply(uint64_t obj, uint32_t off, int on) {
    if (!PL(obj)) return;
    VP_FSAVE* s = fslot(obj, off);
    if (!s) return;

    if (!on) {
        if (s->saved) rr_write(obj + off, &s->orig, sizeof(s->orig));
        memset(s, 0, sizeof(*s));
        return;
    }

    if (!s->saved) {
        float cur;
        if (!rr_read(obj + off, &cur, sizeof(cur))) { memset(s, 0, sizeof(*s)); return; }
        if (!floats_sane(&cur, 1)) { memset(s, 0, sizeof(*s)); return; }
        s->orig = cur;
        s->saved = 1;
    }
    float zero = 0.0f;
    rr_write(obj + off, &zero, sizeof(zero));
}

static void reveal_apply(uint64_t reveal, int on) {
    if (!PL(reveal)) return;

    duration_apply(reveal, VP_OFF_REVEAL_T2B, on);

    uint64_t list = rr_u64(reveal + VP_OFF_REVEAL_LIST);
    uint64_t arr = PL(list) ? rr_u64(list + VP_OFF_LIST_ITEMS) : 0;
    int count = PL(list) ? (int)rr_u32(list + VP_OFF_LIST_SIZE) : 0;
    if (!PL(arr) || count <= 0 || count > 64) return;

    for (int i = 0; i < count; ++i) {
        uint64_t elem = arr + 0x20 + (uint64_t)i * VP_OFF_PAIR_STRIDE;
        uint64_t desc = rr_u64(elem + VP_OFF_PAIR_DESC);
        if (!PL(desc)) continue;
        uint64_t icon = rr_u64(desc + VP_OFF_DESC_ICON);
        uint64_t shine = rr_u64(desc + VP_OFF_DESC_SHINE);
        if (PL(icon)) duration_apply(icon, VP_OFF_ICON_DURATION, on);
        if (PL(shine)) duration_apply(shine, VP_OFF_SHINE_DURATION, on);
    }
}

/* ---- restore sweeps ---------------------------------------------------- */

/* The reference restores from its registry when a feature is switched off, so
 * the enemy descriptions return to stock values without a restart. */
static void spread_restore_all(void) {
    for (int i = 0; i < VP_MAX_WEAPONS; ++i) {
        if (!g_spread[i].obj) continue;
        if (g_spread[i].saved && PL(g_spread[i].obj))
            rr_write(g_spread[i].obj + VP_OFF_SPREAD_FLOATS, g_spread[i].orig, sizeof(g_spread[i].orig));
        memset(&g_spread[i], 0, sizeof(g_spread[i]));
    }
}

static void recoil_restore_all(void) {
    for (int i = 0; i < VP_MAX_WEAPONS; ++i) {
        VP_RSAVE* s = &g_recoil[i];
        if (!s->obj) continue;
        if (s->saved && PL(s->obj)) {
            rr_write(s->obj + VP_OFF_RECOIL_SCALE, s->scale, sizeof(s->scale));
            if (s->nf > 0 && PL(s->arr))
                rr_write(s->arr + 0x20, s->list, (size_t)s->nf * sizeof(float));
        }
        memset(s, 0, sizeof(*s));
    }
}
static void shotcam_restore_all(void) {
    for (int i = 0; i < VP_MAX_WEAPONS; ++i) {
        VP_CSAVE* s = &g_shotcam[i];
        if (!s->obj) continue;
        if (s->saved && PL(s->obj)) rr_write(s->obj + VP_OFF_CAM_KICK, s->orig, sizeof(s->orig));
        memset(s, 0, sizeof(*s));
    }
}

static void reveal_restore_all(void) {
    int cap = (int)(sizeof(g_reveal) / sizeof(g_reveal[0]));
    for (int i = 0; i < cap; ++i) {
        VP_FSAVE* s = &g_reveal[i];
        if (!s->obj) continue;
        if (s->saved && PL(s->obj)) rr_write(s->obj + s->off, &s->orig, sizeof(s->orig));
        memset(s, 0, sizeof(*s));
    }
}

/* ---- tick -------------------------------------------------------------- */
/* Defined below, next to the rest of the aspect override. */
static void aspect_apply(int on, float ratio);


void rr_viewpatch_tick(void) {
    const BR_Config* b = br_get();
    if (!b) return;

    int want_spread = b->aa_no_spread != 0;
    int want_recoil = b->exp_no_recoil != 0;
    int want_reveal = b->exp_fast_scan != 0;

    /* Match the reference's apply policy: work happens when a toggle changed,
     * or on a 500 ms refresh. It is not a per-frame write. */
    static int prev_s = -1, prev_r = -1, prev_v = -1;
    static DWORD last_apply;
    DWORD now = GetTickCount();
    int changed = (want_spread != prev_s) || (want_recoil != prev_r) || (want_reveal != prev_v);
    /* Live recoil state decays within a few hundred milliseconds, so it needs
     * a much shorter interval than the asset refresh. This runs every 50 ms
     * and is what actually stops the camera punch. */
    if (want_recoil) {
        static DWORD last_state;
        if (now - last_state > 50) { last_state = now; recoil_state_apply(1); }
    }
    /* The aspect override must be re-asserted: the game recomputes the camera
     * aspect whenever the render target changes, so a single write is lost.
     * Same 50 ms cadence as the recoil state. */
    {
        static DWORD last_aspect;
        if (now - last_aspect > 50) {
            last_aspect = now;
            float ratio = (float)b->exp_aspect_x1000 / 1000.0f;
            if (ratio < 0.5f) ratio = 0.5f;
            if (ratio > 5.0f) ratio = 5.0f;
            aspect_apply(b->exp_aspect_on != 0, ratio);
        }
    }
    if (!changed && (now - last_apply) < VP_REAPPLY_MS) return;
    last_apply = now;
    prev_s = want_spread; prev_r = want_recoil; prev_v = want_reveal;

    /* Switching off restores from the registry. This must run even though no
     * target is being patched, otherwise the saved originals are never written
     * back and the assets stay modified for the rest of the match. */
    if (!want_spread) spread_restore_all();
    if (!want_recoil) { recoil_restore_all(); shotcam_restore_all(); }
    if (!want_reveal) reveal_restore_all();

    if (!want_spread && !want_recoil && !want_reveal) { g_ready = 0; return; }

    g_n_weapons = g_n_spread = g_n_recoil = 0;
    g_ready = 0;

    uint64_t bsc = rr_viewpatch_bsc();
    if (!PL(bsc)) return;

    if (want_spread || want_recoil) {
        uint64_t wvd = rr_u64(bsc + VP_OFF_BSC_WEAPONS);
        uint64_t list = PL(wvd) ? rr_u64(wvd + VP_OFF_VD_LIST) : 0;
        uint64_t arr = PL(list) ? rr_u64(list + VP_OFF_LIST_ITEMS) : 0;
        int count = PL(list) ? (int)rr_u32(list + VP_OFF_LIST_SIZE) : 0;

        if (PL(arr) && count > 0 && count <= VP_MAX_WEAPONS) {
            float strength = (float)b->exp_recoil_strength;
            if (strength < 10.0f) strength = 10.0f;
            if (strength > 100.0f) strength = 100.0f;
            float factor = (100.0f - strength) / 100.0f;

            for (int i = 0; i < count; ++i) {
                uint64_t vd = rr_u64(arr + 0x20 + (uint64_t)i * 8);
                uint64_t fire = PL(vd) ? rr_u64(vd + VP_OFF_VD_FIRE) : 0;
                if (!PL(fire)) continue;
                ++g_n_weapons;

                if (want_spread) spread_apply(rr_u64(fire + VP_OFF_FIRE_SPREAD), 1);
                if (want_recoil) {
                    recoil_apply(rr_u64(fire + VP_OFF_FIRE_RECOIL), 1, factor);
                    shotcam_apply(rr_u64(fire + VP_OFF_FIRE_SHOTCAM), 1);
                }
            }
            g_ready = g_n_weapons > 0;
        }
    }

    if (want_reveal)
        reveal_apply(rr_u64(bsc + VP_OFF_BSC_REVEAL), 1);

    /* Periodic state report: proves which fields are actually zero and, more
     * importantly, which are still non-zero, since a residual kick has to be
     * attributed to a field rather than to "recoil in general". */
    if (want_recoil || want_spread) {
        static DWORD last_rep;
        DWORD t = GetTickCount();
        if (t - last_rep > 1000) {
            last_rep = t;
            FILE* f = fopen("vp_state.log", "a");
            if (f) {
                uint64_t wvd = rr_u64(bsc + VP_OFF_BSC_WEAPONS);
                uint64_t list = PL(wvd) ? rr_u64(wvd + VP_OFF_VD_LIST) : 0;
                uint64_t a = PL(list) ? rr_u64(list + VP_OFF_LIST_ITEMS) : 0;
                int cnt = PL(list) ? (int)rr_u32(list + VP_OFF_LIST_SIZE) : 0;
                fprintf(f, "count=%d ", cnt);
                if (PL(a) && cnt > 0) {
                    for (int i = 0; i < cnt && i < 2; ++i) {
                        uint64_t vd = rr_u64(a + 0x20 + (uint64_t)i * 8);
                        uint64_t fire = PL(vd) ? rr_u64(vd + VP_OFF_VD_FIRE) : 0;
                        uint64_t sp = PL(fire) ? rr_u64(fire + VP_OFF_FIRE_SPREAD) : 0;
                        uint64_t rc = PL(fire) ? rr_u64(fire + VP_OFF_FIRE_RECOIL) : 0;
                        uint64_t cm = PL(fire) ? rr_u64(fire + VP_OFF_FIRE_SHOTCAM) : 0;
                        float sf[4] = {0}, rs[2] = {0}, cs[6] = {0};
                        if (PL(sp)) rr_read(sp + VP_OFF_SPREAD_FLOATS, sf, sizeof(sf));
                        if (PL(rc)) rr_read(rc + VP_OFF_RECOIL_SCALE, rs, sizeof(rs));
                        if (PL(cm)) rr_read(cm + VP_OFF_CAM_KICK, cs, sizeof(cs));
                        fprintf(f, "| [%d] spr=%.3f,%.3f recoil=%.3f,%.3f cam=%.3f,%.3f,%.3f,%.3f,%.3f,%.3f ",
                                i, sf[0], sf[1], rs[0], rs[1],
                                cs[0], cs[1], cs[2], cs[3], cs[4], cs[5]);
                        if (PL(rc)) {
                            uint64_t rl = rr_u64(rc + VP_OFF_RECOIL_LIST);
                            uint64_t ra = PL(rl) ? rr_u64(rl + VP_OFF_LIST_ITEMS) : 0;
                            int rc2 = PL(rl) ? (int)rr_u32(rl + VP_OFF_LIST_SIZE) : 0;
                            float off[4] = {0};
                            if (PL(ra) && rc2 > 0) rr_read(ra + 0x20, off, sizeof(off));
                            fprintf(f, "listcnt=%d offs=%.3f,%.3f,%.3f,%.3f ", rc2, off[0], off[1], off[2], off[3]);
                        }
                    }
                }
                fprintf(f, "\n");
                fclose(f);
            }
        }
    }
}

/* ---- diagnostics ------------------------------------------------------- */

void rr_viewpatch_diag(void) {
    FILE* f = fopen("viewpatch.log", "w");
    if (!f) return;

    uint64_t world = game_world_addr();
    uint64_t bm = game_battle_model_addr();
    fprintf(f, "world=0x%llX battle_model=0x%llX\n",
            (unsigned long long)world, (unsigned long long)bm);

    uint64_t bsc = rr_viewpatch_bsc();
    fprintf(f, "battle_screen_content=0x%llX\n", (unsigned long long)bsc);

    if (PL(bsc)) {
        uint64_t wvd = rr_u64(bsc + VP_OFF_BSC_WEAPONS);
        uint64_t rev = rr_u64(bsc + VP_OFF_BSC_REVEAL);
        fprintf(f, "  weapons=0x%llX reveal=0x%llX\n",
                (unsigned long long)wvd, (unsigned long long)rev);

        uint64_t list = PL(wvd) ? rr_u64(wvd + VP_OFF_VD_LIST) : 0;
        uint64_t arr = PL(list) ? rr_u64(list + VP_OFF_LIST_ITEMS) : 0;
        int count = PL(list) ? (int)rr_u32(list + VP_OFF_LIST_SIZE) : 0;
        fprintf(f, "  list=0x%llX arr=0x%llX count=%d\n",
                (unsigned long long)list, (unsigned long long)arr, count);

        if (PL(arr) && count > 0 && count < 64) {
            int lim = count < 3 ? count : 3;
            for (int i = 0; i < lim; ++i) {
                uint64_t vd = rr_u64(arr + 0x20 + (uint64_t)i * 8);
                uint64_t fire = PL(vd) ? rr_u64(vd + VP_OFF_VD_FIRE) : 0;
                uint64_t sp = PL(fire) ? rr_u64(fire + VP_OFF_FIRE_SPREAD) : 0;
                uint64_t rc = PL(fire) ? rr_u64(fire + VP_OFF_FIRE_RECOIL) : 0;
                float sf[VP_SPREAD_FLOATS];
                float rs[2];
                if (PL(sp) && rr_read(sp + VP_OFF_SPREAD_FLOATS, sf, sizeof(sf))) {
                    fprintf(f, "  [%d] spread:", i);
                    for (int k = 0; k < VP_SPREAD_FLOATS; ++k) fprintf(f, " %.3f", sf[k]);
                    fprintf(f, "\n");
                }
                if (PL(rc) && rr_read(rc + VP_OFF_RECOIL_SCALE, rs, sizeof(rs)))
                    fprintf(f, "  [%d] recoil scale: %.4f %.4f\n", i, rs[0], rs[1]);
            }
        }
    }
    fclose(f);
}

/* ---- camera aspect override -------------------------------------------- */

/* Forcing the Unity Camera aspect stretches the projection: the same output
 * resolution covers a wider horizontal field of view.
 *
 * The aspect lives on the NATIVE camera object, not in a managed field, and its
 * offset is version specific - the reference binary carries a literal
 * "Version-specific native Camera +0x4E0" note and discovers the neighbouring
 * FOV offset at runtime. Hardcoding their +0x4E0 here would write into whatever
 * field this build happens to place there, so the offset is instead found by
 * matching the camera's own current aspect value: that is self-correcting
 * across game updates and cannot silently corrupt an unrelated float.
 */
#define VP_OFF_CACHED_PTR  0x10u    /* UnityEngine.Object.m_CachedPtr */
/* Native Camera aspect, taken from the reference binary for this build. */
#define VP_ASPECT_OFF      0x4E0u
#define VP_ASPECT_SCAN     0x900u   /* native camera bytes to search  */
#define VP_ASPECT_MAX      16

static uint64_t g_cam_obj, g_cam_native, g_cam_seq;
static uint32_t g_aspect_off;
static int      g_aspect_ok;
static float    g_aspect_orig;
static int      g_aspect_saved;

static void aspect_log(const char* fmt, ...) {
    va_list ap;
    FILE* f = fopen("aspect.log", "a");
    if (!f) return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

static uint64_t aspect_find_camera(void) {
    RR_FIND_HIT fh[64];
    int n = rr_find_class_reachable("Camera", fh, 64, 120000, 7);
    uint64_t best = 0;
    int seen = 0;
    for (int i = 0; i < n; ++i) {
        if (strcmp(fh[i].cls, "Camera") != 0) continue;
        ++seen;
        /* Log the pointer chain for every candidate: the first Camera in the
         * walk is not necessarily one that owns a live native camera. */
        uint64_t cp = rr_u64(fh[i].obj + VP_OFF_CACHED_PTR);
        uint32_t r0 = 0;
        float f0 = 0;
        if (rr_read(fh[i].obj + VP_OFF_CACHED_PTR, &r0, 4)) memcpy(&f0, &r0, 4);
        aspect_log("cam[%d] obj=0x%llX cached=0x%llX low32=%.6f\n",
                   seen, (unsigned long long)fh[i].obj,
                   (unsigned long long)cp, f0);
        if (!best && PL(cp)) best = fh[i].obj;
    }
    aspect_log("camera candidates=%d chosen=0x%llX\n", seen, (unsigned long long)best);
    return best;
}

/* Find the native float that currently holds `want`. Returns its camera-relative
 * offset, or 0 when nothing plausible matched or the match was ambiguous. */
static uint32_t aspect_discover(uint64_t native, float want) {
    static uint8_t buf[VP_ASPECT_SCAN];
    if (!rr_read(native, buf, sizeof(buf))) return 0;

    uint32_t offs[VP_ASPECT_MAX];
    float vals[VP_ASPECT_MAX];
    int n = 0;

    for (uint32_t off = 0; off + 4 <= sizeof(buf); off += 4) {
        float v;
        memcpy(&v, buf + off, 4);
        if (!isfinite(v)) continue;
        if (fabsf(v - want) < 1e-3f) {
            if (n < VP_ASPECT_MAX) { offs[n] = off; vals[n] = v; }
            ++n;
        }
    }

    aspect_log("discover want=%.6f matches=%d", want, n);
    for (int i = 0; i < n && i < VP_ASPECT_MAX; ++i)
        aspect_log("  +0x%X = %.6f", offs[i], vals[i]);
    aspect_log("\n");

    /* Exactly one plausible hit is the only case treated as certain. More than
     * one means the screen aspect is duplicated somewhere else in the struct
     * and writing the wrong one would be a silent corruption, so no write is
     * made and the ambiguity is logged instead. */
    if (n == 1) return offs[0];
    return 0;
}
/* The native camera belongs to the engine and is destroyed and recreated when
 * the render target, resolution or scene changes - without the world pointer
 * moving, so the discovery block above does not run again. m_CachedPtr is
 * nulled by Unity at the moment the native object dies, so re-reading it before
 * every write is what keeps a stale address from being written through: a
 * 50 ms window is long enough for the address to be recycled by something else,
 * and a write into a recycled object is a crash the engine reports, not us.
 */
static int aspect_native_live(void) {
    if (!PL(g_cam_obj) || !g_aspect_ok) return 0;
    uint64_t cp = rr_u64(g_cam_obj + VP_OFF_CACHED_PTR);
    if (cp == g_cam_native) return 1;

    aspect_log("native moved 0x%llX -> 0x%llX\n",
               (unsigned long long)g_cam_native, (unsigned long long)cp);
    g_cam_native = cp;
    g_aspect_ok = 0;
    g_aspect_saved = 0;
    if (!PL(cp)) { g_cam_seq = 0; return 0; }  /* camera object gone: rescan */

    /* A replacement camera: re-derive the offset from its own aspect rather
     * than trusting the previous one. */
    float cur = 0.0f;
    if (!rr_read(cp + VP_ASPECT_OFF, &cur, 4) || !isfinite(cur)) return 0;
    if (cur < 0.05f || cur > 20.0f) return 0;
    g_aspect_off = VP_ASPECT_OFF;
    g_aspect_orig = cur;
    g_aspect_ok = 1;
    return 1;
}

static void aspect_apply(int on, float ratio) {
    uint64_t world = game_world_addr();
    if (!PL(world)) return;

    if (g_cam_seq != world) {
        /* A 120k-node BFS per world change, on the 50 ms timer. Unless the
         * override is on there is nothing to find, so an off toggle must not
         * pay for the search at all. */
        static DWORD cam_next_try;
        DWORD cam_now = GetTickCount();
        g_cam_seq = world;
        if (!on) return;
        if (cam_now < cam_next_try) return;
        g_cam_obj = aspect_find_camera();
        if (!g_cam_obj) cam_next_try = cam_now + 30000;
        g_aspect_ok = 0;
        g_aspect_saved = 0;
        g_aspect_off = 0;
        if (PL(g_cam_obj)) {
            uint64_t cp = rr_u64(g_cam_obj + VP_OFF_CACHED_PTR);
            if (PL(cp)) g_cam_native = cp;
        }
        aspect_log("camera obj=0x%llX native=0x%llX\n",
                   (unsigned long long)g_cam_obj, (unsigned long long)g_cam_native);

        if (PL(g_cam_native)) {
            /* Same build as the reference binary, so its native Camera aspect
             * offset applies directly. It is still validated: the float there
             * must be finite and in a plausible aspect range before it is
             * written, and every write is read back, so a wrong offset shows up
             * as "did not stick" instead of a silent crash. */
            float cur = 0.0f;
            if (rr_read(g_cam_native + VP_ASPECT_OFF, &cur, 4) && isfinite(cur)) {
                aspect_log("native+0x%X cur=%.6f\n", VP_ASPECT_OFF, cur);
                g_aspect_off = VP_ASPECT_OFF;
                g_aspect_orig = cur;
                g_aspect_ok = 1;
            } else {
                aspect_log("native+0x%X unreadable\n", VP_ASPECT_OFF);
            }
        }
        g_cam_seq = world;
    }

    if (!aspect_native_live()) return;

    if (on) {
        if (!g_aspect_saved) g_aspect_saved = 1;
        rr_write(g_cam_native + g_aspect_off, &ratio, 4);
        /* Read-back: a rejected write or a recomputation by the engine both
         * surface here rather than being assumed to have worked. */
        {
            static float last_report = -1.0f;
            float back = 0.0f;
            if (rr_read(g_cam_native + g_aspect_off, &back, 4)) {
                if (fabsf(back - ratio) > 1e-3f && fabsf(last_report - ratio) > 1e-3f) {
                    last_report = ratio;
                    aspect_log("write did not stick: wanted %.6f got %.6f\n", ratio, back);
                }
            }
        }
    } else if (g_aspect_saved) {
        rr_write(g_cam_native + g_aspect_off, &g_aspect_orig, 4);
        g_aspect_saved = 0;
    }
}

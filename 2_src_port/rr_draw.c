/* rr_draw.c - Render ROB RUN snapshots with the gpu.cpp drawing interface.
 *
 * The frame includes player labels, boxes, radar, world markers, vehicle hulls
 * and a skinned reference body. Full-rig poses are filtered in world space
 * before projection. When a rig is unavailable, estimated body points keep
 * basic markers visible. rr_game.c supplies snapshots; this module draws them.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <ctype.h>

#include "gpu.h"
#include "menu_bridge.h"
#include "rr_game.h"
#include "rr_draw.h"
#include "rr_cham_model.h"
#include "rr_body_joints.h"
#include "rr_vehicle_cham_model.h"

static RGBA slot_color(int i) {
    BR_Config* b = br_get();
    if (i < 0 || i >= BR_COLOR_COUNT) return RRGB(255, 255, 255);
    const unsigned char* c = b->color[i].rgb;
    return RARGB(255, c[0], c[1], c[2]);
}

/* Map replicated role names to marker colors for cops, robbers and civilians. */
static RGBA role_color(const char* role) {
    if (strstr(role, "cop")) return RRGB(90, 170, 255);
    if (strstr(role, "robber")) return RRGB(255, 86, 86);
    if (strstr(role, "hubber") || strstr(role, "civilian")) return RRGB(220, 220, 220);
    if (strstr(role, "citizen")) return RRGB(200, 230, 200);
    return 0;
}

static RGBA player_color(const RR_PLAYER* p) {
    if (p->relationships & RR_REL_CLAN) return RRGB(218, 153, 255);
    if (p->relationships & RR_REL_POLICE) return RRGB(86, 255, 246);
    if (p->dead) return slot_color(5);
    RGBA color = role_color(p->role);
    return color ? color : slot_color(0);
}

/* Select a dedicated chams palette entry from the replicated player role.
 * This is intentionally separate from player_color(), which remains the ESP
 * color source for boxes, skeletons, radar markers and labels.
 */
static RGBA player_cham_color(const RR_PLAYER* p) {
    const char* role = p->role;

    /* Visibility first, when enabled: whether a target can actually be shot
     * matters more than its role, and the cham is the largest thing on screen.
     * occluded is the LOS verdict from the same pass that colours the box, so
     * the two can never disagree: 1 = clear, 2 = behind geometry, 0 = not yet
     * traced. An untraced player keeps its role colour rather than being
     * painted as hidden, which would claim knowledge the trace does not have.
     */
    if (br_get()->cham_vis_color) {
        if (p->occluded == 1) return slot_color(BR_COLOR_CHAM_VISIBLE);
        if (p->occluded == 2) return slot_color(BR_COLOR_CHAM_HIDDEN);
    }

    if ((p->relationships & RR_REL_POLICE) || (role && strstr(role, "cop")))
        return slot_color(BR_COLOR_COP_CHAMS);

    if (role && (strstr(role, "robber") || strstr(role, "criminal")))
        return slot_color(BR_COLOR_CRIMINAL_CHAMS);

    /* Civilian aliases and unrecognized roles use the citizen setting. */
    return slot_color(BR_COLOR_CITIZEN_CHAMS);
}

static void corner_box(float x, float y, float w, float h, RGBA col, float stroke) {
    float cx = w * 0.28f;
    float cy = h * 0.28f;
    if (cx < 3) cx = 3;
    if (cy < 3) cy = 3;
    float l = x, t = y, r = x + w, b = y + h;
    gpu_pen(col, stroke);
    r_line(l, t, l + cx, t);
    r_line(l, t, l, t + cy);
    r_line(r, t, r - cx, t);
    r_line(r, t, r, t + cy);
    r_line(l, b, l + cx, b);
    r_line(l, b, l, b - cy);
    r_line(r, b, r - cx, b);
    r_line(r, b, r, b - cy);
}

typedef struct {
    uint64_t object, rig;
    int32_t id;
    uint32_t sampled_at;
    uint32_t last_used;
    int crouch, dead, inveh, full_rig;
    RR_V3 root;
    RR_V3 diag_delta, diag_bone;
    int diag_have_delta, diag_have_bone;
    RR_V3 diag_shape[3], diag_shape_older[3];
    int diag_shape_count;
    RR_V3 anchors[RR_MAX_BONES + 2]; /* feet, head, then skeleton points */
    float skin[RR_CHAM_BONES][12];
} CHAM_VISUAL_POSE;
static int g_cham_diag_enabled;
static RR_CHAM_DIAG g_cham_diag;
void cham_diag_enable(void) { memset(&g_cham_diag, 0, sizeof(g_cham_diag)); g_cham_diag_enabled = 1; }
RR_CHAM_DIAG cham_diag_results(void) { return g_cham_diag; }

static const CHAM_VISUAL_POSE* cham_visual_pose(const RR_PLAYER* p) {
    static CHAM_VISUAL_POSE poses[RR_MAX_PLAYERS];
    static uint32_t serial;
    ++serial;
    CHAM_VISUAL_POSE* previous = &poses[0];
    for (int i = 0; i < RR_MAX_PLAYERS; ++i) {
        CHAM_VISUAL_POSE* candidate = &poses[i];
        if (candidate->object == p->addr && candidate->id == p->id && candidate->rig == p->cham_rig) {
            previous = candidate;
            break;
        }
        if (serial - candidate->last_used > serial - previous->last_used) previous = candidate;
    }
    previous->last_used = serial;
    int same = previous->object == p->addr && previous->id == p->id && previous->rig == p->cham_rig &&
        previous->crouch == p->crouch && previous->dead == p->dead && previous->inveh == p->inveh &&
        previous->full_rig == p->full_rig;
    uint32_t elapsed = p->cham_sample_at - previous->sampled_at;
    if (same && elapsed == 0) {
        if (g_cham_diag_enabled) ++g_cham_diag.repeated;
        return previous;
    }

    const float* first_bone = p->cham_skin[0];
    /* A skin matrix includes the inverse bind transform. Its translation
       moves as the torso rotates, even when the character root is stationary. */
    RR_V3 root = p->mesh_bones ? p->pos :
        (RR_V3) {
        first_bone[3], first_bone[7], first_bone[11]
    };
    float dx = root.x - previous->root.x;
    float dy = root.y - previous->root.y;
    float dz = root.z - previous->root.z;
    int reset = !same || elapsed >= 100 || dx * dx + dy * dy + dz * dz > 0.64f;
    if (g_cham_diag_enabled) {
        ++g_cham_diag.fresh;
        int identity = previous->object == p->addr && previous->id == p->id && previous->rig == p->cham_rig;
        if (!identity) ++g_cham_diag.initial;
        else {
            if (!same) ++g_cham_diag.state;
            if (elapsed >= 100) ++g_cham_diag.gap;
            if (dx * dx + dy * dy + dz * dz > 0.64f) ++g_cham_diag.jump;
            if (elapsed > g_cham_diag.max_gap_ms) g_cham_diag.max_gap_ms = elapsed;
            float jump = sqrtf(dx * dx + dy * dy + dz * dz);
            if (jump > g_cham_diag.max_jump_m) g_cham_diag.max_jump_m = jump;
            RR_V3 bone = { p->cham_skin[RR_RIG_M_HEAD_1_JNT][3] - root.x,p->cham_skin[RR_RIG_M_HEAD_1_JNT][7] - root.y,p->cham_skin[RR_RIG_M_HEAD_1_JNT][11] - root.z };
            if (same && elapsed > 0 && elapsed < 100) {
                if (jump > .01f) {
                    ++g_cham_diag.moving_samples;
                    float prev_len = sqrtf(previous->diag_delta.x * previous->diag_delta.x + previous->diag_delta.y * previous->diag_delta.y + previous->diag_delta.z * previous->diag_delta.z);
                    float dot = dx * previous->diag_delta.x + dy * previous->diag_delta.y + dz * previous->diag_delta.z;
                    if (previous->diag_have_delta && prev_len > .01f && dot < -.5f * jump * prev_len) ++g_cham_diag.reversals;
                }
                if (previous->diag_have_bone) {
                    float bx = bone.x - previous->diag_bone.x, by = bone.y - previous->diag_bone.y, bz = bone.z - previous->diag_bone.z;
                    float delta = sqrtf(bx * bx + by * by + bz * bz);
                    if (delta > .15f) ++g_cham_diag.bone_jumps;
                    if (delta > g_cham_diag.max_bone_delta_m) g_cham_diag.max_bone_delta_m = delta;
                }
                const int indices[3] = { RR_RIG_M_HEAD_1_JNT,RR_RIG_L_ARM_2_JNT,RR_RIG_R_ARM_2_JNT };
                for (int q = 0;q < 3;++q) {
                    const float* mat = p->cham_skin[indices[q]];
                    RR_V3 now_shape = { mat[3] - root.x,mat[7] - root.y,mat[11] - root.z };
                    RR_V3 last = previous->diag_shape[q], older = previous->diag_shape_older[q];
                    float dx1 = now_shape.x - last.x, dy1 = now_shape.y - last.y, dz1 = now_shape.z - last.z;
                    float dx2 = now_shape.x - older.x, dy2 = now_shape.y - older.y, dz2 = now_shape.z - older.z;
                    if (previous->diag_shape_count >= 2 && dx1 * dx1 + dy1 * dy1 + dz1 * dz1 > .0225f && dx2 * dx2 + dy2 * dy2 + dz2 * dz2 < .0064f) {
                        if (q == 0) ++g_cham_diag.head_spikes;
                        else if (q == 1) ++g_cham_diag.left_spikes;
                        else ++g_cham_diag.right_spikes;
                    }
                    previous->diag_shape_older[q] = last;
                    previous->diag_shape[q] = now_shape;
                }
                if (previous->diag_shape_count < 2) ++previous->diag_shape_count;
            }
            else {
                previous->diag_shape_count = 0;
            }
            previous->diag_delta = (RR_V3){ dx,dy,dz }; previous->diag_have_delta = same && elapsed > 0 && elapsed < 100;
            previous->diag_bone = bone; previous->diag_have_bone = 1;
        }
        if (!identity) { previous->diag_have_delta = 0; previous->diag_have_bone = 0; previous->diag_shape_count = 0; }
    }
    /* Keep the filtered rig close to the current pose while damping small
     * animation jitter. A long filter makes moving targets visibly trail. */
    float blend = (float)elapsed / ((float)elapsed + 3.0f);
    if (reset) {
        memcpy(previous->skin, p->cham_skin, sizeof(previous->skin));
    }
    else {
        /* Carry the entire pose with the live root immediately. Filter only
         * the remaining bone motion so the body stays with the runner. */
        for (int bone = 0; bone < RR_CHAM_BONES; ++bone) {
            float* smoothed = previous->skin[bone];
            const float* live = p->cham_skin[bone];
            if (!isfinite(live[0]) || !isfinite(smoothed[0])) {
                memcpy(smoothed, live, sizeof(previous->skin[bone]));continue;
            }
            /* Keep the root and torso responsive; damp arm/hand jitter and
             * damp the legs separately while seated in a moving vehicle. */
            float bone_blend = blend;
            if (bone >= RR_RIG_L_ARM_0_JNT && bone <= RR_RIG_R_ARMTWIST_JNT)
                bone_blend = (float)elapsed / ((float)elapsed + 20.0f);
            else if (p->inveh && bone >= RR_RIG_L_LEG_1_JNT && bone <= RR_RIG_R_FOOT_2_JNT)
                bone_blend = (float)elapsed / ((float)elapsed + 14.0f);
            smoothed[3] += dx;
            smoothed[7] += dy;
            smoothed[11] += dz;
            for (int component = 0; component < 12; ++component)
                smoothed[component] += (live[component] - smoothed[component]) * bone_blend;
        }
    }
    /* Project markers from the same filtered world pose as the mesh. Keep
       camera motion immediate by applying this before screen projection. */
    for (int i = 0; i < RR_MAX_BONES + 2; ++i) {
        if (p->full_rig && i >= 2) {
            int bone = i - 2;
            if (!isfinite(p->bone[bone][0]) || !isfinite(p->bone[bone][1]) || !isfinite(p->bone[bone][2])) {
                previous->anchors[i] = (RR_V3){ NAN,NAN,NAN };continue;
            }
            const float* m = previous->skin[bone];
            const float* a = rr_cham_bones[bone].anchor;
            previous->anchors[i] = (RR_V3){
                m[0] * a[0] + m[1] * a[1] + m[2] * a[2] + m[3],
                m[4] * a[0] + m[5] * a[1] + m[6] * a[2] + m[7],
                m[8] * a[0] + m[9] * a[1] + m[10] * a[2] + m[11] };
            continue;
        }
        RR_V3 live;
        if (i == 0) live = p->pos;
        else if (i == 1) live = p->head;
        else memcpy(&live, p->bone[i - 2], sizeof(live));
        RR_V3* anchor = &previous->anchors[i];
        if (reset) *anchor = live;
        else {
            anchor->x += dx + (live.x - anchor->x - dx) * blend;
            anchor->y += dy + (live.y - anchor->y - dy) * blend;
            anchor->z += dz + (live.z - anchor->z - dz) * blend;
        }
    }
    previous->object = p->addr;
    previous->id = p->id;
    previous->rig = p->cham_rig;
    previous->sampled_at = p->cham_sample_at;
    previous->crouch = p->crouch;
    previous->dead = p->dead;
    previous->inveh = p->inveh;
    previous->full_rig = p->full_rig;
    previous->root = root;
    return previous;
}
void cham_diag_sample(const RR_PLAYER* player) {
    if (player && player->valid && !player->local && !player->is_vehicle && !player->is_loot &&
        player->cham_valid && player->cham_rig && player->cham_sample_at) (void)cham_visual_pose(player);
}

/* Triangles queued into the mesh batch since the last gpu_mesh_flush().
 * r_fill_triangles silently drops everything past 400000 vertices (133333
 * triangles), so the cham loop flushes before a full lobby can overflow the
 * batch. Only the glow passes feed this counter; the vehicle batch is flushed
 * before the player loop starts. */
static int g_cham_queued_tris;
/* Whole-frame cham budget, in glow passes. Reset at the start of each cham
 * pass and spent nearest-first, so a crowded scene degrades gracefully
 * instead of drawing everything at full cost. 44 passes is roughly the
 * cost that held ~1 ms with 30 players on screen. */
static int g_cham_frame_left;

/* Saturated, full-value version of a palette entry. The glow keeps the role
 * hue (red for criminals, blue for police) but drops the pastel mix, so the
 * light reads as emitted rather than painted. Neutral entries stay neutral. */
static RGBA cham_glow_hue(RGBA base) {
    int r = (int)((base >> 16) & 0xFF), g = (int)((base >> 8) & 0xFF), b = (int)(base & 0xFF);
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    if (mx <= 0) return RRGB(255, 255, 255);
    if (mx == mn) return RRGB(mx, mx, mx);
    int range = mx - mn;
    return RRGB((r - mn) * 255 / range, (g - mn) * 255 / range, (b - mn) * 255 / range);
}

static RGBA cham_tint(RGBA hue, int alpha) {
    return RARGB(alpha, (hue >> 16) & 0xFF, (hue >> 8) & 0xFF, hue & 0xFF);
}

/* A fifth of white mixed into the hue: the outline then reads as light rather
 * than as a painted edge. */
static RGBA cham_rim_color(RGBA hue, int alpha) {
    int r = (int)((hue >> 16) & 0xFF), g = (int)((hue >> 8) & 0xFF), b = (int)(hue & 0xFF);
    return RARGB(alpha, r + (255 - r) / 5, g + (255 - g) / 5, b + (255 - b) / 5);
}

/* Front-facing triangle list for one character, rebuilt every frame. Every
 * pass of a character writes one flat colour, so a triangle that a nearer
 * triangle covers contributes nothing but rasteriser work. Dropping one
 * winding halves that work and leaves the silhouette intact: the mesh is
 * closed, so the remaining winding still covers every pixel of it (verified
 * over the rest pose, 100% coverage kept). */
static unsigned short g_cham_front[RR_CHAM_TRIANGLES * 3];
static int g_cham_front_tris;

/* One glow pass: the same silhouette, pushed grow_px along the per-vertex
 * screen direction and written with a flat tint.
 *
 * r_fill_triangles writes premultiplied pixels straight into the composition
 * target and the mesh batch is drawn without blending, so a later pass
 * replaces the pixels of an earlier one. Drawing the silhouette wide first and
 * tighter afterwards therefore yields concentric bands of light instead of
 * stacked translucent layers, which is what the passes below rely on.
 * Vertices the projection rejected stay NaN and drop their triangles. */
static int cham_glow_pass(const float* points, const float* dirs, int count,
                          float grow_px, RGBA color) {
    static float expanded[RR_CHAM_VERTICES * 2];
    for (int i = 0; i < count; ++i) {
        float x = points[i * 2], y = points[i * 2 + 1];
        if (!isfinite(x) || !isfinite(y)) { expanded[i * 2] = expanded[i * 2 + 1] = NAN; continue; }
        expanded[i * 2] = x + dirs[i * 2] * grow_px;
        expanded[i * 2 + 1] = y + dirs[i * 2 + 1] * grow_px;
    }
    int drawn = r_fill_triangles(expanded, count, g_cham_front, g_cham_front_tris, color);
    g_cham_queued_tris += drawn;
    return drawn;
}

/* Render the offline shared game mesh, skinned to this character's live rig.
 * Clothing and body variations may differ from this shared reference mesh.
 *
 * The body is drawn as a glowing silhouette rather than a flat fill: three
 * passes over one projection, widest and faintest first.
 *   +3.2 px  11%  bloom bleeding off the body, the soft edge of the light
 *   +1.0 px  86%  saturated rim, 2.8 px wide once the core cuts inside it
 *   -1.8 px  27%  translucent volume, the game stays readable through it
 * A per-pixel blur would cost far more; this costs two extra triangle
 * emissions per character plus one 94-point joint projection. */
static int mesh_highlight(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh, RGBA color,
                           int max_passes) {
    if (!p->cham_valid) return 0;
    const float (*skin)[12] = p->cham_skin;
    if (p->cham_rig && p->cham_sample_at) skin = cham_visual_pose(p)->skin;
    float points[RR_CHAM_VERTICES * 2];
    RR_V3 positions[RR_CHAM_VERTICES];
    unsigned char dominant[RR_CHAM_VERTICES];
    for (int i = 0;i < RR_CHAM_VERTICES;++i) {
        const RR_CHAM_VERTEX* v = &rr_cham_vertices[i]; RR_V3 world = { 0,0,0 }; float total = 0, best = 0;
        int best_bone = -1;
        for (int k = 0;k < 4;++k) {
            float w = v->weight[k]; int bone = v->bone[k];
            if (w <= 0.0001f || bone >= RR_CHAM_BONES) continue;
            const float* m = skin[bone];
            world.x += w * (m[0] * v->p[0] + m[1] * v->p[1] + m[2] * v->p[2] + m[3]);
            world.y += w * (m[4] * v->p[0] + m[5] * v->p[1] + m[6] * v->p[2] + m[7]);
            world.z += w * (m[8] * v->p[0] + m[9] * v->p[1] + m[10] * v->p[2] + m[11]);
            if (w > best) { best = w; best_bone = bone; }
            total += w;
        }
        dominant[i] = best_bone < 0 ? 0xFF : (unsigned char)best_bone;
        positions[i].x = positions[i].y = positions[i].z = NAN;
        if (total < 0.9f || total>1.1f || !isfinite(world.x) || !isfinite(world.y) || !isfinite(world.z)) continue;
        float dx = world.x - p->pos.x, dy = world.y - p->pos.y, dz = world.z - p->pos.z;
        if (dx * dx + dy * dy + dz * dz > 36.0f) continue;
        positions[i] = world;
    }
    game_w2s_many(cam, positions, RR_CHAM_VERTICES, vw, vh, points);

    /* Off-screen characters skip every pass. */
    float left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
    for (int i = 0; i < RR_CHAM_VERTICES; ++i) {
        float x = points[i * 2], y = points[i * 2 + 1];
        if (!isfinite(x) || !isfinite(y)) continue;
        left = fminf(left, x); right = fmaxf(right, x);
        top = fminf(top, y); bottom = fmaxf(bottom, y);
    }
    float span_y = bottom - top;
    if (!(right - left > 0.5f) || !(span_y > 0.5f)) return 0;
    if (right < -8.0f || bottom < -8.0f || left > vw + 8.0f || top > vh + 8.0f) return 0;
    float centre_x = (left + right) * 0.5f, centre_y = (top + bottom) * 0.5f;
    /* A 200 px tall character gets the full offsets. Further away the body is
     * only a few dozen pixels tall, and a fixed 1.8 px core shrink would eat
     * the silhouette down to a sliver, so the offsets follow the screen size
     * and stop shrinking at 35%. */
    float glow_scale = span_y / 200.0f;
    if (glow_scale > 1.0f) glow_scale = 1.0f;
    if (glow_scale < 0.35f) glow_scale = 0.35f;

    /* Outward screen direction per vertex: away from the vertex's dominant
     * joint, which is the surface normal of a limb. A single radial offset
     * from the body centre would slide whole limbs sideways and close the gaps
     * between the legs; joint-relative directions expand each limb about its
     * own axis. Vertices sitting on top of their joint, or whose joint is
     * behind the camera, fall back to the body centre. */
    RR_V3 anchors[RR_CHAM_BONES];
    float joints[RR_CHAM_BONES * 2];
    for (int b = 0; b < RR_CHAM_BONES; ++b) {
        const float* m = skin[b];
        const float* a = rr_cham_bones[b].anchor;
        anchors[b] = (RR_V3){
            m[0] * a[0] + m[1] * a[1] + m[2] * a[2] + m[3],
            m[4] * a[0] + m[5] * a[1] + m[6] * a[2] + m[7],
            m[8] * a[0] + m[9] * a[1] + m[10] * a[2] + m[11]
        };
    }
    game_w2s_many(cam, anchors, RR_CHAM_BONES, vw, vh, joints);
    static float dirs[RR_CHAM_VERTICES * 2];
    for (int i = 0; i < RR_CHAM_VERTICES; ++i) {
        float x = points[i * 2], y = points[i * 2 + 1];
        dirs[i * 2] = dirs[i * 2 + 1] = 0;
        if (!isfinite(x) || !isfinite(y)) continue;
        float ox = centre_x, oy = centre_y;
        int b = dominant[i];
        if (b < RR_CHAM_BONES && isfinite(joints[b * 2]) && isfinite(joints[b * 2 + 1])) {
            ox = joints[b * 2]; oy = joints[b * 2 + 1];
        }
        float dx = x - ox, dy = y - oy;
        float len = sqrtf(dx * dx + dy * dy);
        if (len > 0.75f) { dirs[i * 2] = dx / len; dirs[i * 2 + 1] = dy / len; }
    }

    /* Keep the winding that faces the camera. Either winding covers the whole
     * silhouette of this closed mesh; keeping one halves every pass below. */
    g_cham_front_tris = 0;
    for (int i = 0; i < RR_CHAM_TRIANGLES; ++i) {
        int a = rr_cham_triangles[i * 3], b = rr_cham_triangles[i * 3 + 1], c = rr_cham_triangles[i * 3 + 2];
        float ax = points[a * 2], ay = points[a * 2 + 1];
        float bx = points[b * 2], by = points[b * 2 + 1];
        float cx = points[c * 2], cy = points[c * 2 + 1];
        float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
        if (!(area > 0.0f)) continue;
        g_cham_front[g_cham_front_tris * 3] = (unsigned short)a;
        g_cham_front[g_cham_front_tris * 3 + 1] = (unsigned short)b;
        g_cham_front[g_cham_front_tris * 3 + 2] = (unsigned short)c;
        ++g_cham_front_tris;
    }
    if (g_cham_front_tris < 16) return 0;

    RGBA hue = cham_glow_hue(color);
    int drew = 0;
    /* Passes, cheapest-useful first.
     *
     * The rim is the pass that carries the silhouette, so it is always drawn.
     * The inner volume and the outer halo are embellishments: they are added
     * only while both this character's allowance and the frame's remaining
     * triangle budget permit. Every pass costs g_cham_front_tris triangles,
     * so the budget is spent in triangles rather than guessed per player.
     *
     * Before this, pass count depended on distance alone, so a crowded scene
     * drew the full three passes for everyone in range and the draw path
     * reached 12-31 ms; the frame rate then swung with how many chams happened
     * to be on screen. The budget makes the cost of a dense scene independent
     * of the number of players in it.
     */
    int want = max_passes < 1 ? 1 : (max_passes > 3 ? 3 : max_passes);
    float d = p->dist;
    if (!isfinite(d) || d < 0.0f) d = 0.0f;
    if (d > 70.0f && want > 1) want = 1;
    else if (d > 35.0f && want > 2) want = 2;
    if (want > g_cham_frame_left) want = g_cham_frame_left;
    if (want < 1) return 0;

    /* Rim first: it is the pass that must never be dropped. */
    drew += cham_glow_pass(points, dirs, RR_CHAM_VERTICES, 1.0f * glow_scale, cham_rim_color(hue, 0xE0));
    if (want >= 2) {
        drew += cham_glow_pass(points, dirs, RR_CHAM_VERTICES, -1.8f * glow_scale, cham_tint(hue, 0x42));
    }
    if (want >= 3) {
        drew += cham_glow_pass(points, dirs, RR_CHAM_VERTICES, 3.2f * glow_scale, cham_tint(hue, 0x22));
    }
    g_cham_frame_left -= want;
    return drew > 0;
}

/* Draw anatomical parent links. Attachment helpers can be parked at the
 * character origin and must not appear as body skeleton segments. */
static void draw_full_skeleton(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh) {
    RR_V3 world[RR_CHAM_BONES]; float xy[RR_CHAM_BONES * 2];
    memcpy(world, p->bone, sizeof(world));
    game_w2s_many(cam, world, RR_CHAM_BONES, vw, vh, xy);
    for (int b = 0;b < RR_CHAM_BONES;++b) {
        int parent = rr_cham_bones[b].parent;
        if (parent < 0 || parent >= RR_CHAM_BONES) continue;
        if (!rr_rig_is_skeleton_joint(b) || !rr_rig_is_skeleton_joint(parent))continue;
        float x = xy[b * 2], y = xy[b * 2 + 1], px = xy[parent * 2], py = xy[parent * 2 + 1];
        if (isfinite(x) && isfinite(y) && isfinite(px) && isfinite(py)) r_line(px, py, x, y);
    }
}

/* Build short labels without variadic formatting in the draw loop. */
static void fmt_num(char* out, size_t n, unsigned v, const char* suffix) {
    char tmp[16];
    int k = 0;
    size_t o = 0;
    if (!n) return;
    do { tmp[k++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && k < 15);
    while (k > 0 && o + 1 < n) out[o++] = tmp[--k];
    while (suffix && *suffix && o + 1 < n) out[o++] = *suffix++;
    out[o] = 0;
}
static void fmt_copy(char* out, size_t n, const char* a, const char* b) {
    size_t o = 0;
    if (!n) return;
    if (a) while (*a && o + 1 < n) out[o++] = *a++;
    if (b) while (*b && o + 1 < n) out[o++] = *b++;
    out[o] = 0;
}

static int world_marker_visible(const RR_PLAYER* p, const BR_Config* b) {
    return ((p->is_loot == 1 && b->show_loot) || (p->is_loot == 2 && b->show_loot_nodes))
        ? br_loot_rarity_visible(b, p->loot_rarity)
        : (p->is_loot == 3 && b->show_containers) ||
        (p->is_loot == 4 && b->show_doors) ||
        (p->is_loot == 5 && b->show_dropped_loot) ||
        (p->is_loot == 6 && b->show_vehicle_loot);
}

static void draw_radar(const RR_PLAYER* arr, int n, const RR_CAMERA* cam,
    int vw, int vh, const BR_Config* b) {
    const RR_PLAYER* local = NULL;
    for (int i = 0; i < n; ++i) {
        if (arr[i].valid && arr[i].local == RR_LOCAL_CONFIRMED) {
            local = &arr[i];
            break;
        }
    }
    /* Match the centre of ROB RUN's top-left minimap at 1920x1080; scale the
     * HUD coordinates with height so the overlay follows the game client. */
    float width = fminf((float)vh * (210.0f / 1080.0f), (float)vw * .25f);
    float height = fminf((float)vh * (180.0f / 1080.0f), (float)vw * .25f);
    if (!local || width < 70.0f || height < 70.0f || b->radar_range <= 0) return;
    float fx = cam->fwd.x, fz = cam->fwd.z;
    float length = hypotf(fx, fz);
    if (!(length > 0.01f) || !isfinite(length)) {
        fx = sinf(local->rot_yaw);
        fz = cosf(local->rot_yaw);
    }
    else {
        fx /= length;
        fz /= length;
    }
    float cx = (float)vh * (148.0f / 1080.0f);
    float cy = (float)vh * (130.0f / 1080.0f);
    float left = cx - width * .5f, top = cy - height * .5f;
    float plot_x = width * .5f - 6.0f, plot_y = height * .5f - 6.0f;
    float range = (float)b->radar_range;
    /* The transparent centre leaves the game's map and icons visible. */
    r_rect(left, top, width, height, RARGB(180, 230, 224, 245), 1.0f);

    for (int i = 0; i < n; ++i) {
        const RR_PLAYER* p = &arr[i];
        if (!p->valid || p->local) continue;
        if (p->is_vehicle && (!b->radar_world || !b->show_vehicle_markers)) continue;
        if (p->is_loot) {
            if (!b->radar_world || !world_marker_visible(p, b)) continue;
        }
        else if (!p->is_vehicle && !rr_relationship_allowed(p->relationships, b->show_clan, b->show_police)) continue;
        float dx = p->pos.x - local->pos.x, dz = p->pos.z - local->pos.z;
        float lateral = dx * fz - dz * fx, forward = dx * fx + dz * fz;
        if (!(fabsf(lateral) <= range && fabsf(forward) <= range)) continue;
        float x = cx + lateral * (plot_x / range), y = cy - forward * (plot_y / range);
        if (p->is_vehicle) {
            r_fill_ellipse(x, y, 2.8f, 2.8f, RRGB(255, 214, 110));
            continue;
        }
        if (p->is_loot) {
            RGBA color = p->is_loot == 1 ? RRGB(235, 235, 235) :
                p->is_loot == 2 ? RRGB(201, 155, 255) :
                p->is_loot == 3 ? RRGB(255, 190, 92) :
                p->is_loot == 4 ? RRGB(200, 200, 200) :
                p->is_loot == 5 ? RRGB(111, 232, 145) : RRGB(105, 178, 255);
            r_fill_ellipse(x, y, 2.3f, 2.3f, color);
            continue;
        }
        RGBA color = player_color(p);
        if (p->dead) r_ellipse(x, y, 3.0f, 3.0f, color, 1.0f);
        else {
            r_fill_ellipse(x, y, 4.5f, 4.5f, RRGB(16, 11, 25));
            r_fill_ellipse(x, y, 3.1f, 3.1f, color);
        }
    }
}

/* Out-of-FOV arrows.
 *
 * A target behind or outside the view has no screen position, so the arrow is
 * placed where the view ray toward it crosses the screen border. Only the
 * horizontal bearing is used: it stays stable when the camera pitches, and a
 * target straight behind resolves to a side rather than an arbitrary corner.
 */
static void draw_oof(const RR_PLAYER* arr, int n, const RR_CAMERA* cam,
    int vw, int vh, const BR_Config* b) {
    if (!b->show_oof || !arr || !cam || !cam->valid || vw < 32 || vh < 32) return;
    const RR_PLAYER* local = NULL;
    for (int i = 0; i < n; ++i)
        if (arr[i].valid && arr[i].local == RR_LOCAL_CONFIRMED) { local = &arr[i]; break; }
    if (!local) return;
    float fx = cam->fwd.x, fz = cam->fwd.z;
    float fl = hypotf(fx, fz);
    if (!(fl > 0.01f)) return;
    fx /= fl; fz /= fl;
    float cx = vw * 0.5f, cy = vh * 0.5f;
    float margin = 34.0f;
    float halfw = cx - margin, halfh = cy - margin;
    float range = (float)(b->oof_range > 0 ? b->oof_range : 30000) / 100.0f;
    for (int i = 0; i < n; ++i) {
        const RR_PLAYER* p = &arr[i];
        if (!p->valid || p->local || p->is_vehicle || p->is_loot || p->dead || p->hidden_in_object) continue;
        if (!rr_relationship_allowed(p->relationships, b->show_clan, b->show_police)) continue;
        if (!isfinite(p->dist) || p->dist > range) continue;
        /* Inside the drawn FOV the ESP already marks it; an arrow would double up. */
        float sx, sy;
        if (game_w2s(cam, &p->head, vw, vh, &sx, &sy)) continue;
        float dx = p->pos.x - local->pos.x, dz = p->pos.z - local->pos.z;
        float lateral = dx * fz - dz * fx, forward = dx * fx + dz * fz;
        float ll = hypotf(lateral, forward);
        if (!(ll > 0.05f)) continue;
        /* Direction in the local frame: x right, y up on screen, so the
         * bearing is mirrored for x to keep it pointing at the target. */
        float dirx = lateral / ll, diry = -forward / ll;
        float t = fminf(halfw / fmaxf(fabsf(dirx), 1e-4f),
                        halfh / fmaxf(fabsf(diry), 1e-4f));
        float ax = cx + dirx * t, ay = cy + diry * t;
        float px = -diry, py = dirx;
        RGBA color = player_color(p);
        float tri[6] = {
            ax + dirx * 7.0f,        ay + diry * 7.0f,
            ax - dirx * 3.0f + px * 5.5f, ay - diry * 3.0f + py * 5.5f,
            ax - dirx * 3.0f - px * 5.5f, ay - diry * 3.0f - py * 5.5f
        };
        static const unsigned short idx[3] = { 0, 1, 2 };
        r_fill_triangles(tri, 3, idx, 1, color);
    }
}

static const RR_VEHICLE_MESH* vehicle_mesh(const RR_PLAYER* p) {
    char key[RR_NAME_MAX];
    size_t length = 0;
    for (const unsigned char* c = (const unsigned char*)p->name; *c && length < sizeof(key) - 1; ++c) {
        if (isalnum(*c)) key[length++] = (char)tolower(*c);
    }
    key[length] = '\0';
    for (size_t i = 0; i < sizeof(rr_vehicle_meshes) / sizeof(rr_vehicle_meshes[0]); ++i) {
        const RR_VEHICLE_MESH* mesh = &rr_vehicle_meshes[i];
        if (strstr(key, mesh->name)) return mesh;
    }
    return NULL;
}

static void draw_vehicle_cham(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh) {
    const RR_VEHICLE_MESH* mesh = vehicle_mesh(p);
    if (!mesh) return;
    RR_V3 positions[RR_VEHICLE_MESH_MAX_VERTICES];
    float projected[2 * RR_VEHICLE_MESH_MAX_VERTICES];
    const float* pose = p->vehicle_pose;
    for (int i = 0; i < mesh->vertices; ++i) {
        const short* v = mesh->positions + 3 * i;
        float x = v[0] * 0.001f, y = v[1] * 0.001f, z = v[2] * 0.001f;
        positions[i] = (RR_V3){
            pose[0] * x + pose[1] * y + pose[2] * z + pose[3],
            pose[4] * x + pose[5] * y + pose[6] * z + pose[7],
            pose[8] * x + pose[9] * y + pose[10] * z + pose[11]
        };
    }
    game_w2s_many(cam, positions, mesh->vertices, vw, vh, projected);
    float left = INFINITY, top = INFINITY, right = -INFINITY, bottom = -INFINITY;
    for (int i = 0; i < mesh->vertices; ++i) {
        float x = projected[2 * i], y = projected[2 * i + 1];
        if (!isfinite(x) || !isfinite(y)) continue;
        left = fminf(left, x); right = fmaxf(right, x);
        top = fminf(top, y); bottom = fmaxf(bottom, y);
    }
    if (right < 0 || bottom < 0 || left > vw || top > vh || right - left < 2.0f || bottom - top < 2.0f) return;
    /* Keep vehicle chams independent from player ESP and player chams colors. */
    RGBA color = slot_color(BR_COLOR_VEHICLE_CHAMS);
    r_fill_triangles(projected, mesh->vertices, mesh->triangles, mesh->faces, color);
}

static void draw_loot(const RR_PLAYER* p, const RR_CAMERA* cam, int vw, int vh) {
    static const char* const rarity_names[] = { "", "Common", "Uncommon", "Rare", "Epic", "Legendary", "Exotic" };
    static const RGBA rarity_colors[] = {
        RRGB(230, 230, 230), RRGB(230, 230, 230), RRGB(111, 232, 145), RRGB(105, 178, 255),
        RRGB(211, 155, 255), RRGB(255, 190, 92), RRGB(255, 113, 149)
    };
    float x, y;
    if (!game_w2s(cam, &p->pos, vw, vh, &x, &y)) return;
    int rarity = p->loot_rarity >= 1 && p->loot_rarity <= 6 ? p->loot_rarity : 0;
    const char* name = p->name[0] ? p->name : "Loot";
    const char* prefix = p->is_loot == 2 ? "Node: " : "";
    char label[RR_NAME_MAX + 80];
    /* A container reports its contents when the server has revealed them.
     * Zero slots is meaningful: it is what an unopened box looks like. */
    if (p->is_loot == 3) {
        if (p->loot_slots > 0)
            snprintf(label, sizeof(label), "Container [%d] %s (%.0f m)",
                p->loot_slots, p->loot_value > 0 ? "value" : "no price", p->dist);
        else
            snprintf(label, sizeof(label), "Container [empty] (%.0f m)", p->dist);
        if (p->loot_value > 0) {
            char value[32];
            snprintf(value, sizeof value, " $%lld", p->loot_value);
            strncat(label, value, sizeof(label) - strlen(label) - 1);
        }
    }
    else snprintf(label, sizeof(label), "%s%s%s%s (%.0f m)", prefix, name,
        rarity ? " / " : "", rarity_names[rarity], p->dist);
    RGBA color = rarity_colors[rarity];
    if (p->is_loot == 2) r_ellipse(x, y, 4.0f, 4.0f, color, 1.5f);
    else r_fill_ellipse(x, y, 4.0f, 4.0f, color);
    gpu_font(12.0f);
    r_text(x, y + 6.0f, label, color, RT_CENTER | RT_OUTLINE);
}

/* Rounded pill. Three primitives, because the backend has no rounded rect:
 * a body rectangle plus one circle at each end.
 */
static void r_pill(float cx, float cy, float w, float h, RGBA c) {
    float r = h * 0.5f;
    if (w < h) w = h;
    r_fill(cx - w * 0.5f + r, cy - r, w - 2.0f * r, h, c);
    r_fill_ellipse(cx - w * 0.5f + r, cy, r, r, c);
    r_fill_ellipse(cx + w * 0.5f - r, cy, r, r, c);
}

/* Pill height for a font size. Single source of the +7 padding so a caller can
 * stack pills without hardcoding the height. */
static float pill_height(float px) { return px + 7.0f; }

/* One line of text on a dark pill, centred on (cx,cy). Returns the pill
 * height so a caller can stack the next one below it.
 */
static float draw_pill_text(float cx, float cy, const char* s, float px,
                            RGBA fg, RGBA bg) {
    if (!s || !s[0]) return 0.0f;
    gpu_font(px);
    float tw = r_text_width(s);
    float h = pill_height(px);
    r_pill(cx, cy, tw + px * 1.30f, h, bg);
    r_text(cx, cy - px * 0.54f, s, fg, RT_CENTER);
    return h;
}

/* Rebuild a display name from a replicated weapon id.
 *
 * The id is a lowercase concatenation with no display name anywhere in the
 * metadata ("kl545_m2", "kl_545_m_2", "dp9_m1"), so the label is derived:
 * a letter run followed by a digit run becomes LETTERS-DIGITS, and a bare
 * "m<digit>" run becomes Mk<digit>. That reproduces the names the game shows
 * ("KL-545 Mk2") without a lookup table that would rot on the next patch.
 */
static void weapon_display(const char* id, char* out, size_t n) {
    if (!out || n < 2) return;
    out[0] = 0;
    if (!id || !id[0]) return;
    /* Tokenise on underscore into letter/digit runs, then merge a letters-only
     * token with a digits-only token that follows it: the id is written both
     * "kl545_m2" and "kl_545_m_2" for the same weapon, and only the merged form
     * names it correctly. */
    char let[16][12]; char dig[16][12]; int nt = 0;
    const char* q = id;
    while (*q && nt < 16) {
        char L[12]; int nl = 0;
        char D[12]; int nd = 0;
        while (*q && *q != (char)95) {
            char ch = *q++;
            if (ch >= (char)65 && ch <= (char)90) ch = (char)(ch + 32);
            if (ch >= (char)97 && ch <= (char)122) { if (nl < 11) L[nl++] = ch; }
            else if (ch >= (char)48 && ch <= (char)57) { if (nd < 11) D[nd++] = ch; }
        }
        if (*q == (char)95) ++q;
        if (!nl && !nd) continue;
        L[nl] = 0; D[nd] = 0;
        /* A letters-only token joins the digits-only token after it. */
        if (nl && !nd) {
            const char* save = q;
            char L2[12]; int nl2 = 0; char D2[12]; int nd2 = 0;
            while (*save && *save != (char)95) {
                char ch = *save++;
                if (ch >= (char)65 && ch <= (char)90) ch = (char)(ch + 32);
                if (ch >= (char)97 && ch <= (char)122) { if (nl2 < 11) L2[nl2++] = ch; }
                else if (ch >= (char)48 && ch <= (char)57) { if (nd2 < 11) D2[nd2++] = ch; }
            }
            if (!nl2 && nd2) {
                q = save; if (*q == (char)95) ++q;
                memcpy(dig[nt], D2, (size_t)nd2); dig[nt][nd2] = 0;
            } else {
                dig[nt][0] = 0;
            }
        } else {
            memcpy(dig[nt], D, (size_t)nd); dig[nt][nd] = 0;
        }
        memcpy(let[nt], L, (size_t)nl); let[nt][nl] = 0;
        ++nt;
    }
    size_t o = 0;
    for (int i = 0; i < nt && o + 24 < n; ++i) {
        int nl = (int)strlen(let[i]), nd = (int)strlen(dig[i]);
        if (!nl && !nd) continue;
        /* "s<digit>" is a skin variant, not part of the weapon name. */
        if (nl == 1 && let[i][0] == (char)115 && nd) continue;
        if (o) out[o++] = (char)32;
        if (nl == 1 && let[i][0] == (char)109 && nd) {
            if (o + 3 < n) { out[o++] = (char)77; out[o++] = (char)107; }
            for (int d = 0; d < nd && o + 1 < n; ++d) out[o++] = dig[i][d];
        } else if (nl >= 2 && nd) {
            for (int L = 0; L < nl && o + 2 < n; ++L) out[o++] = (char)(let[i][L] - 32);
            out[o++] = (char)45;
            for (int d = 0; d < nd && o + 1 < n; ++d) out[o++] = dig[i][d];
        } else {
            for (int L = 0; L < nl && o + 1 < n; ++L) out[o++] = (char)(let[i][L] - 32);
            for (int d = 0; d < nd && o + 1 < n; ++d) out[o++] = dig[i][d];
        }
    }
    out[o] = 0;
    if (!o) {
        size_t k = 0;
        for (const char* t = id; *t && k + 1 < n; ++t)
            out[k++] = (*t >= (char)97 && *t <= (char)122) ? (char)(*t - 32) : *t;
        out[k] = 0;
    }
}

void draw_esp(const RR_PLAYER* arr, int n, const RR_CAMERA* cam, int vw, int vh) {
    BR_Config* b = br_get();
    b->telem_cham_n = 0;
    if (!b->enabled) return;
    /* The screen-space FOV circle does not depend on a player or camera. */
    if (!arr || !cam || !cam->valid || n < 0) n = 0;

    float line_w = (float)(b->line_w < 1 ? 1 : (b->line_w > 4 ? 4 : b->line_w));
    if (vw < 16 || vh < 16) return;
    /* Local feet, for the "aiming at you" test. Found once per frame; the
     * roster carries the local player as an ordinary entry. */
    RR_V3 me = {0,0,0};
    int have_me = 0;
    for (int i = 0; i < n; ++i) {
        if (arr[i].valid && arr[i].local) { me = arr[i].pos; have_me = 1; break; }
    }
    if (n > RR_MAX_PLAYERS) n = RR_MAX_PLAYERS;

    if ((b->cham_on || b->vehicle_chams) && n > 0) {
        /* Always put vehicles behind player chams, regardless of roster order. */
        if (b->vehicle_chams) for (int i = 0;i < n;++i) {
            const RR_PLAYER* p = &arr[i];
            if (!p->valid || !p->is_vehicle || !p->vehicle_cham_valid ||
                (b->max_distance > 0 && p->dist > (float)b->max_distance / 100.0f)) continue;
            draw_vehicle_cham(p, cam, vw, vh);
        }
        gpu_mesh_flush();
        /* The glow uses three passes per character, so a full lobby can reach
         * the 400000-vertex mesh cap. Flush in chunks and never lose the tail
         * of the roster to r_fill_triangles' silent overflow break. */
        g_cham_queued_tris = 0;
        /* Nearest first.
         *
         * The frame budget is finite, so the order players are considered in
         * decides who keeps the full glow. A near character fills far more of
         * the screen than a distant one, so it gets the passes and the ones at
         * the back of the room degrade to a rim. Drawing in roster order would
         * let whoever happened to be indexed first consume the budget
         * regardless of where they are.
         */
        enum { CHAM_MAX_ORDER = RR_MAX_PLAYERS };
        static int order[CHAM_MAX_ORDER];
        int norder = 0;
        for (int i = 0; i < n && norder < CHAM_MAX_ORDER; ++i) {
            const RR_PLAYER* p = &arr[i];
            if (!p->valid || (p->local && !b->show_self) || p->is_loot) continue;
            if (p->is_vehicle) continue;
            if (!b->cham_on || !p->cham_valid) continue;
            if (b->max_distance > 0 && p->dist > (float)b->max_distance / 100.0f) continue;
            if (b->cham_distance > 0 && p->dist > (float)b->cham_distance / 100.0f) continue;
            if (!rr_relationship_allowed(p->relationships, b->show_clan, b->show_police)) continue;
            order[norder++] = i;
        }
        /* Insertion sort by distance: the roster is a few dozen entries at most,
         * so this is cheaper than a comparator call per element. */
        for (int a = 1; a < norder; ++a) {
            int key = order[a];
            float kd = arr[key].dist;
            int j2 = a - 1;
            while (j2 >= 0 && arr[order[j2]].dist > kd) { order[j2 + 1] = order[j2]; --j2; }
            order[j2 + 1] = key;
        }

        /* Every character in range keeps its rim pass; the two embellishment
         * passes are rationed from a fixed pool and spent nearest-first.
         *
         * The rim is what makes a cham readable, so it is never rationed - a
         * budget that could starve a player entirely would make characters
         * vanish from a crowded room, which is worse than a plainer glow. The
         * pool bounds the total to N + 12 passes instead of 3N, so the cost of
         * a full lobby is linear with a small constant rather than tripled.
         */
        g_cham_frame_left = 12;
        for (int k = 0; k < norder; ++k) {
            const RR_PLAYER* p = &arr[order[k]];
            float fx, fy, hx, hy;
            if (!game_w2s(cam, &p->pos, vw, vh, &fx, &fy) &&
                !game_w2s(cam, &p->head, vw, vh, &hx, &hy)) continue;
            if (g_cham_queued_tris + RR_CHAM_TRIANGLES > 130000) {
                gpu_mesh_flush();
                g_cham_queued_tris = 0;
            }
            /* Only the allowance is decided here; mesh_highlight spends it,
             * because only it knows how many passes it actually emitted. */
            int passes = 1;
            if (k < 4 && g_cham_frame_left >= 2) passes = 3;
            else if (k < 12 && g_cham_frame_left >= 1) passes = 2;
            if (mesh_highlight(p, cam, vw, vh, player_cham_color(p), passes)) {
                ++b->telem_cham_n;
            }
        }
        gpu_mesh_flush();
    }

    if (b->show_self) {
        const RR_PLAYER* self = NULL;
        for (int i = 0; i < n; ++i) if (arr[i].valid && arr[i].local) { self = &arr[i]; break; }
        gpu_font(12.0f);
        r_text(12.0f, 12.0f, !self ? "SELF: unavailable" :
            self->hidden_in_object ? "SELF: hiding object detected" : "SELF: no hiding object detected",
            RRGB(227, 215, 252), RT_LEFT | RT_OUTLINE);
    }
    int drawn = 0;
    for (int i = 0; i < n; i++) {
        /* Apply the player drawing budget while walking the mixed snapshot. */
        if (drawn >= RR_MAX_PLAYERS) continue;
        const RR_PLAYER* p = &arr[i];
        if (!p->valid || (p->local && !b->show_self)) continue;
        if (!rr_relationship_allowed(p->relationships, b->show_clan, b->show_police)) continue;
        /* Menu settings are stored in centimetres; positions use metres. */
        if (b->max_distance > 0 && p->dist > (float)b->max_distance / 100.0f) continue;

        if (p->is_loot) {
            int visible = (p->is_loot == 1 && b->show_loot) ||
                (p->is_loot == 2 && b->show_loot_nodes) ||
                world_marker_visible(p, b);
            if (visible && (p->is_loot > 2 || br_loot_rarity_visible(b, p->loot_rarity)))
                draw_loot(p, cam, vw, vh);
            continue;
        }
        if (p->is_vehicle) {
            if (b->show_vehicle_markers) {
                float x, y;
                if (game_w2s(cam, &p->pos, vw, vh, &x, &y)) {
                    char label[RR_NAME_MAX + 32];
                    const char* name = p->name[0] ? p->name : (p->is_vehicle == 2 ? "Helicopter" : "Car");
                    if (b->show_vehicle_occupants && p->occupants_known)
                        snprintf(label, sizeof label, "%s [%d] (%.0f m)", name, p->occupants, p->dist);
                    else snprintf(label, sizeof label, "%s (%.0f m)", name, p->dist);
                    RGBA color = RRGB(255, 214, 110);
                    r_fill_ellipse(x, y, 4.0f, 4.0f, color);
                    gpu_font(12.0f); r_text(x, y + 6.0f, label, color, RT_CENTER | RT_OUTLINE);
                }
            }
            continue;
        }

        RR_PLAYER visual;
        if (p->cham_valid && p->cham_rig && p->cham_sample_at && (!p->inveh || p->full_rig)) {
            const CHAM_VISUAL_POSE* pose = cham_visual_pose(p);
            visual = *p;
            visual.pos = pose->anchors[0];
            visual.head = pose->anchors[1];
            memcpy(visual.bone, &pose->anchors[2], sizeof(visual.bone));
            p = &visual;
        }

        float fx = NAN, fy = NAN, hx = NAN, hy = NAN;
        /* Without a usable rig, estimate a seated body at 1.45 m and widen the
         * box to match the vehicle marker.
         */
        RR_V3 top = p->head;
        /* Use the resolved head joint for seated players when available; the
         * fixed-height fallback can place the marker above the vehicle roof.
         */
        if (p->inveh && !p->mesh_bones) { top.x = p->pos.x; top.y = p->pos.y + 1.45f; top.z = p->pos.z; }
        int feet_ok = game_w2s(cam, &p->pos, vw, vh, &fx, &fy);
        int head_ok = game_w2s(cam, &top, vw, vh, &hx, &hy);
        if ((!feet_ok && !head_ok) || !isfinite(fx) || !isfinite(fy) || !isfinite(hx) || !isfinite(hy)) continue;

        float bh = fabsf(fy - hy);
        if (bh < 4.0f) bh = 4.0f;
        if (p->inveh && bh > 420.0f) bh = 420.0f;
        float bw = bh * (p->inveh ? 1.30f : 0.52f) + fabsf(hx - fx);
        float bx = (fx + hx) * 0.5f - bw * 0.5f;
        float by = fminf(hy, fy);
        if (bx < -200 || bx > vw + 200 || by < -200 || by > vh + 200) continue;

        RGBA col = player_color(p);
        /* A player confirmed behind geometry stays drawn, but in the occluded
         * palette so it never reads as targetable. Unknown (0) keeps the normal
         * colour: no LOS data must not look like proof of a wall. */
        if (p->occluded == 2) col = slot_color(BR_COLOR_OCCLUDED);
        if (p->dead) {
            /* downed: dim, but still visible */
            int a = 255 * 60 / 100;
            col = (col & 0x00FFFFFFu) | ((uint32_t)a << 24);
        }


        if (b->show_box) {
            corner_box(bx, by, bw, bh, col, line_w);
        }
        if (b->show_head) {
            /* Clamp the head-dot radius so nearby players do not produce oversized
             * markers.
             */
            float r = bw * 0.11f;
            if (r < 2.0f) r = 2.0f;
            if (r > 9.0f) r = 9.0f;
            r_fill_ellipse(hx, hy, r, r, col);
        }
        if (b->show_skeleton && (!p->inveh || p->full_rig) && !p->hidden_in_object &&
            (b->skel_distance <= 0 || p->dist <= (float)b->skel_distance / 100.0f)) {
            gpu_pen(col, line_w);
            if (p->full_rig && p->nbones == RR_CHAM_BONES) {
                draw_full_skeleton(p, cam, vw, vh);
            }
            else if (p->nbones > 1) {
                /* spine chain and head from the animated SkeletonModel rig */
                for (int k = 0; k + 1 < p->nbones; k++) {
                    float ax, ay, bx2, by2;
                    if (!game_w2s(cam, (const RR_V3*)p->bone[k], vw, vh, &ax, &ay)) continue;
                    if (!game_w2s(cam, (const RR_V3*)p->bone[k + 1], vw, vh, &bx2, &by2)) continue;
                    r_line(ax, ay, bx2, by2);
                }
                float hxx, hyy;
                if (game_w2s(cam, (const RR_V3*)p->bone[p->nbones - 1], vw, vh, &hxx, &hyy)) {
                    float r = fabsf(fy - hyy) * 0.075f;
                    if (r < 2.5f) r = 2.5f;
                    if (r > 11.0f) r = 11.0f;
                    r_fill_ellipse(hxx, hyy - r * 0.5f, r, r, col);
                }
            }
            else {
                /* no rig data yet: two-segment torso fallback */
                float mid = by + bh * 0.55f;
                r_line(fx, by + bh * 0.10f, fx, mid);
                r_line(fx, mid, fx, by + bh);
                r_line(fx - bw * 0.30f, mid, fx + bw * 0.30f, mid);
            }
        }

        /* Above-head stack, reading downward to the head: engagement state,
         * role, then name. Plain text on the outline rather than filled
         * plates - a filled badge covers the cham silhouette behind it and
         * reads as part of the world instead of an overlay. */
        float ny = by - 16.0f;          /* name row, just above the head */
        int near_player = (p->dist < 220.0f);
        if (b->show_name && near_player) {
            /* "AIMING AT YOU": the target body yaw points back at the local
             * player. Body yaw is what the character rotates to when it aims,
             * so this is the same cue a player reads off the screen. */
            /* Bearing from the target to us, against the target body yaw. A
             * body turned to within 35 degrees of the line between us is
             * squared up on us; yaw is atan2(x,z) in degrees, the same
             * convention the recoil sampler uses. */
            /* Cosine between the target's look vector and the line from it to
             * us, rather than a difference of angles.
             *
             * The previous version subtracted rot_yaw from a bearing computed
             * with atan2. Those two numbers do not share a convention: rot_yaw
             * comes from the transform's yaw field, which reads 0.0 for some
             * characters and never tracked the bearing in the logs, so the label
             * fired on noise. A dot product needs no convention at all - both
             * operands are directions in the same world space.
             * 0.82 is about 35 degrees.
             */
            int aiming_at_me = 0;
            if (have_me && !p->local && (p->look_x != 0.0f || p->look_z != 0.0f)) {
                float tx = me.x - p->pos.x, tz = me.z - p->pos.z;
                float tl = sqrtf(tx * tx + tz * tz);
                if (tl > 1.0f) {
                    float cosang = (p->look_x * tx + p->look_z * tz) / tl;
                    aiming_at_me = (cosang >= 0.82f);
                }
            }
            if (aiming_at_me) {
                gpu_font(10.0f);
                r_text(fx, ny - 23.0f, "AIMING AT YOU", RRGB(255, 56, 56),
                       RT_CENTER | RT_OUTLINE);
            }
            if (p->role[0] || p->relationships) {
                const char* rt = 0;
                RGBA rc = RRGB(214, 168, 110);   /* criminal */
                if (p->relationships & RR_REL_CLAN) {
                    rt = "CLAN MEMBER"; rc = RRGB(140, 220, 255);
                } else if (p->relationships & RR_REL_POLICE) {
                    rt = "POLICE COWORKER"; rc = RRGB(120, 180, 255);
                } else if (strstr(p->role, "cop")) {
                    rt = "Police"; rc = RRGB(120, 180, 255);
                } else if (strstr(p->role, "robber")) {
                    rt = "Criminal"; rc = RRGB(214, 168, 110);
                } else if (strstr(p->role, "hubber")) {
                    rt = "Civilian"; rc = RRGB(150, 220, 150);
                } else if (strstr(p->role, "citizen")) {
                    rt = "Citizen"; rc = RRGB(150, 220, 150);
                }
                if (rt) {
                    gpu_font(11.0f);
                    r_text(fx, ny - 12.0f, rt, rc, RT_CENTER | RT_OUTLINE);
                }
            }
            char label[RR_NAME_MAX];
            if (p->local) fmt_copy(label, sizeof(label), "YOU", 0);
            else if (p->name[0]) fmt_copy(label, sizeof(label), p->name, 0);
            else if (p->id) { label[0] = 0x23; fmt_num(label + 1, sizeof(label) - 1, (unsigned)p->id, 0); }
            else label[0] = 0;
            if (label[0]) {
                gpu_font(13.0f);
                r_text(fx, ny, label, RRGB(255, 255, 255), RT_CENTER | RT_OUTLINE);
            }
        }
        if (p->hidden_in_object) {
            gpu_font(11.0f);
            r_text(fx, ny - 34.0f, p->hidden_in_object == 2 ? "POSSIBLY HIDING" : "HIDING",
                   col, RT_CENTER | RT_OUTLINE);
        }
        if (p->inveh) {
            char vbuf[32];
            if (p->veh[0]) fmt_copy(vbuf, sizeof(vbuf), "IN ", p->veh);
            else fmt_copy(vbuf, sizeof(vbuf), "IN VEHICLE", 0);
            gpu_font(11.0f);
            r_text(fx, ny - 34.0f, vbuf, col, RT_CENTER | RT_OUTLINE);
        }

        /* Below the feet: distance then weapon, each on its own dark pill so
         * both stay readable against snow, sand and the sky. */
        float label_y = by + bh + 10.0f;
        {
            const RGBA pill_bg = RARGB(170, 12, 14, 18);
            const RGBA pill_fg = RRGB(236, 236, 240);
            float cy = label_y;      /* centre of the next pill */
            float stacked_h = 0.0f;  /* height of the pill already drawn */
            if (b->show_distance) {
                char buf[32];
                snprintf(buf, sizeof buf, "%.1fm", p->dist);
                stacked_h = draw_pill_text(fx, cy, buf, 12.0f, pill_fg, pill_bg);
                cy += stacked_h * 0.5f;   /* cy is now the lower edge */
            }
            if (b->show_weapon && p->weapon[0]) {
                char wbuf[40];
                weapon_display(p->weapon, wbuf, sizeof wbuf);
                /* From the lower edge of the pill above: 5 px of air, then the
                 * half height of this pill, so the gap is exactly 5 px whatever
                 * the font size. */
                if (stacked_h > 0.0f) cy += 5.0f + pill_height(12.0f) * 0.5f;
                draw_pill_text(fx, cy, wbuf, 12.0f, pill_fg, pill_bg);
            }
            label_y = cy + 16.0f;
        }

        if (b->show_health && p->health >= 0) {
            char health[32];
            snprintf(health, sizeof health, "HP: %d", p->health);
            gpu_font(10.0f);
            r_text(fx, label_y, health, slot_color(6), RT_CENTER | RT_OUTLINE);
            label_y += 11.0f;
        }
        if (b->show_crouch && p->crouch == 1) {
            gpu_font(10.0f);
            r_text(fx, label_y, "CROUCHING", slot_color(6), RT_CENTER | RT_OUTLINE);
            label_y += 11.0f;
        }
        if (b->show_armor && p->armor == 1) {
            gpu_font(9.0f);
            r_text(fx + bw * 0.5f + 3.0f, by + 2.0f, "ARMOR", slot_color(9), RT_LEFT | RT_OUTLINE);
        }
        if (p->dead) {
            gpu_font(10.0f);
            r_text(fx, by + bh * 0.5f, "DOWN", slot_color(5), RT_CENTER | RT_OUTLINE);
        }
        drawn++;
    }

    /* Aim-assist FOV circle: same circle that defines the capture zone. */
    if (b->aa_on && b->aa_show_fov) {
        int r = b->aa_fov_px;
        if (r < 10) r = 10;
        if (r > 1200) r = 1200;
        r_ellipse((float)vw * 0.5f, (float)vh * 0.5f, (float)r, (float)r,
            slot_color(14), 1.0f);
    }
    if (b->radar_on && n > 0) draw_radar(arr, n, cam, vw, vh, b);
    draw_oof(arr, n, cam, vw, vh, b);

    b->telem_targets = drawn;
    /* Roster counts, not draw counts: a player hidden behind the distance
     * filter or excluded by the relationship filters is still in the match,
     * and the count is meant to answer "how many people are here". */
    b->telem_players = 0;
    b->telem_police = 0;
    for (int i2 = 0; i2 < n; ++i2) {
        const RR_PLAYER* q = &arr[i2];
        if (!q->valid || q->is_loot || q->is_vehicle) continue;
        ++b->telem_players;
        if (q->relationships & RR_REL_POLICE) ++b->telem_police;
    }
}
/* rr_esp.c - ROB RUN overlay entry point and application lifecycle.
 *
 * Owns the window, hotkeys, configuration, worker threads and diagnostic
 * command dispatch. rr_game.c supplies snapshots, rr_draw.c renders them,
 * and menu_webview.cpp hosts the embedded HTML settings page. The transport
 * in rr_mem.c sends game-memory requests to the KpPod driver.
 *
 * Offline modes: --menu, --demo and --selftest.
 * Other diagnostics may attach to a process, use the driver or modify state;
 * read their implementations before running them.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <mmsystem.h>
#include <tlhelp32.h>      /* Thread enumeration for diagnostic requests. */
#include <stdio.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <wchar.h>

#include "menu_bridge.h"
#include "gpu.h"
#include "rr_mem.h"
#include "rr_spawn.h"      /* Process-hide helper; success depends on the mapped driver. */

/* A focus-return event requests a rescan because scene pointers may have
 * changed while the game was inactive. The reader consumes the flag.
 */
static volatile LONG g_rescan_now = 0;
#include "rr_unity.h"
#include "rr_chain.h"
#include "rr_game.h"
#include "rr_draw.h"
#include "rr_aim.h"
#include "rr_los.h"
#include "rr_find.h"
#include "rr_viewpatch.h"
#include "robrun_offsets.h"

#pragma comment(lib, "winmm.lib")

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif

#ifndef WDA_NONE
#define WDA_NONE 0x00000000
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#define GAME_EXE      "ROB RUN.exe"

static HWND  g_hwnd   = NULL;
static int   g_sw = 0, g_sh = 0;
static volatile LONG g_quit = 0;

/* Snapshot. */

static CRITICAL_SECTION g_cs;
static RR_PLAYER g_buf[2][RR_MAX_PLAYERS];
static RR_CAMERA g_cam[2];
static int       g_nbuf[2];
static int       g_front = 0;
static unsigned  g_snapshot_seq;
static DWORD     g_snapshot_at;
static volatile LONG g_snap_count;   /* published snapshots, for status.log */
/* Render-side perf, published for status.log. Draw cost and aim rate are the
 * two numbers that decide whether the overlay feels smooth, so they are
 * measured instead of assumed. */
static volatile LONG g_render_fps;
static volatile LONG g_aim_hz;
static volatile LONG g_draw_us;
/* Split timers. draw= alone cannot say whether a dense scene is slow
 * because of the chams or because of the line-of-sight traces, and those
 * two have completely different fixes. Reported side by side. */
static volatile LONG g_cham_us;
static volatile LONG g_los_us;
static volatile LONG g_occluded_count; /* players the last LOS pass proved blocked */
static volatile LONG g_fire_blocked;  /* shots withheld because geometry was in the way */
/* Hit accounting. The only ground truth the client can read for a landed
 * shot is the target's replicated health dropping; comparing that against
 * the shots fired gives a real hit rate instead of a guess. */
static volatile LONG g_shots_fired;
static volatile LONG g_hits_landed;
struct rr_hp_seen { uint64_t addr; int hp; DWORD at; };
static struct rr_hp_seen g_hp_prev[64];
static volatile LONG g_repaint_pending;
static volatile LONG g_present_retry;
static int       g_nrender = 0;
static RR_PLAYER g_render[RR_MAX_PLAYERS];
static RR_CAMERA g_rcam;

static volatile LONG g_game_ok = 0;
static int g_show_footer = 1;   /* status line: useful while probing, hide once it works */

/* Hotkeys can arrive through WM_HOTKEY, Raw Input, a low-level hook or
 * GetAsyncKeyState polling. Each source is logged to distinguish missing
 * input from a failed action. Held-key state and a debounce interval combine
 * duplicate deliveries into one action.
 */
static int g_hk_menu = 0, g_hk_esp = 0, g_hk_quit = 0;
static HHOOK g_kb_hook = NULL;
static DWORD g_hk_last[4] = { 0, 0, 0, 0 };

/* Random per-launch window class name, so the literal "RR_Overlay" a detector
 * can enumerate by does not match. Filled once before registration. */
static char g_clsname[24] = "RR_Overlay";
/* The window title is the last literal a detector can enumerate once the
 * class name is random: EnumWindows + GetWindowTextA still finds "RobRunESP"
 * in one pass. Generated from the same generator as the class name. */
static char g_wintitle[24] = "RobRunESP";

/* Same shape as a shell surface name, so a title match against a cheat-brand
 * list finds nothing. Seeded separately from the class name so the two are
 * unrelated. */
static void make_window_title(char* out, size_t cap) {
    static const char alnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    unsigned seed = (unsigned)(qpc.QuadPart >> 16) ^ (GetTickCount() * 2246822519u) ^
                     (GetCurrentThreadId() * 3266489917u);
    size_t n = 0;
    if (cap < 4) return;
    for (; n < 12 && n + 1 < cap; ++n) {
        seed = seed * 1103515245u + 12345u;
        out[n] = alnum[(seed >> 20) % 36];
    }
    out[n] = 0;
}

static void make_class_name(char* out, size_t cap) {
    static const char alnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    unsigned seed = (unsigned)(qpc.QuadPart ^ (qpc.QuadPart >> 32)) ^ (GetCurrentProcessId() * 2654435761u);
    size_t n = 0;
    if (cap < 4) return;
    out[n++] = 'w';
    for (; n < 13 && n + 1 < cap; ++n) {
        seed = seed * 1664525u + 1013904223u;
        out[n] = alnum[(seed >> 16) % 36];
    }
    out[n] = 0;
}
/* 1 while the physical key is held. Set when a press is acted on, cleared by
 * the release. This is what makes a held key one action instead of a stream. */
static volatile LONG g_hk_down[4] = { 0, 0, 0, 0 };
/* 1 when the key has been seen released since the last accepted press. */
static volatile LONG g_hk_armed[4] = { 1, 1, 1, 1 };
static long g_cashfind_bad;

/* Hotkey input arrives from four sources (hotkey, hook, raw input, polling),
 * and they can run on different threads. Serialize the log so a line from one
 * source cannot be interleaved with another's. */
static CRITICAL_SECTION g_hk_log_cs;
static volatile LONG g_hk_log_ready;

static void hklogf(const char* fmt, ...) {
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, MAX_PATH);
    char* slash = strrchr(path, '\\');
    if (slash) *(slash + 1) = 0; else path[0] = 0;
    strncat(path, "hotkeys.log", MAX_PATH - strlen(path) - 1);
    if (!g_hk_log_ready) {
        if (InterlockedCompareExchange(&g_hk_log_ready, 1, 0) == 0)
            InitializeCriticalSection(&g_hk_log_cs);
    }
    if (g_hk_log_ready) EnterCriticalSection(&g_hk_log_cs);
    FILE* f = fopen(path, "a");
    if (f) {
        fprintf(f, "%lu ", (unsigned long)GetTickCount());
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    if (g_hk_log_ready) LeaveCriticalSection(&g_hk_log_cs);
}


static DWORD g_menu_open_at;

static void hk_action(int id) {
    BR_Config* b = br_get();
    DWORD now = GetTickCount();
    if (id == 1) {
        /* Duplicate deliveries from the other input sources can arrive after a
         * focus change replays the key. Those must not close a menu that was
         * just opened, so a close needs the key physically down and needs the
         * menu to have been open for a moment. */
        if (b->menu_open && !(GetAsyncKeyState(VK_F4) & 0x8000)) {
            hklogf("F4 close ignored (key up)");
            return;
        }
        if (b->menu_open && (DWORD)(now - g_menu_open_at) < 600) {
            hklogf("F4 close ignored (just opened)");
            return;
        }
    }
    if (id == 1) {
        br_request_toggle();
        if (b->menu_open) g_menu_open_at = now;
        hklogf("F4 menu=%s", b->menu_open ? "open" : "closed");
        if (b->menu_open) g_show_footer = 1;
    } else if (id == 2) {
        b->enabled = !b->enabled;
        hklogf("INSERT esp=%s", b->enabled ? "on" : "off");
    } else if (id == 3) {
        hklogf("END quit");
        InterlockedExchange(&g_quit, 1);
        if (g_hwnd) PostMessageA(g_hwnd, WM_CLOSE, 0, 0);
    }
}

static int vk_to_id(int vk) {
    if (vk == VK_F4) return 1;
    if (vk == VK_INSERT) return 2;
    if (vk == VK_END) return 3;
    return 0;
}

static int hk_vk(int id) {
    return id == 1 ? VK_F4 : id == 2 ? VK_INSERT : id == 3 ? VK_END : 0;
}

static void hk_release(int id) {
    if (id < 1 || id > 3) return;
    /* A break can be replayed by the raw path while the key is still held.
     * Clearing the state then re-arms the toggle, so the next auto-repeat
     * keydown flips the feature back off. Only a real release re-arms. */
    if (GetAsyncKeyState(hk_vk(id)) & 0x8000) return;
    InterlockedExchange(&g_hk_down[id], 0);
    InterlockedExchange(&g_hk_armed[id], 1);
}

static void hk_deliver(int id, const char* src) {
    DWORD now, prev, age;
    if (id < 1 || id > 3) return;
    int vk = hk_vk(id);
    int down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    now = GetTickCount();

    /* Edge detection on the physical key state. Four sources can report the
     * same press and Windows repeats a held key; only a press that follows an
     * observed release may act, so one press is one toggle. */
    if (!down) {
        InterlockedExchange(&g_hk_armed[id], 1);
        InterlockedExchange(&g_hk_down[id], 0);
        return;
    }
    if (InterlockedCompareExchange(&g_hk_armed[id], 1, 1) == 0) {
        hklogf("key id=%d src=%s held, ignored", id, src);
        return;
    }
    prev = (DWORD)InterlockedExchange((volatile LONG*)&g_hk_last[id], (LONG)now);
    age = now - prev;
    if (age < 300) {
        hklogf("key id=%d src=%s debounced (age=%lu)", id, src, (unsigned long)age);
        return;
    }
    if (InterlockedCompareExchange(&g_hk_armed[id], 0, 1) != 1) {
        hklogf("key id=%d src=%s held, ignored", id, src);
        return;
    }
    InterlockedExchange(&g_hk_down[id], 1);
    hklogf("key id=%d src=%s act (age=%lu)", id, src, (unsigned long)age);
    hk_action(id);
}

/* Low-level hook: catches the key even when another process (the game) owns
 * the foreground and even when RegisterHotKey was refused. */

static LRESULT CALLBACK kb_hook_proc(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT* k = (const KBDLLHOOKSTRUCT*)l;
        if (w == WM_KEYDOWN || w == WM_SYSKEYDOWN) {
            int id = vk_to_id((int)k->vkCode);
            if (id) PostMessageA(g_hwnd, WM_APP + 2, (WPARAM)id, 0);
        } else if (w == WM_KEYUP || w == WM_SYSKEYUP) {
            /* The release is what separates a real second press from the
             * auto-repeat stream a held key produces. Without it, holding
             * INSERT flips the ESP on and off for as long as it is held. */
            int id = vk_to_id((int)k->vkCode);
            if (id) PostMessageA(g_hwnd, WM_APP + 3, (WPARAM)id, 0);
        }
    }
    return CallNextHookEx(NULL, code, w, l);
}

static int game_focused(void) {
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return g_rr_pid && pid == g_rr_pid;
}

typedef struct { DWORD pid; HWND window; long area; } GAME_WINDOW_SEARCH;
static BOOL CALLBACK find_game_window(HWND window, LPARAM param) {
    GAME_WINDOW_SEARCH* s = (GAME_WINDOW_SEARCH*)param;
    DWORD pid = 0; RECT rc;
    GetWindowThreadProcessId(window, &pid);
    if (pid != s->pid || !IsWindowVisible(window) || IsIconic(window) ||
        GetWindow(window, GW_OWNER) || !GetClientRect(window, &rc)) return TRUE;
    long width = rc.right - rc.left, height = rc.bottom - rc.top;
    if (width > 100 && height > 100 && width * height > s->area) {
        s->area = width * height; s->window = window;
    }
    return TRUE;
}

static void sync_game_window(void) {
    if (!g_rr_pid || !g_hwnd) return;
    GAME_WINDOW_SEARCH s = { g_rr_pid, NULL, 0 };
    EnumWindows(find_game_window, (LPARAM)&s);
    if (!s.window) return;
    RECT client, overlay; POINT origin = {0, 0};
    if (!GetClientRect(s.window, &client) || !ClientToScreen(s.window, &origin) ||
        !GetWindowRect(g_hwnd, &overlay)) return;
    int width = client.right - client.left, height = client.bottom - client.top;
    if (overlay.left != origin.x || overlay.top != origin.y ||
        overlay.right - overlay.left != width || overlay.bottom - overlay.top != height) {
        /* While the menu is open it must stay above this window, or it cannot
         * be clicked or dragged. HWND_TOPMOST here would re-raise the overlay
         * over the menu every 500 ms; HWND_TOP keeps it above the game instead.
         */
        SetWindowPos(g_hwnd, br_get()->menu_open ? HWND_TOP : HWND_TOPMOST,
                     origin.x, origin.y, width, height,
                     SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

/* Raw Input: device-level delivery, independent of focus and of the async key
 * table (which some anti-cheats filter for other processes). */
static int raw_input_on(void) {
    RAWINPUTDEVICE rid;
    rid.usUsagePage = 0x01;       /* generic desktop */
    rid.usUsage = 0x06;           /* keyboard        */
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_hwnd;
    return RegisterRawInputDevices(&rid, 1, sizeof(rid)) ? 1 : 0;
}
static char g_exe[64] = GAME_EXE;  /* overridable with --exe for driver tests */
static int  g_demo = 0;            /* --demo: synthetic players, no driver/game */
static char g_status[192] = "starting";

/* Cfg. */

typedef struct {
    const char* key;
    size_t offset;
    int minimum, maximum;
} CFG_INT;

#define CFG_FIELD(field, initial, minimum, maximum) { #field, offsetof(BR_Config, field), minimum, maximum },
static const CFG_INT g_cfg_ints[] = { BR_SETTINGS(CFG_FIELD) };
#undef CFG_FIELD

int br_config_set(BR_Config* b, const char* key, int value) {
    for (size_t i = 0; i < sizeof(g_cfg_ints) / sizeof(g_cfg_ints[0]); ++i) {
        const CFG_INT* field = &g_cfg_ints[i];
        if (strcmp(key, field->key) != 0) continue;
        if (value < field->minimum) value = field->minimum;
        if (value > field->maximum) value = field->maximum;
        *(int*)((char*)b + field->offset) = value;
        return 1;
    }
    return 0;
}

static int cfg_path(wchar_t* path, size_t capacity) {
    DWORD length = GetModuleFileNameW(NULL, path, (DWORD)capacity);
    if (!length || length >= capacity) return 0;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return 0;
    size_t prefix = (size_t)(slash + 1 - path);
    return wcscpy_s(path + prefix, capacity - prefix, L"CoreRR.cfg") == 0;
}

static int cfg_save_at(const wchar_t* path, const BR_Config* b) {
    wchar_t temp[MAX_PATH + 20];
    if (swprintf_s(temp, _countof(temp), L"%ls.%lu.tmp", path, GetCurrentProcessId()) < 0) return 0;
    FILE* f = _wfopen(temp, L"w");
    if (!f) return 0;
    fprintf(f, "# CoreRR settings\n");
    for (size_t i = 0; i < sizeof(g_cfg_ints) / sizeof(g_cfg_ints[0]); ++i) {
        const CFG_INT* field = &g_cfg_ints[i];
        int value = *(const int*)((const char*)b + field->offset);
        fprintf(f, "%s=%d\n", field->key, value);
    }
    for (int i = 0; i < BR_COLOR_COUNT; ++i)
        fprintf(f, "color%d=%u,%u,%u,0\n", i, (unsigned)b->color[i].rgb[0],
                (unsigned)b->color[i].rgb[1], (unsigned)b->color[i].rgb[2]);
    int ok = !ferror(f);
    if (fclose(f) != 0) ok = 0;
    if (ok && MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
    DeleteFileW(temp);
    return 0;
}

static int cfg_load_at(const wchar_t* path, BR_Config* b) {
    FILE* f = _wfopen(path, L"r");
    if (!f) return 0;
    BR_Config loaded = *b;
    int legacy_visible = -1, legacy_head = -1;
    int have_los = 0, have_bone = 0;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char* nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!line[0] || line[0] == '#') continue;
        char* value = strchr(line, '=');
        if (!value) continue;
        *value++ = 0;
        if (!strncmp(line, "color", 5)) {
            char* end;
            long index = strtol(line + 5, &end, 10);
            int red, green, blue;
            if (end != line + 5 && !*end && index >= 0 && index < BR_COLOR_COUNT &&
                sscanf(value, "%d,%d,%d", &red, &green, &blue) == 3 &&
                (unsigned)red <= 255 && (unsigned)green <= 255 && (unsigned)blue <= 255) {
                loaded.color[index].rgb[0] = (unsigned char)red;
                loaded.color[index].rgb[1] = (unsigned char)green;
                loaded.color[index].rgb[2] = (unsigned char)blue;
            }
            continue;
        }
        char* end;
        long number = strtol(value, &end, 10);
        if (end == value || *end) continue;
        if (!strcmp(line, "aa_visible") && (number == 0 || number == 1))
            legacy_visible = (int)number;
        else if (!strcmp(line, "aa_head") && (number == 0 || number == 1))
            legacy_head = (int)number;
        else if (br_config_set(&loaded, line, (int)number)) {
            if (!strcmp(line, "aa_los_on")) have_los = 1;
            if (!strcmp(line, "aa_bone")) have_bone = 1;
        }
    }
    int ok = !ferror(f);
    fclose(f);
    if (ok) {
        if (!have_los && legacy_visible >= 0) loaded.aa_los_on = legacy_visible;
        if (!have_bone && legacy_head >= 0) loaded.aa_bone = legacy_head ? 0 : 1;
#define BR_APPLY(field, initial, minimum, maximum) b->field = loaded.field;
        BR_SETTINGS(BR_APPLY)
#undef BR_APPLY
        memcpy(b->color, loaded.color, sizeof(b->color));
    }
    return ok;
}

int br_config_save(void) {
    wchar_t path[MAX_PATH];
    return cfg_path(path, MAX_PATH) && cfg_save_at(path, br_get());
}

int br_config_load(void) {
    wchar_t path[MAX_PATH];
    return cfg_path(path, MAX_PATH) && cfg_load_at(path, br_get());
}

/* Muzzle velocity by weapon name, in metres per second.
 *
 * Flight time is a real part of the lead: a round that takes 120 ms to cover
 * 100 m has to be aimed where the target will be 120 ms from now. Treating
 * every gun as the same speed made the lead wrong by a body width at range on
 * everything that was not close to the assumed 800 m/s. Names come from the
 * replicated WeaponDescription.Name; unmapped weapons fall back to the value
 * configured in aa_bullet_speed.
 */
static const struct { const char* name; float speed; } g_muzzle[] = {
    { "dp9",     900.0f },   /* pistol / SMG class */
    { "ak",      715.0f },
    { "m4",      880.0f },
    { "ar",      880.0f },
    { "sniper",  850.0f },
    { "svd",     830.0f },
    { "shotgun", 400.0f },
    { "sawnoff", 380.0f },
    { "lmg",     850.0f },
    { "mp5",     400.0f },
    { "uzi",     390.0f },
};

/* Speed for the equipped weapon, or 0 when it is not mapped. */
static float muzzle_speed_for(const char* weapon) {
    if (!weapon || !weapon[0]) return 0.0f;
    for (size_t i = 0; i < sizeof(g_muzzle) / sizeof(g_muzzle[0]); ++i)
        if (strstr(weapon, g_muzzle[i].name)) return g_muzzle[i].speed;
    return 0.0f;
}

/* The weapon the local player is holding, refreshed by the sampler. */
static char g_my_weapon[20];

/* Recoil compensation.
 *
 * The game applies a per-bullet pattern to the shot direction, which is why a
 * spray walks up and sideways. WeaponDescription does expose the authored
 * pattern, but resolving it means calling through Func/Enum wrappers at
 * runtime; far simpler and just as accurate in practice is to observe the
 * camera angle before and after each shot we fire and learn the actual step
 * for whatever weapon is in hand.
 *
 * That measurement is per weapon, cached, and averaged over the burst, so a
 * spray is pre-aimed into the space the pattern is about to pull away from.
 * Only the mandatory component is predictable - the random part cannot be - so
 * this removes the systematic climb, which is the dominant term.
 */
#define RR_RECOIL_SLOTS 8
#define RR_RECOIL_MAX   32
#define RR_RECOIL_SAMPLES 16
struct rr_recoil_slot {
    char  weapon[20];
    int   n;                     /* samples accumulated */
    float pitch_sum;             /* degrees the camera rose per shot */
    float yaw_sum;
    int   have_prev;
    float prev_pitch, prev_yaw;
    /* Per-bullet curve: a spray is not a constant kick. Bullet 1 moves far less
     * than bullet 6, so a single average mis-predicts both ends of the burst.
     * These hold the measured step indexed by position in the burst. */
    int   burst_idx;             /* shots into the current burst */
    float step_pitch[RR_RECOIL_MAX];
    float step_yaw[RR_RECOIL_MAX];
    int   step_n[RR_RECOIL_MAX];
};
static struct rr_recoil_slot g_recoil[RR_RECOIL_SLOTS];

static struct rr_recoil_slot* recoil_slot(const char* weapon, int create) {
    if (!weapon || !weapon[0]) return NULL;
    for (int i = 0; i < RR_RECOIL_SLOTS; ++i)
        if (g_recoil[i].weapon[0] && !strcmp(g_recoil[i].weapon, weapon)) return &g_recoil[i];
    if (!create) return NULL;
    for (int i = 0; i < RR_RECOIL_SLOTS; ++i)
        if (!g_recoil[i].weapon[0]) {
            memset(&g_recoil[i], 0, sizeof(g_recoil[i]));
            strncpy(g_recoil[i].weapon, weapon, sizeof(g_recoil[i].weapon) - 1);
            return &g_recoil[i];
        }
    return NULL;
}

/* Convert a measured per-shot angle step into mouse counts to pre-apply. */
static void recoil_offsets(const char* weapon, float* out_dx, float* out_dy) {
    *out_dx = 0.0f; *out_dy = 0.0f;
    struct rr_recoil_slot* sl = recoil_slot(weapon, 0);
    if (!sl || sl->n < 2) return;
    /* Prefer the per-bullet curve: it predicts the actual next step for this
     * position in the burst instead of an average that fits neither the first
     * nor the last shot. Falls back to the mean while a position has too few
     * samples to trust. */
    int b = sl->burst_idx;
    if (b >= 0 && b < RR_RECOIL_MAX && sl->step_n[b] >= 2) {
        *out_dy = -sl->step_pitch[b];
        *out_dx = -sl->step_yaw[b];
        return;
    }
    *out_dy = -(sl->pitch_sum / (float)sl->n);
    *out_dx = -(sl->yaw_sum / (float)sl->n);
}

/* Aim assist. */

/* Set only by --aimtest, which measures counts-to-angle from a known input
 * amount and must send that amount as one event. */
static int g_no_split;

static void aa_move_mouse(int dx, int dy) {
    if (!dx && !dy) return;
    if (g_no_split) {
        INPUT in;
        memset(&in, 0, sizeof(in));
        in.type = INPUT_MOUSE;
        in.mi.dx = dx;
        in.mi.dy = dy;
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &in, sizeof(in));
        return;
    }
    /* One event carrying the whole correction reads as a teleport. Split it
     * into a random number of small packets instead. The generator is seeded
     * per call from the tick and the delta so two identical corrections do not
     * share a split pattern. */
    static unsigned rng;
    unsigned r = rng ^ GetTickCount() ^ 0xcafebabeu ^ ((unsigned)dx * 0x9E3779B1u) ^
                 ((unsigned)dy * 0x85EBCA77u);
    if (!r) r = 0x6D2B79F5u;
    r ^= r << 13; r ^= r >> 17; r ^= r << 5;
    rng = r;
    int steps = (int)(r % 6u) + 6;
    int left_x = dx, left_y = dy;
    for (int i = 0; i < steps; ++i) {
        int sx, sy;
        if (i == steps - 1) {
            sx = left_x;
            sy = left_y;
        } else {
            sx = left_x > 20 ? 20 : left_x < -20 ? -20 : left_x;
            sy = left_y > 20 ? 20 : left_y < -20 ? -20 : left_y;
        }
        left_x -= sx;
        left_y -= sy;
        if (sx || sy) {
            INPUT in;
            memset(&in, 0, sizeof(in));
            in.type = INPUT_MOUSE;
            in.mi.dx = sx;
            in.mi.dy = sy;
            in.mi.dwFlags = MOUSEEVENTF_MOVE;
            SendInput(1, &in, sizeof(in));
        }
        if (i + 1 < steps) Sleep(0);
    }
}

/* Autofire. Track whether the button held down is ours so a real press is never
 * cancelled: only a click this code started is released again. */
static int g_fire_ours;

static void aa_fire(int press) {
    /* Entry trace. Whether this is called at all, and with what state, is
     * the one fact the earlier logs could not establish: no success, no
     * failure and no refusal is consistent with never being entered. */
    {
        static DWORD last_entry;
        DWORD en = GetTickCount();
        if (en - last_entry > 1000) {
            last_entry = en;
            hklogf("aim: fire entry press=%d ours=%d lmb=%d", press, g_fire_ours,
                   (GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? 1 : 0);
        }
    }
    if (press == g_fire_ours) return;
    /* A real press is already down: never synthesise the matching release, or
     * autofire would cancel the user's own shot the moment it loses the target. */
    if (!g_fire_ours && (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
        /* Reported, not silent. This is the one rejection that is invisible
         * otherwise: the trigger decision is satisfied, the click is never
         * sent, and nothing in the log says why. */
        static DWORD last_userheld;
        DWORD un = GetTickCount();
        if (un - last_userheld > 1000) {
            last_userheld = un;
            hklogf("aim: fire refused (user button held)");
        }
        return;
    }
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = press ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    if (SendInput(1, &in, sizeof(in)) != 1) {
        static DWORD last_fail;
        DWORD fn = GetTickCount();
        if (fn - last_fail > 1000) {
            last_fail = fn;
            hklogf("aim: fire SendInput failed err=%lu", (unsigned long)GetLastError());
        }
        return;
    }
    g_fire_ours = press;
    hklogf("aim: fire=%s", press ? "down" : "up");
}

/* Only a positive sighting of blocking geometry may reject a target. "Unknown"
 * means the LOS caches are cold or mid-rebuild, which is the normal state for
 * the first seconds of every round; failing closed there made the aimbot look
 * completely dead instead of merely unable to verify. */
static int aa_clear_path(RR_V3 start, RR_V3 end) {
    return rr_los_check(start,end) != RR_LOS_BLOCKED;
}

static void aa_tick(unsigned snapshot_seq, DWORD snapshot_at) {
    static unsigned last_snapshot;
    static DWORD last_update;
    static uint64_t locked_addr;
    static int32_t locked_id;
    static int last_group;
    /* Short position history for velocity. One 16 ms sample is mostly noise,
     * so the lead is driven by a least-squares fit over the last few frames.
     * That is what makes a crossing target trackable instead of jittery. */
    static RR_V3 hist_pos[RR_AIM_HIST];
    static DWORD hist_at[RR_AIM_HIST];
    static int hist_n, hist_i;
    static DWORD last_position_at;
    static RR_AIM_STEER steer;
    /* Humanized targeting state. Two instances on purpose: the mouse-aim lock
     * and the silent-aim selection can hold different players in the same
     * tick, and one shared state would re-roll both every frame. */
    static RR_AIM_HUMAN human, human_silent;
    static DWORD last_diag;
    BR_Config* b = br_get();
    DWORD now = timeGetTime();
    int held = b->aa_on && (GetAsyncKeyState(b->aa_key) & 0x8000);
    if (!held) locked_addr = 0;

    /* Log aim-worker gating decisions twice per second while enabled: hold
     * key, foreground window, snapshot age and target selection.
     */
    if (b->aa_on && now - last_diag > 500) {
        last_diag = now;
        hklogf("aim: held=%d key=0x%02X menu=%d focused=%d cam=%d n=%d age=%lu keydown=%d los=%d af=%d nofire=%d",
               held, b->aa_key, b->menu_open, game_focused(),
               g_rcam.valid, g_nrender, (unsigned long)(now - snapshot_at),
               (GetAsyncKeyState(b->aa_key) & 0x8000) ? 1 : 0,
               b->telem_los_state, b->aa_autofire, (int)g_fire_blocked);
    }

    if (!held || b->menu_open ||
        !game_focused() || !g_rcam.valid || !g_nrender || now - snapshot_at > 30) {
        steer = (RR_AIM_STEER){0};
        last_position_at = 0;
        aa_fire(0);
        return;
    }
    /* The equipped weapon, read straight from the local character. It cannot
     * come from the render snapshot: show_self hides the local player from
     * that copy, so the name was always empty and every weapon fell back to
     * the default speed with no recoil slot to learn under. */
    {
        char lw[20] = {0};
        if (game_local_weapon(lw, sizeof(lw)) && lw[0]) {
            strncpy(g_my_weapon, lw, sizeof(g_my_weapon) - 1);
            g_my_weapon[sizeof(g_my_weapon) - 1] = 0;
        }
    }
    /* Latency: 0 in the setting means follow the game's own measured ping.
     * A slider cannot track a route that changes during a match, and lead
     * error grows linearly with it, so the measured number is the better
     * default and the slider is the manual override.
     *
     * This is the FULL round trip, not half of it. The server samples the
     * position, the snapshot takes RTT/2 to arrive, the shot takes RTT/2 back,
     * and the server resolves it against the state at that later moment. The
     * target therefore moved for a whole RTT between the sampled position and
     * the resolution, and leading by RTT/2 left the aim behind every moving
     * target by an equal amount - the shot that visually connects is scored
     * against where they no longer are. */
    int lead_ms = b->aa_lead_ms;
    if (lead_ms <= 0) {
        int measured = game_ping_ms();
        lead_ms = measured > 0 ? measured : 90;
    }
    /* Let the game apply the previous input before issuing a new correction. */
    DWORD elapsed = now - last_update;
    /* The floor must match the rate at which the game CONSUMES mouse input.
     *
     * The sampler publishes at ~650 Hz, but the game reads accumulated mouse
     * delta once per rendered frame (~144 Hz here). Issuing a correction every
     * 3 ms meant two or three full corrections landed between two game frames;
     * each was computed from an error the game had not yet acted on, so the
     * total overshot by roughly the number of stacked moves and the view
     * oscillated - the camera appearing to fly around on its own.
     *
     * 7 ms is one correction per frame at 144 Hz: the error each move is
     * computed from is the error after the previous move was applied, which is
     * what makes the loop converge instead of ringing. */
    if (snapshot_seq == last_snapshot || elapsed < 7) return;
    last_snapshot = snapshot_seq;
    last_update = now;
    int group = b->aa_bone;
    RECT rc;
    int vw = g_sw, vh = g_sh;
    if (g_hwnd && GetClientRect(g_hwnd, &rc)) { vw = rc.right; vh = rc.bottom; }
    float cx = vw * 0.5f, cy = vh * 0.5f;
    /* Target selection is deliberately NOT filtered by line of sight. The lock
     * has to survive the target stepping behind a wall or a car, otherwise the
     * aim snaps away the moment they take cover and has to re-acquire when they
     * peek. Visibility belongs on the trigger, which is gated separately below;
     * here it would only make the tracking forget what it was tracking. */
    RR_AIM_PICK pick = rr_aim_pick(g_render, g_nrender, &g_rcam, vw, vh, b,
                                  locked_addr, locked_id, NULL);
    if (!pick.player) {
        steer = (RR_AIM_STEER){0};
        last_position_at = 0;
        aa_fire(0);
        /* Nothing was selected. Report how many candidates were even live and
         * how far the nearest one sat from the crosshair, so an empty pick is
         * attributable to a filter, a radius or missing data. */
        static DWORD last_nopick;
        if (now - last_nopick > 500) {
            last_nopick = now;
            int valid = 0, inrange = 0; float best_px = -1.0f; float best_d = -1.0f;
            for (int qi = 0; qi < g_nrender; ++qi) {
                const RR_PLAYER* q = &g_render[qi];
                if (!q->valid || q->local || q->is_loot || q->is_vehicle) continue;
                if (q->dead) continue;
                ++valid;
                if (b->aa_dist > 0 && q->dist > (float)b->aa_dist) continue;
                ++inrange;
                float px, py;
                if (!game_w2s(&g_rcam, &q->head, vw, vh, &px, &py)) continue;
                float dd = hypotf(px - cx, py - cy);
                if (best_px < 0.0f || dd < best_px) { best_px = dd; best_d = q->dist; }
            }
            hklogf("aim: nopick valid=%d inrange=%d best_px=%.1f dist=%.1f fov=%d",
                   valid, inrange, best_px, best_d, b->aa_fov_px);
        }
        return;
    }
    const RR_PLAYER* p = pick.player;
    /* Humanized targeting: replace the picked joint with the bone this lock
     * rolled, and keep it for the whole lock, so the aim does not hop between
     * joints frame to frame (which reads as machine precision, not a hand).
     * Skipped when the pick was a deadzone hit: that contract says the
     * crosshair stays put, so deliberately moving it down to the chest would
     * break it. */
    if (b->aa_human && !(b->aa_deadzone > 0 && pick.dx == 0.0f && pick.dy == 0.0f)) {
        int hgroup = rr_aim_human_group(&human, p->addr, p->id, b->aa_head_pct);
        RR_V3 hp;
        float hx, hy;
        if (hgroup != group && rr_aim_human_point(p, hgroup, &g_rcam, vw, vh, &hp) &&
            game_w2s(&g_rcam, &hp, vw, vh, &hx, &hy) && isfinite(hx) && isfinite(hy)) {
            pick.point = hp;
            pick.dx = hx - cx;
            pick.dy = hy - cy;
            group = hgroup;
        }
    }
    /* Hoisted: the shot telemetry below reports these regardless of which
     * branch produced the aim point. */
    float flight_ms = 0.0f;
    float vconf = 0.0f, vx = 0.0f, vz = 0.0f;
    if (!locked_addr || last_group != group) {
        /* New target: drop the per-axis remainder and history, but keep the
         * learned counts-per-pixel estimate. Zeroing the whole struct threw it
         * away on every brief target loss, so calibration restarted from the
         * configured value and each re-acquisition crawled again. */
        steer.x.carry = steer.x.prev_err = steer.x.prev_out = 0.0f; steer.x.have = 0;
        steer.y.carry = steer.y.prev_err = steer.y.prev_out = 0.0f; steer.y.have = 0;
    } else {
        RR_V3 predicted;
        float sx, sy;
        /* Flight time for this specific target: RobRun rounds travel, so the
         * lead has to cover the distance the projectile still has to cross.
         * dist is metres and speed m/s, so dist/speed is seconds. */
        /* Prefer the equipped weapon's real muzzle velocity; the configured
         * value is only the fallback for a gun that is not in the table. */
        float muzzle = muzzle_speed_for(g_my_weapon);
        if (!(muzzle > 0.0f)) muzzle = (float)b->aa_bullet_speed;
        if (muzzle > 0.0f && isfinite(p->dist) && p->dist > 0.0f)
            flight_ms = p->dist * 1000.0f / muzzle;
        int have_v = rr_aim_velocity(hist_pos, hist_at, hist_n, &vx, &vz, &vconf);
        if (last_position_at && p->addr == locked_addr && !p->inveh && have_v &&
            rr_aim_lead_point(pick.point, vx, vz, vconf,
                              snapshot_at, now, b->aa_smooth, lead_ms,
                              flight_ms, (float)b->aa_lead_cap * 0.01f, &predicted) &&
            game_w2s(&g_rcam, &predicted, vw, vh, &sx, &sy)) {
            float dx = sx - cx, dy = sy - cy;
            /* No visibility test here: tracking continues through cover. Only
             * the trigger consults line of sight. */
            if (isfinite(dx) && isfinite(dy)) {
                pick.dx = dx;
                pick.dy = dy;
            }
        }
    }
    if (p->addr != locked_addr) { hist_n = 0; hist_i = 0; }
    locked_addr = p->addr;
    locked_id = p->id;
    last_group = group;
    /* Append the sample the velocity fit regresses over. A fixed ring is
     * enough: six frames is roughly 100 ms of travel at the loop rate. */
    hist_pos[hist_i] = p->pos;
    hist_at[hist_i] = (unsigned)snapshot_at;
    hist_i = (hist_i + 1) % RR_AIM_HIST;
    if (hist_n < RR_AIM_HIST) ++hist_n;
    last_position_at = snapshot_at;
    /* Hand tremor last, after the lead: it is the residual human error the
     * player would have anyway, and the autofire gate below has to see it in
     * pick.dx/dy so its tolerance accounts for the same error. */
    if (b->aa_human && b->aa_jitter > 0)
        rr_aim_human_jitter(&human, b->aa_jitter, (unsigned)now, &pick.dx, &pick.dy);
    steer.snap = (unsigned char)(b->aa_snap ? 1 : 0);
    int mx, my;
    rr_aim_step(&steer, pick.dx, pick.dy, g_rcam.fov, vh, b->aa_smooth, b->aa_aim_cal,
                elapsed, (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0, &mx, &my);
    if (mx || my)
        hklogf("aim: move mx=%d my=%d dist=%.1f err=(%.1f,%.1f)", mx, my, p->dist,
               pick.dx, pick.dy);
    if (mx || my) {
        static DWORD aim_t0; static int aim_n;
        DWORD at = GetTickCount();
        if (!aim_t0) aim_t0 = at;
        ++aim_n;
        if (at - aim_t0 >= 1000) {
            InterlockedExchange(&g_aim_hz, (LONG)((aim_n * 1000u) / (at - aim_t0)));
            aim_n = 0; aim_t0 = at;
        }
    }
    aa_move_mouse(mx, my);
    /* Fire only once the crosshair is actually on the chosen point: firing while
     * still sweeping wastes the magazine and, with a snap step, the round after
     * the jump is the first one that can hit. The tolerance is a few pixels,
     * converted to the same reference space the step uses. */
    if (b->aa_autofire) {
        float fov = g_rcam.fov;
        float scale = (1080.0f / (float)vh) * (tanf(fov * 3.14159265f / 360.0f) / 0.57735027f);
        /* The tolerance must be a fraction of the target's own size on screen,
         * never a fixed pixel count. A 200 m player is only ~10 px tall, so a
         * flat 6 px window fires while the crosshair is half a body off, which
         * is exactly the long-range miss this is meant to remove. Body height
         * comes from the same head/feet projection the boxes are drawn with. */
        float hx2 = 0.0f, hy2 = 0.0f, fx2 = 0.0f, fy2 = 0.0f;
        float body_px = 0.0f;
        /* Both ends are required. Testing them with || left the unused pair
         * uninitialised, so a successful head projection paired with garbage
         * feet produced an astronomically large size and the tolerance pinned
         * itself to its ceiling on every shot. */
        if (game_w2s(&g_rcam, &p->head, vw, vh, &hx2, &hy2) &&
            game_w2s(&g_rcam, &p->pos, vw, vh, &fx2, &fy2)) {
            float b = fabsf(fy2 - hy2);
            if (isfinite(b)) body_px = b;
        }
        /* Aim at the centre of mass, so the usable window is a fraction of the
         * torso rather than of the whole figure. Bounded so a degenerate or
         * extreme projection neither fires blindly nor never fires. */
        float tol_px = body_px * 0.18f;
        if (tol_px < 1.5f) tol_px = 1.5f;
        if (tol_px > 24.0f) tol_px = 24.0f;
        /* Both the error and the tolerance are screen pixels, so the FOV/
         * resolution scale must NOT be applied here. Multiplying by it
         * (1.3x at 1440p, 1.55x at a wide FOV) loosened the trigger by up to
         * half a body width, so shots fired while the crosshair was still
         * off the target - a direct hit-rate loss that looked like bad aim. */
        /* Humanized tremor is deliberate aim error, so the fire window has to
         * include it; otherwise the gate rejects every shot at the amplitude
         * it was configured with. */
        float tol = tol_px + (b->aa_human ? (float)b->aa_jitter : 0.0f);
        /* Recoil pre-aim: shift the aim point into the space the next shot is
         * about to be pulled away from, using this weapon's measured step. The
         * offset is in degrees, so it converts through the same scale the
         * prediction uses rather than a separate constant. */
        /* No recoil pre-aim: the weapon kick in this game is visual only,
         * measured at 0.00-0.08 degrees, so compensating for it just injects
         * noise into the aim point on every shot and makes the view bounce. */
        float adj_x = pick.dx, adj_y = pick.dy;
        /* Circular gate, not a square one. Testing each axis against the
         * tolerance separately accepts the box corner, where the real
         * offset is tol*sqrt(2) - 41% further off than the tolerance claims.
         * A shot taken there misses by design. The radius test fires only
         * when the crosshair is genuinely within tol of the aim point.
         */
        int on_target = (adj_x * adj_x + adj_y * adj_y) <= tol * tol;
        /* Spread gate: the shot cone widens with distance, and past the point
         * where it exceeds the target no angle can land. Firing there only
         * spends the magazine, so hold the trigger until geometry allows a hit.
         * The cone is the weapon's own authored maximum. */
        {
            static float spread_still = -1.0f, spread_moving = -1.0f;
            static DWORD last_spread_at;
            if (now - last_spread_at > 1000) {
                last_spread_at = now;
                game_local_spread_deg(&spread_still, &spread_moving);
            }
            if (spread_still >= 0.0f && isfinite(p->dist) && p->dist > 0.0f) {
                float deg = spread_still;
                if (spread_moving > deg) deg = spread_moving;
                float half_cone_m = tanf(deg * 3.14159265f / 180.0f) * p->dist;
                /* Target height in metres from its own on-screen size. */
                float body_m = body_px > 0.0f
                             ? (p->dist * body_px / (float)(vh > 0 ? vh : 1080)) : 0.0f;
                if (body_m > 0.0f && half_cone_m > body_m * 0.8f) on_target = 0;
            }
        }
        /* Do not shoot through walls. A target can be centred on screen while
         * the round would hit geometry in front of it, so every shot re-traces
         * from the camera to the exact point being aimed at. UNKNOWN is not
         * permission to fire: only a confirmed clear line lets the trigger go,
         * because a wasted shot gives away position and reloads for nothing. */
                /* The trace is conservative: a mid-refresh frame, a body it will not
         * vouch for or a shape it cannot classify all report UNKNOWN, which is
         * not a wall. Treating UNKNOWN as a block is what made the trigger
         * stutter on a target standing in the open, so only a positive BLOCKED
         * suppresses fire, and a recent verdict is reused for the frames where
         * the trace has nothing to say. */
        static uint64_t verdict_addr;
        static int verdict_clear;
        static DWORD verdict_at;
        int clear = 0;
        int v = RR_LOS_UNKNOWN;   /* hoisted: reported by the autofire log below */
        if (on_target || g_fire_ours) {
            __try { v = rr_los_check(g_rcam.pos, pick.point); }
            __except (EXCEPTION_EXECUTE_HANDLER) { v = RR_LOS_UNKNOWN; }
            if (v == RR_LOS_BLOCKED) {
                clear = 0;                     /* confirmed geometry in the way */
            } else if (v == RR_LOS_CLEAR) {
                clear = 1;
            } else if (p->addr == verdict_addr && now - verdict_at <= 250) {
                clear = verdict_clear;         /* reuse a recent verdict */
            } else {
                /* UNKNOWN is not evidence of a wall: it means the trace has
                 * not finished, or refuses to vouch for a shape. Refusing to
                 * fire on that held the trigger back over a thousand times in
                 * one match while the target stood in the open, so an unknown
                 * verdict now allows the shot. Only a positive BLOCKED stops
                 * it, which is the case the feature actually exists for. */
                clear = 1;
            }
            if (v != RR_LOS_UNKNOWN) {
                verdict_addr = p->addr;
                verdict_clear = (v == RR_LOS_CLEAR);
                verdict_at = now;
            }
        }
        if (on_target && !clear) InterlockedIncrement(&g_fire_blocked);
        /* Why the trigger did or did not go down. nofire= alone says a shot was
         * withheld but not by what, and the two causes need opposite fixes:
         * "not on target" is an aim problem, "blocked" is a line-of-sight
         * problem. Logged once a second alongside the raw verdict.
         */
        {
            static DWORD last_af;
            if (now - last_af > 1000) {
                last_af = now;
                hklogf("aim: autofire on=%d clear=%d los=%d err=(%.1f,%.1f) tol=%.1f dist=%.1f ours=%d hp=%.0f/%s",
                       on_target, clear, v, adj_x, adj_y, tol, p->dist, g_fire_ours,
                       p->health, p->name);
            }
        }
        {
            static DWORD last_sd;
            if (now - last_sd > 3000) {
                last_sd = now;
                float ss = -1.0f, sm = -1.0f;
                int ok = game_local_spread_deg(&ss, &sm);
                hklogf("aim: spread ok=%d still=%.3f moving=%.3f deg dist=%.1f",
                       ok, ss, sm, p->dist);
            }
        }
        /* Recoil progress: which gun, how many samples, and the learned step. */
        {
            static DWORD last_rt;
            if (now - last_rt > 2000) {
                last_rt = now;
                struct rr_recoil_slot* sl = recoil_slot(g_my_weapon, 0);
                hklogf("aim: recoil gun=%s n=%d step=(%.2f,%.2f) burst=%d b0=%.2f b1=%.2f b2=%.2f b3=%.2f",
                       g_my_weapon[0] ? g_my_weapon : "?",
                       sl ? sl->n : 0,
                       sl && sl->n ? sl->yaw_sum / (float)sl->n : 0.0f,
                       sl && sl->n ? sl->pitch_sum / (float)sl->n : 0.0f,
                       sl ? sl->burst_idx : 0,
                       sl ? sl->step_pitch[0] : 0.0f,
                       sl ? sl->step_pitch[1] : 0.0f,
                       sl ? sl->step_pitch[2] : 0.0f,
                       sl ? sl->step_pitch[3] : 0.0f);
            }
        }
        /* Count a shot when the trigger actually goes down for us. */
        if (on_target && clear && !g_fire_ours) {
            InterlockedIncrement(&g_shots_fired);
            /* Record the camera angle at the moment of the shot. The next
             * sample compares against it to learn this weapon's recoil step. */
            struct rr_recoil_slot* sl = recoil_slot(g_my_weapon, 1);
            if (sl) {
                /* RR_CAMERA carries a forward vector, not Euler angles, so the
                 * pitch and yaw are derived from it. atan2 on the horizontal
                 * pair is stable across the +-180 wrap that a raw atan would
                 * jump at, which matters because the step is a difference. */
                sl->prev_yaw = atan2f(g_rcam.fwd.x, g_rcam.fwd.z) * 57.29578f;
                sl->prev_pitch = asinf(fmaxf(-1.0f, fminf(1.0f, g_rcam.fwd.y))) * 57.29578f;
                sl->have_prev = 1;
            }
        }
        /* One line per shot attempt: distance, projectile flight, the fitted
         * velocity and how much of the lead was trusted. Reading the landed
         * impacts against this is the only way to correct bullet speed instead
         * of guessing it. */
        static DWORD last_shot_log;
        if (on_target && now - last_shot_log > 120) {
            last_shot_log = now;
            /* err/errpx is the distance between the crosshair and the point
             * being aimed at, at the instant the trigger decision is made.
             * A shot that fires with errpx above a couple of pixels is a
             * miss that no amount of tuning hides; this is the number that
             * decides hit rate, so it is logged rather than inferred. */
            hklogf("aim: shot dist=%.1f body=%.1fpx tol=%.1fpx err=(%.1f,%.1f) "
                   "errpx=%.1f flight=%.0fms vconf=%.2f clear=%d fire=%d",
                   p->dist, body_px, tol_px, adj_x, adj_y,
                   sqrtf(adj_x*adj_x + adj_y*adj_y), flight_ms, vconf, clear,
                   (on_target && clear) ? 1 : 0);
        }
        /* Silent aim: while the trigger is held, redirect the engine's own
         * shot direction at the chosen point. The camera never moves, so
         * there is no mouse input, no sensitivity calibration and no input
         * lag - the round leaves along the vector written here. The original
         * look vector is restored the moment the trigger releases. */
        int firing_now = on_target && clear;
        int want_fire = 0;   /* the single fire decision, dispatched once below */
        /* Log the value that actually drives the click, at the point it is
         * used. The earlier "autofire on=1 clear=1" line proves the gate
         * passed, but not that firing_now reached aa_fire, and the two can
         * disagree if the branch structure routes elsewhere. */
        {
            static DWORD last_fn;
            if (now - last_fn > 1000) {
                last_fn = now;
                hklogf("aim: dispatch firing_now=%d on=%d clear=%d ours=%d silent=%d",
                       firing_now, on_target, clear, g_fire_ours, b->aa_silent);
            }
        }
        /* Silent aim does not need the crosshair on the target - that is the
         * entire point of the feature. It runs its own selection inside its
         * own FOV, measured from the screen centre, and redirects the shot
         * regardless of where the player is actually looking. */
        if (b->aa_silent) {
            const RR_PLAYER* sp = NULL;
            RR_V3 spoint = {0,0,0};
            float best_d2 = 1e30f;
            float sradius = (float)(b->aa_silent_fov > 0 ? b->aa_silent_fov : 400);
            for (int si = 0; si < g_nrender; ++si) {
                const RR_PLAYER* q = &g_render[si];
                if (!q->valid || q->local || q->is_loot || q->is_vehicle || q->dead || q->hidden_in_object) continue;
                if (!rr_relationship_allowed(q->relationships, b->aa_target_clan, b->aa_target_police)) continue;
                if (b->aa_dist > 0 && q->dist > (float)b->aa_dist) continue;
                RR_V3 pt;
                float sx2, sy2;
                if (!rr_aim_point(q, group, &g_rcam, vw, vh, &pt)) continue;
                if (!game_w2s(&g_rcam, &pt, vw, vh, &sx2, &sy2)) continue;
                float ddx = sx2 - cx, ddy = sy2 - cy;
                float d2q = ddx*ddx + ddy*ddy;
                if (!isfinite(d2q) || d2q > sradius * sradius) continue;
                if (d2q < best_d2) { best_d2 = d2q; sp = q; spoint = pt; }
            }
            /* Same bone mix for the redirected shot. Silent aim has its own
             * state because it can hold a different player than the mouse-aim
             * lock, and sharing one would re-roll the bone every frame. */
            if (sp && b->aa_human) {
                int hgroup = rr_aim_human_group(&human_silent, sp->addr, sp->id, b->aa_head_pct);
                RR_V3 hp;
                if (hgroup != group && rr_aim_human_point(sp, hgroup, &g_rcam, vw, vh, &hp))
                    spoint = hp;
            }
            /* Silent aim writes LookDirectionModel, and the third-person
             * camera derives its ORIGIN from that same model
             * (InteractExtensions.GetCameraPosition takes the look model), so
             * every write orbits the camera around the player. Writing it on
             * every tick while merely aiming at someone - which is what this
             * did - dragged the view continuously: the camera appeared to fly
             * around on its own.
             *
             * A write is therefore only legitimate while the shot is actually
             * being fired, and it must be released immediately after, so the
             * camera is displaced for the duration of a shot instead of for as
             * long as a target exists.
             */
            int trigger_held = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            /* Hard cap on how long the override may stay applied. Even while
             * firing, the camera is displaced for as long as the write stands,
             * so a stuck trigger or a missed release must not leave the view
             * parked on a target indefinitely. */
            {
                static DWORD sa_since;
                static int sa_was;
                if (!trigger_held) { sa_was = 0; sa_since = 0; }
                if (trigger_held && !sa_was) { sa_was = 1; sa_since = now; }
                if (trigger_held && sa_since && now - sa_since > 400) trigger_held = 0;
            }
            if (sp && trigger_held) {
                static DWORD last_sa_log;
                int why = -1;
                /* Two silent-aim paths, selectable so they can be compared
                 * in-game: 0 writes the derived LookDirectionModel, 1 writes
                 * the engine's own input payload (BattleInputData). */
                int wrote = (b->aa_silent_mode == 1)
                                ? game_silent_aim_input(&spoint, &why)
                                : game_silent_aim_to_ex(&spoint, &why);
                if (now - last_sa_log > 1000) {
                    last_sa_log = now;
                    hklogf("aim: silent write=%d why=%d dist=%.1f fov=%d px=%.1f", wrote,
                           why, sp->dist, (int)sradius, sqrtf(best_d2));
                }
                want_fire = 1;
            } else {
                game_silent_aim_release();
            }
        } else {
            game_silent_aim_release();
        }
        /* Autofire is decided here, on its own, and dispatched exactly once.
         *
         * It used to be dispatched from inside the silent-aim branch, so any
         * change to that branch silently disabled autofire: the gate could pass
         * (on=1 clear=1) while the click was never issued, which is precisely
         * the symptom. The two features now share one dispatch, so neither can
         * suppress the other and there is a single place where a click happens.
         */
        if (b->aa_autofire && firing_now) want_fire = 1;
        aa_fire(want_fire);
        /* Learn the pattern from what the previous shot actually did: the
         * camera angle now, minus the angle it had when that shot left. */
        if (g_fire_ours) {
            struct rr_recoil_slot* sl = recoil_slot(g_my_weapon, 0);
            if (sl && sl->have_prev && sl->n < RR_RECOIL_SAMPLES) {
                float yaw = atan2f(g_rcam.fwd.x, g_rcam.fwd.z) * 57.29578f;
                float pitch = asinf(fmaxf(-1.0f, fminf(1.0f, g_rcam.fwd.y))) * 57.29578f;
                float dy = pitch - sl->prev_pitch;
                float dx = yaw - sl->prev_yaw;
                while (dx > 180.0f) dx -= 360.0f;
                while (dx < -180.0f) dx += 360.0f;
                /* Only plausible recoil steps; a jump means the player moved
                 * the mouse and that sample must not pollute the average. */
                if (fabsf(dy) < 12.0f && fabsf(dx) < 12.0f) {
                    sl->pitch_sum += dy;
                    sl->yaw_sum += dx;
                    ++sl->n;
                    /* Record the step at this position in the burst. A spray is
                     * not a constant kick: bullet 1 moves far less than bullet 6,
                     * so one average mis-predicts both ends. A gap longer than
                     * 400 ms starts a new burst and the index restarts. */
                    {
                        static DWORD last_step_at;
                        if (now - last_step_at > 400) sl->burst_idx = 0;
                        last_step_at = now;
                        int b = sl->burst_idx;
                        if (b >= 0 && b < RR_RECOIL_MAX) {
                            int k = sl->step_n[b];
                            sl->step_pitch[b] = (sl->step_pitch[b] * (float)k + dy) / (float)(k + 1);
                            sl->step_yaw[b]   = (sl->step_yaw[b]   * (float)k + dx) / (float)(k + 1);
                            sl->step_n[b] = k + 1;
                        }
                        ++sl->burst_idx;
                    }
                    sl->prev_pitch = pitch;
                    sl->prev_yaw = yaw;
                } else { sl->have_prev = 0; sl->burst_idx = 0; }
            }
        }
    } else aa_fire(0);
}

/* Threads. */

/* Demo. */

/* Deterministic synthetic players: six targets spread in front of a camera at
 * eye height looking down +Z. Positions rotate slowly so the frame is alive
 * and any projection mistake is obvious (boxes would slide together). */
static int demo_snapshot(RR_PLAYER* out, int max, RR_CAMERA* cam) {
    static const char* names[] = { "PLAYER ONE", "PLAYER TWO", "PLAYER THREE",
                                   "PLAYER FOUR", "PLAYER FIVE", "PLAYER SIX" };
    if (!out || max <= 0) return 0;

    memset(cam, 0, sizeof(*cam));
    cam->pos.x = 0.0f; cam->pos.y = 1.7f; cam->pos.z = 0.0f;
    cam->fwd.x = 0.0f; cam->fwd.y = -0.02f; cam->fwd.z = 1.0f;
    cam->rot.w = 1.0f;
    cam->fov = 70.0f;
    cam->valid = 1;

    static DWORD t0 = 0;
    if (!t0) t0 = GetTickCount();
    float t = (float)(GetTickCount() - t0) * 0.0004f;

    int n = max < 7 ? max : 7;
    for (int i = 0; i < n; i++) {
        RR_PLAYER* p = &out[i];
        memset(p, 0, sizeof(*p));
        float a = t + (float)i * 1.0472f;
        float dist = 9.0f + (float)i * 6.0f;
        p->addr = 0x1000 + (uint64_t)i;
        p->id = 100 + i;
        p->pos.x = sinf(a) * dist * 0.55f;
        p->pos.y = 0.0f;
        p->pos.z = cosf(a) * dist + 6.0f;
        p->head = p->pos;
        p->head.y += 1.8f;
        float dx = p->pos.x - cam->pos.x, dy = p->pos.y - cam->pos.y, dz = p->pos.z - cam->pos.z;
        p->dist = sqrtf(dx * dx + dy * dy + dz * dz);
        p->dead = (i == 4);
        if (i == 6) { p->local = RR_LOCAL_CONFIRMED; p->pos = (RR_V3){0}; }
        if (i == 1 || i == 3) p->relationships |= RR_REL_CLAN;
        if (i == 2 || i == 3) p->relationships |= RR_REL_POLICE;
        p->valid = 1;
        snprintf(p->name, sizeof(p->name), "%s", names[i % 6]);
    }
    return n;
}
/* Exit the overlay without requesting driver unload or process relinking.
 * rr_drv_close() closes this client handle only. The mapped driver remains
 * resident; the current hide implementation leaves its detached list entry
 * self-linked. This behavior is not a general guarantee of kernel safety.
 */
static void overlay_exit(int code) {
    br_config_save();
    ExitProcess((UINT)code);
}

static DWORD WINAPI ReadThread(LPVOID p) {
    (void)p;
    timeBeginPeriod(1);
    int tick = 0;
    int dead_ticks = 0;
    int game_gone = 0;
    /* Measure snapshot construction separately from time since publication.
     * g_snapshot_at is stamped after sampling, so a fresh publication can still
     * contain data that took a long time to collect.
     */
    DWORD snap_started = 0, rate_t0 = 0, last_snap_ms = 0;
    int rate_n = 0, last_hz = 0;
    /* The snapshot grew with the skinned mesh; keeping two full player arrays
       on this thread's 1 MiB stack leaves too little room for rig traversal. */
    static RR_PLAYER tmp[RR_MAX_PLAYERS];
    for (;;) {
        /* The game can start after the overlay, or restart mid-session: keep
         * trying to attach so the tool recovers instead of reporting a
         * permanent "game not found". */
        if (!g_demo && g_rr_pid == 0) {
            if (rr_drv_open()) rr_attach(GAME_EXE);
            if (g_rr_pid) { game_init(); }
        }
        if (InterlockedCompareExchange(&g_quit, 0, 0)) break;

        /* --demo: the same snapshot the game produces, generated locally.
         * It exercises projection, culling, box/name/distance drawing and the
         * menu bridge without a driver, a game or an anchor. */
        if (g_demo) {
            RR_CAMERA cam;
            int n = demo_snapshot(tmp, RR_MAX_PLAYERS, &cam);
            EnterCriticalSection(&g_cs);
            int back = g_front ^ 1;
            memcpy(g_buf[back], tmp, sizeof(RR_PLAYER) * (size_t)n);
            g_nbuf[back] = n;
            g_cam[back] = cam;
            g_front = back;
            ++g_snapshot_seq;      /* consumers gate on this: every publish bumps it */
            g_snapshot_at = timeGetTime();
            LeaveCriticalSection(&g_cs);
            InterlockedExchange(&g_game_ok, 1);
            Sleep(16);
            continue;
        }
        RR_CAMERA cam;
        memset(&cam, 0, sizeof(cam));
        int n = 0;
        snap_started = timeGetTime();
        __try {
            n = game_snapshot(tmp, RR_MAX_PLAYERS, &cam);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            hklogf("exception in game_snapshot");
            n = 0;
        }
        {
            DWORD finished = timeGetTime();
            last_snap_ms = finished - snap_started;
            if (!rate_t0) rate_t0 = finished;
            ++rate_n;
            if (finished - rate_t0 >= 1000) {
                last_hz = (int)((rate_n * 1000u) / (finished - rate_t0));
                rate_n = 0;
                rate_t0 = finished;
            }
        }

        /* Retry discovery when snapshots are empty or the world anchor is missing.
         * A nonzero entry count alone does not establish that discovery succeeded.
         */
        /* Retry after 40 empty/missing-world iterations. Elapsed time depends on
         * the actual reader cadence.
         */
        /* Reattach after a failed initialization or a process restart. */
        if (InterlockedExchange(&g_rescan_now, 0) && !game_discovery_active()) {
            game_init();
            n = game_snapshot(tmp, RR_MAX_PLAYERS, &cam);
        }
        /* Check the image signature for attachment liveness. Three failed checks
         * trigger reattachment while tolerating a brief read failure.
         */
        if ((tick % 20) == 0) {
            uint8_t mz[2];
            uint64_t img = rr_image_base();
            if (img && rr_read(img, mz, sizeof(mz))) {
                dead_ticks = 0;
            } else if (++dead_ticks >= 3) {
                dead_ticks = 0;
                /* Clear first: if the relaunch has not happened yet, the attach
                 * below fails and the loop at the top of this function takes
                 * over, so the stale anchors must already be gone by then. */
                hklogf("target process lost - clearing anchors and re-attaching");
                game_reattach_reset();
                if (rr_attach(g_exe)) {
                    hklogf("re-attached to pid %u", g_rr_pid);
                    game_init();
                    n = game_snapshot(tmp, RR_MAX_PLAYERS, &cam);
                } else {
                    g_rr_pid = 0;   /* the attach loop at the loop head retries */
                }
            }
        }
        /* Close after two successful process snapshots omit the game. Enumeration
         * errors are handled separately so they do not count as confirmed exits.
         */
        if ((tick % 240) == 0 && g_rr_pid) {
            if (rr_process_visible(g_rr_pid) == 0) {
                if (++game_gone >= 2) {
                    hklogf("target pid %u exited - shutting down", (unsigned)g_rr_pid);
                    overlay_exit(0);
                }
            } else {
                game_gone = 0;
            }
        }
        if (!game_discovery_active() && (tick % 40) == 0 &&
            (n == 0 || game_world_addr() == 0)) {
            game_init();
            n = game_snapshot(tmp, RR_MAX_PLAYERS, &cam);
        }
        /* Weapon and loot view-description patches. The targets are assets, so
         * a write stays in effect; a slow re-apply is enough and costs nothing
         * per frame. Re-applied on a one-second timer so a scene change or a
         * weapon swap cannot leave a stock description behind. */
        {
            static DWORD last_vp;
            DWORD vnow = GetTickCount();
            if (vnow - last_vp > 1000) {
                last_vp = vnow;
                rr_viewpatch_tick();
            }
        }
        /* One-shot chain dump, so a failed resolution is diagnosable from
         * viewpatch.log instead of by guessing offsets again. */
        {
            static int diag_done;
            if (!diag_done && game_world_addr()) {
                diag_done = 1;
                rr_viewpatch_diag();
            }
        }

        EnterCriticalSection(&g_cs);
        int back = g_front ^ 1;
        memcpy(g_buf[back], tmp, sizeof(RR_PLAYER) * (size_t)n);
        g_nbuf[back] = n;
        g_cam[back] = cam;
        g_front = back;
        ++g_snapshot_seq;
        g_snapshot_at = timeGetTime();
        LeaveCriticalSection(&g_cs);

        /* Counted for the io= field in status.log (see the log block below). */
        InterlockedIncrement(&g_snap_count);

        InterlockedExchange(&g_game_ok, n > 0);
        if ((tick % 3000) == 0) {
            char dpath[MAX_PATH];
            GetModuleFileNameA(NULL, dpath, MAX_PATH);
            char* dslash = strrchr(dpath, 0x5C);
            if (dslash) *(dslash + 1) = 0;
            strncat(dpath, "status.log", MAX_PATH - strlen(dpath) - 1);
            FILE* df = fopen(dpath, "a");
            if (df) {
                char stx[192];
                game_status(stx, sizeof(stx));
                RR_LOS_DIAG ld; memset(&ld, 0, sizeof(ld)); rr_los_diag(&ld);
                /* io = IOCTLs per snapshot since the previous line. The read
                 * path is the dominant cost at high player counts, so this is
                 * the number to watch after a game patch or a config change. */
                static long last_calls;
                static long last_snaps;
                long calls = rr_stat_calls();
                long snaps_now = (long)g_snap_count;
                long dsnaps = snaps_now - last_snaps;
                long per_snap = dsnaps > 0 ? (calls - last_calls) / dsnaps : 0;
                last_calls = calls;
                last_snaps = snaps_now;
                fprintf(df, "%lu pid=%lu n=%d inst=%d world=%llX snap=%lums hz=%d io=%ld los=%d occl=%d nofire=%d shots=%d hits=%d ping=%d status=[%s]\n",
                        (unsigned long)GetTickCount(), (unsigned long)g_rr_pid, n, game_instance_mode(),
                        (unsigned long long)game_world_addr(), (unsigned long)last_snap_ms, last_hz, per_snap,
                        br_get()->telem_los_state, (int)g_occluded_count, (int)g_fire_blocked,
                        (int)g_shots_fired, (int)g_hits_landed, game_ping_ms(), stx);
                {
                    long end_us = 0, pres_us = 0;
                    gpu_timings(&end_us, &pres_us);
                    fprintf(df, "  perf: draw=%ldus end=%ldus pres=%ldus cham=%ldus los=%ldus fps=%ld aim=%ldhz\n",
                            (long)g_draw_us, end_us, pres_us, (long)g_cham_us, (long)g_los_us,
                            (long)g_render_fps, (long)g_aim_hz);
                }
                fprintf(df, "  los: ready=%d sa=%u/%u/%u ra=%u/%u/%u sms=%u rms=%u nodes=%d bodies=%d rsn=%d items=%d rb=%d\n",
                        ld.ready, ld.static_attempts, ld.static_ok, ld.static_fail,
                        ld.runtime_attempts, ld.runtime_ok, ld.runtime_fail,
                        ld.static_ms, ld.runtime_ms, ld.static_nodes, ld.static_bodies,
                        ld.runtime_static_nodes, ld.runtime_items, ld.runtime_bodies);
                fclose(df);
            }
        }
        if (n > 0 && !br_get()->menu_open) g_show_footer = 0;   /* it was only a probe aid */
        if ((tick % 250) == 0) {
            char st[192];
            game_status(st, sizeof(st));
            EnterCriticalSection(&g_cs);
            snprintf(g_status, sizeof(g_status), "%s players=%d", st, n);
            LeaveCriticalSection(&g_cs);
            BR_Config* b = br_get();
            b->telem_game_pid = (int)g_rr_pid;
        }
        tick++;

        /* 1 ms tick: a high-resolution waitable timer gives ~1 ms periods
         * without the CPU cost of a spin loop (Sleep(1) lands at ~1.6 ms). */
        {
            static HANDLE tick_timer;
            if (!tick_timer) {
                tick_timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /*HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
                if (!tick_timer) tick_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
                LARGE_INTEGER due;
                due.QuadPart = -10000;            /* 1 ms */
                SetWaitableTimer(tick_timer, &due, 1, NULL, NULL, FALSE);
            }
            WaitForSingleObject(tick_timer, 3);
        }
    }
    return 0;
}

/* Hash frame inputs to skip rendering when the signature is unchanged.
 * As with any finite hash, collisions are possible.
 */
static uint64_t frame_signature(void) {
    uint64_t h = 1469598103934665603ULL;
#define MIXB(v) do { uint32_t _b_; memcpy(&_b_, &(v), 4); h ^= _b_; h *= 1099511628211ULL; } while (0)
#define MIX(v)  do { h ^= (uint64_t)(v); h *= 1099511628211ULL; } while (0)
    MIX(g_nrender);
    /* raw float bits: any camera movement at all must change the frame */
    MIXB(g_rcam.pos.x); MIXB(g_rcam.pos.y); MIXB(g_rcam.pos.z);
    MIXB(g_rcam.fwd.x); MIXB(g_rcam.fwd.y); MIXB(g_rcam.fwd.z);
    MIXB(g_rcam.right.x); MIXB(g_rcam.right.y); MIXB(g_rcam.right.z);
    MIXB(g_rcam.up.x); MIXB(g_rcam.up.y); MIXB(g_rcam.up.z); MIXB(g_rcam.fov);
    MIXB(g_rcam.rot.x); MIXB(g_rcam.rot.y); MIXB(g_rcam.rot.z); MIXB(g_rcam.rot.w);
    BR_Config* b = br_get();
    MIX(b->enabled); MIX(b->show_box); MIX(b->show_name); MIX(b->show_distance);
    MIX(b->show_head); MIX(b->show_self); MIX(b->show_skeleton); MIX(b->show_weapon); MIX(b->show_armor); MIX(b->show_crouch); MIX(b->show_health); MIX(b->show_vehicle_markers); MIX(b->show_vehicle_occupants); MIX(b->cham_on);
    MIX(b->radar_on); MIX(b->radar_range); MIX(b->radar_world); MIX(b->show_containers); MIX(b->show_doors); MIX(b->show_dropped_loot); MIX(b->show_vehicle_loot);    MIX(b->line_w); MIX(b->aa_on); MIX(b->aa_fov_px); MIX(b->menu_open);
    MIX(b->max_distance); MIX(b->skel_distance);
    MIX(b->show_clan); MIX(b->show_police);
    MIX(b->show_loot); MIX(b->show_loot_nodes); MIX(b->vehicle_chams);
    MIX(b->loot_tier_none); MIX(b->loot_tier_common); MIX(b->loot_tier_uncommon);
    MIX(b->loot_tier_rare); MIX(b->loot_tier_epic); MIX(b->loot_tier_legendary); MIX(b->loot_tier_exotic);
    int lim = g_nrender;
    for (int i = 0; i < lim; i++) {
        const RR_PLAYER* p = &g_render[i];
        MIXB(p->pos.x); MIXB(p->pos.y); MIXB(p->pos.z);
        MIXB(p->head.x); MIXB(p->head.y); MIXB(p->head.z);
        MIXB(p->dist);
        MIX(p->relationships); MIX(p->full_rig);
        if (b->radar_on && p->local) MIXB(p->rot_yaw);
        MIX(p->id); MIX(p->local); MIX(p->hidden_in_object); MIX(p->dead); MIX(p->armor); MIX(p->crouch); MIX(p->health); MIX(p->is_vehicle); MIX(p->is_loot); MIX(p->loot_rarity); MIX(p->occupants); MIX(p->occupants_known);
        if (b->vehicle_chams && p->is_vehicle) {
            MIX(p->vehicle_cham_valid);
            if (p->vehicle_cham_valid) for (int j = 0; j < 12; ++j) MIXB(p->vehicle_pose[j]);
        }
        if (b->cham_on) {
            MIX(p->cham_valid);
            MIX(p->cham_rig);
            if (p->cham_valid) for (int j=0;j<RR_CHAM_BONES;++j) for (int k=0;k<12;++k) MIXB(p->cham_skin[j][k]);
        }
        for (size_t j = 0; j < sizeof(p->name); ++j) MIX((unsigned char)p->name[j]);
        for (size_t j = 0; j < sizeof(p->weapon); ++j) MIX((unsigned char)p->weapon[j]);
        for (size_t j = 0; j < sizeof(p->role); ++j) MIX((unsigned char)p->role[j]);
        if ((b->show_skeleton || b->cham_on) && p->nbones > 0 && p->nbones <= RR_MAX_BONES) {
            MIX(p->nbones);
            for (int k = 0; k < p->nbones; ++k) {
                MIXB(p->bone[k][0]); MIXB(p->bone[k][1]); MIXB(p->bone[k][2]);
            }
        }
    }
#undef MIX
#undef MIXB
    return h;
}
static int KeyPressed(int vk, int* was) {
    int down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    int hit = down && !*was;
    *was = down;
    return hit;
}

/* Frame interval that matches the primary display's refresh rate. Presenting
 * faster cannot be shown and only burns compositor time; presenting slower
 * looks choppy. Falls back to 144 Hz when the query fails. */
static int present_period_ms(void) {
    DEVMODEA dm;
    memset(&dm, 0, sizeof(dm));
    dm.dmSize = sizeof(dm);
    int hz = 0;
    if (EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm))
        hz = (int)dm.dmDisplayFrequency;
    if (hz < 30 || hz > 480) hz = 144;   /* 59/60/120 reported as 0/1 on some drivers */
    int ms = 1000 / hz;
    if (ms < 2) ms = 2;
    if (ms > 16) ms = 16;
    return ms;
}

/* The overlay is WS_EX_TRANSPARENT, so it never receives mouse input: clicks
 * fall through to the window beneath it, which is the menu when the menu is
 * open. That is what makes the panel clickable, and it means the overlay must
 * stay VISIBLE the whole time. Hiding it here (an earlier workaround for a menu
 * that did not render) also killed every ESP draw whenever the menu was open,
 * and left the ESP dead for good if the menu flag stuck. The window therefore
 * stays shown and keeps painting whether or not the menu is open. */
static void menu_visibility_tick(void) {
    if (!g_hwnd) return;
    if (!IsWindowVisible(g_hwnd)) {
        ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static DWORD WINAPI RenderThread(LPVOID p) {
    (void)p;
    timeBeginPeriod(1);
    int k_f1 = 0, k_ins = 0, k_end = 0;
    uint64_t last_sig = 0;
    DWORD last_post = 0;
    unsigned last_seq = 0;
    int have_seq = 0;
    /* Present at most once per display refresh. Rendering faster than the
     * compositor can show is pure waste; the 1 ms loop below still runs so aim
     * assist keeps its latency. */
    int present_period = present_period_ms();
    for (;;) {
        if (InterlockedCompareExchange(&g_quit, 0, 0)) break;

        /* Re-arm a toggle as soon as its key is physically up, even when the
         * release event itself was never delivered to the window. */
        if (!(GetAsyncKeyState(VK_F4) & 0x8000)) InterlockedExchange(&g_hk_armed[1], 1);
        if (!(GetAsyncKeyState(VK_INSERT) & 0x8000)) InterlockedExchange(&g_hk_armed[2], 1);
        if (!(GetAsyncKeyState(VK_END) & 0x8000)) InterlockedExchange(&g_hk_armed[3], 1);

        if (KeyPressed(VK_F4, &k_f1)) hk_deliver(1, "poll");
        if (KeyPressed(VK_INSERT, &k_ins)) hk_deliver(2, "poll");
        if (KeyPressed(VK_END, &k_end)) { hk_deliver(3, "poll"); break; }

        /* Publish a render snapshot. The copy is ~5.7 KB per player, so it runs
         * only when the sampler published; a 1 ms tick that copied it anyway
         * cost hundreds of MB/s and held g_cs against the sampler. */
        unsigned snapshot_seq;
        DWORD snapshot_at;
        EnterCriticalSection(&g_cs);
        {
            static unsigned seen_seq;
            static int have_seen;
            unsigned cur = g_snapshot_seq;
            if (!have_seen || cur != seen_seq) {
                g_nrender = g_nbuf[g_front];
                if (g_nrender > 0)
                    memcpy(g_render, g_buf[g_front], sizeof(RR_PLAYER) * (size_t)g_nrender);
                g_rcam = g_cam[g_front];
                seen_seq = cur;
                have_seen = 1;
            }
            snapshot_seq = g_snapshot_seq;
            snapshot_at = g_snapshot_at;
            g_status[sizeof(g_status) - 1] = 0;
        }
        LeaveCriticalSection(&g_cs);

        /* Demo mode must not generate mouse input from synthetic targets. */
        if (!g_demo) { __try { aa_tick(snapshot_seq, snapshot_at); } __except (EXCEPTION_EXECUTE_HANDLER) { hklogf("exception in aa_tick"); } }

        /* Present only when there is something new to show. The snapshot
         * sequence increments when the sampler publishes, so it is a one-word
         * gate in front of frame_signature(), which hashes every bone and cham
         * matrix of every player. That hash used to run on every 1 ms tick;
         * now it runs once per new frame.
         */
        {
            BR_Config* b = br_get();
            DWORD now = timeGetTime();
            int period = b->menu_open ? 16 : present_period;
            if (g_nrender == 0) period = 200;      /* nothing to draw: 5 fps  */
            if (g_hwnd && now - last_post >= (DWORD)period &&
                !InterlockedCompareExchange(&g_repaint_pending, 0, 0)) {
                int retry = InterlockedCompareExchange(&g_present_retry, 0, 0);
                int changed = !have_seq || snapshot_seq != last_seq || retry ||
                              (now - last_post > 500);
                if (changed) {
                    uint64_t sig = frame_signature();
                    if ((sig != last_sig || retry || now - last_post > 500) &&
                        gpu_frame_ready()) {
                        /* Present on this thread. Posting WM_PAINT instead
                         * added a variable 0-16 ms delay (and Windows
                         * coalesces paints), which is what stuttered.
                         * Drawing here keeps frame pacing tied to the
                         * snapshot, not to the window message queue. */
                        InterlockedExchange(&g_repaint_pending, 1);
                        __try { overlay_draw_frame(); }
                        __except (EXCEPTION_EXECUTE_HANDLER) {
                            hklogf("exception in overlay_draw_frame");
                        }
                        last_sig = sig;
                        last_seq = snapshot_seq;
                        have_seq = 1;
                        last_post = now;
                        InterlockedExchange(&g_repaint_pending, 0);
                    } else {
                        /* Same pixels, or the GPU has no frame ready yet. Mark
                         * the snapshot seen so the hash is not repeated. */
                        last_seq = snapshot_seq;
                        have_seq = 1;
                    }
                }
            }
        }
        /* The menu is a separate window in the same topmost band. Rather than
         * keep fighting z-order, take the overlay out of the picture entirely
         * while the menu is open: nothing can intercept a click then, and the
         * ESP is not needed behind a panel that covers it. */
        menu_visibility_tick();
        /* A real 1 ms period. Sleep(1) resolves to 1.5-2 ms under the
         * default timer and varies with system load, which is felt as an
         * uneven aim step and an uneven repaint. The waitable timer holds
         * the period steady while costing no CPU. */
        {
            static HANDLE r_timer;
            if (!r_timer) {
                r_timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
                if (!r_timer) r_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
                if (r_timer) {
                    LARGE_INTEGER due;
                    due.QuadPart = -10000;      /* 1 ms */
                    SetWaitableTimer(r_timer, &due, 1, NULL, NULL, FALSE);
                }
            }
            if (r_timer) WaitForSingleObject(r_timer, g_nrender > 0 ? 3 : 50);
            else Sleep(g_nrender > 0 ? 1 : 48);
        }
    }
    return 0;
}

/* Window. */

/* One complete overlay frame: gather the private copy, resolve occlusion,
 * draw, present.
 *
 * This used to live inside WM_PAINT and was reached through PostMessage from
 * the render thread. That hop costs a variable 0-16 ms depending on what else
 * the window thread is doing, and Windows coalesces WM_PAINT, so frames
 * arrived unevenly - which is felt as stutter no matter how fast the drawing
 * itself is. The render thread now calls this directly; WM_PAINT still calls
 * it so an expose or resize repaints correctly.
 *
 * Returns 1 when a frame was presented.
 */
/* Aim diagnostics, off the draw path.
 *
 * This reads the local player's DamageData and compares every remote
 * player's health against the previous sample. Both are chains of driver
 * reads: walking the hit dictionary costs tens of milliseconds, which was
 * measured as a 49 ms draw spike once a second and felt as a hitch. The work
 * is diagnostic, not visual, so it runs on its own thread at a low rate and
 * the frame never waits for it.
 */
static void overlay_diagnostics(void) {
    static RR_PLAYER paint_players[RR_MAX_PLAYERS];
    int paint_count;
    EnterCriticalSection(&g_cs);
    paint_count = g_nrender;
    if (paint_count < 0) paint_count = 0;
    if (paint_count > RR_MAX_PLAYERS) paint_count = RR_MAX_PLAYERS;
    memcpy(paint_players, g_render, sizeof(RR_PLAYER) * (size_t)paint_count);
    LeaveCriticalSection(&g_cs);
    if (g_demo || paint_count <= 0) return;
        /* Damage readback for aim calibration.
         *
         * PrivateData only exists on your own character - enemy health is not
         * replicated, which is why the game itself never shows it. Your own
         * DamageData though records every hit you land: amount, headshot and
         * armour flags. Reading it turns "did that connect" from a guess into
         * a measurement, and shows whether aiming a given bone is landing on
         * the hitbox it is supposed to.
         */
        if (!g_demo && paint_count > 0) {
            static DWORD last_dmg;
            DWORD dn = timeGetTime();
            if (dn - last_dmg > 1000) {
                last_dmg = dn;
                uint64_t lobj = 0;
                for (int li = 0; li < paint_count; ++li)
                    if (paint_players[li].local && paint_players[li].addr) {
                        lobj = paint_players[li].addr; break;
                    }
                uint64_t dd = 0, hd = 0;
                if (lobj) {
                    uint64_t dt = rr_u64(lobj + RR_OFF_CHAR_DATA);
                    uint64_t pv = PL(dt) ? rr_u64(dt + RR_OFF_DATA_PRIVATE) : 0;
                    dd = PL(pv) ? rr_u64(pv + 0x48u) : 0;   /* DamageData */
                    hd = PL(dd) ? rr_u64(dd + 0x28u) : 0;   /* DictionaryData */
                }
                /* DictionaryData wraps a Dictionary rather than being one, and
                 * the dump cannot resolve offsets for generic types, so reading
                 * a Dictionary count straight off the wrapper always gave zero.
                 * Find the wrapped Dictionary`2 by class name instead. */
                if (PL(hd)) {
                    int found = -1, n = 0; uint64_t inner = 0;
                    for (int off = 0x10; off <= 0x60; off += 8) {
                        uint64_t cand = rr_u64(hd + (uint64_t)off);
                        if (!PL(cand) || !u_is(cand, "Dictionary`2")) continue;
                        int c = 0;
                        if (!rr_read(cand + U_DICT_COUNT, &c, 4) || c < 0 || c > 4096) continue;
                        found = off; inner = cand; n = c; break;
                    }
                    if (found >= 0) {
                        /* Walk the entries and read the first HitData: damage,
                         * headshot and armour flags are what tell us whether
                         * the aim point is landing where it is aimed. */
                        int dmg = -1, head = -1, found_val = 0;
                        uint64_t val_addr = 0, dbg_arr = 0, dbg_cap = 0;
                        int dbg_off = found;
                        if (n > 0) {
                            uint64_t arr = 0, cap = 0;
                            dbg_arr = arr; dbg_cap = cap;
                            if (rr_read(inner + U_DICT_ENTRIES, &arr, 8) && PL(arr) &&
                                rr_read(arr + U_ARR_LEN, &cap, 8) && cap > 0 && cap < 8192) {
                                dbg_arr = arr; dbg_cap = cap;
                                /* One-shot raw dump: the decode below failed with
                                 * val=0 on a dictionary that provably holds an
                                 * entry, so the packing is not any of the four
                                 * guesses. The bytes settle the layout instead of
                                 * adding a fifth guess. */
                                {
                                    static int dumped;
                                    if (!dumped) {
                                        dumped = 1;
                                        unsigned char raw[3 * 40];
                                        uint64_t want = 3ull * 40ull;
                                        if (rr_read(arr + U_ARR_DATA, raw, want)) {
                                            char hex[3 * 40 * 3 + 1];
                                            int o = 0;
                                            for (int b = 0; b < (int)want; ++b)
                                                o += snprintf(hex + o, sizeof(hex) - o, "%02X", raw[b]);
                                            hklogf("aim: raw entries=%s", hex);
                                        }
                                    }
                                }
                                /* Unity Dictionary entries are hash(4), next(4),
                                 * key, value; for int keys that pads to 24 bytes with
                                 * the value at +16. Some builds pack tighter, so try
                                 * the plausible layouts until one yields an object. */
                                static const int strides[] = { 24, 20, 32, 16 };
                                static const int valoffs[] = { 16, 12, 8, 24 };
                                for (size_t si = 0; si < 4 && !found_val; ++si) {
                                    for (uint64_t e = 0; e < cap; ++e) {
                                        unsigned char row[40]; int hash = 0; uint64_t val = 0;
                                        if (!rr_read(arr + U_ARR_DATA + e * (uint64_t)strides[si], row, 40)) break;
                                        memcpy(&hash, row, 4);
                                        if (hash < 0) continue;
                                        int vo = valoffs[si];
                                        if (vo + 8 > 40) continue;
                                        memcpy(&val, row + vo, 8);
                                        if (PL(val)) { val_addr = val; found_val = 1; dbg_off = 0x100 + si; break; }
                                    }
                                }
                            }
                        }
                        /* HitData is CompositeData: Damage at 0x20, IsHead at 0x28.
                         * Each is an IPrimitiveData<int|bool>, so the value sits
                         * at +0x18 of the box. Report the raw pointers too, so a
                         * failure can be attributed instead of guessed at. */
                        uint64_t dbx = 0, hbx = 0;
                        if (found_val) {
                            dbx = rr_u64(val_addr + 0x20u);
                            hbx = rr_u64(val_addr + 0x28u);
                            if (PL(dbx)) rr_read(dbx + 0x18u, &dmg, 4);
                            if (PL(hbx)) { uint8_t b = 0; rr_read(hbx + 0x18u, &b, 1); head = b; }
                        }
                        hklogf("aim: hits n=%d dmg=%d head=%d val=%llX db=%llX hb=%llX arr=%llX cap=%llu off=0x%X inner=%llX",
                               n, dmg, head, (unsigned long long)val_addr,
                               (unsigned long long)dbx, (unsigned long long)hbx,
                               (unsigned long long)dbg_arr, (unsigned long long)dbg_cap,
                               dbg_off, (unsigned long long)inner);
                    }
                    else
                        hklogf("aim: hits no-inner dd=%llX hd=%llX",
                               (unsigned long long)dd, (unsigned long long)hd);
                } else if (dd) {
                    hklogf("aim: hits unavailable dd=%llX", (unsigned long long)dd);
                }
            }
        }
        {
            static DWORD last_hp_diag;
            DWORD hn = timeGetTime();
            if (hn - last_hp_diag > 3000) {
                last_hp_diag = hn;
                int known = 0, unknown = 0;
                for (int di = 0; di < paint_count; ++di) {
                    if (!paint_players[di].valid || paint_players[di].local) continue;
                    if (paint_players[di].health >= 0) ++known; else ++unknown;
                }
                /* Yaw convention check: log each player body yaw next to the
                 * bearing from them to us, so the ESP "aiming at you" test can be
                 * confirmed against a real player instead of assumed. If the two
                 * use different units or a different zero the pairs will not track.
                 */
                RR_V3 me_pos = {0,0,0}; int have_me_pos = 0;
                for (int di = 0; di < paint_count; ++di)
                    if (paint_players[di].valid && paint_players[di].local) {
                        me_pos = paint_players[di].pos; have_me_pos = 1; break;
                    }
                for (int di = 0; have_me_pos && di < paint_count; ++di) {
                    const RR_PLAYER* q = &paint_players[di];
                    if (!q->valid || q->local) continue;
                    float bx = me_pos.x - q->pos.x, bz = me_pos.z - q->pos.z;
                    if (bx * bx + bz * bz < 1.0f) continue;
                    /* Both facings side by side, plus the cosine the ESP now
                     * uses. rot_yaw is the transform angle; look is the
                     * replicated direction. The cosine is what decides the
                     * label, so if the label ever looks wrong this line says
                     * whether the direction or the test is at fault. */
                    {
                        float tl = sqrtf(bx * bx + bz * bz);
                        float cs = tl > 1.0f
                                 ? (q->look_x * bx + q->look_z * bz) / tl : 0.0f;
                        hklogf("yaw: name=%s rot=%.1f look=(%.2f,%.2f) bearing=%.1f cos=%.2f dist=%.1f",
                               q->name, q->rot_yaw, q->look_x, q->look_z,
                               atan2f(bx, bz) * 57.29578f, cs, q->dist);
                    }
                }
                /* Spread probe, unconditional. Every other spread call sits
                 * inside the picked-target path, so with nobody in view the
                 * chain was never walked and no dump was ever written. This
                 * runs whether or not a target exists, which is what makes
                 * the spread offsets verifiable outside a fight. */
                {
                    float pss = -1.0f, psm = -1.0f;
                    int sok = game_local_spread_deg(&pss, &psm);
                    hklogf("aim: spreadprobe ok=%d stage=%d still=%.3f moving=%.3f",
                           sok, game_spread_stage(), pss, psm);
                }
                hklogf("aim: hp known=%d unknown=%d (hit detection needs known>0)",
                       known, unknown);
                /* Damage witness. The hit-record chain the counter reads has
                 * never resolved (dmg stays -1), so a landed shot is proven by
                 * the victim's own health dropping instead. A drop is logged
                 * once per player, with the amount removed. */
                {
                    static int prev_h[RR_MAX_PLAYERS];
                    static uint64_t prev_id[RR_MAX_PLAYERS];
                    static int prev_n;
                    int di2 = 0;
                    for (int pi = 0; pi < paint_count && di2 < RR_MAX_PLAYERS; ++pi) {
                        if (!paint_players[pi].valid || paint_players[pi].local) continue;
                        if (paint_players[pi].health < 0) continue;
                        int slot = -1;
                        for (int qi = 0; qi < prev_n; ++qi)
                            if (prev_id[qi] == paint_players[pi].id) { slot = qi; break; }
                        if (slot < 0) {
                            slot = prev_n < RR_MAX_PLAYERS ? prev_n++ : 0;
                            prev_id[slot] = paint_players[pi].id;
                            prev_h[slot] = paint_players[pi].health;
                        } else if (paint_players[pi].health < prev_h[slot]) {
                            hklogf("aim: DAMAGE id=%d from=%d to=%d lost=%d",
                                   (int)paint_players[pi].id, prev_h[slot],
                                   paint_players[pi].health,
                                   prev_h[slot] - paint_players[pi].health);
                            prev_h[slot] = paint_players[pi].health;
                        } else {
                            prev_h[slot] = paint_players[pi].health;
                        }
                        ++di2;
                    }
                }

            }
        }
        /* Health-delta hit detection. A drop in a target's replicated health
         * between frames means a round connected; that is the only hit signal
         * the client can read, and it is what makes a hit rate measurable at
         * all rather than assumed. */
        if (!g_demo && paint_count > 0) {
            for (int hi = 0; hi < paint_count; ++hi) {
                const RR_PLAYER* hp = &paint_players[hi];
                if (!hp->valid || hp->local || hp->health < 0) continue;
                struct rr_hp_seen* rec = NULL;
                for (size_t k = 0; k < sizeof(g_hp_prev) / sizeof(g_hp_prev[0]); ++k)
                    if (g_hp_prev[k].addr == hp->addr) { rec = &g_hp_prev[k]; break; }
                if (!rec) {
                    for (size_t k = 0; k < sizeof(g_hp_prev) / sizeof(g_hp_prev[0]); ++k)
                        if (!g_hp_prev[k].addr) { rec = &g_hp_prev[k]; break; }
                    if (rec) { rec->addr = hp->addr; rec->hp = hp->health; }
                    continue;
                }
                if (hp->health < rec->hp) {
                    InterlockedIncrement(&g_hits_landed);
                    hklogf("aim: HIT %s hp %d->%d dist=%.1f",
                           hp->name, rec->hp, hp->health, hp->dist);
                }
                rec->hp = hp->health;
            }
        }
}

static DWORD WINAPI DiagThread(LPVOID p) {
    (void)p;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        if (InterlockedCompareExchange(&g_quit, 0, 0)) break;
        __try { overlay_diagnostics(); }
        __except (EXCEPTION_EXECUTE_HANDLER) { hklogf("exception in diagnostics"); }
        Sleep(500);
    }
    return 0;
}

static int overlay_draw_frame(void) {
    /* Both the render thread and WM_PAINT can reach this, and the GPU
     * backend is single-threaded: two concurrent Begin/Present pairs would
     * corrupt the batch. Serialise the whole frame. */
    static CRITICAL_SECTION draw_cs;
    static LONG draw_cs_state;   /* 0 uninitialised, 1 initialising, 2 ready */
    if (InterlockedCompareExchange(&draw_cs_state, 1, 0) == 0) {
        InitializeCriticalSection(&draw_cs);
        InterlockedExchange(&draw_cs_state, 2);
    } else {
        /* Another thread is initialising; wait for it rather than entering
         * a structure that is not ready yet. */
        while (InterlockedCompareExchange(&draw_cs_state, 2, 2) != 2)
            SwitchToThread();
    }
    EnterCriticalSection(&draw_cs);
    static RR_PLAYER paint_players[RR_MAX_PLAYERS];
    RR_CAMERA paint_camera;
    int paint_count;
    EnterCriticalSection(&g_cs);
    paint_count = g_nrender;
    if (paint_count < 0) paint_count = 0;
    if (paint_count > RR_MAX_PLAYERS) paint_count = RR_MAX_PLAYERS;
    memcpy(paint_players, g_render, sizeof(RR_PLAYER) * (size_t)paint_count);
    paint_camera = g_rcam;
    LeaveCriticalSection(&g_cs);
        /* Resolve occlusion on this private paint copy, never on g_render: the
         * sampler refills g_render from g_buf at up to 667 Hz while LOS is only
         * re-traced at 10 Hz, so writing the flag to the shared buffer made the
         * colour flicker between role colour and occluded colour every frame. */
        if (!g_demo && paint_count > 0 && paint_camera.valid) {
            /* Adaptive throttle. A static LOS trace has been measured at
             * ~15 ms, and this runs on the draw path, so a fixed 100 ms
             * cadence produced a visible hitch ten times a second. The
             * interval now grows with the measured cost: cheap traces keep
             * the 100 ms cadence, expensive ones back off until the work
             * costs well under a frame. */
            static DWORD last_los;
            static DWORD los_interval = 100;
            DWORD now_los = timeGetTime();
            LARGE_INTEGER lqpf, lq0, lq1;
            QueryPerformanceFrequency(&lqpf);
            QueryPerformanceCounter(&lq0);
            BR_Config* bl = br_get();
            /* Nothing consumes the verdict unless one of the two features is
             * on, so the trace is skipped entirely rather than cached unused. */
            int want_los = bl->aa_los_on || bl->cham_vis_color;
            int traced = want_los && now_los - last_los >= los_interval;
            DWORD trace_t0 = now_los;
            if (traced) last_los = now_los;
            /* Verdict cache.
             *
             * The trace runs at 10 Hz or slower while the frame runs at 100+
             * Hz. Clearing the flag on every throttled frame therefore made a
             * player read as "unknown" on nine frames out of ten, and the cham
             * flipped between the visibility colour and the role colour at the
             * frame rate - a strobe, not a flicker. The verdict is a property
             * of the scene, not of the frame, so it is cached per player and
             * re-applied until a newer trace replaces it.
             *
             * Entries expire so a player who walks behind cover is not painted
             * as visible forever: after LOS_HOLD_MS without a fresh trace the
             * player falls back to the role colour rather than keeping a stale
             * claim. The window is generous because a trace costs ~15 ms.
             */
            enum { LOS_CACHE = RR_MAX_PLAYERS, LOS_HOLD_MS = 1500 };
            static struct { uint64_t addr; int verdict; DWORD at; } los_cache[LOS_CACHE];
            static int los_cache_n;
            if (traced) {
                /* Fold this pass into the cache. Rebuild rather than mutate so
                 * departed players leave no entries behind. */
                int kept = 0;
                for (int i = 0; i < paint_count; ++i) {
                    const RR_PLAYER* pp = &paint_players[i];
                    if (!pp->valid || pp->local || pp->is_loot ||
                        pp->is_vehicle || pp->dead) continue;
                    if (kept >= LOS_CACHE) break;
                    int v = RR_LOS_UNKNOWN;
                    __try { v = rr_los_check(paint_camera.pos, pp->head); }
                    __except (EXCEPTION_EXECUTE_HANDLER) { v = RR_LOS_UNKNOWN; }
                    int verdict = v == RR_LOS_BLOCKED ? 2 : (v == RR_LOS_CLEAR ? 1 : 0);
                    /* Keep the previous verdict when this trace has nothing to
                     * say: an UNKNOWN is the trace declining to answer, not a
                     * change of state. */
                    if (verdict == 0) {
                        for (int c = 0; c < los_cache_n; ++c)
                            if (los_cache[c].addr == pp->addr) { verdict = los_cache[c].verdict; break; }
                    }
                    los_cache[kept].addr = pp->addr;
                    los_cache[kept].verdict = verdict;
                    los_cache[kept].at = now_los;
                    ++kept;
                }
                los_cache_n = kept;
            }
            /* Apply the cache to every frame, traced or not. */
            {
                int off = 0, counted = 0;
                for (int i = 0; i < paint_count; ++i) {
                    RR_PLAYER* pp = &paint_players[i];
                    pp->occluded = 0;
                    if (!pp->valid || pp->local || pp->is_loot ||
                        pp->is_vehicle || pp->dead) continue;
                    for (int c = 0; c < los_cache_n; ++c) {
                        if (los_cache[c].addr != pp->addr) continue;
                        if (now_los - los_cache[c].at > LOS_HOLD_MS) break;
                        pp->occluded = los_cache[c].verdict;
                        if (pp->occluded == 2) ++counted;
                        break;
                    }
                }
                (void)off;
                InterlockedExchange(&g_occluded_count, counted);
            }
            if (!traced && los_cache_n == 0) {
                /* Nothing traced yet: leave every player at role colour. */
            }
            /* Back the cadence off in proportion to the measured cost, so
             * the trace never eats a meaningful share of the frame.
             * Cheap traces stay at 100 ms; a 15 ms trace drops to 300 ms. */
            QueryPerformanceCounter(&lq1);
            if (lqpf.QuadPart) {
                long long lus = (long long)((lq1.QuadPart - lq0.QuadPart) * 1000000LL / lqpf.QuadPart);
                if (lus >= 0 && lus < 200000) InterlockedExchange(&g_los_us, (LONG)lus);
            }
            if (traced) {
                DWORD spent = timeGetTime() - trace_t0;
                DWORD want = spent * 20u;
                if (want < 100u) want = 100u;
                if (want > 1000u) want = 1000u;
                los_interval = want;
            }
        }
        /* No BeginPaint here: this function is called straight from the
         * render thread as well as from WM_PAINT. The GPU backend owns the
         * surface, so no device context is needed. */
        RECT rc;
        GetClientRect(g_hwnd, &rc);
        int vw = rc.right - rc.left, vh = rc.bottom - rc.top;
        if (vw > 0 && vh > 0) {
            if (!gpu_ready() && !gpu_init(g_hwnd, vw, vh)) {
                return 0;
            }
            gpu_size(vw, vh);
            if (!g_demo) game_refresh_render_camera(&paint_camera);
            LARGE_INTEGER qpf, qp0;
            QueryPerformanceFrequency(&qpf);
            QueryPerformanceCounter(&qp0);
            __try {
                gpu_begin();
                {
                    LARGE_INTEGER cqpf, cq0, cq1;
                    QueryPerformanceFrequency(&cqpf);
                    QueryPerformanceCounter(&cq0);
                    __try { draw_esp(paint_players, paint_count, &paint_camera, vw, vh); }
                    __except (EXCEPTION_EXECUTE_HANDLER) { hklogf("exception in draw_esp"); }
                    QueryPerformanceCounter(&cq1);
                    if (cqpf.QuadPart) {
                        long long cus = (long long)((cq1.QuadPart - cq0.QuadPart) * 1000000LL / cqpf.QuadPart);
                        if (cus >= 0 && cus < 200000) InterlockedExchange(&g_cham_us, (LONG)cus);
                    }
                }

                /* footer: state, so an empty screen says *why* it is empty */
                if (g_show_footer) {
                    gpu_font(11.0f);
                    char line[256];
                    snprintf(line, sizeof(line), "ROB RUN  %s", g_status);
                    r_text(12.0f, (float)vh - 18.0f, line, RARGB(170, 170, 170, 170),
                           RT_LEFT | RT_OUTLINE);
                }
                int presented = gpu_present();
                InterlockedExchange(&g_present_retry, !presented);
                if (presented) {
                    static DWORD fps_t0; static int fps_n;
                    LARGE_INTEGER qp1; QueryPerformanceCounter(&qp1);
                    if (qpf.QuadPart) {
                        long long us = (long long)((qp1.QuadPart - qp0.QuadPart) * 1000000LL / qpf.QuadPart);
                        if (us > 0 && us < 200000) InterlockedExchange(&g_draw_us, (LONG)us);
                    }
                    DWORD ft = GetTickCount();
                    if (!fps_t0) fps_t0 = ft;
                    ++fps_n;
                    if (ft - fps_t0 >= 1000) {
                        InterlockedExchange(&g_render_fps, (LONG)((fps_n * 1000u) / (ft - fps_t0)));
                        fps_n = 0; fps_t0 = ft;
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                hklogf("exception in paint");
                InterlockedExchange(&g_present_retry, 1);
            }
        }
        LeaveCriticalSection(&draw_cs);
        return 1;
}

/* Re-assert WDA_EXCLUDEFROMCAPTURE only when the wanted state differs from
 * the applied one, so the timer costs a compare in the steady state. Setting
 * it once at creation meant a menu toggle of stream_proof left the window
 * capturable until the next restart. */
static void overlay_apply_affinity(void) {
    static int applied = -1;
    int want;
    BOOL ok;
    DWORD err;

    if (!g_hwnd) return;
    want = br_get()->stream_proof ? 1 : 0;
    if (want == applied) return;
    ok = SetWindowDisplayAffinity(g_hwnd,
                                  want ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
    err = ok ? 0 : GetLastError();
    /* Keep applied at -1 on failure so the next tick retries: a driver that
     * rejects the call at creation may accept it once compositing is up. */
    applied = ok ? want : -1;
    hklogf("overlay: display affinity %d (err %lu)", ok ? 1 : 0,
           (unsigned long)err);
}

static LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    (void)l;
    switch (m) {
    case WM_TIMER:
        if (w == 18) {
            if (!g_demo) sync_game_window();
            menu_visibility_tick();
            overlay_apply_affinity();
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_ACTIVATE:
    case WM_SETFOCUS:
        /* Request discovery when focus returns so changed world/camera pointers
         * can be checked again.
         */
        InterlockedExchange(&g_rescan_now, 1);
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_APP + 1:
        InvalidateRect(h, NULL, FALSE);
        return 0;
    case WM_HOTKEY:
        hk_deliver((int)w, "hotkey");
        return 0;
    case WM_APP + 2:                      /* from the low-level hook */
        hk_deliver((int)w, "hook");
        return 0;
    case WM_APP + 3:                      /* key released (low-level hook) */
        hk_release((int)w);
        return 0;
    case WM_INPUT: {                      /* device-level keyboard */
        static BYTE buf[128];
        UINT size = sizeof(buf);
        if (GetRawInputData((HRAWINPUT)l, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1) {
            RAWINPUT* ri = (RAWINPUT*)buf;
            if (ri->header.dwType == RIM_TYPEKEYBOARD) {
                const RAWKEYBOARD* kb = &ri->data.keyboard;
                int id = vk_to_id((int)kb->VKey);
                if (id && (kb->Flags & RI_KEY_BREAK)) hk_release(id);
                else if (id) hk_deliver(id, "raw");
            }
        }
        return DefWindowProc(h, m, w, l);
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        (void)hdc;
        overlay_draw_frame();
        EndPaint(h, &ps);
        InterlockedExchange(&g_repaint_pending, 0);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProc(h, m, w, l);
}

/* Offline tests. */

/* A GUI-subsystem binary has no stdout of its own, so every test/probe line
 * goes to the console *and* to a log file: whoever runs --selftest from a
 * terminal sees it, whoever double-clicks it still has selftest.log. */
static FILE* g_out = NULL;

static void out_open(const char* path) {
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) AllocConsole();
    freopen("CONOUT$", "w", stdout);
    g_out = fopen(path, "w");
}

static void out_close(void) {
    if (g_out) { fclose(g_out); g_out = NULL; }
    FreeConsole();
}

static void out(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    if (g_out) {
        va_start(ap, fmt);
        vfprintf(g_out, fmt, ap);
        va_end(ap);
        fflush(g_out);
    }
}

static int g_fail = 0;
static void check(int cond, const char* what) {
    out("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) g_fail++;
}


static int run_selftest(void) {
    wchar_t temp_dir[MAX_PATH], config_path[MAX_PATH];
    /* Use the same writable working directory as the self-test log. */
    DWORD temp_len = GetCurrentDirectoryW(_countof(temp_dir), temp_dir);
    int have_temp = temp_len && temp_len < _countof(temp_dir) &&
        GetTempFileNameW(temp_dir, L"rrc", 0, config_path);
    BR_Config written = {0}, loaded = {0};
    written.radar_range = 275;
    written.radar_on = 1;
    written.radar_world = 1;
    written.show_health = written.show_crouch = written.show_vehicle_markers = written.show_vehicle_occupants = 1;
    written.show_containers = written.show_doors = written.show_dropped_loot = written.show_vehicle_loot = 1;
    written.aa_los_on = 1;
    written.aa_closest_first = 1;
    written.show_loot = written.show_loot_nodes = written.vehicle_chams = 1;
    written.show_self = 1;
    written.loot_tier_none = written.loot_tier_uncommon = written.loot_tier_epic = written.loot_tier_exotic = 1;
    written.aa_key = VK_RBUTTON;
    written.aa_bone = RR_AIM_FEET;
    written.color[7].rgb[0] = 117;
    check(have_temp && cfg_save_at(config_path, &written) && cfg_load_at(config_path, &loaded) &&
          loaded.radar_range == 275 && loaded.radar_on == 1 && loaded.radar_world == 1 &&
          loaded.show_containers == 1 && loaded.show_doors == 1 && loaded.show_dropped_loot == 1 && loaded.show_vehicle_loot == 1 &&
          loaded.show_health == 1 && loaded.show_crouch == 1 && loaded.show_vehicle_markers == 1 && loaded.show_vehicle_occupants == 1 && loaded.aa_los_on == 1 &&
          loaded.aa_closest_first == 1 && loaded.aa_key == VK_RBUTTON && loaded.aa_bone == RR_AIM_FEET && loaded.color[7].rgb[0] == 117,
          "config round trip saves radar, aim and colors");
    check(loaded.show_loot && loaded.show_loot_nodes && loaded.vehicle_chams,
          "config round trip saves loot and vehicle chams switches");
    check(loaded.show_self == 1, "config round trip saves self ESP switch");
    check(br_loot_rarity_visible(&loaded, 0) && !br_loot_rarity_visible(&loaded, 1) &&
          br_loot_rarity_visible(&loaded, 2) && !br_loot_rarity_visible(&loaded, 3) &&
          br_loot_rarity_visible(&loaded, 4) && !br_loot_rarity_visible(&loaded, 5) &&
          br_loot_rarity_visible(&loaded, 6) && br_loot_rarity_visible(&loaded, -1),
          "loot tier filters round trip and map each rarity");
    if (have_temp) {
        written.radar_range = 125;
        check(cfg_save_at(config_path, &written) && cfg_load_at(config_path, &loaded) &&
              loaded.radar_range == 125, "config save replaces the previous profile");
        FILE* legacy = _wfopen(config_path, L"w");
        int legacy_written = 0;
        if (legacy) {
            fputs("aa_visible=1\naa_head=0\n", legacy);
            legacy_written = fclose(legacy) == 0;
        }
        loaded.aa_los_on = 0;
        check(legacy_written && cfg_load_at(config_path, &loaded) &&
              loaded.aa_los_on == 1 && loaded.aa_bone == 1 && loaded.radar_range == 125,
              "config imports legacy aim settings and retains unspecified values");
        legacy = _wfopen(config_path, L"a");
        legacy_written = 0;
        if (legacy) {
            fputs("aa_los_on=0\naa_bone=2\naa_visible=1\naa_head=0\n", legacy);
            legacy_written = fclose(legacy) == 0;
        }
        check(legacy_written && cfg_load_at(config_path, &loaded) &&
              loaded.aa_los_on == 0 && loaded.aa_bone == 2,
              "config prefers current keys over legacy aliases");
        DeleteFileW(config_path);
    }

    /* 1. Check the IL2CPP layout constants used by this reader. */
    check(U_OBJ_HEADER == 0x10, "IL2CPP object header is 16 bytes");
    check(U_CLASS_STATIC == 0xB8, "Il2CppClass.static_fields at 0xB8 (metadata 39 layout)");
    check(U_STR_LEN == 0x10 && U_STR_CHARS == 0x14, "Il2CppString length/char layout");
    check(U_DICT_ENTRIES == 0x18 && U_DICT_COUNT == 0x20, "Dictionary _entries/_count layout");

    /* 2. generated offsets: present and plausible */
    check(RR_OFF_CHAR_TRANSFORM == 0x58, "BattleCharacterModel.Transform from dump (0x58)");
    check(RR_OFF_WEM_BATTLE_CHARS == 0x18, "WorldEntitiesModel._battleCharacters from dump (0x18)");
    check(RR_OFF_WORLD_ENTITIES == 0x38, "WorldModel.WorldEntitiesModel from dump (0x38)");
    check(RR_OFF_CAM_POS == 0x10 && RR_OFF_CAM_ROT == 0x1C, "BattleCameraModel Position/Orientation");

    /* 3. projection math: camera at origin looking +Z, 90 deg vertical FOV */
    RR_CAMERA cam;
    memset(&cam, 0, sizeof(cam));
    cam.pos.x = 0; cam.pos.y = 0; cam.pos.z = 0;
    cam.fwd.x = 0; cam.fwd.y = 0; cam.fwd.z = 1;
    cam.rot.w = 1.0f;
    cam.fov = 90.0f;
    cam.valid = 1;

    const int W = 1920, H = 1080;
    float sx = 0, sy = 0;
    RR_V3 p = { 0, 0, 10 };
    check(game_w2s(&cam, &p, W, H, &sx, &sy) == 1 &&
          fabsf(sx - 960.0f) < 0.5f && fabsf(sy - 540.0f) < 0.5f,
          "world point on the axis projects to the screen centre");

    p.x = 10; p.y = 0; p.z = 10;            /* 45 deg right */
    int inside = game_w2s(&cam, &p, W, H, &sx, &sy);
    /* 90 deg is the VERTICAL fov, so the horizontal half-angle is
     * atan(aspect * tan(45)) = 60.6 deg and a 45 deg ray is inside the frame:
     * ndc_x = tan(45) / aspect = 0.5625 -> x = 1500. */
    check(inside == 1 && fabsf(sx - 1500.0f) < 1.0f && fabsf(sy - 540.0f) < 0.5f,
          "45 deg right ray lands where the aspect ratio puts it");

    /* the ray exactly on the horizontal edge: atan(aspect*tan(45)) */
    p.x = 1.7777778f * 10.0f; p.y = 0; p.z = 10;
    game_w2s(&cam, &p, W, H, &sx, &sy);
    check(sx > 1918.0f && sx < 1922.0f, "ray on the horizontal edge lands on the right border");

    p.x = 0; p.y = 10; p.z = 10;            /* 45 deg up */
    game_w2s(&cam, &p, W, H, &sx, &sy);
    check(fabsf(sx - 960.0f) < 0.5f && sy < 5.0f, "45 deg up ray lands on the top edge");

    p.x = 0; p.y = 0; p.z = -5;
    check(game_w2s(&cam, &p, W, H, &sx, &sy) == 0, "point behind the camera is rejected");
    (void)inside;

    /* 4. chain file parser (no driver needed: parsing only) */
    {
        const char* tmp = "selftest_chain.txt";
        FILE* f = fopen(tmp, "w");
        if (f) {
            fprintf(f, "# test\nworld = GameAssembly.dll+0x81B7148\ncamera = world+0x38 +0x18\n");
            fclose(f);
        }
        int n = chain_load(tmp);
        check(n == 2, "chain file parsed two symbols");
        check(chain_defined("world") && chain_defined("camera"), "chain symbols are registered");
        DeleteFileA(tmp);
    }

    out("\n%s (%d failure%s)\n", g_fail ? "SELFTEST FAILED" : "SELFTEST OK",
           g_fail, g_fail == 1 ? "" : "s");
    return g_fail;
}

/* Probe. */

static void cls_of(uint64_t obj, char* out, size_t n) {
    out[0] = 0;
    uint64_t k = u_klass(obj);
    if (!k) { snprintf(out, n, "<no class>"); return; }
    char nm[120];
    if (!u_class_name(k, nm, sizeof(nm))) { snprintf(out, n, "<bad name>"); return; }
    snprintf(out, n, "%s", nm);
}

static int run_probe(void) {
    if (!rr_attach(g_exe)) {
        out("[probe] '%s' is not running\n", g_exe);
        return 2;
    }
    out("[probe] pid %u\n", g_rr_pid);
    if (!rr_drv_open()) {
        out("[probe] kernel backend unavailable (map kernel-mode.sys first)\n");
        return 3;
    }
    uint64_t mod = 0;
    uint32_t size = 0;
    if (!rr_module("GameAssembly.dll", &mod, &size)) {
        out("[probe] GameAssembly.dll not in the module list of '%s'\n", g_exe);
        /* List loaded modules to help diagnose a missing GameAssembly.dll and
         * check whether the PEB/loader walk returns plausible results.
         */
        {
            static char names[96][64];
            uint64_t bases[96];
            uint32_t sizes[96];
            int n = rr_modules(&names[0][0], bases, sizes, 96);
            out("[probe] target modules: %d\n", n);
            for (int i = 0; i < n && i < 16; i++)
                out("    %-40s base=%llX size=%X\n", names[i],
                    (unsigned long long)bases[i], sizes[i]);
        }
        return 4;
    }
    out("[probe] GameAssembly.dll base=%llX size=%X\n",
           (unsigned long long)mod, size);
    out("[probe] image base=%llX\n", (unsigned long long)rr_image_base());
    {
        uint64_t world = 0, battle = 0, camera = 0;
        int found = game_entry_probe(&world, &battle, &camera);
        out("[probe] UnityEntry: %s world=%llX battle=%llX camera=%llX\n",
            found ? "validated" : "unavailable; scan fallback",
            (unsigned long long)world, (unsigned long long)battle,
            (unsigned long long)camera);
    }

    chain_load("robrun_chain.txt");
    out("[probe] chain symbols: %d\n", chain_count());
    for (int i = 0; i < chain_count(); i++) {
        uint64_t v = chain_value(i);
        char cn[120];
        cls_of(v, cn, sizeof(cn));
        out("  %-12s = %llX  (%s)\n", chain_name(i), (unsigned long long)v, v ? cn : "null");
    }

    /* static-field candidates straight from the generated header */
    const struct { const char* n; uint32_t rva; } statics[] = {
        { "WorldEntitiesModel", RR_SF_WORLDENTITIESMODEL },
        { "WorldModel",         RR_SF_WORLDMODEL },
        { "BattleCameraModel",  RR_SF_BATTLECAMERAMODEL },
        { "BattleCharacterModel", RR_SF_BATTLECHARACTERMODEL },
    };
    for (int i = 0; i < (int)(sizeof(statics) / sizeof(statics[0])); i++) {
        if (!statics[i].rva) continue;
        uint64_t p = rr_u64(mod + statics[i].rva);
        char cn[120];
        cls_of(p, cn, sizeof(cn));
        out("  static %-22s rva=%07X -> %llX (%s)\n", statics[i].n,
               statics[i].rva, (unsigned long long)p, p ? cn : "null");
    }

    int ok = game_init();
    out("[probe] game_init: %s\n", ok ? "world found" : "no world");
    char st[192];
    game_status(st, sizeof(st));
    out("[probe] status: %s\n", st);
    out("[probe] prim offset=0x%X dict offset=0x%X\n",
           game_prim_offset(), game_dict_offset());

    static RR_PLAYER players[RR_MAX_PLAYERS];
    RR_CAMERA cam;
    int n = game_snapshot(players, RR_MAX_PLAYERS, &cam);
    out("[probe] players=%d camera=%s\n", n, cam.valid ? "valid" : "missing");
    for (int i = 0; i < n && i < 16; i++) {
        out("  #%-3d id=%-5d pos=(%.2f, %.2f, %.2f) dist=%.1f dead=%d\n",
               i, players[i].id, players[i].pos.x, players[i].pos.y, players[i].pos.z,
               players[i].dist, players[i].dead);
    }
    if (n > 0) {
        uint64_t obj = players[0].addr;
        char cn[120];
        cls_of(obj, cn, sizeof(cn));
        out("[probe] player[0] class=%s\n", cn);
        uint64_t hits[8];
        int h = chain_sweep_ptr(obj, 0x10, 0x200, "BattleCameraModel", hits, 8);
        out("[probe] player[0] -> BattleCameraModel hits: %d\n", h);
        for (int i = 0; i < h; i++) out("    %llX\n", (unsigned long long)hits[i]);
    }
    if (PL(chain_addr("world"))) {
        uint64_t w = chain_addr("world");
        uint64_t hits[8];
        int h = chain_sweep_ptr(w, 0x10, 0x200, "WorldEntitiesModel", hits, 8);
        out("[probe] world -> WorldEntitiesModel hits (offset 0x38 expected): %d\n", h);
        for (int i = 0; i < h; i++) {
            uint64_t e = hits[i];
            for (uint32_t off = 0x10; off <= 0x200; off += 8) {
                if (rr_u64(w + off) == e) out("    at +0x%X\n", off);
            }
        }
    }
    return n >= 0 ? 0 : 1;
}

/* Input test. */

/* --inputtest logs events from the same low-level keyboard hook used by
 * the overlay. Compare this log with the hotkey log to narrow down where
 * input delivery or action handling fails.
 */
static LRESULT CALLBACK inputtest_proc(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && (w == WM_KEYDOWN || w == WM_SYSKEYDOWN)) {
        const KBDLLHOOKSTRUCT* k = (const KBDLLHOOKSTRUCT*)l;
        out("key vk=0x%02X %s ctrl=%d\n", (unsigned)k->vkCode,
            vk_to_id((int)k->vkCode) ? "<hotkey>" : "",
            (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 1 : 0);
    }
    return CallNextHookEx(NULL, code, w, l);
}

/* --offsets: resolve classes at runtime and dump their current field tables and
 * static-storage RVAs. This is the fallback when a static IL2CPP dump cannot
 * locate the metadata registration for the current GameAssembly build. */
static int run_objlist(void) {
    if (!rr_drv_open()) { out("[objlist] kernel backend unavailable\n"); return 3; }
    if (!rr_attach(g_exe)) { out("[objlist] '%s' is not running\n", g_exe); return 2; }
    game_objlist_diag(g_out);
    out("[objlist] done\n");
    return 0;
}

static int run_gomlist(void) {
    if (!rr_drv_open()) { out("[gomlist] kernel backend unavailable\n"); return 3; }
    if (!rr_attach(g_exe)) { out("[gomlist] '%s' is not running\n", g_exe); return 2; }
    game_gom_list_diag(g_out);
    out("[gomlist] done\n");
    return 0;
}

static int run_chaindiag(void) {
    if (!rr_drv_open()) { out("[chain] kernel backend unavailable\n"); return 3; }
    if (!rr_attach(g_exe)) { out("[chain] '%s' is not running\n", g_exe); return 2; }
    game_chain_diag(g_out);
    out("[chain] done\n");
    return 0;
}

static int run_gomdiag(void) {
    if (!rr_drv_open()) { out("[gomdiag] kernel backend unavailable\n"); return 3; }
    if (!rr_attach(g_exe)) { out("[gomdiag] '%s' is not running\n", g_exe); return 2; }
    game_gom_diag(g_out);
    out("[gomdiag] done\n");
    return 0;
}

static int run_offsets(void) {
    if (!rr_drv_open()) {
        out("[offsets] kernel backend unavailable (map kernel-mode.sys first)\n");
        return 3;
    }
    if (!rr_attach(g_exe)) {
        out("[offsets] '%s' is not running\n", g_exe);
        return 2;
    }
    out("[offsets] pid %u\n", g_rr_pid);
    game_init();
    {
        char st[192];
        game_status(st, sizeof(st));
        out("[offsets] world=0x%llX status: %s\n",
            (unsigned long long)game_world_addr(), st);
    }

    static const char* classes[] = {
        "WorldModel", "WorldEntitiesModel", "BattleCameraModel", "BattleCharacterModel",
        "CharacterTransformModel", "TransformModel", "CharacterReplicatedTransformModel",
        "BattleCharacterData", "BattleCharacterCommonData", "BattleCharacterPrivateData",
        "BattleCharacterPublicData", "WeaponModel", "CrouchModel", "BattleStanceModel",
        "PlayerBattleModel", "HealthModel"
    };
    for (int i = 0; i < (int)(sizeof(classes) / sizeof(classes[0])); ++i) {
        out("[offsets] resolving %s ...\n", classes[i]);
        game_dump_class(classes[i], g_out);
    }

    static const char* statics[] = {
        "WorldModel", "WorldEntitiesModel", "BattleCharacterModel", "BattleCameraModel"
    };
    for (int i = 0; i < (int)(sizeof(statics) / sizeof(statics[0])); ++i) {
        out("[offsets] static %s ...\n", statics[i]);
        game_dump_static(statics[i], g_out);
    }

    out("[offsets] done\n");
    return 0;
}

static int run_inputtest(int seconds) {
    if (seconds <= 0) seconds = 30;
    out("input test: %d s, press F1 / Ctrl+F1 / INSERT / END ...\n", seconds);
    HHOOK h = SetWindowsHookExW(WH_KEYBOARD_LL, inputtest_proc, GetModuleHandleW(NULL), 0);
    out("low-level hook: %s\n", h ? "installed" : "FAILED");
    if (!h) return 1;
    DWORD end = GetTickCount() + (DWORD)seconds * 1000;
    while (GetTickCount() < end) {
        MSG m;
        while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessage(&m);
        }
        Sleep(10);
    }
    UnhookWindowsHookEx(h);
    out("input test done\n");
    return 0;
}

/* Crash log. */

/* Record unhandled exceptions so an unexpected exit leaves diagnostics. */
/* Proper x64 walk (StackWalk64), so a crash log names the caller, not just the
 * CRT routine that happened to fault. */
static void rr_log_stack(EXCEPTION_POINTERS* ep, FILE* f) {
    HMODULE dbg = LoadLibraryA("dbghelp.dll");
    if (!dbg) return;
    typedef BOOL (WINAPI *PFN_SW64)(DWORD,HANDLE,HANDLE,LPSTACKFRAME64,PVOID,
        PREAD_PROCESS_MEMORY_ROUTINE64,PFUNCTION_TABLE_ACCESS_ROUTINE64,
        PGET_MODULE_BASE_ROUTINE64,PTRANSLATE_ADDRESS_ROUTINE64);
    typedef BOOL (WINAPI *PFN_SYM)(HANDLE,PCSTR,BOOL);
    typedef BOOL (WINAPI *PFN_SF)(HANDLE,DWORD64,PSYMBOL_INFO,PDWORD64);
    PFN_SW64 pSW = (PFN_SW64)(void*)GetProcAddress(dbg, "StackWalk64");
    PFN_SYM pSI = (PFN_SYM)(void*)GetProcAddress(dbg, "SymInitialize");
    PFN_SF pSF = (PFN_SF)(void*)GetProcAddress(dbg, "SymFromAddr");
    if (!pSW || !pSI) return;
    static int inited = 0;
    if (!inited) { pSI(GetCurrentProcess(), NULL, TRUE); inited = 1; }

    CONTEXT ctx = *ep->ContextRecord;
    STACKFRAME64 sf;
    memset(&sf, 0, sizeof(sf));
    sf.AddrPC.Offset = ctx.Rip;    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp; sf.AddrStack.Mode = AddrModeFlat;

    for (int k = 0; k < 12; k++) {
        if (!pSW(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(),
                 &sf, &ctx, NULL, NULL, NULL, NULL)) break;
        HMODULE hm = NULL;
        char m[MAX_PATH] = "?";
        if (GetModuleHandleExA(0x4 | 0x2, (LPCSTR)sf.AddrPC.Offset, &hm) && hm)
            GetModuleFileNameA(hm, m, MAX_PATH);
        fprintf(f, "  frame[%d] %s+0x%llX\n", k, m,
                (unsigned long long)(sf.AddrPC.Offset - (uint64_t)hm));
    }
}

static LONG WINAPI rr_crash_filter(EXCEPTION_POINTERS* ep) {
    FILE* f = fopen("crash.log", "a");
    if (f) {
        {
            /* Name the module and RVA so the fault can be placed in a source file */
            char mod[MAX_PATH] = "?";
            HMODULE hm = NULL;
            if (GetModuleHandleExA(0x00000004 /*FROM_ADDRESS*/ | 0x00000002 /*UNCHANGED_REFCOUNT*/,
                                  (LPCSTR)ep->ExceptionRecord->ExceptionAddress, &hm) && hm)
                GetModuleFileNameA(hm, mod, MAX_PATH);
            fprintf(f, "%lu exception=%08lX address=%p module=%s rva=0x%llX\n",
                    (unsigned long)GetTickCount(),
                    (unsigned long)ep->ExceptionRecord->ExceptionCode,
                    ep->ExceptionRecord->ExceptionAddress, mod,
                    (unsigned long long)((uintptr_t)ep->ExceptionRecord->ExceptionAddress - (uintptr_t)hm));
        }
        rr_log_stack(ep, f);
        fclose(f);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

/* Loot object dump. */

/* --lootdump prints the cached objects behind displayed loot names.
 * Inspect the model, description, loot description and item description at
 * their resolved addresses to study fields not used by the renderer.
 */
static void loot_hexdump(uint64_t base, const uint8_t* p, unsigned len) {
    unsigned i, j;
    for (i = 0; i < len; i += 16) {
        unsigned n = len - i;
        if (n > 16) n = 16;
        out("    %016llX  ", (unsigned long long)(base + i));
        for (j = 0; j < 16; j++) {
            if (j < n) out("%02X ", p[i + j]);
            else out("   ");
        }
        out(" |");
        for (j = 0; j < n; j++) {
            unsigned char c = p[i + j];
            out("%c", (c >= 32 && c < 127) ? c : '.');
        }
        out("|\n");
    }
}

static void loot_dump_obj(uint64_t addr, const char* label) {
    static uint8_t buf[0x800];
    char cn[96];
    uint64_t klass;
    uint32_t isz_e8 = 0, isz_f0 = 0;
    int ok_e8, ok_f0;
    unsigned isize, want, o;

    if (!PL(addr)) {
        out("  %s ---\n", label);
        return;
    }
    klass = u_klass(addr);
    if (!u_class_name(klass, cn, sizeof cn)) strcpy(cn, "?");
    ok_e8 = PL(klass) ? rr_read(klass + U_CLASS_GENCONT, &isz_e8, 4) : 0;
    ok_f0 = PL(klass) ? rr_read(klass + U_CLASS_INST_SIZE, &isz_f0, 4) : 0;

    /* Try the current and older instance-size locations, then use a bounded
     * measured window. A fallback size is an estimate and may omit fields.
     */
    if (ok_f0 && isz_f0 >= 0x18 && isz_f0 <= 0x800) isize = isz_f0;
    else if (ok_e8 && isz_e8 >= 0x18 && isz_e8 <= 0x800) isize = isz_e8;
    else if (strstr(cn, "LootNodeModel") || strstr(cn, "RandomLootObjectModel")) isize = 0xC0;
    else isize = 0x100;

    out("  %s @ %016llX  class=%s  size=0x%X  [0xF0=%u/%s 0xE8=%u/%s]\n",
        label, (unsigned long long)addr, cn, isize,
        isz_f0, ok_f0 ? "ok" : "unreadable", isz_e8, ok_e8 ? "ok" : "unreadable");

    want = isize;
    while (want > 0x18 && !rr_read(addr, buf, want)) want -= 8;
    if (!rr_read(addr, buf, want)) { out("    (unreadable)\n"); return; }

    for (o = 0x10; o + 8 <= want; o += 8) {
        uint64_t v, k2;
        char c2[96];
        memcpy(&v, buf + o, 8);
        if (!v) continue;
        if (!PL(v)) {
            uint32_t lo;
            float fv;
            memcpy(&lo, &v, 4);
            memcpy(&fv, &lo, 4);
            out("    +0x%02X = %d, %d   (0x%016llX)  lo32 f=%g\n",
                o, (int)lo, (int)(uint32_t)(v >> 32),
                (unsigned long long)v, (double)fv);
            continue;
        }
        k2 = u_klass(v);
        if (!u_class_name(k2, c2, sizeof c2)) {
            /* Print both 32-bit halves when a value is not identified as a pointer;
             * a packed pair of integers can be numerically larger than the pointer cutoff.
             */
            uint32_t lo;
            float fv;
            memcpy(&lo, &v, 4);
            memcpy(&fv, &lo, 4);
            out("    +0x%02X = %d, %d   (0x%016llX)  lo32 f=%g\n",
                o, (int)lo, (int)(uint32_t)(v >> 32),
                (unsigned long long)v, (double)fv);
            continue;
        }
        out("    +0x%02X -> %s @ %016llX", o, c2, (unsigned long long)v);
        if (strcmp(c2, "String") == 0) {
            char s[128];
            if (u_string(v, s, sizeof s)) out("  \"%s\"", s);
        } else if (strstr(c2, "IntData")) {
            out("  value=%d", rr_i32(v + 0x18));
        } else if (strstr(c2, "BoolData")) {
            out("  value=%u", (unsigned)rr_u32(v + 0x18));
        } else if (strstr(c2, "FloatData")) {
            out("  value=%.3f", rr_f32(v + 0x18));
        }
        out("\n");

        /* One level deeper for the wrapper types. A PrimitiveModel`1 /
         * ReferenceData`1 holds the real value at +0x10, so a field whose class
         * is only a wrapper tells us nothing until it is opened: the node's
         * per-instance amount, if it has one, is exactly this shape -
         * node+0x20 -> PrimitiveModel`1 -> +0x10 -> IntData -> +0x18. */
        if (strstr(c2, "PrimitiveModel") || strstr(c2, "ReferenceData")) {
            uint64_t inner = rr_u64(v + 0x10);
            char c3[96];
            if (PL(inner) && u_class_name(u_klass(inner), c3, sizeof c3)) {
                out("        inner %s @ %016llX", c3, (unsigned long long)inner);
                if (strstr(c3, "IntData")) out(" value=%d", rr_i32(inner + 0x18));
                else if (strstr(c3, "FloatData")) out(" value=%.3f", rr_f32(inner + 0x18));
                else if (strstr(c3, "BoolData")) out(" value=%u", (unsigned)rr_u32(inner + 0x18));
                else if (strstr(c3, "StringData")) {
                    uint64_t sp = rr_u64(inner + 0x18);
                    char s[96];
                    if (PL(sp) && u_string(sp, s, sizeof s)) out(" \"%s\"", s);
                } else if (strcmp(c3, "String") == 0) {
                    char s[96];
                    if (u_string(inner, s, sizeof s)) out(" \"%s\"", s);
                }
                out("\n");
            }
        }
    }
    loot_hexdump(addr, buf, want);
}

/* Case-insensitive substring test. Used for the name filter because the item
 * name in the data does not have to match the case the ESP draws. */
static int ci_contains(const char* hay, const char* needle) {
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (; *hay; ++hay) {
        size_t k = 0;
        while (k < nl && hay[k]) {
            char a = hay[k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            ++k;
        }
        if (k == nl) return 1;
    }
    return 0;
}

static void loot_dump_entry(const RR_LOOT_ENT* e, int idx, const char* tag) {
    out("\n%s[%d] id=%d kind=%d rarity=%d name=\"%s\" pos=(%.1f, %.1f, %.1f)\n",
        tag, idx, e->id, e->kind, e->rarity, e->name, e->pos.x, e->pos.y, e->pos.z);
    loot_dump_obj(e->obj, "node");
    loot_dump_obj(e->desc, "desc");
    loot_dump_obj(e->loot, "loot");
    loot_dump_obj(e->inv, "item");
}

static void loot_report(const RR_LOOT_DEBUG* d, int got) {
    out("[lootdump] world=%016llX nodes dict=%016llX count=%d loose dict=%016llX count=%d cached=%d\n",
        (unsigned long long)d->world,
        (unsigned long long)d->dict_nodes, d->entries_nodes,
        (unsigned long long)d->dict_loose, d->entries_loose, got);
    out("[lootdump] nodes: seen=%d empty=%d unresolved=%d   loose: seen=%d empty=%d unresolved=%d\n",
        d->nodes_seen, d->nodes_empty, d->nodes_bad,
        d->loose_seen, d->loose_empty, d->loose_bad);
}

static int run_lootdump(const char* filter) {
    static RR_LOOT_ENT ents[256];
    RR_LOOT_DEBUG dbg;
    int loops, n = 0, i, shown = 0, got;
    enum { MAX_SHOW = 3 };

    if (!rr_attach(g_exe)) { out("[lootdump] '%s' is not running\n", g_exe); return 2; }
    if (!rr_drv_open()) { out("[lootdump] kernel backend unavailable\n"); return 3; }
    if (!game_init()) { out("[lootdump] game_init: no world\n"); return 4; }
    out("[lootdump] pid %u filter=\"%s\"\n", g_rr_pid, filter ? filter : "");

    /* Drive the cache directly: the discovery worker only refreshes it every two
     * seconds and only when the overlay's loot switches are on, which a CLI
     * process cannot rely on. */
    memset(&dbg, 0, sizeof dbg);
    got = rr_loot_refresh(&dbg);
    loot_report(&dbg, got);
    for (loops = 0; got <= 0 && loops < 40; ++loops) {
        Sleep(200);
        got = rr_loot_refresh(&dbg);
    }
    if (got > 0) n = rr_loot_snapshot(ents, 256);
    out("[lootdump] %d loot entries after %d poll(s)\n", n, loops);
    if (!n) {
        loot_report(&dbg, got);
        out("[lootdump] nothing published.\n"
            "           world=0 means the scan found no WorldEntitiesModel;\n"
            "           count=0 means the dictionary is empty (area not streamed in);\n"
            "           count>0 with cached=0 means the entries failed validation.\n");
        return 5;
    }

    /* The names first: the filter is a convenience, and guessing at a name that
     * the data does not use is what makes a good dump look like an empty one. */
    out("\n[lootdump] all entries:\n");
    for (i = 0; i < n; ++i)
        out("  [%02d] kind=%d id=%-5d rarity=%d name=\"%s\"\n",
            i, ents[i].kind, ents[i].id, ents[i].rarity, ents[i].name);

    /* "#73" dumps exactly that index from the list above; otherwise nodes are
     * preferred over loose loot, because a filter like "cash" matches both and
     * the interesting one is the node. */
    {
        int want_idx = (filter && filter[0] == '#') ? atoi(filter + 1) : -1;
        if (want_idx >= 0) {
            if (want_idx < n) {
                loot_dump_entry(&ents[want_idx], want_idx, "");
                shown = 1;
            } else {
                out("\n[lootdump] index %d out of range (0..%d)\n", want_idx, n - 1);
            }
        } else {
            int pass, k;
            for (pass = 0; pass < 2 && shown < MAX_SHOW; ++pass) {
                int want_kind = pass == 0 ? 2 : 1;
                for (k = 0; k < n && shown < MAX_SHOW; ++k) {
                    if (ents[k].kind != want_kind) continue;
                    if (!ci_contains(ents[k].name, filter)) continue;
                    loot_dump_entry(&ents[k], k, "");
                    ++shown;
                }
            }
        }
    }

    /* Nothing matched: the node's structure does not depend on its name, so dump
     * a couple of them anyway rather than returning empty-handed again. */
    if (!shown) {
        int fallback = 0;
        out("\n[lootdump] no name matched \"%s\" - dumping nodes regardless\n", filter);
        for (i = 0; i < n && fallback < 2; ++i) {
            if (ents[i].kind != 2) continue;
            loot_dump_entry(&ents[i], i, "  ");
            ++fallback;
        }
        shown = fallback;
    }

    out("\n[lootdump] %d of %d entries dumped\n", shown, n);
    return shown ? 0 : 6;
}

/* --lootset writes a requested range to each distinct cached loot-table
 * record. Read back each write to check the client value at that moment.
 * This does not establish that the server accepted a change.
 */
static int run_lootset(const char* filter, int vmin, int vmax) {
    static RR_LOOT_ENT ents[256];
    static uint64_t done[32];
    RR_LOOT_DEBUG dbg;
    int n, i, k, ndone = 0, written = 0;

    if (!rr_attach(g_exe)) { out("[lootset] '%s' is not running\n", g_exe); return 2; }
    if (!rr_drv_open()) { out("[lootset] kernel backend unavailable\n"); return 3; }
    if (!game_init()) { out("[lootset] game_init: no world\n"); return 4; }
    (void)rr_loot_refresh(&dbg);
    n = rr_loot_snapshot(ents, 256);
    out("[lootset] %d entries, filter=\"%s\", target %d..%d\n",
        n, filter ? filter : "", vmin, vmax);
    if (!n) return 5;

    for (i = 0; i < n; ++i) {
        RR_LOOT_ENT* e = &ents[i];
        int old_min, old_max, new_min = -1, new_max = -1, dup = 0;

        if (!ci_contains(e->name, filter)) continue;
        if (!u_is(e->loot, "LootNodeLootDescription")) continue;
        for (k = 0; k < ndone; ++k) if (done[k] == e->loot) { dup = 1; break; }
        if (dup) continue;
        if (ndone < (int)(sizeof(done) / sizeof(done[0]))) done[ndone++] = e->loot;

        old_min = rr_i32(e->loot + 0x28);
        old_max = rr_i32(e->loot + 0x2C);
        if (rr_write(e->loot + 0x28, &vmin, 4) && rr_write(e->loot + 0x2C, &vmax, 4)) {
            new_min = rr_i32(e->loot + 0x28);
            new_max = rr_i32(e->loot + 0x2C);
        }
        out("  %-22s table %016llX  %d..%d -> %d..%d  %s\n",
            e->name, (unsigned long long)e->loot, old_min, old_max,
            new_min, new_max,
            (new_min == vmin && new_max == vmax) ? "VERIFIED" : "NOT APPLIED");
        if (new_min == vmin && new_max == vmax) written++;
    }
    out("[lootset] %d distinct table(s), %d written and verified\n", ndone, written);
    return written ? 0 : 6;
}

/* --itemset writes the shared item-description value and checks the
 * client result. The meaning and persistence of that value depend on the
 * game build; a successful local write does not prove a payout changed.
 */
static int run_itemset(const char* filter, int value) {
    static RR_LOOT_ENT ents[256];
    static uint64_t done[32];
    RR_LOOT_DEBUG dbg;
    int n, i, k, ndone = 0, written = 0;

    if (!rr_attach(g_exe)) { out("[itemset] '%s' is not running\n", g_exe); return 2; }
    if (!rr_drv_open()) { out("[itemset] kernel backend unavailable\n"); return 3; }
    if (!game_init()) { out("[itemset] game_init: no world\n"); return 4; }
    (void)rr_loot_refresh(&dbg);
    n = rr_loot_snapshot(ents, 256);
    out("[itemset] %d entries, filter=\"%s\", value=%d\n", n, filter ? filter : "", value);
    if (!n) return 5;

    for (i = 0; i < n; ++i) {
        RR_LOOT_ENT* e = &ents[i];
        int old_v, new_v = -1, dup = 0;

        if (!ci_contains(e->name, filter)) continue;
        if (!u_is(e->inv, "InventoryItemDescription")) continue;
        for (k = 0; k < ndone; ++k) if (done[k] == e->inv) { dup = 1; break; }
        if (dup) continue;
        if (ndone < (int)(sizeof(done) / sizeof(done[0]))) done[ndone++] = e->inv;

        old_v = rr_i32(e->inv + 0x2C);
        if (rr_write(e->inv + 0x2C, &value, 4)) new_v = rr_i32(e->inv + 0x2C);
        out("  %-22s item %016llX  value %d -> %d  %s\n",
            e->name, (unsigned long long)e->inv, old_v, new_v,
            (new_v == value) ? "VERIFIED" : "NOT APPLIED");
        if (new_v == value) written++;

        /* Loose loot also stores an instance quantity at +0x28 in this build.
         * Write it separately from the shared item-description value.
         */
        if (u_is(e->loot, "LootObjectItemDescription")) {
            int lo = rr_i32(e->loot + 0x28), ln = -1;
            if (rr_write(e->loot + 0x28, &value, 4)) ln = rr_i32(e->loot + 0x28);
            out("  %-22s loot %016llX  count %d -> %d  %s\n",
                e->name, (unsigned long long)e->loot, lo, ln,
                (ln == value) ? "VERIFIED" : "NOT APPLIED");
        }
    }
    out("[itemset] %d distinct item(s), %d written and verified\n", ndone, written);
    return written ? 0 : 6;
}

/* --cashscan searches the local character object graph for a supplied
 * amount as int32 and int64 values at four-byte alignment. Search depth
 * bounds traversal cost. A numeric match is a candidate, not proof that the
 * field controls the displayed balance. This diagnostic only reads memory.
 */
typedef struct { uint64_t addr, parent; uint32_t poff; int depth; } CASHNODE;

static int cash_visited(const CASHNODE* q, int n, uint64_t a) {
    int i;
    for (i = 0; i < n; ++i) if (q[i].addr == a) return 1;
    return 0;
}

static int run_cashscan(long long amount, int maxdepth) {
    static CASHNODE q[3000];
    char cn[96];
    uint64_t start;
    int qn = 0, head = 0, hits = 0;

    if (!rr_attach(g_exe)) { out("[cashscan] '%s' is not running\n", g_exe); return 2; }
    if (!rr_drv_open()) { out("[cashscan] kernel backend unavailable\n"); return 3; }
    if (!game_init()) { out("[cashscan] game_init: no world\n"); return 4; }

    start = rr_local_player();
    if (!start) {
        RR_CAMERA cam;
        static RR_PLAYER players[RR_MAX_PLAYERS];
        int n = game_snapshot(players, RR_MAX_PLAYERS, &cam);
        out("[cashscan] no local player flagged yet (%d entities) - try again in game\n", n);
        return 5;
    }
    if (!u_class_name(u_klass(start), cn, sizeof cn)) strcpy(cn, "?");
    out("[cashscan] local player %016llX (%s), looking for %lld, depth %d\n",
        (unsigned long long)start, cn, amount, maxdepth);

    q[qn].addr = start; q[qn].parent = 0; q[qn].poff = 0; q[qn].depth = 0; qn++;

    while (head < qn) {
        CASHNODE n = q[head++];
        uint64_t klass = u_klass(n.addr);
        uint32_t isz = 0;
        unsigned want = 0x120, o;
        static uint8_t buf[0x400];

        if (!u_class_name(klass, cn, sizeof cn)) strcpy(cn, "?");
        if (PL(klass)) {
            isz = rr_u32(klass + U_CLASS_INST_SIZE);
            if (isz >= 0x18 && isz < 0x401) want = isz;
        }
        while (want > 0x18 && !rr_read(n.addr, buf, want)) want -= 8;
        if (!rr_read(n.addr, buf, want)) continue;

        /* 4-byte granularity catches an int32 wallet that is not 8-aligned. */
        for (o = 0x10; o + 4 <= want; o += 4) {
            int32_t v32;
            memcpy(&v32, buf + o, 4);
            if ((long long)v32 == amount) {
                out("[cashscan] HIT int32 %lld at %016llX  [%s]%s\n", amount,
                    (unsigned long long)(n.addr + o), cn,
                    n.parent ? "" : " (root object)");
                if (n.parent)
                    out("[cashscan]    reached from %016llX +0x%X\n",
                        (unsigned long long)n.parent, n.poff);
                hits++;
            }
            if (o + 8 <= want) {
                int64_t v64;
                memcpy(&v64, buf + o, 8);
                if (v64 == amount) {
                    out("[cashscan] HIT int64 %lld at %016llX  [%s]\n", amount,
                        (unsigned long long)(n.addr + o), cn);
                    hits++;
                }
            }
        }

        /* Any IntData/Int32Data in the graph is worth listing by value even when
         * it does not match: it shows what the wallet-sized fields look like. */
        if (strstr(cn, "IntData") || strstr(cn, "Int32Data")) {
            out("[cashscan]   intdata %016llX %s value=%d\n",
                (unsigned long long)n.addr, cn, rr_i32(n.addr + 0x18));
        }

        if (n.depth >= maxdepth) continue;
        for (o = 0x10; o + 8 <= want; o += 8) {
            uint64_t v, k2;
            char c2[96];
            memcpy(&v, buf + o, 8);
            if (!PL(v)) continue;
            k2 = u_klass(v);
            if (!u_class_name(k2, c2, sizeof c2)) continue;
            if (qn >= (int)(sizeof(q) / sizeof(q[0]))) break;
            if (cash_visited(q, qn, v)) continue;
            q[qn].addr = v; q[qn].parent = n.addr; q[qn].poff = o; q[qn].depth = n.depth + 1; qn++;
        }
    }
    out("[cashscan] %d object(s) walked, %d hit(s)\n", qn, hits);
    return hits ? 0 : 6;
}

/* Read a printable class name from a candidate Il2CppClass. Check the
 * embedded type self-pointer at both supported offsets and report the result
 * as stronger/weaker evidence rather than assuming one universal layout.
 */
static int klass_name_at(uint64_t v, char* name, size_t n, int* strong) {
    uint64_t image, self;
    int i, any = 0;

    *strong = 0;
    if (!PL(v) || (v & 7)) return 0;
    image = rr_u64(v);
    if (!PL(image)) return 0;
    if (!u_class_name(v, name, n)) return 0;
    for (i = 0; name[i] && i < (int)n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 32 || c > 126) return 0;
        any = 1;
    }
    if (!any) return 0;
    if (rr_read(v + 0x20, &self, sizeof self) && self == v) *strong = 1;
    else if (rr_read(v + 0x18, &self, sizeof self) && self == v) *strong = 1;
    return 1;
}

/* Distinct class names seen behind the value matches, so a class that appears
 * many times can be told from a one-off false positive at a glance. */
typedef struct { char name[64]; int count, strong; } CASHCLS;
static CASHCLS g_cashcls[48];
static int g_ncashcls;

static void cashcls_note(const char* n, int strong) {
    int i;
    for (i = 0; i < g_ncashcls; ++i) {
        if (strcmp(g_cashcls[i].name, n) == 0) { g_cashcls[i].count++; g_cashcls[i].strong |= strong; return; }
    }
    if (g_ncashcls < (int)(sizeof(g_cashcls) / sizeof(g_cashcls[0]))) {
        memset(&g_cashcls[g_ncashcls], 0, sizeof(g_cashcls[g_ncashcls]));
        strncpy(g_cashcls[g_ncashcls].name, n, sizeof(g_cashcls[g_ncashcls].name) - 1);
        g_cashcls[g_ncashcls].count = 1;
        g_cashcls[g_ncashcls].strong = strong;
        g_ncashcls++;
    }
}

/* Report one hit, with the class of the object that contains it found by
 * scanning back for the object header (klass pointer at offset 0). Returns 1
 * when a class was identified, 0 when the hit was just a number. */
static int cashfind_report(uint64_t hit, long long amount, int verbose) {
    char cn[96];
    unsigned off;
    for (off = 0x10; off <= 0x400; off += 8) {
        uint64_t base = hit - off;
        int strong = 0;
        if (base < 0x10000) break;
        if (klass_name_at(base, cn, sizeof cn, &strong)) {
            cashcls_note(cn, strong);
            if (verbose)
                out("[cashfind] %016llX = %lld   in %s +0x%X (%s)\n",
                    (unsigned long long)hit, amount, cn, off, strong ? "strong" : "weak");
            return 1;
        }
    }
    return 0;
}

/* --cashfind searches committed memory for a supplied int32 value and
 * keeps matches near a plausible managed-object header. This filters noise
 * but does not prove that a matched field controls the displayed amount.
 */
static int run_cashfind(long long amount) {
    enum { BATCH = 64, CHUNK = 0x1000, MAXSHOW = 80 };
    uint64_t addr = 0x10000;
    const uint64_t limit = 0x7FFFFFFEFFFFull;
    uint8_t* pool;
    long chunks = 0;
    int hits = 0, raw = 0;
    long long last_mb = -1;

    if (!rr_attach(g_exe)) { out("[cashfind] '%s' is not running\n", g_exe); return 2; }
    if (!rr_drv_open()) { out("[cashfind] kernel backend unavailable\n"); return 3; }
    pool = (uint8_t*)malloc((size_t)BATCH * CHUNK);
    if (!pool) return 6;
    out("[cashfind] searching all private memory for the int32 %lld\n", amount);

    /* Check class identification against the independently resolved local
     * player before interpreting search results. Failure here makes negative
     * results from the same identification logic inconclusive.
     */
    {
        uint64_t lp = rr_local_player();
        if (!lp) {
            out("[cashfind] self-check skipped: no local player flagged yet\n");
        } else {
            uint64_t k = u_klass(lp);
            char n[96];
            int strong = 0;
            if (klass_name_at(k, n, sizeof n, &strong))
                out("[cashfind] self-check: player klass %016llX -> %s (%s)\n",
                    (unsigned long long)k, n, strong ? "strong" : "weak");
            else {
                free(pool);
                out("[cashfind] self-check FAILED: could not name the local player's own class\n"
                    "[cashfind] the identification logic is broken, so a scan would mean nothing - stop\n");
                return 7;
            }
        }
    }

    while (addr < limit) {
        RR_REGION rg;
        if (!rr_query_region(addr, &rg) || !rg.size) { addr += 0x10000; continue; }
        {
            uint64_t start = rg.base < 0x10000 ? 0x10000 : rg.base;
            uint64_t end = rg.base + rg.size;
            uint32_t pr = rg.protect & 0xFF;
            int usable = rg.state == 0x1000 && rg.type == 0x20000 &&
                         pr != 0 && !(pr & 0x01) && !(pr & 0x100);
            uint64_t q;
            for (q = start; usable && q < end; q += (uint64_t)BATCH * CHUNK) {
                RR_RD_REQ req[BATCH];
                int n = 0, i;
                for (i = 0; i < BATCH && q + (uint64_t)i * CHUNK < end; i++) {
                    uint64_t a = q + (uint64_t)i * CHUNK;
                    unsigned sz = (unsigned)((end - a) < CHUNK ? (end - a) : CHUNK);
                    req[n].addr = a; req[n].size = sz; req[n].dst = pool + (size_t)n * CHUNK;
                    memset(req[n].dst, 0, sz);
                    n++;
                }
                if (!n) break;
                if (rr_read_batch(req, n) <= 0) g_cashfind_bad++;
                for (i = 0; i < n; i++) {
                    uint8_t* p = (uint8_t*)(pool + (size_t)i * CHUNK);
                    unsigned o;
                    for (o = 0; o + 4 <= req[i].size; o += 4) {
                        int32_t v;
                        memcpy(&v, p + o, 4);
                        if ((long long)v != amount) continue;
                        raw++;
                        if (cashfind_report(req[i].addr + (uint64_t)o, amount, hits < MAXSHOW))
                            hits++;
                    }
                }
                chunks += n;
                {
                    long long mb = ((long long)chunks * CHUNK) >> 20;
                    if (mb != last_mb) {
                        last_mb = mb;
                        out("[cashfind] %lld MB read, %d raw, %d identified\n", mb, raw, hits);
                    }
                }
            }
            addr = (end > addr) ? end : addr + 0x10000;
        }
    }
    free(pool);
    out("[cashfind] %ld chunks, %d value(s) matched, %d inside an identifiable object%s\n",
        chunks, raw, hits, hits >= MAXSHOW ? " (display limit reached)" : "");
    /* Group matches by candidate class to highlight repeated patterns for
     * further inspection. Match frequency alone does not establish field meaning.
     */
    if (g_ncashcls) {
        int i, k;
        out("[cashfind] classes behind the matches:\n");
        for (i = 0; i < g_ncashcls; ++i) {
            int best = i;
            for (k = i + 1; k < g_ncashcls; ++k)
                if (g_cashcls[k].count > g_cashcls[best].count) best = k;
            if (best != i) { CASHCLS t = g_cashcls[i]; g_cashcls[i] = g_cashcls[best]; g_cashcls[best] = t; }
            out("  %-40s %3d  %s\n", g_cashcls[i].name, g_cashcls[i].count,
                g_cashcls[i].strong ? "strong" : "weak");
        }
    }
    if (g_cashfind_bad)
        out("[cashfind] WARNING: %ld batches returned no data\n", g_cashfind_bad);
    return hits ? 0 : 6;
}

/* --xfprobe samples both character transform fields and counts observed
 * changes. Comparing their cadence helps separate replicated updates from
 * rendered interpolation. The observed rate depends on the current session.
 */
static int run_xfprobe(int ms) {
    static RR_PLAYER players[RR_MAX_PLAYERS];
    RR_CAMERA cam;
    uint64_t addr = 0, t58 = 0, t60 = 0;
    float pa[3], pb[3];
    int have = 0, ca = 0, cb = 0, differ = 0, samples = 0;
    DWORD last_a = 0, last_b = 0;
    long sum_a = 0, sum_b = 0;

    if (!rr_attach(g_exe)) { out("[xfprobe] '%s' is not running\n", g_exe); return 2; }
    if (!rr_drv_open()) { out("[xfprobe] kernel backend unavailable\n"); return 3; }
    if (!game_init()) { out("[xfprobe] no world - get into a match first\n"); return 4; }

    int n = game_snapshot(players, RR_MAX_PLAYERS, &cam);
    float best = 1e30f;
    int best_i = -1;
    for (int i = 0; i < n; ++i) {
        if (!players[i].valid || players[i].local || players[i].is_loot ||
            players[i].is_vehicle || players[i].dead) continue;
        if (players[i].dist > 0.5f && players[i].dist < best) {
            best = players[i].dist;
            best_i = i;
        }
    }
    if (best_i < 0) { out("[xfprobe] no remote player in view (%d entries)\n", n); return 5; }

    addr = players[best_i].addr;
    t58 = rr_u64(addr + RR_OFF_CHAR_TRANSFORM);
    t60 = rr_u64(addr + RR_OFF_CHAR_REPL_TRANSFORM);
    out("[xfprobe] %d entries, target %016llX at %.1f m\n",
        n, (unsigned long long)addr, (double)best);
    out("[xfprobe] Transform          0x58 -> %016llX\n", (unsigned long long)t58);
    out("[xfprobe] ReplicatedTransform 0x60 -> %016llX\n", (unsigned long long)t60);
    if (!PL(t58) && !PL(t60)) {
        out("[xfprobe] neither offset resolved to a model - offsets are stale\n");
        return 6;
    }
    if (PL(t58) && rr_read(t58 + 0x10, pa, sizeof(pa)) == 0) memset(pa, 0, sizeof(pa));
    if (PL(t60) && rr_read(t60 + 0x10, pb, sizeof(pb)) == 0) memset(pb, 0, sizeof(pb));
    have = 1;

    if (ms < 500) ms = 500;
    if (ms > 5000) ms = 5000;
    out("[xfprobe] sampling for %d ms - keep the target moving\n", ms);
    DWORD t0 = timeGetTime();
    for (;;) {
        DWORD now = timeGetTime();
        if ((int)(now - t0) >= ms) break;
        if (PL(t58)) {
            float v[3];
            if (rr_read(t58 + 0x10, v, sizeof(v)) && memcmp(v, pa, sizeof(v)) != 0) {
                if (have && last_a) sum_a += (long)(now - last_a);
                ++ca;
                last_a = now;
                memcpy(pa, v, sizeof(pa));
            }
        }
        if (PL(t60)) {
            float v[3];
            if (rr_read(t60 + 0x10, v, sizeof(v)) && memcmp(v, pb, sizeof(v)) != 0) {
                if (have && last_b) sum_b += (long)(now - last_b);
                ++cb;
                last_b = now;
                memcpy(pb, v, sizeof(pb));
            }
        }
        if (PL(t58) && PL(t60) && memcmp(pa, pb, sizeof(pa)) != 0) ++differ;
        ++samples;
        Sleep(1);
    }

    out("[xfprobe] %d samples over %d ms\n", samples, ms);
    out("[xfprobe] 0x58 Transform          : %d changes, mean interval %.1f ms\n",
        ca, ca > 1 ? (double)sum_a / (double)(ca - 1) : 0.0);
    out("[xfprobe] 0x60 ReplicatedTransform: %d changes, mean interval %.1f ms\n",
        cb, cb > 1 ? (double)sum_b / (double)(cb - 1) : 0.0);
    out("[xfprobe] samples where the two disagree: %d of %d\n", differ, samples);
    out("[xfprobe] --- read this ---\n");
    out("[xfprobe] an interval near the simulated tick is the network transform;\n"
        "[xfprobe] one changing far more often is interpolated and is what the\n"
        "[xfprobe] overlay should be reading. If they never disagree, 0x60 is not\n"
        "[xfprobe] a separate transform on this build and the fix has to be\n"
        "[xfprobe] extrapolation by time-since-last-change instead.\n");
    return 0;
}

/* --aimtest samples the camera around a known SendInput movement to
 * estimate the current counts-to-angle ratio. No observed rotation can have
 * several causes, including focus, input filtering or a stale camera sample.
 */
static float aimtest_yaw(const RR_CAMERA* c) {
    return atan2f(c->fwd.x, c->fwd.z) * 57.29577951f;
}

static int run_aimtest(void) {
    static RR_PLAYER players[RR_MAX_PLAYERS];
    RR_CAMERA cam;
    float before, after;
    int n;

    /* Calibration measures counts-to-angle from a known input amount, so it
     * needs that amount delivered as one event. */
    g_no_split = 1;

    if (!rr_attach(g_exe)) {
        out("[aimtest] '%s' is not running\n", g_exe);
        return 2;
    }
    if (!rr_drv_open()) {
        out("[aimtest] kernel backend unavailable\n");
        return 3;
    }
    if (!game_init()) {
        out("[aimtest] no world - get into a match first\n");
        return 4;
    }

    n = game_snapshot(players, RR_MAX_PLAYERS, &cam);
    if (!cam.valid) {
        out("[aimtest] camera invalid (players=%d) - cannot measure\n", n);
        return 5;
    }
    before = aimtest_yaw(&cam);
    out("[aimtest] players=%d  yaw before = %.3f deg\n", n, before);
    out("[aimtest] click into the game now - injecting in 5 s\n");
    Sleep(5000);

    out("[aimtest] sending 20 x +8 px horizontal\n");
    for (int i = 0; i < 20; i++) {
        aa_move_mouse(8, 0);
        Sleep(15);
    }
    Sleep(250);

    n = game_snapshot(players, RR_MAX_PLAYERS, &cam);
    after = cam.valid ? aimtest_yaw(&cam) : before;
    out("[aimtest] players=%d  yaw after  = %.3f deg  (delta %.3f)\n", n, after,
        after - before);

    /* Estimate mouse counts per degree from the observed yaw change. This
     * calibration depends on the current game sensitivity and valid camera reads.
     */
    float counts_sent = 20.0f * 8.0f;
    if (fabsf(after - before) > 0.05f) {
        float delta = fabsf(after - before);
        float deg_per_count = delta / counts_sent;
        /* rr_aim_step measures error in reference pixels (1080p at 60 deg), so
         * the angle one reference pixel subtends is fixed: 60/1080. Using the
         * live FOV and window height here produced a calibration that was off
         * by the very scale factor the reference conversion applies, which is
         * why `aa_aim_cal=100` never matched the real counts-per-pixel and the
         * proportional loop crawled. */
        const float ref_deg_per_px = 60.0f / 1080.0f;
        float counts_per_px = ref_deg_per_px / deg_per_count;
        int vh = g_sh > 16 ? g_sh : 1080;
        out("[aimtest] PASS: injected input moves the view (delta %.3f deg for %.0f counts)\n",
            after - before, (double)counts_sent);
        out("[aimtest] CALIBRATION %.2f mouse counts per degree   (%.4f deg per count)\n",
            (double)(counts_sent / delta), (double)deg_per_count);
        out("[aimtest] at %.0f deg FOV over %d px: %.3f counts per screen pixel\n",
            (double)cam.fov, vh, (double)counts_per_px);
        out("[aimtest] aim maths assumed 1.000 -> set aa_aim_cal=%d\n",
            (int)(counts_per_px * 100.0f + 0.5f));
        out("[aimtest] (CoreRR.cfg: aa_aim_cal=%d, then restart the overlay)\n",
            (int)(counts_per_px * 100.0f + 0.5f));
    } else
        out("[aimtest] FAIL: the view did not move. The game is not accepting\n"
            "           injected mouse input, so no aim tuning can help.\n");
    return 0;
}

/* --ctxread requests a thread context and logs the returned status.
 * It requests no suspension or register modification. The result tests this
 * driver operation only; it does not establish thread execution behavior.
 */
static int find_game_threads(uint32_t pid, uint32_t* out, int max);

static int run_ctxread(void) {
    uint32_t tids[64];
    int n, got = 0, denied = 0;
    long first_fail = 0;

    if (!rr_attach(g_exe)) {
        out("[ctx] '%s' is not running\n", g_exe);
        return 2;
    }
    if (!rr_drv_open()) {
        out("[ctx] kernel backend unavailable (map the new kernel-mode.sys)\n");
        return 3;
    }

    n = find_game_threads(g_rr_pid, tids, 64);
    out("[ctx] pid %u, %d thread(s)\n", g_rr_pid, n);
    if (!n) return 4;

    for (int i = 0; i < n && i < 16; i++) {
        RR_THREAD_CTX ctx;
        long st = rr_drv_get_context(tids[i], &ctx);

        if (st == 0 && ctx.ok) {
            got++;
            out("[ctx] tid %-6u rip=%016llX rsp=%016llX rbp=%016llX flags=%08llX\n",
                tids[i], (unsigned long long)ctx.rip, (unsigned long long)ctx.rsp,
                (unsigned long long)ctx.rbp, (unsigned long long)ctx.rflags);
        } else {
            denied++;
            if (!first_fail) first_fail = st;
        }
    }

    out("[ctx] %d context(s) readable, %d not", got, denied);
    if (denied && first_fail)
        out(" (first status %08lX)\n", (unsigned long)first_fail);
    else
        out("\n");

    if (!got) {
        out("[ctx] no context obtainable - a context hijack is not available\n"
            "      on this system, and the write-only feature set stands.\n");
        return 5;
    }
    out("[ctx] contexts are readable; the next step is a stub that restores\n"
        "      the saved registers before resuming.\n");
    return 0;
}

/* Enumerate up to max thread IDs belonging to pid. Return the stored count,
 * or zero if the process has no matching threads or enumeration fails.
 */
static int find_game_threads(uint32_t pid, uint32_t* out, int max) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te;
    int n = 0;

    if (snap == INVALID_HANDLE_VALUE) return 0;
    memset(&te, 0, sizeof(te));
    te.dwSize = sizeof(te);
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (n < max) out[n++] = te.th32ThreadID;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return n;
}

/* Driver write self-test. */

/* --writetest checks driver reads and writes against a buffer owned by
 * this process, including rejection of an invalid address and split-batch
 * behavior. It requires the driver; it is separate from --selftest.
 */
static int run_writetest(void) {
    const size_t N = 64;
    uint8_t pattern[64], back[64];
    uint8_t* buf;
    int pass = 0, fail = 0;

    out("driver write test\n");

    if (!rr_drv_open()) {
        out("FAIL: driver not available (mapped? elevated? session key?)\n");
        return 1;
    }

    buf = (uint8_t*)VirtualAlloc(NULL, N, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!buf) {
        out("FAIL: could not allocate the test buffer\n");
        rr_drv_close();
        return 1;
    }

    /* Address requests to this process so the test uses its own allocation. */
    g_rr_pid = GetCurrentProcessId();
    out("target pid %u (this process)\n", (unsigned)g_rr_pid);
    out("buffer %p, %u bytes\n", (void*)buf, (unsigned)N);

    for (size_t i = 0; i < N; i++) pattern[i] = (uint8_t)(0xA5u ^ (unsigned)(i * 7u));
    memset(buf, 0, N);

    if (rr_write((uint64_t)(uintptr_t)buf, pattern, N)) {
        pass++;
        out("write: accepted\n");
    } else {
        fail++;
        out("FAIL: rr_write rejected\n");
    }

    memset(back, 0, sizeof(back));
    if (!rr_read((uint64_t)(uintptr_t)buf, back, N)) {
        fail++;
        out("FAIL: read back rejected\n");
    } else if (memcmp(back, pattern, N) != 0) {
        fail++;
        out("FAIL: memory does not hold what was written\n");
    } else {
        pass++;
        out("read back: %u bytes match\n", (unsigned)N);
    }

    /* A write to an address no process maps must be refused, not "succeed":
     * reporting a failed write as done is the failure mode that would make a
     * feature look like it worked while changing nothing. */
    if (rr_write(0x10, pattern, 8)) {
        fail++;
        out("FAIL: write to 0x10 reported success\n");
    } else {
        pass++;
        out("write to 0x10 correctly refused\n");
    }

    /* Check a 64-page request (256 KiB) to exercise client-side splitting
     * across the driver reply limit. Verify item statuses and returned contents.
     */
    {
        enum { PAGES = 64, PSIZE = 0x1000 };
        const size_t BIG = (size_t)PAGES * PSIZE;
        static uint8_t back2[PAGES * PSIZE];
        uint8_t* big = (uint8_t*)VirtualAlloc(NULL, BIG, MEM_COMMIT | MEM_RESERVE,
                                              PAGE_READWRITE);
        if (!big) {
            fail++;
            out("FAIL: could not allocate the batch buffer\n");
        } else {
            RR_RD_REQ req[PAGES];
            int i, got, match = 1;
            size_t k;
            for (k = 0; k < BIG; k++) big[k] = (uint8_t)(k * 13u + 7u);
            memset(back2, 0, sizeof(back2));
            for (i = 0; i < PAGES; i++) {
                req[i].addr = (uint64_t)(uintptr_t)(big + (size_t)i * PSIZE);
                req[i].size = PSIZE;
                req[i].dst = back2 + (size_t)i * PSIZE;
            }
            got = rr_read_batch(req, PAGES);
            for (k = 0; k < BIG && match; k++) if (back2[k] != big[k]) match = 0;
            if (got == PAGES && match) {
                pass++;
                out("batch read: %d x 4 KB copied and matched (%u KB)\n",
                    PAGES, (unsigned)(BIG >> 10));
            } else {
                fail++;
                out("FAIL: batch read returned %d of %d want, content %s\n",
                    got, PAGES, match ? "ok" : "MISMATCH");
            }
            VirtualFree(big, 0, MEM_RELEASE);
        }
    }

    VirtualFree(buf, 0, MEM_RELEASE);
    g_rr_pid = 0;
    rr_drv_close();

    out("result: %d passed, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}

/* Main. */

/* Scanner entry points live in their own translation units (rr_nodescan.c,
 * rr_classscan.c) because they own a whole-address-space read loop and have
 * nothing to do with the overlay. */
int run_nodescan(const char* text);
int run_classscan(const char* text);

/* `--no-pause`: the diagnostic modes normally wait for a key so a double-clicked
 * window does not vanish, but a .bat driving them would block forever. */
static int g_cli_no_pause;

static void cli_pause(void) {
    if (g_cli_no_pause) return;
    cli_pause();
}

/* Read-only, headless sample of the same pose filter used by the renderer. */
static int run_chamdiag(int trace) {
    if (!rr_attach(g_exe) || !rr_drv_open()) { out("attach or driver unavailable\n"); return 2; }
    BR_Config* cfg=br_get();
    cfg->enabled=1; cfg->cham_on=1; cfg->show_self=0;
    cfg->vehicle_chams=0; cfg->show_loot=0; cfg->show_loot_nodes=0; cfg->aa_on=0;
    out("initializing live reader\n");
    uint64_t world_hint=0;
    FILE* status=fopen("..\\1_run\\status.log","r");
    if (status) {
        char line[512];
        while (fgets(line,sizeof(line),status)) {
            char* found=strstr(line,"world=");
            if (found) world_hint=_strtoui64(found+6,NULL,16);
        }
        fclose(status);
    }
    if (!game_pose_diag_init(world_hint)) { out("live roster unavailable\n"); return 3; }
    game_pose_diag_enable(); cham_diag_enable();
    FILE* trace_file=trace?fopen("chamtrace.csv","w"):NULL;
    uint64_t trace_target=0;
    if (trace && !trace_file) { out("could not open trace file\n"); return 4; }
    if (trace_file) {
        fprintf(trace_file,"utc_ms,tick_ms,frame,id,player_x,player_y,player_z");
        const char* labels[4]={"head","neck","left","right"};
        for(int b=0;b<4;++b) for(int k=0;k<12;++k) fprintf(trace_file,",%s_%d",labels[b],k);
        fputc('\n',trace_file);
    }
    static RR_PLAYER players[RR_MAX_PLAYERS]; RR_CAMERA camera;
    DWORD start=timeGetTime(), report=start;
    unsigned ticks=0, players_seen=0;
    while (timeGetTime()-start < (trace?90000u:30000u)) {
        int n=game_snapshot(players,RR_MAX_PLAYERS,&camera);
        if (trace_file && !trace_target) {
            int chosen=-1;
            for (int i=0;i<n;++i) if (players[i].valid && !players[i].local && !players[i].is_loot &&
                !players[i].is_vehicle && players[i].cham_valid) {
                if (!_stricmp(players[i].name,"Ranzar")) { chosen=i; break; }
            }
            if (chosen>=0) { trace_target=players[chosen].addr; out("trace target name=%s id=%d\n",players[chosen].name,players[chosen].id); }
        }
        for (int i=0;i<n;++i) {
            if (players[i].valid && !players[i].local && !players[i].is_vehicle && !players[i].is_loot) ++players_seen;
            cham_diag_sample(&players[i]);
            if (trace_file && trace_target && players[i].addr==trace_target && players[i].cham_valid) {
                FILETIME ft; ULARGE_INTEGER utc;
                GetSystemTimeAsFileTime(&ft); utc.LowPart=ft.dwLowDateTime; utc.HighPart=ft.dwHighDateTime;
                unsigned long long utc_ms=(utc.QuadPart-116444736000000000ULL)/10000ULL;
                RR_PLAYER* x=&players[i];
                fprintf(trace_file,"%llu,%lu,%u,%d,%.6f,%.6f,%.6f",utc_ms,(unsigned long)timeGetTime(),ticks,x->id,x->pos.x,x->pos.y,x->pos.z);
                const int bones[4]={4,3,6,17};
                for(int b=0;b<4;++b) for(int k=0;k<12;++k) fprintf(trace_file,",%.7g",x->cham_skin[bones[b]][k]);
                fputc('\n',trace_file);
            }
        }
        ++ticks;
        DWORD now=timeGetTime();
        if (now-report >= 10000) {
            RR_CHAM_DIAG c=cham_diag_results(); RR_POSE_DIAG p=game_pose_diag_results();
            out("elapsed=%lu ticks=%u observed=%u fresh=%u repeated=%u initial=%u state=%u gap=%u jump=%u max_gap_ms=%u max_jump_m=%.3f attempts=%u success=%u failed=%u mesh_reused=%u cham_reused=%u no_mesh=%u\n",
                (unsigned long)(now-start),ticks,players_seen,c.fresh,c.repeated,c.initial,c.state,c.gap,c.jump,c.max_gap_ms,c.max_jump_m,
                p.attempts,p.success,p.failed,p.reused_mesh,p.reused_cham,p.missing_rig);
            out("motion moving=%u reversals=%u bone_jumps=%u max_bone_delta_m=%.3f head_spikes=%u left_spikes=%u right_spikes=%u\n",c.moving_samples,c.reversals,c.bone_jumps,c.max_bone_delta_m,c.head_spikes,c.left_spikes,c.right_spikes);
            out("local_quaternions samples=%u neck_reversals=%u left_reversals=%u right_reversals=%u paired_reads=%u paired_changes=%u\n",p.quat_samples,p.neck_reversals,p.left_reversals,p.right_reversals,p.pair_samples,p.pair_changes);
            out("asset_rest both_arms=%u rest_then_return=%u\n",p.both_arms_rest,p.rest_reversions);
            out("rotation_return_run_lengths 1=%u 2=%u 3=%u 4=%u 5=%u 6=%u\n",p.rotation_run_return[0],p.rotation_run_return[1],p.rotation_run_return[2],p.rotation_run_return[3],p.rotation_run_return[4],p.rotation_run_return[5]);
            out("coordinated_pose_holds=%u\n",p.held_spikes);
            out("standing_samples=%u seated_samples=%u seated_holds=%u seated_root_bypass=%u\n",p.standing_samples,p.seated_samples,p.seated_holds,p.seated_root_bypass);
            out("rotation_masks none=%u head=%u left=%u head_left=%u right=%u head_right=%u arms=%u all=%u\n",p.change_mask[0],p.change_mask[1],p.change_mask[2],p.change_mask[3],p.change_mask[4],p.change_mask[5],p.change_mask[6],p.change_mask[7]);
            out("rig_mapping_joints=%u close_alternatives=%u\n",p.mapping_joints,p.mapping_ambiguous);
            out("rig_named_joints=%u name_mismatches=%u\n",p.named_joints,p.mismatched_joints);
            for (int b=0;b<RR_CHAM_BONES;++b) if (p.ambiguous_by_bone[b]) out("rig_ambiguous bone=%d count=%u\n",b,p.ambiguous_by_bone[b]);
            for (int b=0;b<RR_CHAM_BONES;++b) if (p.mismatch_by_bone[b]) out("rig_mismatch bone=%d count=%u\n",b,p.mismatch_by_bone[b]);
            report=now;
        }
        Sleep(8);
    }
    if (trace_file) fclose(trace_file);
    return 0;
}
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR lpCmd, int nShow) {
    (void)hPrev; (void)nShow;
    SetUnhandledExceptionFilter(rr_crash_filter);
    int mode_menu = lpCmd && strstr(lpCmd, "--menu");
    int mode_probe = lpCmd && strstr(lpCmd, "--probe");
    int mode_gomdiag = lpCmd && strstr(lpCmd, "--gomdiag");
    int mode_chain = lpCmd && strstr(lpCmd, "--chain");
    int mode_gomlist = lpCmd && strstr(lpCmd, "--gomlist");
    int mode_objlist = lpCmd && strstr(lpCmd, "--objlist");
    int mode_offsets = lpCmd && strstr(lpCmd, "--offsets");
    int mode_chamdiag = lpCmd && strstr(lpCmd, "--chamdiag");
    int mode_chamtrace = lpCmd && strstr(lpCmd, "--chamtrace");
    int mode_test = lpCmd && strstr(lpCmd, "--selftest");
    int mode_input = lpCmd && strstr(lpCmd, "--inputtest");
    int mode_write = lpCmd && strstr(lpCmd, "--writetest");
    int mode_nodescan = lpCmd && strstr(lpCmd, "--nodescan");
    int mode_classscan = lpCmd && strstr(lpCmd, "--classscan");
    int mode_lootdump = lpCmd && strstr(lpCmd, "--lootdump");
    int mode_lootset = lpCmd && strstr(lpCmd, "--lootset");
    int mode_itemset = lpCmd && strstr(lpCmd, "--itemset");
    int mode_cashscan = lpCmd && strstr(lpCmd, "--cashscan");
    int mode_cashfind = lpCmd && strstr(lpCmd, "--cashfind");
    int mode_ctx = lpCmd && strstr(lpCmd, "--ctxread");
    int mode_aimtest = lpCmd && strstr(lpCmd, "--aimtest");
    int mode_xfprobe = lpCmd && strstr(lpCmd, "--xfprobe");
    int mode_demo = lpCmd && strstr(lpCmd, "--demo");
    /* Process hiding requests a kernel process-list change. Availability and
     * behavior depend on the mapped driver and Windows build; check the request
     * result rather than assuming that the process became hidden.
     */
    /* Hiding is requested by default unless --nohide is supplied. Several
     * diagnostic modes bypass it explicitly below; menu/demo modes should also
     * be started with --nohide when studying the UI without driver access.
     */
    int mode_nohide = lpCmd && strstr(lpCmd, "--nohide");
    int mode_hide = !mode_nohide;
    /* Scripted runs must not stop at the end-of-mode prompt. */
    g_cli_no_pause = (lpCmd && strstr(lpCmd, "--no-pause")) ? 1 : 0;
    g_demo = mode_demo;
    if (mode_hide && !mode_nohide && !mode_test && !mode_probe && !mode_input &&
        !mode_write && !mode_aimtest && !mode_ctx && !mode_xfprobe)
        (void)rr_hide_my_process();
    {
        const char* e = lpCmd ? strstr(lpCmd, "--exe ") : NULL;
        if (e) {
            e += 6;
            size_t i = 0;
            while (*e && *e != ' ' && i + 1 < sizeof(g_exe)) g_exe[i++] = *e++;
            g_exe[i] = 0;
        }
    }
    {
        const char* p = lpCmd ? strstr(lpCmd, "--pid ") : NULL;
        if (p) {
            unsigned long v = strtoul(p + 6, NULL, 10);
            if (v) rr_force_pid((uint32_t)v);
        }
    }

    if (mode_test) {
        out_open("selftest.log");
        out("RobRunESP selftest\n");
        int rc = run_selftest();
        if (getenv("RR_PAUSE")) { out("press enter..."); (void)getchar(); }
        out_close();
        return rc;
    }
    if (mode_chamdiag || mode_chamtrace) {
        out_open("chamdiag.log");
        int rc=run_chamdiag(mode_chamtrace);
        out_close();
        return rc;
    }
    if (mode_input) {
        out_open("inputtest.log");
        int secs = 30;
        const char* s = lpCmd ? strstr(lpCmd, "--inputtest") : NULL;
        if (s) { s += 11; while (*s == ' ') s++; if (*s >= '0' && *s <= '9') secs = atoi(s); }
        int rc = run_inputtest(secs);
        out_close();
        return rc;
    }
    if (mode_offsets) {
        out_open("offsets.log");
        out("RobRun offsets probe\n");
        int rc = run_offsets();
        out_close();
        return rc;
    }
    if (mode_objlist) {
        out_open("objlist.log");
        out("RobRun objlist diagnostic\n");
        int rc = run_objlist();
        out_close();
        return rc;
    }
    if (mode_gomlist) {
        out_open("gomlist.log");
        out("RobRun gomlist diagnostic\n");
        int rc = run_gomlist();
        out_close();
        return rc;
    }
    if (mode_chain) {
        out_open("chain.log");
        out("RobRun chain diagnostic\n");
        int rc = run_chaindiag();
        out_close();
        return rc;
    }
    if (mode_gomdiag) {
        out_open("gomdiag.log");
        out("RobRun GOM diagnostic\n");
        int rc = run_gomdiag();
        out_close();
        return rc;
    }
    if (mode_probe) {
        out_open("probe.log");
        out("RobRunESP probe\n");
        int rc = run_probe();
        cli_pause();
        out_close();
        return rc;
    }
    if (mode_write) {
        out_open("writetest.log");
        int rc = run_writetest();
        cli_pause();
        out_close();
        return rc;
    }
    if (mode_xfprobe) {
        int ms = 2000;
        const char* a = lpCmd ? strstr(lpCmd, "--xfprobe ") : NULL;
        if (a) { int v = atoi(a + 10); if (v > 0) ms = v; }
        out_open("xfprobe.log");
        out("RobRunESP transform probe\n");
        int rc = run_xfprobe(ms);
        cli_pause();
        out_close();
        return rc;
    }
    if (mode_aimtest) {
        out_open("aimtest.log");
        out("RobRunESP injected input test\n");
        int rc = run_aimtest();
        cli_pause();
        out_close();
        return rc;
    }
    if (mode_nodescan) {
        out_open("nodescan.log");
        out("RobRunESP node scan\n");
        const char* a = strstr(lpCmd, "--nodescan ");
        int rc = run_nodescan(a ? a + 11 : "node_cash_1");
        cli_pause();
        out_close();
        return rc;
    }
    if (mode_cashfind) {
        const char* a = lpCmd ? strstr(lpCmd, "--cashfind ") : NULL;
        long long amount = 0;
        if (a) (void)sscanf(a + 11, "%lld", &amount);
        out_open("cashfind.log");
        out("RobRunESP whole-heap value search");
        int rc = run_cashfind(amount);
        out_close();
        return rc;
    }
    if (mode_cashscan) {
        const char* a = lpCmd ? strstr(lpCmd, "--cashscan ") : NULL;
        long long amount = 0;
        int depth = 3;
        if (a) (void)sscanf(a + 11, "%lld %d", &amount, &depth);
        if (depth < 1) depth = 1;
        if (depth > 5) depth = 5;
        out_open("cashscan.log");
        out("RobRunESP cash field scan");
        int rc = run_cashscan(amount, depth);
        out_close();
        return rc;
    }
    if (mode_itemset) {
        const char* a = lpCmd ? strstr(lpCmd, "--itemset ") : NULL;
        int value = 0;
        char filt[64];
        memset(filt, 0, sizeof filt);
        strcpy(filt, "cash");
        if (a) (void)sscanf(a + 10, "%d %63s", &value, filt);
        out_open("itemset.log");
        out("RobRunESP item value write");
        int rc = run_itemset(filt, value);
        out_close();
        return rc;
    }
    if (mode_lootset) {
        const char* a = lpCmd ? strstr(lpCmd, "--lootset ") : NULL;
        int vmin = 0, vmax = 0;
        char filt[64];
        memset(filt, 0, sizeof filt);
        strcpy(filt, "cash");
        if (a) (void)sscanf(a + 10, "%d %d %63s", &vmin, &vmax, filt);
        out_open("lootset.log");
        out("RobRunESP loot table write\n");
        int rc = run_lootset(filt, vmin, vmax);
        out_close();
        return rc;
    }
    if (mode_lootdump) {
        const char* a = lpCmd ? strstr(lpCmd, "--lootdump ") : NULL;
        const char* f = a ? a + 11 : "";
        out_open("lootdump.log");
        out("RobRunESP loot object dump\n");
        int rc = run_lootdump(f);
        out_close();
        return rc;
    }
    if (mode_classscan) {
        /* run_classscan owns its own log and console; it must not share the
         * out() file handle or the two would truncate each other's log. */
        const char* a = strstr(lpCmd, "--classscan ");
        int rc = run_classscan(a ? a + 12 : "LootNodeModel,InventoryItemDescription");
        return rc;
    }
    if (mode_ctx) {
        out_open("ctxread.log");
        out("RobRunESP thread context probe\n");
        int rc = run_ctxread();
        cli_pause();
        out_close();
        return rc;
    }

    g_sw = GetSystemMetrics(SM_CXSCREEN);
    g_sh = GetSystemMetrics(SM_CYSCREEN);

    InitializeCriticalSection(&g_cs);
    /* One overlay at a time. Every mode reaching this point shares
     * %LOCALAPPDATA%\RRToolPortWebView2, and a second instance fails to start
     * the WebView (0x800705B4) and paints its failure screen over the first.
     * The health tools return above here, so they are unaffected. */
    static HANDLE once = NULL;
    once = CreateMutexW(NULL, TRUE, L"Local\\RobRunPort_overlay");
    if (once && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxA(NULL, "An overlay is already running.\n\nPress End in it first.",
                    "RobRunESP", 0);
        return 5;
    }
    br_get();                       /* allocates the shared config + defaults */
    br_config_load();

    if (!mode_menu && !mode_demo) {
        if (!rr_attach(GAME_EXE)) {
            MessageBoxA(NULL, "ROB RUN is not running", "RobRunESP", 0);
            return 1;
        }
        if (!rr_drv_open()) {
            MessageBoxA(NULL, "Kernel backend unavailable - run START.bat to map the driver",
                        "RobRunESP", 0);
            return 2;
        }
        /* Run discovery on ReadThread because scanning can take seconds. This
         * keeps the window, menu and hotkeys responsive while the footer shows progress.
         */
        g_show_footer = 1;
        snprintf(g_status, sizeof(g_status), "starting - discovering world...");
    }
    if (mode_demo) {
        snprintf(g_status, sizeof(g_status), "DEMO - synthetic players");
        g_show_footer = 1;
    }
    /* Standalone UI opens immediately; the overlay opens its menu with F1. */
    br_set_menu_visible(mode_menu ? 1 : 0);
    br_start_menu();

    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = hInst;
    make_class_name(g_clsname, sizeof(g_clsname));
    make_window_title(g_wintitle, sizeof(g_wintitle));
    wc.lpszClassName = g_clsname;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);

    g_hwnd = CreateWindowExA(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE |
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        g_clsname, g_wintitle, WS_POPUP | WS_VISIBLE, 0, 0, g_sw, g_sh,
        NULL, NULL, hInst, NULL);
    if (!g_hwnd) return 4;

    SetLayeredWindowAttributes(g_hwnd, 0, 255, LWA_ALPHA);

    /* WDA_EXCLUDEFROMCAPTURE removes the window from screenshots, OBS and
     * every BitBlt-based capture. Some drivers and remote-desktop sessions
     * reject it, so the result is logged instead of assumed. Re-applied from
     * the frame loop as well: setting it only at creation left the old state
     * in place after the menu toggled stream_proof, until a restart. */
    overlay_apply_affinity();

    /* Real system hotkeys: delivered as WM_HOTKEY to the overlay thread even
     * while the game (or the menu) has the foreground. MOD_NOREPEAT so holding
     * the key does not flap the menu. The polled path in the render thread
     * covers the keys another application already registered. */
    g_hk_menu = RegisterHotKey(g_hwnd, 1, MOD_CONTROL | MOD_NOREPEAT, VK_F4) ? 1 : 0;
    g_hk_esp  = RegisterHotKey(g_hwnd, 2, MOD_CONTROL | MOD_NOREPEAT, VK_INSERT) ? 1 : 0;
    g_hk_quit = RegisterHotKey(g_hwnd, 3, MOD_CONTROL | MOD_NOREPEAT, VK_END) ? 1 : 0;
    if (br_get()->ll_hook)
        g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, kb_hook_proc, GetModuleHandleW(NULL), 0);
    /* The timer also drives menu visibility, so it runs in every GUI mode. */
    if (!mode_menu && !mode_demo) sync_game_window();
    SetTimer(g_hwnd, 18, 500, NULL);
    int raw_ok = raw_input_on();
    hklogf("init F4=%d INSERT=%d END=%d llhook=%d rawinput=%d",
           g_hk_menu, g_hk_esp, g_hk_quit, g_kb_hook ? 1 : 0, raw_ok);
    if (!mode_menu && !mode_demo) rr_los_start();
    if (!mode_menu) CreateThread(NULL, 0, ReadThread, NULL, 0, NULL);
    if (!mode_menu) CreateThread(NULL, 0, RenderThread, NULL, 0, NULL);
    /* Diagnostics run on their own low-priority thread: the hit-dictionary
     * walk costs tens of milliseconds and must never sit in a frame. */
    if (!mode_menu) CreateThread(NULL, 0, DiagThread, NULL, 0, NULL);

    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    InterlockedExchange(&g_quit, 1);
    br_stop_menu();
    br_config_save();
    rr_los_stop();
    /* After the message loop exits, close this client device handle. The
     * mapped image stays resident. overlay_exit() describes the exit policy.
     */
    rr_drv_close();
    return 0;
}


















































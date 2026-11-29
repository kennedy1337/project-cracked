/* aio_launcher.c - ROB RUN all-in-one launcher.
 *
 * One executable that performs the whole start-up sequence:
 *
 *   1. Refuse to run while VBS / Hyper-V / Memory Integrity is active.
 *      The mapper cannot load an image into the kernel in that state, so the
 *      launcher reports why instead of letting kd2.exe fail obscurely.
 *   2. Extract the mapper, driver image, overlay and WebView2 loader from
 *      embedded resources into a payload folder beside the launcher.
 *   3. Map the KpPod driver with `kd2.exe --auto` and verify
 *      that the image published its session Key and reached Stage 2.
 *   4. Wait until ROB RUN.exe is running, then hold the overlay back until the
 *      game owns a visible window and menu_delay seconds have passed, so the
 *      overlay starts on the main menu instead of during engine start-up.
 *   5. Start RobRunPort.exe (the overlay) from the payload folder and supervise
 *      it: if it has not reported game data within attach_timeout seconds, it
 *      is restarted (reattached) with a clean runtime cache.
 *
 * The check in step 1 is intentionally conservative: a running hypervisor or
 * an enabled VBS/HVCI policy blocks kernel image mapping, so both are refused.
 * `--ignore-vbs` bypasses the refusal for diagnostics only.
 *
 * Build with build_aio.bat. The launcher is self-contained; only the
 * WebView2 Runtime itself is a separate installation.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>      /* UNICODE_STRING, OBJECT_ATTRIBUTES, FILE_OPEN */
#include <commctrl.h>
#include <tlhelp32.h>
#include <bcrypt.h>
#include <intrin.h>
#include <shellapi.h>      /* ShellExecuteW: steam:// launch of the game */
#include <stdio.h>
#include <stdlib.h>        /* _countof */
#include <stdarg.h>
#include <string.h>
#include <wchar.h>

#include "aio_resources.h"
#include "brand_resources.h"
/* The overlay's own identity and trace modules, so the launcher and the menu
 * perform exactly the same writes. */
#include "rr_hwid.h"
#include "rr_clean.h"
#pragma comment(lib, "msimg32.lib")
#pragma comment(lib, "gdi32.lib")

#pragma comment(lib, "bcrypt.lib")

#define PAYLOAD_DIR_NAME L"payload"
#define GAME_EXE_NAME    L"ROB RUN.exe"
#define OVERLAY_EXE      L"RobRunPort.exe"
#define MAPPER_EXE       L"kd2.exe"
#define DRIVER_IMAGE     L"kernel-mode.sys"
#define WV2_LOADER       L"WebView2Loader.dll"
#define LOG_FILE_NAME    L"aio.log"

/* The image rejected by MAP-DRIVER.bat because of the 2026-11-07 crash dump.
 * Refusing it here keeps the launcher from re-introducing a known-bad image. */
#define KNOWN_BAD_SHA256 \
    "ec3a09682c300747dc3029c4baca5728b01403b20e2193a802bf80dbb14166aa"

#define MAP_TIMEOUT_MS   180000u
#define DRIVER_WAIT_MS    30000u
#define MENU_WINDOW_TIMEOUT_MS 300000u
#define MENU_DELAY_DEFAULT      30

/* The overlay is started only after the game has been sitting on its main menu.
 * Two knobs control that, both settable in RobRunAIO.ini or on the command line:
 *   menu_wait_window - wait until the game owns a visible top-level window
 *   menu_delay       - extra seconds to wait after that window appears
 * The window appears when the engine finishes booting; the delay covers the
 * menu's own load. Tune menu_delay to the observed boot time of the game. */
static int g_menu_delay = MENU_DELAY_DEFAULT;
static int g_menu_wait_window = 1;
/* Launch the game through Steam when it is not already running. Off means the
 * launcher waits for the user to start it, which is the old behaviour. */
static int g_auto_launch = 1;

/* After the overlay starts, its status.log shows whether it attached. If a
 * match is running and no snapshot appears within attach_timeout seconds, the
 * overlay is restarted (reattached) with a clean runtime cache. */
static int g_attach_timeout = 120;
static int g_reattach_attempts = 3;
/* Game pid taken from the visible game window; passed to the overlay so it
 * attaches to that exact process instead of the first same-named one. */
static DWORD g_expected_pid = 0;
/* The driver's mailbox transport has no process-list operation: unlinking
 * ActiveProcessLinks is cross-checked by PatchGuard and bugchecks 0x109. The
 * ini key is still parsed so an older configuration is not silently ignored,
 * but it only produces a log line saying the option is unsupported. The
 * benign-name masquerade below is what keeps the launcher out of Task Manager. */
static int g_hide_launcher = 0;

/* Each launch copies the launcher and the overlay to a random name from this
 * pool, so Task Manager never shows RobRunAIO.exe or RobRunPort.exe. */
/* Default on: the masquerade copies the launcher and the overlay into %TEMP%
 * under a random benign name, so neither Task Manager nor a process-list scan
 * sees RobRunAIO.exe or RobRunPort.exe. This is the crash-free replacement for
 * process hiding.
 *
 * REQUIRES a Defender exclusion for the temp folder. Without one the copy is
 * quarantined on write, CopyFileW succeeds but the file disappears, and the
 * launcher falls back to running in place - still functional, but under its
 * real name, which is the whole signal this setting exists to remove. The
 * fallback is logged; see the setup notes in README.md. */
static int g_masquerade = 1;
/* --spoof-volume: accept that the volume write dismounts the game's drive. */
static int g_spoof_volume = 0;
/* 0 = keep the game's files, 1 = clear the identity files on every launch,
 * 2 = also clear player_prefs and settings (a fresh game profile).
 * Mode 1 is the default: the identifiers that link accounts go, the menu
 * options stay. */
static int g_wipe_mode = 1;
static wchar_t g_ini_path[MAX_PATH * 2];
static wchar_t g_masq_name[64];
/* Folder the overlay actually runs from (its own directory), which is where it
 * writes status.log, robrun_runtime.txt and CoreRR.cfg. */
static wchar_t g_overlay_dir[MAX_PATH * 2];
static wchar_t g_overlay_override[MAX_PATH * 2];

static HWND    g_wnd    = NULL;
/* Filled by make_window_class before RegisterClassW. See there. */
static wchar_t g_launcherClass[16];
static HWND    g_status = NULL;
static HWND    g_log    = NULL;
static wchar_t g_workdir[MAX_PATH * 2];
static wchar_t g_logpath[MAX_PATH * 2];

/* ------------------------------------------------------------------ ui ---- */

static void pump(void) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

static void ui_status(const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (g_status) SetWindowTextW(g_status, buf);
    pump();
}

static void log_add(const wchar_t* fmt, ...) {
    wchar_t line[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(line, _countof(line), _TRUNCATE, fmt, ap);
    va_end(ap);

    if (g_log) {
        int len = GetWindowTextLengthW(g_log);
        SendMessageW(g_log, EM_SETSEL, (WPARAM)len, (LPARAM)len);
        SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)line);
        SendMessageW(g_log, EM_REPLACESEL, FALSE, (LPARAM)L"\r\n");
    }
    if (g_logpath[0]) {
        FILE* f = _wfopen(g_logpath, L"a, ccs=UTF-8");
        if (f) {
            fwprintf(f, L"%s\n", line);   /* text mode supplies CRLF */
            fclose(f);
        }
    }
    pump();
}

/* Fatal error: report through a message box, then exit non-zero. */
static void fail(const wchar_t* fmt, ...) {
    wchar_t buf[4096];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    log_add(L"FAILED: %s", buf);
    if (g_wnd) SetWindowTextW(g_status, L"Failed. See the message.");
    pump();
    MessageBoxW(g_wnd, buf, L"Felonious Funnery", MB_ICONERROR | MB_OK | MB_SETFOREGROUND);
    ExitProcess(1);
}

/* Brand palette (Felonious Funnery). */
#define C_BG     RGB(8, 9, 13)
#define C_SURF   RGB(16, 18, 24)
#define C_LINE   RGB(42, 47, 60)
#define C_LIME   RGB(165, 255, 54)
#define C_PURPLE RGB(155, 92, 255)
#define C_INK    RGB(245, 245, 247)
#define C_MUTE   RGB(146, 152, 165)

static HFONT   g_f_brand = NULL, g_f_brand_small = NULL, g_f_status = NULL, g_f_log = NULL;
static HBRUSH  g_log_brush = NULL;
static int     g_fonts_loaded = 0;

static void add_mem_font(int id) {
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(id), RT_RCDATA);
    HGLOBAL h;
    void* data;
    DWORD size, count = 0;
    if (!r) return;
    h = LoadResource(NULL, r);
    if (!h) return;
    data = LockResource(h);
    size = SizeofResource(NULL, r);
    if (data && size) AddFontMemResourceEx(data, size, NULL, &count);
}

static void load_brand_fonts(void) {
    if (g_fonts_loaded) return;
    g_fonts_loaded = 1;
    add_mem_font(IDR_FONT_SPACE);
    add_mem_font(IDR_FONT_INTER);
    g_f_brand = CreateFontW(-16, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Space Grotesk");
    g_f_brand_small = CreateFontW(-8, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Space Grotesk");
    g_f_status = CreateFontW(-11, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Space Grotesk");
    g_f_log = CreateFontW(-9, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Inter");
}

/* Hexagon emblem with the two F glyphs, drawn with GDI. */
static void draw_emblem(HDC dc, int x, int y, int s) {
    POINT p[6];
    HBRUSH fb, oldb;
    HPEN pen, oldp;
    HFONT f, oldf;
    p[0].x = x + s / 2;       p[0].y = y + 1;
    p[1].x = x + s - 2;       p[1].y = y + s / 4;
    p[2].x = x + s - 2;       p[2].y = y + 3 * s / 4;
    p[3].x = x + s / 2;       p[3].y = y + s - 1;
    p[4].x = x + 2;           p[4].y = y + 3 * s / 4;
    p[5].x = x + 2;           p[5].y = y + s / 4;
    fb = CreateSolidBrush(C_SURF);
    pen = CreatePen(PS_SOLID, 2, C_LIME);
    oldb = (HBRUSH)SelectObject(dc, fb);
    oldp = (HPEN)SelectObject(dc, pen);
    Polygon(dc, p, 6);
    SelectObject(dc, oldb);
    SelectObject(dc, oldp);
    DeleteObject(fb);
    DeleteObject(pen);

    f = CreateFontW(-(s * 42 / 100), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET,
                    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                    DEFAULT_PITCH, L"Space Grotesk");
    oldf = (HFONT)SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, C_LIME);
    TextOutW(dc, x + s * 16 / 100, y + s * 24 / 100, L"F", 1);
    SetTextColor(dc, C_PURPLE);
    TextOutW(dc, x + s * 43 / 100, y + s * 24 / 100, L"F", 1);
    SelectObject(dc, oldf);
    DeleteObject(f);
}

static void paint_window(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    TRIVERTEX tv[2];
    GRADIENT_RECT gr;
    int s = 38, tx = 24 + 38 + 14;
    SIZE word = { 0, 0 };
    HPEN pen, oldp;
    HBRUSH nullb, oldb;
    HFONT oldf;

    GetClientRect(h, &rc);
    tv[0].x = 0; tv[0].y = 0;
    tv[0].Red = 0x0c00; tv[0].Green = 0x0f00; tv[0].Blue = 0x1400; tv[0].Alpha = 0;
    tv[1].x = rc.right; tv[1].y = rc.bottom;
    tv[1].Red = 0x0800; tv[1].Green = 0x0900; tv[1].Blue = 0x0d00; tv[1].Alpha = 0;
    gr.UpperLeft = 0; gr.LowerRight = 1;
    GradientFill(dc, tv, 2, &gr, 1, GRADIENT_FILL_RECT_V);

    draw_emblem(dc, 24, 22, s);

    SetBkMode(dc, TRANSPARENT);
    oldf = (HFONT)SelectObject(dc, g_f_brand);
    SetTextCharacterExtra(dc, 2);
    GetTextExtentPoint32W(dc, L"FELONIOUS ", 10, &word);
    SetTextColor(dc, C_INK);
    TextOutW(dc, tx, 26, L"FELONIOUS", 9);
    SetTextColor(dc, C_LIME);
    TextOutW(dc, tx + word.cx, 26, L"FUNNERY", 7);
    SetTextCharacterExtra(dc, 0);
    SelectObject(dc, g_f_brand_small);
    SetTextColor(dc, C_MUTE);
    TextOutW(dc, tx, 50, L"ROB RUN  //  PRIVATE BUILD", 26);
    SelectObject(dc, oldf);

    pen = CreatePen(PS_SOLID, 1, C_LINE);
    oldp = (HPEN)SelectObject(dc, pen);

    MoveToEx(dc, 24, 78, NULL);
    LineTo(dc, rc.right - 24, 78);

    nullb = (HBRUSH)GetStockObject(NULL_BRUSH);
    oldb = (HBRUSH)SelectObject(dc, nullb);
    RoundRect(dc, 22, 112, rc.right - 22, rc.bottom - 36, 12, 12);
    SelectObject(dc, oldb);

    MoveToEx(dc, 24, rc.bottom - 38, NULL);
    LineTo(dc, rc.right - 24, rc.bottom - 38);
    SelectObject(dc, oldp);
    DeleteObject(pen);

    oldf = (HFONT)SelectObject(dc, g_f_brand_small);
    SetTextColor(dc, C_MUTE);
    SetTextCharacterExtra(dc, 2);
    TextOutW(dc, 24, rc.bottom - 26, L"FELONIOUS FUNNERY", 17);
    SetTextCharacterExtra(dc, 0);
    SelectObject(dc, oldf);

    EndPaint(h, &ps);
}

static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        RECT rc;
        load_brand_fonts();
        g_log_brush = CreateSolidBrush(C_SURF);
        GetClientRect(h, &rc);
        g_status = CreateWindowExW(0, L"STATIC", L"Starting...",
                                   WS_CHILD | WS_VISIBLE | SS_LEFT,
                                   24, 86, rc.right - 48, 22, h, NULL, NULL, NULL);
        g_log = CreateWindowExW(0, L"EDIT", L"",
                                WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
                                ES_READONLY | ES_AUTOVSCROLL,
                                24, 116, rc.right - 48, rc.bottom - 156, h, NULL, NULL, NULL);
        if (g_f_status) SendMessageW(g_status, WM_SETFONT, (WPARAM)g_f_status, TRUE);
        if (g_f_log) SendMessageW(g_log, WM_SETFONT, (WPARAM)g_f_log, TRUE);
        return 0;
    }
    case WM_SIZE: {
        RECT rc;
        GetClientRect(h, &rc);
        if (g_status) MoveWindow(g_status, 24, 86, rc.right - 48, 22, TRUE);
        if (g_log) MoveWindow(g_log, 24, 116, rc.right - 48, rc.bottom - 156, TRUE);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint_window(h);
        return 0;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        if ((HWND)lp == g_log) {
            SetTextColor(dc, C_MUTE);
            SetBkColor(dc, C_SURF);
            return (LRESULT)g_log_brush;
        }
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, C_LIME);
        return (LRESULT)GetStockObject(NULL_BRUSH);
    }
    case WM_CLOSE:
        /* Closing the window cancels the sequence and leaves the system as it
         * is: a mapped driver stays mapped, which is the documented behavior. */
        ExitProcess(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void create_window(HINSTANCE inst, const wchar_t* title) {
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = inst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon         = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = NULL;
    /* Random per-launch class name. The literal was the one stable handle
     * on the launcher: FindWindowW by class found it regardless of the
     * process name the masquerade had chosen. Not visible in the UI. */
    {
        LARGE_INTEGER qpc;
        unsigned seed;
        int i;
        QueryPerformanceCounter(&qpc);
        seed = (unsigned)(qpc.QuadPart ^ (qpc.QuadPart >> 32)) ^
               (GetCurrentProcessId() * 2654435761u);
        g_launcherClass[0] = L'w';
        for (i = 1; i < 12; i++) {
            seed = seed * 1664525u + 1013904223u;
            g_launcherClass[i] = (wchar_t)(L'a' + (seed >> 16) % 26);
        }
        g_launcherClass[12] = 0;
    }
    wc.lpszClassName = g_launcherClass;
    RegisterClassW(&wc);

    int w = 640, h = 480;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
    int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    g_wnd = CreateWindowExW(WS_EX_APPWINDOW, g_launcherClass,
                            title ? title : L"Felonious Funnery",
                            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                            x, y, w, h, NULL, NULL, inst, NULL);
    if (g_wnd) {
        ShowWindow(g_wnd, SW_SHOWNORMAL);
        UpdateWindow(g_wnd);
    }
}

/* ----------------------------------------------------------------- fs ----- */

static void exe_dir(wchar_t* out, size_t cap) {
    GetModuleFileNameW(NULL, out, (DWORD)cap);
    wchar_t* s = wcsrchr(out, L'\\');
    if (s) *s = 0;
}

static void path_join(const wchar_t* dir, const wchar_t* name, wchar_t* out, size_t cap) {
    _snwprintf_s(out, cap, _TRUNCATE, L"%s\\%s", dir, name);
}

static void ensure_dir(const wchar_t* path) {
    wchar_t tmp[MAX_PATH * 2];
    wcsncpy_s(tmp, _countof(tmp), path, _TRUNCATE);
    for (wchar_t* p = tmp + 3; *p; ++p) {
        if (*p == L'\\') {
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = L'\\';
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static int dir_writable(const wchar_t* dir) {
    wchar_t probe[MAX_PATH * 2];
    path_join(dir, L"~aio_write_test.tmp", probe, _countof(probe));
    HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(h);
    return 1;
}

/* Set by --verify: the posture report must not disturb the machine or the
 * previous run's evidence, so the log is appended to instead of truncated and
 * no config is copied into a payload folder that this run never uses. */
static int g_verify_only = 0;

/* Adopt a folder as the payload location and start a fresh log inside it. */
static void use_workdir(const wchar_t* dir) {
    ensure_dir(dir);
    wcsncpy_s(g_workdir, _countof(g_workdir), dir, _TRUNCATE);
    path_join(g_workdir, LOG_FILE_NAME, g_logpath, _countof(g_logpath));
    if (!g_verify_only) {
        FILE* f = _wfopen(g_logpath, L"w, ccs=UTF-8");
        if (f) fclose(f);
    }
    log_add(L"payload folder: %s", g_workdir);
    if (g_verify_only) return;

    /* The overlay keeps its settings beside its own exe, which is now the
     * payload folder. Carry over a CoreRR.cfg shipped next to the launcher so
     * an existing configuration is not silently reset. */
    {
        wchar_t exedir[MAX_PATH * 2], src[MAX_PATH * 2], dst[MAX_PATH * 2];
        exe_dir(exedir, _countof(exedir));
        path_join(exedir, L"CoreRR.cfg", src, _countof(src));
        path_join(g_workdir, L"CoreRR.cfg", dst, _countof(dst));
        if (GetFileAttributesW(src) != INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW(dst) == INVALID_FILE_ATTRIBUTES &&
            CopyFileW(src, dst, TRUE))
            log_add(L"copied CoreRR.cfg into the payload folder");
    }

    /* Mapper switches travel with the payload, because kd2.exe reads its cfg
     * from its own folder. Copied every run so an edit takes effect at once. */
    {
        wchar_t exedir[MAX_PATH * 2], src[MAX_PATH * 2], dst[MAX_PATH * 2];
        exe_dir(exedir, _countof(exedir));
        path_join(exedir, L"kd2.cfg", src, _countof(src));
        path_join(g_workdir, L"kd2.cfg", dst, _countof(dst));
        if (GetFileAttributesW(src) != INVALID_FILE_ATTRIBUTES &&
            CopyFileW(src, dst, TRUE))
            log_add(L"copied kd2.cfg into the payload folder");
    }
}

/* Prefer a payload folder beside the launcher so the exe stays portable. Fall
 * back to %LOCALAPPDATA% when the launcher sits in a read-only directory. */
static void choose_workdir(void) {
    wchar_t dir[MAX_PATH * 2], cand[MAX_PATH * 2];

    exe_dir(dir, _countof(dir));
    _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%s\\%s", dir, PAYLOAD_DIR_NAME);
    ensure_dir(cand);
    if (dir_writable(cand)) {
        wcsncpy_s(g_workdir, _countof(g_workdir), cand, _TRUNCATE);
    } else {
        wchar_t local[MAX_PATH * 2];
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, (DWORD)_countof(local));
        if (!n || n >= _countof(local))
            n = GetTempPathW((DWORD)_countof(local), local);
        if (!n)
            fail(L"No writable folder for the payload.\n\n"
                 L"Allow writes beside the launcher, or set LOCALAPPDATA.");
        _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%s\\RRAIO\\%s", local, PAYLOAD_DIR_NAME);
        ensure_dir(cand);
        if (!dir_writable(cand))
            fail(L"No writable folder for the payload.\n\n"
                 L"Tried:\n%s", cand);
        wcsncpy_s(g_workdir, _countof(g_workdir), cand, _TRUNCATE);
    }
    use_workdir(g_workdir);
}

/* ---------------------------------------------------------- masquerade ---- */

static const wchar_t* kMasqNames[] = {
    L"dllhost", L"taskhostw", L"RuntimeBroker", L"SearchProtocolHost",
    L"backgroundTaskHost", L"WmiPrvSE", L"smartscreen", L"ctfmon", L"sihost"
};

/* Pick a different benign name for every launch. */
static void masq_pick_name(wchar_t* out, size_t cap) {
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    unsigned seed = (unsigned)GetTickCount() ^ (unsigned)q.LowPart ^
                    (unsigned)GetCurrentProcessId();
    srand(seed);
    size_t n = sizeof(kMasqNames) / sizeof(kMasqNames[0]);
    wcsncpy_s(out, cap, kMasqNames[rand() % n], _TRUNCATE);
}

static void masq_write_track(const wchar_t* track, const wchar_t* path) {
    FILE* f = _wfopen(track, L"w, ccs=UTF-8");
    if (!f) return;
    fwprintf(f, L"%s\n", path);
    fclose(f);
}

/* Remove the copy created by the previous launch. A still-running copy cannot
 * be deleted and is simply left for the next attempt. */
static void masq_remove_previous(const wchar_t* track) {
    wchar_t path[MAX_PATH * 2];
    path[0] = 0;
    FILE* f = _wfopen(track, L"r, ccs=UTF-8");
    if (!f) return;
    if (!fgetws(path, _countof(path), f)) path[0] = 0;
    fclose(f);
    wchar_t* nl = wcschr(path, L'\n');
    if (nl) *nl = 0;
    if (path[0]) DeleteFileW(path);
}

static void exe_base_name(wchar_t* out, size_t cap) {
    wchar_t path[MAX_PATH * 2];
    GetModuleFileNameW(NULL, path, _countof(path));
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    wcsncpy_s(out, cap, base, _TRUNCATE);
    wchar_t* dot = wcsrchr(out, L'.');
    if (dot) *dot = 0;
}

static void temp_dir(wchar_t* out, size_t cap) {
    DWORD n = GetTempPathW((DWORD)cap, out);
    if (!n || n >= cap) {
        wcsncpy_s(out, cap, L".", _TRUNCATE);
        return;
    }
    if (n > 0 && out[n - 1] == L'\\') out[n - 1] = 0;
}

/* Copy this launcher to %TEMP% under a random name and start it there, so
 * neither the name nor the path points at the tool folder. The payload is on
 * the command line so the copy keeps using the original extracted files.
 * Returns 1 when the child started (the caller then exits). */
static int spawn_masquerade(const wchar_t* cmdline) {
    wchar_t dir[MAX_PATH * 2], self[MAX_PATH * 2], tmp[MAX_PATH * 2], dest[MAX_PATH * 2];
    wchar_t track[MAX_PATH * 2], ini[MAX_PATH * 2], cmd[MAX_PATH * 4];

    exe_dir(dir, _countof(dir));
    GetModuleFileNameW(NULL, self, _countof(self));
    temp_dir(tmp, _countof(tmp));
    path_join(dir, L"masq.txt", track, _countof(track));
    masq_remove_previous(track);

    if (!g_masq_name[0]) masq_pick_name(g_masq_name, _countof(g_masq_name));
    _snwprintf_s(dest, _countof(dest), _TRUNCATE, L"%s\\%s.exe", tmp, g_masq_name);
    if (!CopyFileW(self, dest, FALSE)) {
        /* Runs in place instead. Usually a Defender quarantine of the %TEMP%
         * copy, which is why the exclusion is documented as required. Read
         * the error first: argument evaluation order is unspecified. */
        DWORD err = GetLastError();
        log_add(L"masquerade: copy to %s failed (0x%08lX); running in place",
                dest, err);
        return 0;
    }

    if (g_ini_path[0])
        wcsncpy_s(ini, _countof(ini), g_ini_path, _TRUNCATE);
    else
        path_join(dir, L"RobRunAIO.ini", ini, _countof(ini));

    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE,
                 L"\"%s\" --masq --ini \"%s\" --payload \"%s\"%s%s",
                 dest, ini, g_workdir, (cmdline && *cmdline) ? L" " : L"",
                 (cmdline && *cmdline) ? cmdline : L"");

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));
    if (!CreateProcessW(dest, cmd, NULL, NULL, FALSE, 0, NULL, tmp, &si, &pi)) {
        DeleteFileW(dest);
        return 0;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    masq_write_track(track, dest);
    return 1;
}

/* ------------------------------------------------------------- settings ---- */

static wchar_t* trim_w(wchar_t* s) {
    while (*s == L' ' || *s == L'\t' || *s == L'\r' || *s == L'\n') ++s;
    wchar_t* e = s + wcslen(s);
    while (e > s && (e[-1] == L' ' || e[-1] == L'\t' || e[-1] == L'\r' || e[-1] == L'\n')) --e;
    *e = 0;
    return s;
}

/* Read RobRunAIO.ini, either from --ini or from beside the launcher. Missing
 * file means defaults; a malformed line is ignored rather than treated as an
 * error. */
static void load_launcher_ini(void) {
    wchar_t dir[MAX_PATH * 2], path[MAX_PATH * 2];
    if (g_ini_path[0]) {
        wcsncpy_s(path, _countof(path), g_ini_path, _TRUNCATE);
    } else {
        exe_dir(dir, _countof(dir));
        path_join(dir, L"RobRunAIO.ini", path, _countof(path));
    }
    FILE* f = _wfopen(path, L"r, ccs=UTF-8");
    if (!f) return;

    wchar_t line[512];
    while (fgetws(line, _countof(line), f)) {
        wchar_t* s = trim_w(line);
        if (*s == 0 || *s == L'#' || *s == L';' || *s == L'[') continue;
        wchar_t* eq = wcschr(s, L'=');
        if (!eq) continue;
        *eq = 0;
        wchar_t* key = trim_w(s);
        int n = _wtoi(trim_w(eq + 1));
        if (!_wcsicmp(key, L"menu_delay"))
            g_menu_delay = (n < 0) ? 0 : (n > 600 ? 600 : n);
        else if (!_wcsicmp(key, L"menu_wait_window"))
            g_menu_wait_window = (n != 0);
        else if (!_wcsicmp(key, L"attach_timeout"))
            g_attach_timeout = (n < 5) ? 5 : (n > 600 ? 600 : n);
        else if (!_wcsicmp(key, L"reattach_attempts"))
            g_reattach_attempts = (n < 0) ? 0 : (n > 10 ? 10 : n);
        else if (!_wcsicmp(key, L"hide_launcher"))
            g_hide_launcher = (n != 0);
        else if (!_wcsicmp(key, L"auto_launch"))
            g_auto_launch = (n != 0);
        else if (!_wcsicmp(key, L"masquerade"))
            g_masquerade = (n != 0);
        else if (!_wcsicmp(key, L"wipe_mode"))
            g_wipe_mode = (n < 0) ? 0 : (n > 2 ? 2 : n);
        else if (!_wcsicmp(key, L"wipe_identity"))
            g_wipe_mode = (n != 0) ? 2 : 0;
    }
    fclose(f);
}


/* -------------------------------------------------------- identity wipe ---- */
/* The game keeps several identifiers that survive an HWID change and are what
 * actually link a new account to an old one:
 *   .sentry-native\installation_id  - sent with every crash/error report
 *   Sentry\                         - the SDK's queued events
 *   *.db / *.sqlite                 - DevToDev's database, which stores the
 *                                     PREVIOUS device identifier next to the
 *                                     current one
 *   player_prefs\ and settings\     - per-SteamID state
 *   HKCU\Software\Kefir\ROB RUN     - Unity PlayerPrefs
 * Nothing here touches the install itself.
 */
static void wipe_tree(const wchar_t* dir) {
    wchar_t pat[MAX_PATH * 2];
    path_join(dir, L"*", pat, _countof(pat));
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            wchar_t child[MAX_PATH * 2];
            path_join(dir, fd.cFileName, child, _countof(child));
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                wipe_tree(child);
            } else {
                SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}

/* Delete one file, or one directory tree, and log the verdict. */
static void wipe_one(const wchar_t* base, const wchar_t* rel) {
    wchar_t path[MAX_PATH * 2];
    if (*rel)
        path_join(base, rel, path, _countof(path));
    else
        wcsncpy_s(path, _countof(path), base, _TRUNCATE);
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        log_add(L"wipe: %s (absent)", path);
        return;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY)
        wipe_tree(path);
    else {
        SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(path);
    }
    log_add(L"wipe: %s -> %s", path,
            GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES ? L"removed" : L"still there");
}

static void wipe_steam_userdata(void);
static void wipe_eos_cache(void);

/* Drop the per-identity artifacts. Safe with the game already open: the files
 * are rewritten by the game, not read once at install.
 *
 * `full` also removes player_prefs and settings, which are keyed by SteamID and
 * hold the game's own options. Identity-only keeps them, so a per-launch wipe
 * does not reset the menu every session. */
static void wipe_identity(int full) {
    wchar_t base[MAX_PATH * 2], low[MAX_PATH], part[MAX_PATH * 2];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", low, _countof(low));
    if (!n || n >= _countof(low)) {
        log_add(L"wipe: LOCALAPPDATA unavailable");
        return;
    }
    /* path_join reads and writes through overlapping buffers, so every step
     * needs its own destination. */
    path_join(low, L"..\\LocalLow", part, _countof(part));
    path_join(part, L"Kefir", base, _countof(base));
    path_join(base, L"Rob Run", part, _countof(part));
    wcsncpy_s(base, _countof(base), part, _TRUNCATE);
    if (GetFileAttributesW(base) == INVALID_FILE_ATTRIBUTES) {
        log_add(L"wipe: %s does not exist yet (start the game once)", base);
        return;
    }

    wipe_one(base, L".sentry-native");
    wipe_one(base, L"Sentry");
    if (full) {
        wipe_one(base, L"player_prefs");
        wipe_one(base, L"settings");
    }

    /* The DevToDev database name varies by build; match by extension. */
    wchar_t pat[MAX_PATH * 2];
    path_join(base, L"*", pat, _countof(pat));
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const wchar_t* dot = wcsrchr(fd.cFileName, L'.');
            if (!dot) continue;
            if (_wcsicmp(dot, L".db") && _wcsicmp(dot, L".sqlite") &&
                _wcsicmp(dot, L".sqlite3")) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            wipe_one(base, fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    /* Logs sit next to the identity files and carry the device hash and the
     * hardware profile in their header, so they go with them. */
    wipe_one(base, L"Player.log");
    wipe_one(base, L"Player-prev.log");
    wipe_one(base, L"sentry-unity.lock");

    /* Per-app caches under LOCALAPPDATA. Deliberately NOT the shared Epic and
     * Steam folders: those hold the user's Epic account and other games'
     * cloud saves, and deleting them is neither reversible nor this
     * program's business. */
    wchar_t lp[MAX_PATH * 2], sub[MAX_PATH * 2];
    path_join(low, L"Sentry", lp, _countof(lp));
    wipe_one(lp, L"");
    path_join(low, L"Temp\\Kefir", lp, _countof(lp));
    wipe_one(lp, L"");
    path_join(low, L"EOSUserHelper", lp, _countof(lp));
    wipe_one(lp, L"");


    wipe_steam_userdata();
    wipe_eos_cache();

    LONG r = RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Kefir\\ROB RUN");
    log_add(L"wipe: HKCU\\Software\\Kefir\\ROB RUN -> %ld", (long)r);
}


static int reg_get_sz(HKEY root, const wchar_t* key, const wchar_t* name,
                      wchar_t* out, DWORD chars);

/* ------------------------------------------------- Steam cloud userdata ---- */
/* userdata\<SteamID3>\4262460 holds a cloud-synced copy of player_prefs and
 * settings. Deleting the LocalLow originals alone does nothing while Steam
 * Cloud is on: the launcher restores them before the game reads them. Found
 * through SteamPath rather than a hardcoded drive.
 *
 * Only the 4262460 subtree is touched. The sibling folders are other games'
 * saves and are none of this program's business. Every account folder is
 * backed up to <exe>\userdata_backup before removal, because Steam may hold a
 * session open on a folder that cannot be recreated. */
#define ROBRUN_APPID L"4262460"

/* Recursive copy, used to keep a working copy of a userdata subtree before it
 * is removed. Returns the number of files copied. */
static int copy_tree(const wchar_t* src, const wchar_t* dst) {
    int copied = 0;
    ensure_dir(dst);
    wchar_t pat[MAX_PATH * 2];
    path_join(src, L"*", pat, _countof(pat));
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wchar_t from[MAX_PATH * 2], to[MAX_PATH * 2];
        path_join(src, fd.cFileName, from, _countof(from));
        path_join(dst, fd.cFileName, to, _countof(to));
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            copied += copy_tree(from, to);
        else if (CopyFileW(from, to, FALSE))
            copied++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return copied;
}

static void wipe_steam_userdata(void) {
    wchar_t steam[MAX_PATH * 2];
    if (!reg_get_sz(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath",
                    steam, _countof(steam))) {
        log_add(L"wipe: SteamPath not set (Steam never run?)");
        return;
    }
    wchar_t root[MAX_PATH * 2];
    path_join(steam, L"userdata", root, _countof(root));
    if (GetFileAttributesW(root) == INVALID_FILE_ATTRIBUTES) {
        log_add(L"wipe: %s absent", root);
        return;
    }

    wchar_t base[MAX_PATH * 2], backup_root[MAX_PATH * 2];
    exe_dir(base, _countof(base));
    path_join(base, L"userdata_backup", backup_root, _countof(backup_root));

    wchar_t acct[MAX_PATH * 2];
    path_join(root, L"*", acct, _countof(acct));
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(acct, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;

        wchar_t user[MAX_PATH * 2], app[MAX_PATH * 2];
        path_join(root, fd.cFileName, user, _countof(user));
        path_join(user, ROBRUN_APPID, app, _countof(app));
        if (GetFileAttributesW(app) == INVALID_FILE_ATTRIBUTES) continue;

        /* Keep a copy first: Steam may hold a lock, and a restored cloud
         * folder is cheaper than a re-download. */
        wchar_t dest[MAX_PATH * 2];
        path_join(backup_root, fd.cFileName, dest, _countof(dest));
        int copied = copy_tree(app, dest);
        log_add(L"wipe: backup %s -> %s (%d files)", app, dest, copied);

        wipe_one(user, ROBRUN_APPID);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* EOS registers this machine under one device id: the "machine": {"id": ...}
 * value in %LOCALAPPDATA%\Epic Games\Epic Online Services\MainService\
 * startup-config.json. A device ban follows that value, so the whole
 * Epic Online Services tree goes, together with EOSOverlay and the UI
 * Helper's Chromium profile inside it. The path list lives in rr_clean.c so
 * this wipe and the menu's "clean traces" action can never drift apart; the
 * Epic Games store and the user's Epic launcher are left alone. */
static void wipe_eos_cache(void) {
    int n = rr_clean_wipe_eos();
    log_add(L"wipe: EOS device identity -> %d item(s) removed", n);
}

/* ------------------------------ registry --------------------------------- */

static int reg_get_sz(HKEY root, const wchar_t* key, const wchar_t* name,
                      wchar_t* out, DWORD chars) {
    HKEY h;
    if (RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE, &h) != ERROR_SUCCESS) return 0;
    DWORD type = 0, bytes = chars * sizeof(wchar_t);
    LONG r = RegQueryValueExW(h, name, NULL, &type, (BYTE*)out, &bytes);
    RegCloseKey(h);
    if (r != ERROR_SUCCESS || type != REG_SZ) return 0;
    out[chars - 1] = 0;
    return 1;
}


/* Parse "--name <int>". Returns 1 when a number was present. */
static int parse_int_arg(const wchar_t* cmdline, const wchar_t* name, int* out) {
    if (!cmdline) return 0;
    const wchar_t* p = wcsstr(cmdline, name);
    if (!p) return 0;
    p += wcslen(name);
    while (*p == L' ' || *p == L'\t' || *p == L'=') ++p;
    int v = 0, any = 0;
    while (*p >= L'0' && *p <= L'9') {
        v = v * 10 + (int)(*p - L'0');
        ++p;
        any = 1;
    }
    if (!any) return 0;
    if (v > 600) v = 600;
    *out = v;
    return 1;
}

/* Write one embedded resource. An existing file of the right size is kept,
 * which keeps start-up fast and tolerates a file locked by a running overlay. */
static int extract_resource(int id, const wchar_t* name) {
    HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!res) {
        log_add(L"error: embedded resource %d is missing", id);
        return 0;
    }
    DWORD size = SizeofResource(NULL, res);
    HGLOBAL glob = LoadResource(NULL, res);
    void* data = glob ? LockResource(glob) : NULL;
    if (!data || !size) {
        log_add(L"error: embedded resource %d could not be read", id);
        return 0;
    }

    wchar_t path[MAX_PATH * 2];
    path_join(g_workdir, name, path, _countof(path));

    /* Reuse the extracted copy only when its bytes match the embedded payload.
     * A size-only check kept a stale overlay forever after a rebuild that did
     * not change the image length, which silently ran old code against the
     * game. */
    {
        HANDLE have = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (have != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER flen;
            int same = 0;
            if (GetFileSizeEx(have, &flen) && flen.QuadPart == (LONGLONG)size) {
                void* old = malloc(size);
                if (old) {
                    DWORD got = 0;
                    if (ReadFile(have, old, size, &got, NULL) && got == size &&
                        memcmp(old, data, size) == 0)
                        same = 1;
                    free(old);
                }
            }
            CloseHandle(have);
            if (same) return 1;
            log_add(L"%s is out of date; rewriting it", name);
        }
    }

    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
            log_add(L"warning: %s is in use; keeping the existing copy", name);
            return 1;
        }
        log_add(L"error: cannot create %s (0x%08lX)", name, GetLastError());
        return 0;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(h, data, size, &written, NULL);
    CloseHandle(h);
    if (!ok || written != size) {
        log_add(L"error: could not write %s (0x%08lX)", name, GetLastError());
        return 0;
    }
    log_add(L"extracted %s (%lu bytes)", name, (unsigned long)size);
    return 1;
}

/* SHA-256 of a small file, lowercase hex. Returns 0 when hashing is unavailable
 * or the file cannot be read; callers treat that as "not the known-bad image". */
static int sha256_file(const wchar_t* path, char outhex[65]) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 4 * 1024 * 1024) {
        CloseHandle(h);
        return 0;
    }
    DWORD len = (DWORD)sz.QuadPart;
    BYTE* buf = (BYTE*)HeapAlloc(GetProcessHeap(), 0, len);
    DWORD read = 0;
    BOOL ok = buf && ReadFile(h, buf, len, &read, NULL);
    CloseHandle(h);
    if (!ok || read != len) {
        if (buf) HeapFree(GetProcessHeap(), 0, buf);
        return 0;
    }

    BCRYPT_ALG_HANDLE alg = NULL;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0) {
        HeapFree(GetProcessHeap(), 0, buf);
        return 0;
    }
    UCHAR digest[32];
    NTSTATUS st = BCryptHash(alg, NULL, 0, buf, len, digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(alg, 0);
    HeapFree(GetProcessHeap(), 0, buf);
    if (st < 0) return 0;

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        outhex[i * 2]     = hex[digest[i] >> 4];
        outhex[i * 2 + 1] = hex[digest[i] & 15];
    }
    outhex[64] = 0;
    return 1;
}

/* SHA-256 of an in-memory buffer, same hex form as sha256_file. Used for the
 * embedded driver: that is the image the mapper will actually map, while a
 * file in the payload folder may be a stale copy left by an earlier run. */
static int sha256_mem(const void* data, DWORD len, char outhex[65]) {
    BCRYPT_ALG_HANDLE alg = NULL;
    UCHAR digest[32];
    NTSTATUS st;

    if (!data || !len) return 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0)
        return 0;
    st = BCryptHash(alg, NULL, 0, (PUCHAR)data, len, digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st < 0) return 0;
    {
        static const char hex[] = "0123456789abcdef";
        for (int i = 0; i < 32; ++i) {
            outhex[i * 2]     = hex[digest[i] >> 4];
            outhex[i * 2 + 1] = hex[digest[i] & 15];
        }
    }
    outhex[64] = 0;
    return 1;
}

/* ------------------------------------------------------------- vbs check --- */

static int reg_dword(const wchar_t* sub, const wchar_t* name, DWORD* out) {
    DWORD v = 0, cb = sizeof(v);
    LONG r = RegGetValueW(HKEY_LOCAL_MACHINE, sub, name, RRF_RT_REG_DWORD,
                          NULL, &v, &cb);
    if (r != ERROR_SUCCESS) return 0;
    if (out) *out = v;
    return 1;
}

static int hypervisor_present(void) {
    int regs[4] = { 0, 0, 0, 0 };
    __cpuid(regs, 1);
    return (regs[2] >> 31) & 1;   /* CPUID.1:ECX[31] - hypervisor present */
}

static void check_virtualization(int ignore, int report_only) {
    ui_status(L"Checking VBS and virtualization state...");

    const wchar_t* dg = L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard";
    DWORD vbs = 0, hvci = 0, cg = 0;
    int has_vbs  = reg_dword(dg, L"EnableVirtualizationBasedSecurity", &vbs);
    int has_hvci = reg_dword(L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard"
                             L"\\Scenarios\\HypervisorEnforcedCodeIntegrity",
                             L"Enabled", &hvci);
    int has_cg   = reg_dword(L"SYSTEM\\CurrentControlSet\\Control\\DeviceGuard"
                             L"\\Scenarios\\CredentialGuard",
                             L"Enabled", &cg);
    int hv = hypervisor_present();

    DWORD sb = 0;
    int has_sb = reg_dword(L"SYSTEM\\CurrentControlSet\\Control\\SecureBoot\\State",
                           L"UEFISecureBootEnabled", &sb);
    log_add(L"hypervisor present : %s", hv ? L"YES" : L"no");
    log_add(L"VBS registry       : %s", has_vbs ? (vbs ? L"ENABLED" : L"disabled") : L"not set");
    log_add(L"memory integrity   : %s", has_hvci ? (hvci ? L"ENABLED" : L"disabled") : L"not set");
    log_add(L"credential guard   : %s", has_cg ? (cg ? L"ENABLED" : L"disabled") : L"not set");
    /* Secure Boot is reported, never refused: it does not stop a manual map,
     * and refusing on it would lock out machines where it is simply on. */
    log_add(L"secure boot        : %s", has_sb ? (sb ? L"ENABLED" : L"disabled") : L"not set");

    /* Only actually-enforced policy blocks a kernel image map. A hypervisor
     * merely being present (Hyper-V / WSL2 / Docker) does not: what blocks the
     * mapper is HVCI or VBS enforcement, and with both off the mapping works
     * under Hyper-V. Refusing on CPUID alone was over-conservative and sent
     * people to bcdedit for no reason.
     *
     * An explicit registry 0 ("set, but disabled") is a pass, not a fail. */
    int vbs_on  = has_vbs  && vbs;
    int hvci_on = has_hvci && hvci;
    int cg_on   = has_cg   && cg;
    int bad = vbs_on || hvci_on || cg_on;

    if (!bad) {
        if (hv)
            log_add(L"hypervisor present; VBS/HVCI/CG all off, attempting map anyway");
        else
            log_add(L"virtualization check passed");
        ui_status(hv ? L"Hypervisor present but no VBS/HVCI policy; attempting map..."
                     : L"Virtualization check passed.");
        return;
    }
    if (ignore || report_only) {
        log_add(L"WARNING: enforced VBS/HVCI policy is active%s",
                ignore ? L"; continuing because --ignore-vbs was given"
                       : L" (reported only by --selftest)");
        ui_status(L"WARNING: VBS/HVCI active; continuing because a bypass flag was given.");
        return;
    }

    fail(L"An enforced virtualization policy is blocking kernel image mapping.\n\n"
         L"Hypervisor running : %s\n"
         L"VBS (DeviceGuard)  : %s\n"
         L"Memory Integrity   : %s\n"
         L"Credential Guard   : %s\n\n"
         L"Turn off the one that is ENABLED, then reboot:\n"
         L"  Memory Integrity: Windows Security > Device security > Core isolation\n"
         L"    > Memory integrity = Off.\n"
         L"  VBS: Group Policy > Computer Configuration > Administrative Templates\n"
         L"    > System > Device Guard > Turn on Virtualization Based Security\n"
         L"    = Disabled, or set EnableVirtualizationBasedSecurity = 0 under\n"
         L"    HKLM\\SYSTEM\\CurrentControlSet\\Control\\DeviceGuard.\n"
         L"  Credential Guard: same policy page, Credential Guard = Disabled.\n\n"
         L"If all three already read 'disabled', the policy is applied by the\n"
         L"firmware or by Windows after Group Policy; check\n"
         L"Get-CimInstance -Namespace root\\Microsoft\\Windows\\DeviceGuard\n"
         L"  -ClassName Win32_DeviceGuard  (VirtualizationBasedSecurityStatus).",
         hv ? L"YES" : L"no",
         vbs_on ? L"ENABLED" : L"disabled",
         hvci_on ? L"ENABLED" : L"disabled",
         cg_on ? L"ENABLED" : L"disabled");
}

/* --------------------------------------------------------------- driver ---- */

/* The mapped image creates no object, so there is nothing to open. Readiness
 * is a value the driver publishes: Key must equal the key an image of THIS
 * boot would derive, and Stage >= 2 proves its worker is running.
 *
 * Comparing Key against zero was wrong. The key is written to a non-volatile
 * registry key and nothing clears it, so after a reboot the previous boot's
 * Key and Stage=2 were still there, the launcher skipped the mapper, and every
 * overlay command reported "kernel backend unavailable" for the whole boot.
 * Deriving the expected value from BootId (the same derivation the driver and
 * rr_mem.c use) distinguishes a live image from a leftover value. */
static DWORD driver_token(void) {
    DWORD v = 0;
    reg_dword(L"SYSTEM\\KpPod", L"Key", &v);
    return v;
}

static DWORD driver_init_status(void) {
    DWORD v = 0;
    reg_dword(L"SYSTEM\\KpPod", L"BootState", &v);
    return v;
}

static DWORD driver_stage(void) {
    DWORD v = 0;
    reg_dword(L"SYSTEM\\KpPod", L"Stage", &v);
    return v;
}

/* The boot id the driver recorded when it initialised, compared against the
 * machine's current one. The driver publishes the value it actually used, so
 * this needs no shared derivation: a value left by an earlier boot simply
 * disagrees, which is the case that must not stop the mapper.
 *
 * Comparing the key against a locally re-derived copy was the first attempt and
 * was wrong in one direction: the driver falls back to the system clock when
 * BootId is unreadable, so a live image could look stale and get a second image
 * mapped over it. */
static DWORD current_boot_id(void) {
    DWORD boot = 0;
    reg_dword(L"SYSTEM\\CurrentControlSet\\Control\\Session Manager"
              L"\\Memory Management\\PrefetchParameters", L"BootId", &boot);
    return boot;
}

static DWORD driver_boot_id(void) {
    DWORD v = 0;
    reg_dword(L"SYSTEM\\KpPod", L"BootId", &v);
    return v;
}

/* 1 only for an image that speaks the mailbox protocol, of this boot, with its
 * worker running. Proto is the marker that separates this build from an older
 * one still resident: an old image publishes Key and Stage but never Proto. */
static DWORD driver_proto(void) {
    DWORD v = 0;
    reg_dword(L"SYSTEM\\KpPod", L"Proto", &v);
    return v;
}

static int driver_ready(void) {
    DWORD boot = current_boot_id();

    if (!driver_token() || driver_stage() < 2) return 0;
    if (!driver_proto()) return 0;    /* older build, not our transport */
    if (!boot) return 1;              /* BootId unreadable: accept the rest */
    return driver_boot_id() == boot ? 1 : 0;
}

/* A key from an earlier boot is not a live image, so it must not stop the
 * mapper. This reports only "a value is present", for the log line. */
static int driver_key_published(void) {
    return driver_token() != 0;
}

/* The mailbox driver creates no device object and never reads this value.
 *
 * It is no longer written: a freshly generated leaf made the absence probe in
 * posture_report() vacuous, because it named a leaf no earlier image could
 * share. What the probe must find is the leaf an OLDER build left behind, so
 * the report reads whatever value is already there and says so when it is
 * absent. Leaving it untouched also means a stale image stays detectable
 * across runs instead of being overwritten by the next launch.
 */

#define PE_LOG log_add
#include "pe_rand.h"

/* kd2.exe exits 0 even when the payload's DriverEntry fails: it reports the
 * status on its console and returns success. Treating the exit code as the
 * verdict therefore reported "the driver did not come up" thirty seconds later
 * instead of naming the cause. Its console is captured to a file here and read
 * back, so the first failing stage is what gets reported. */
static wchar_t g_mapper_log[MAX_PATH * 2];

static const wchar_t* mapper_cause(void) {
    static wchar_t cause[600];
    FILE* f;
    char text[8192];
    size_t got;

    cause[0] = 0;
    if (!g_mapper_log[0]) return cause;
    f = _wfopen(g_mapper_log, L"rb");
    if (!f) return cause;
    got = fread(text, 1, sizeof(text) - 1, f);
    fclose(f);
    text[got] = 0;

    /* Order matters: the first stage that failed is the one to report. */
    if (strstr(text, "Vulnerable driver load failed")) {
        wcsncpy_s(cause, _countof(cause),
                  L"the Intel diagnostic driver could not be loaded.\n\n"
                  L"Something already owns \\\\.\\Nal (a running Intel service), or the\n"
                  L"signed image is blocked by a policy.", _TRUNCATE);
    } else if (strstr(text, "kernel-mode.sys is missing")) {
        wcsncpy_s(cause, _countof(cause),
                  L"kd2.exe could not find kernel-mode.sys beside itself.\n\n"
                  L"The payload extraction is incomplete; delete the payload folder\n"
                  L"and run the launcher again.", _TRUNCATE);
    } else if (strstr(text, "Failed to read driver image")) {
        wcsncpy_s(cause, _countof(cause),
                  L"the driver image could not be read (locked or truncated).", _TRUNCATE);
    } else if (strstr(text, "map_driver failed")) {
        wcsncpy_s(cause, _countof(cause),
                  L"the mapper could not place the image.\n\n"
                  L"Either its ntoskrnl pattern scan found nothing (a Windows build\n"
                  L"newer than its tables) or the pool allocation was refused\n"
                  L"(HVCI, or an antivirus blocking executable pool memory).", _TRUNCATE);
    } else if (strstr(text, "DriverEntry STATUS_ACCESS_DENIED")) {
        wcsncpy_s(cause, _countof(cause),
                  L"the payload's DriverEntry was refused (STATUS_ACCESS_DENIED).\n\n"
                  L"A code-integrity policy is rejecting the mapped pages.", _TRUNCATE);
    } else if (strstr(text, "DriverEntry STATUS_OBJECT_NAME_NOT_FOUND")) {
        wcsncpy_s(cause, _countof(cause),
                  L"the payload's DriverEntry could not find an object it needs\n"
                  L"(STATUS_OBJECT_NAME_NOT_FOUND).", _TRUNCATE);
    } else if (strstr(text, "DriverEntry STATUS_INSUFFICIENT_RESOURCES")) {
        wcsncpy_s(cause, _countof(cause),
                  L"the pool allocation for the image failed\n"
                  L"(STATUS_INSUFFICIENT_RESOURCES). Close other tools and retry.", _TRUNCATE);
    } else if (strstr(text, "DriverEntry")) {
        /* kd2 logs "DriverEntry <status>" whether the map worked or not, so the
         * line alone is not a failure. Only a non-zero status is: treating
         * STATUS_SUCCESS as a cause made every good map report
         * "mapper failed but the driver is live". */
        char* line = strstr(text, "DriverEntry");
        char* eol = strpbrk(line, "\r\n");
        size_t n = eol ? (size_t)(eol - line) : strlen(line);
        int failed = 1;
        char* code = strstr(line, "(0x");
        if (n > 200) n = 200;
        if (code && code < line + n)
            failed = (strtoul(code + 3, NULL, 16) != 0);
        else if (strstr(line, "STATUS_SUCCESS"))
            failed = 0;
        if (failed) {
            wcsncpy_s(cause, _countof(cause),
                      L"the payload's DriverEntry returned an error: ", _TRUNCATE);
            MultiByteToWideChar(CP_ACP, 0, line, (int)n,
                                cause + wcslen(cause),
                                (int)(_countof(cause) - wcslen(cause) - 1));
        }
    }
    return cause;
}

static int run_mapper(void) {
    wchar_t exe[MAX_PATH * 2], cmd[MAX_PATH * 4];
    path_join(g_workdir, MAPPER_EXE, exe, _countof(exe));
    /* kd2 always maps "kernel-mode.sys" from its own directory; --auto keeps it
     * from waiting for a key press. */
    wchar_t drv[MAX_PATH * 2];
    path_join(g_workdir, DRIVER_IMAGE, drv, _countof(drv));
    pe_randomize_section(drv);
    _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\" --auto", exe);

    /* Its console is the only place the failing stage is named. */
    path_join(g_workdir, L"kd2.log", g_mapper_log, _countof(g_mapper_log));
    SECURITY_ATTRIBUTES sa;
    ZeroMemory(&sa, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE out = CreateFileW(g_mapper_log, GENERIC_WRITE, FILE_SHARE_READ, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    if (out != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = out;
        si.hStdError = out;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    ZeroMemory(&pi, sizeof(pi));

    BOOL started = CreateProcessW(exe, cmd, NULL, NULL, out != INVALID_HANDLE_VALUE,
                                  CREATE_NO_WINDOW, NULL, g_workdir, &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!started) {
        log_add(L"error: could not start kd2.exe (0x%08lX)", GetLastError());
        return 0;
    }
    ui_status(L"Mapping the kernel driver...");
    DWORD wait = WaitForSingleObject(pi.hProcess, MAP_TIMEOUT_MS);
    DWORD code = 0xFFFFFFFF;
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (wait != WAIT_OBJECT_0) {
        log_add(L"error: kd2.exe did not finish within %lu s",
                (unsigned long)(MAP_TIMEOUT_MS / 1000));
        return 0;
    }
    log_add(L"kd2.exe exit code: %lu", (unsigned long)code);
    if (mapper_cause()[0]) {
        log_add(L"kd2.exe cause: %s", mapper_cause());
        return 0;
    }
    return code == 0;
}

static void wait_for_driver(void) {
    ui_status(L"Verifying the mapped driver...");
    DWORD deadline = GetTickCount() + DRIVER_WAIT_MS;
    for (;;) {
        if (driver_ready()) {
            log_add(L"driver ready (Key 0x%08lX)", (unsigned long)driver_token());
            return;
        }
        if (GetTickCount() > deadline) break;
        pump();
        Sleep(400);
    }
    log_add(L"probe: Key=0x%08lX stage=%lu", (unsigned long)driver_token(),
            (unsigned long)driver_stage());
    {
        const wchar_t* why = mapper_cause();
        fail(L"The driver did not come up.\n\n"
             L"%s%s"
             L"Key published  : 0x%08lX\n"
             L"Stage          : %lu\n"
             L"BootState      : 0x%08lX\n\n"
             L"Reboot, then run this launcher once more. The mapper's full output\n"
             L"is in kd2.log beside the payload. Confirm that Memory Integrity\n"
             L"and VBS are off before trying again.",
             why[0] ? why : L"kd2.exe reported success, but no image answered.\n\n",
             why[0] ? L"\n" : L"",
             (unsigned long)driver_token(),
             (unsigned long)driver_stage(),
             (unsigned long)driver_init_status());
    }
}

/* ---------------------------------------------------------------- game ----- */

static DWORD find_process(const wchar_t* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

/* The volume serial belongs to the disk the game is installed on. Before the
 * game exists its image path is not available, so read the install folder out
 * of the Steam library list. Returns 0 when it cannot be found, which makes
 * rr_hwid skip the volume write instead of rewriting another disk. */
static wchar_t steam_game_drive(void) {
    wchar_t steam[MAX_PATH * 2];
    wchar_t roots[8][MAX_PATH * 2];
    wchar_t letter = 0;
    int nroots = 0, i;

    if (!reg_get_sz(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath",
                    steam, _countof(steam)))
        return 0;
    for (wchar_t* s = steam; *s; ++s) /* SteamPath is written with forward slashes */
        if (*s == L'/') *s = L'\\';
    wcsncpy_s(roots[nroots++], _countof(roots[0]), steam, _TRUNCATE);

    /* libraryfolders.vdf lists the other libraries. Scan for the "path" values
     * rather than parse the file: the format is one key per line. */
    {
        wchar_t vdf[MAX_PATH * 3], line[1024];
        FILE* f;
        path_join(steam, L"steamapps\\libraryfolders.vdf", vdf, _countof(vdf));
        f = _wfopen(vdf, L"r, ccs=UTF-8");
        if (f) {
            while (nroots < (int)_countof(roots) && fgetws(line, _countof(line), f)) {
                wchar_t* p = wcsstr(line, L"\"path\"");
                wchar_t* q;
                int k = 0;
                if (!p) continue;
                p += 6;
                while (*p == L' ' || *p == L'\t') ++p;
                if (*p != L'"') continue;
                ++p;
                q = wcschr(p, L'"');
                if (!q) continue;
                while (p < q && k < (int)_countof(roots[0]) - 1) {
                    if (p[0] == L'\\' && p + 1 < q && p[1] == L'\\') {
                        roots[nroots][k++] = L'\\';
                        p += 2;
                    } else {
                        roots[nroots][k++] = *p++;
                    }
                }
                roots[nroots][k] = 0;
                if (k > 1 && roots[nroots][1] == L':') ++nroots;
            }
            fclose(f);
        }
    }

    /* FindFirstFile takes a wildcard only in the last component, so walk the
     * game folders one level at a time. */
    for (i = 0; i < nroots && !letter; i++) {
        WIN32_FIND_DATAW fd;
        HANDLE h;
        wchar_t pat[MAX_PATH * 3];
        path_join(roots[i], L"steamapps\\common\\*", pat, _countof(pat));
        h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wchar_t dir[MAX_PATH * 3], folder[MAX_PATH * 3], exe[MAX_PATH * 3];
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            path_join(roots[i], L"steamapps\\common", dir, _countof(dir));
            path_join(dir, fd.cFileName, folder, _countof(folder));
            path_join(folder, GAME_EXE_NAME, exe, _countof(exe));
            if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) continue;
            if (roots[i][1] == L':') letter = roots[i][0];
            break;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return letter;
}

/* Identity and traces are handled before the game process exists: the volume
 * write needs its volume dismounted, and the trace sweep cannot delete files
 * the game holds open. Both are on by default; --no-spoof and --no-clean are
 * for a launch that must leave the machine alone. */
static void prelaunch_hygiene(const wchar_t* cmdline) {
    int do_spoof = !(cmdline && (wcsstr(cmdline, L"--no-spoof") ||
                                 wcsstr(cmdline, L"--hwid-restore")));
    int do_clean = !(cmdline && wcsstr(cmdline, L"--no-clean"));
    DWORD running = find_process(GAME_EXE_NAME);

    if (running)
        log_add(L"hygiene: %s is already running (pid %lu); the trace sweep needs "
                L"it closed and is skipped",
                GAME_EXE_NAME, (unsigned long)running);

    if (do_spoof) {
        wchar_t drive = running ? 0 : steam_game_drive();
        /* The volume write dismounts the game's drive, which invalidates every
         * handle on it - including whatever else lives there. It is opt-in for
         * that reason and because the value only matters after a reboot. */
        rr_hwid_allow_volume(g_spoof_volume);
        rr_hwid_set_volume_drive(drive);
        ui_status(L"Spoofing the machine identity...");
        if (!rr_hwid_regenerate()) {
            log_add(L"hwid: regenerate failed (%S)", rr_hwid_error());
        } else if (rr_hwid_apply()) {
            log_add(L"hwid: %S (volume drive %c:)", rr_hwid_summary(),
                    drive ? drive : L'-');
            if (drive && !g_spoof_volume)
                log_add(L"hwid: volume serial NOT written; --spoof-volume would "
                        L"dismount %c: and kill anything else on it", drive);
        } else {
            log_add(L"hwid: apply failed (%S)", rr_hwid_error());
        }
    }

    if (do_clean && !running) {
        ui_status(L"Clearing local traces...");
        rr_clean_traces();
        log_add(L"clean: %S", rr_clean_summary());
    }
}

static DWORD wait_for_game(void) {
    DWORD start = GetTickCount();
    int launched = 0;
    for (;;) {
        DWORD pid = find_process(GAME_EXE_NAME);
        if (pid) {
            if (launched) log_add(L"%s came up (pid %lu)", GAME_EXE_NAME, (unsigned long)pid);
            else log_add(L"%s is running (pid %lu)", GAME_EXE_NAME, (unsigned long)pid);
            return pid;
        }

        /* Start it through Steam rather than waiting for the user. Three
         * seconds of grace first, so a game that is already launching is not
         * started twice. */
        DWORD waited = GetTickCount() - start;
        if (g_auto_launch && !launched && waited > 3000) {
            HINSTANCE r = ShellExecuteW(NULL, L"open", L"steam://rungameid/4262460",
                                        NULL, NULL, SW_SHOWNORMAL);
            launched = 1;
            if ((INT_PTR)r > 32) {
                log_add(L"asked Steam to launch %s (steam://rungameid/4262460)", GAME_EXE_NAME);
            } else {
                log_add(L"warning: Steam launch request failed (%lld); start the game yourself",
                        (long long)(INT_PTR)r);
            }
        }

        ui_status(L"Waiting for %s ...  %lu s%s",
                  GAME_EXE_NAME, (unsigned long)(waited / 1000),
                  launched ? L"  (launch requested via Steam)" : L"");
        pump();
        Sleep(500);
    }
}

/* Same window criteria the overlay uses: a visible, non-minimized top-level
 * window owned by the game, larger than 100x100. The biggest one wins so a
 * splash or launcher window does not mask the real game window. */
typedef struct { DWORD pid; HWND best; long area; } WIN_SEARCH;

static BOOL CALLBACK find_win_cb(HWND w, LPARAM lp) {
    WIN_SEARCH* s = (WIN_SEARCH*)lp;
    DWORD pid = 0;
    RECT rc;
    GetWindowThreadProcessId(w, &pid);
    if (pid != s->pid) return TRUE;
    if (!IsWindowVisible(w) || IsIconic(w) || GetWindow(w, GW_OWNER)) return TRUE;
    if (!GetClientRect(w, &rc)) return TRUE;
    long width = rc.right - rc.left, height = rc.bottom - rc.top;
    if (width > 100 && height > 100 && width * height > s->area) {
        s->area = width * height;
        s->best = w;
    }
    return TRUE;
}

static int game_window(DWORD pid, wchar_t* title, size_t cap, int* cw, int* ch) {
    WIN_SEARCH s;
    ZeroMemory(&s, sizeof(s));
    s.pid = pid;
    EnumWindows(find_win_cb, (LPARAM)&s);
    if (!s.best) return 0;
    if (title && cap) {
        title[0] = 0;
        GetWindowTextW(s.best, title, (int)cap);
    }
    RECT rc;
    if (cw && ch && GetClientRect(s.best, &rc)) {
        *cw = (int)(rc.right - rc.left);
        *ch = (int)(rc.bottom - rc.top);
    }
    return 1;
}

static HWND game_window_hwnd(DWORD pid) {
    WIN_SEARCH s;
    ZeroMemory(&s, sizeof(s));
    s.pid = pid;
    EnumWindows(find_win_cb, (LPARAM)&s);
    return s.best;
}

/* Several processes can share the image name (a crashed copy left behind, a
 * second launcher). Selection is by the process that actually owns a window,
 * not by enumeration order. */
static int find_processes(const wchar_t* name, DWORD* pids, int max) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);
    int n = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name) == 0 && n < max)
                pids[n++] = pe.th32ProcessID;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return n;
}

/* Hold the overlay back until the game is at its main menu: first the game's
 * own window must exist, then menu_delay seconds must pass so the menu can
 * finish loading. Waiting for the process alone starts the overlay during the
 * engine's own start-up, which is what this delay exists to avoid.
 * Returns the pid that owns the game window, or 0 when it was not located. */
static DWORD wait_for_menu(void) {
    DWORD window_pid = 0;
    if (!g_menu_wait_window && g_menu_delay <= 0) {
        log_add(L"menu wait disabled");
        return 0;
    }

    if (g_menu_wait_window) {
        DWORD start = GetTickCount();
        wchar_t title[256];
        int cw = 0, ch = 0;
        for (;;) {
            DWORD pids[8];
            int np = find_processes(GAME_EXE_NAME, pids, (int)_countof(pids));
            if (np == 0)
                fail(L"%s closed before its main window appeared.", GAME_EXE_NAME);

            long best_area = 0;
            DWORD best_pid = 0;
            wchar_t best_title[256];
            best_title[0] = 0;
            int best_w = 0, best_h = 0;
            for (int i = 0; i < np; ++i) {
                wchar_t t[256];
                int w = 0, h = 0;
                if (!game_window(pids[i], t, _countof(t), &w, &h)) continue;
                long area = (long)w * h;
                if (area > best_area) {
                    best_area = area;
                    best_pid = pids[i];
                    best_w = w;
                    best_h = h;
                    wcsncpy_s(best_title, _countof(best_title), t, _TRUNCATE);
                }
            }
            if (best_pid) {
                wcsncpy_s(title, _countof(title), best_title, _TRUNCATE);
                cw = best_w;
                ch = best_h;
                window_pid = best_pid;
                log_add(L"game window \"%s\" %dx%d (pid %lu) after %lu s",
                        title, cw, ch, (unsigned long)best_pid,
                        (unsigned long)((GetTickCount() - start) / 1000));
                break;
            }
            ui_status(L"Waiting for the game window...  %lu s",
                      (unsigned long)((GetTickCount() - start) / 1000));
            pump();
            Sleep(250);
            if (GetTickCount() - start > MENU_WINDOW_TIMEOUT_MS) {
                log_add(L"warning: no game window after %lu s; continuing",
                        (unsigned long)(MENU_WINDOW_TIMEOUT_MS / 1000));
                break;
            }
        }
    }

    if (g_menu_delay > 0) {
        log_add(L"waiting %d s for the main menu", g_menu_delay);
        DWORD start = GetTickCount();
        DWORD total = (DWORD)g_menu_delay * 1000u;
        for (;;) {
            DWORD elapsed = GetTickCount() - start;
            if (elapsed >= total) break;
            if (!find_process(GAME_EXE_NAME))
                fail(L"%s closed while waiting for the main menu.", GAME_EXE_NAME);
            ui_status(L"Waiting for the main menu...  %lu s left",
                      (unsigned long)((total - elapsed + 999) / 1000));
            pump();
            Sleep(200);
        }
    }
    log_add(L"menu wait finished");
    return window_pid;
}

/* --------------------------------------------------------------- overlay --- */

typedef struct {
    HANDLE proc;
    HANDLE thread;
    DWORD  pid;
} OVERLAY;

/* Snapshot of the overlay's own status.log. The overlay appends one line per
 * 3000 ticks: "<tick> pid=<game pid> n=<players> ... status=[...]". A line with
 * n > 0 written after the launch proves the overlay attached to the game. */
typedef struct {
    int   attached;   /* a line after `since` had n > 0                    */
    DWORD game_pid;   /* game pid the overlay reported last, 0 when none   */
    int   lines;      /* lines written after `since`                       */
} OVERLAY_STATE;

static void read_overlay_status(DWORD since, OVERLAY_STATE* out) {
    ZeroMemory(out, sizeof(*out));
    wchar_t path[MAX_PATH * 2];
    const wchar_t* base = g_overlay_dir[0] ? g_overlay_dir : g_workdir;
    path_join(base, L"status.log", path, _countof(path));
    FILE* f = _wfopen(path, L"r, ccs=UTF-8");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long size = ftell(f);
    if (size <= 0) { fclose(f); return; }
    long start = size > 131072 ? size - 131072 : 0;   /* last 128 KiB */
    if (fseek(f, start, SEEK_SET) != 0) { fclose(f); return; }

    wchar_t line[512];
    int skip_partial = start > 0;
    while (fgetws(line, _countof(line), f)) {
        if (skip_partial) { skip_partial = 0; continue; }
        unsigned long t = 0, pid = 0;
        int n = 0;
        if (swscanf(line, L"%lu pid=%lu n=%d", &t, &pid, &n) != 3) continue;
        if ((DWORD)t < since) continue;
        out->lines++;
        out->game_pid = (DWORD)pid;
        if (n > 0) {
            out->attached = 1;
            break;
        }
    }
    fclose(f);
}

/* A stale runtime cache can keep pointing at a dead world, so a reattach starts
 * from a clean scan. The old file is kept for inspection. */
static void reset_overlay_state(void) {
    const wchar_t* base = g_overlay_dir[0] ? g_overlay_dir : g_workdir;
    wchar_t rt[MAX_PATH * 2], bak[MAX_PATH * 2];
    path_join(base, L"robrun_runtime.txt", rt, _countof(rt));
    path_join(base, L"robrun_runtime.bak", bak, _countof(bak));
    if (GetFileAttributesW(rt) == INVALID_FILE_ATTRIBUTES) return;
    DeleteFileW(bak);
    if (MoveFileW(rt, bak))
        log_add(L"moved robrun_runtime.txt aside for a clean rescan");
    else if (DeleteFileW(rt))
        log_add(L"deleted robrun_runtime.txt for a clean rescan");
}

static void overlay_exe_path(wchar_t* exe, size_t cap, wchar_t* dir, size_t dircap) {
    if (g_overlay_override[0]) {
        wcsncpy_s(exe, cap, g_overlay_override, _TRUNCATE);
        wcsncpy_s(dir, dircap, g_overlay_override, _TRUNCATE);
        wchar_t* s = wcsrchr(dir, L'\\');
        if (s) *s = 0;
        return;
    }
    path_join(g_workdir, OVERLAY_EXE, exe, cap);
    wcsncpy_s(dir, dircap, g_workdir, _TRUNCATE);
}

/* Start one overlay instance. Returns 1 when it is still running after the
 * start-up grace period; a fast exit is reported as a failure because retrying
 * cannot fix a missing WebView2 Runtime or a broken payload. */
static int launch_overlay(OVERLAY* ov) {
    wchar_t exe[MAX_PATH * 2], dir[MAX_PATH * 2], run_dir[MAX_PATH * 2], cmd[MAX_PATH * 4];
    overlay_exe_path(exe, _countof(exe), dir, _countof(dir));
    wcsncpy_s(run_dir, _countof(run_dir), dir, _TRUNCATE);

    /* Give the overlay a random benign name and run it from %TEMP%, so neither
     * its name nor its path points at the tool folder. WebView2Loader.dll and
     * CoreRR.cfg travel with it; status.log and the runtime cache then live in
     * the same temp folder, which is where the launcher reads them from. */
    if (g_masquerade && !g_overlay_override[0]) {
        wchar_t track[MAX_PATH * 2], dest[MAX_PATH * 2], name[64], tmp[MAX_PATH * 2];
        temp_dir(tmp, _countof(tmp));
        path_join(g_workdir, L"masq_overlay.txt", track, _countof(track));
        masq_remove_previous(track);
        masq_pick_name(name, _countof(name));
        _snwprintf_s(dest, _countof(dest), _TRUNCATE, L"%s\\%s.exe", tmp, name);
        /* Replace any previous copy: a leftover file from an earlier run made
         * the masquerade silently run a stale overlay. If it is locked by a
         * still-running overlay, pick a different name instead. */
        if (!CopyFileW(exe, dest, TRUE)) {
            DeleteFileW(dest);
            if (!CopyFileW(exe, dest, TRUE)) {
                masq_pick_name(name, _countof(name));
                _snwprintf_s(dest, _countof(dest), _TRUNCATE, L"%s\\%s.exe", tmp, name);
                CopyFileW(exe, dest, TRUE);
            }
        }
        if (GetFileAttributesW(dest) != INVALID_FILE_ATTRIBUTES) {
            wchar_t src[MAX_PATH * 2], dst[MAX_PATH * 2];
            path_join(dir, L"WebView2Loader.dll", src, _countof(src));
            path_join(tmp, L"WebView2Loader.dll", dst, _countof(dst));
            CopyFileW(src, dst, FALSE);
            path_join(dir, L"CoreRR.cfg", src, _countof(src));
            path_join(tmp, L"CoreRR.cfg", dst, _countof(dst));
            if (GetFileAttributesW(dst) == INVALID_FILE_ATTRIBUTES)
                CopyFileW(src, dst, FALSE);

            /* Carry the resolved runtime cache into the temp folder too. Without
             * it the overlay starts a cold class/world discovery, which blocks
             * its read thread before the first snapshot and looks like "waiting
             * for game data" for minutes. The overlay validates every cached
             * pointer, so a stale file is safe: it is simply discarded. */
            path_join(dir, L"robrun_runtime.txt", src, _countof(src));
            path_join(tmp, L"robrun_runtime.txt", dst, _countof(dst));
            CopyFileW(src, dst, FALSE);
            path_join(dir, L"robrun_chain.txt", src, _countof(src));
            path_join(tmp, L"robrun_chain.txt", dst, _countof(dst));
            CopyFileW(src, dst, FALSE);

            masq_write_track(track, dest);
            wcsncpy_s(exe, _countof(exe), dest, _TRUNCATE);
            wcsncpy_s(run_dir, _countof(run_dir), tmp, _TRUNCATE);
            log_add(L"overlay runs as %s.exe in %s", name, tmp);
        } else {
            log_add(L"warning: overlay masquerade copy failed (0x%08lX)", GetLastError());
        }
    }
    wcsncpy_s(g_overlay_dir, _countof(g_overlay_dir), run_dir, _TRUNCATE);

    if (g_expected_pid)
        _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\" --pid %lu", exe,
                     (unsigned long)g_expected_pid);
    else
        _snwprintf_s(cmd, _countof(cmd), _TRUNCATE, L"\"%s\"", exe);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    ZeroMemory(&pi, sizeof(pi));

    ui_status(L"Starting the overlay...");
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, run_dir, &si, &pi)) {
        fail(L"Could not start the overlay (0x%08lX).\n\nPath:\n%s",
             GetLastError(), exe);
    }

    /* The overlay runs until the game exits or End is pressed. Exiting within a
     * couple of seconds means it failed to initialize (for example a missing
     * WebView2 Runtime), so report the exit code instead of closing silently. */
    DWORD wait = WaitForSingleObject(pi.hProcess, 2500);
    if (wait == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        fail(L"The overlay exited immediately (code %lu).\n\n"
             L"Check that the WebView2 Runtime is installed and that WebView2Loader.dll\n"
             L"is beside the overlay:\n%s",
             (unsigned long)code, exe);
    }

    ov->proc = pi.hProcess;
    ov->thread = pi.hThread;
    ov->pid = pi.dwProcessId;
    log_add(L"overlay started (pid %lu)", (unsigned long)ov->pid);
    return 1;
}

/* True when the game has a visible, non-minimized window. A minimized game or
 * one that has not created its window yet cannot show overlay data, so a
 * restart there would only churn. */
static int game_visible(DWORD pid) {
    if (pid) {
        HWND gw = game_window_hwnd(pid);
        if (gw && !IsIconic(gw)) return 1;
    }
    DWORD pids[8];
    int np = find_processes(GAME_EXE_NAME, pids, (int)_countof(pids));
    for (int i = 0; i < np; ++i) {
        HWND gw = game_window_hwnd(pids[i]);
        if (gw && !IsIconic(gw)) return 1;
    }
    return 0;
}

/* Watch the overlay after start-up. An in-match game that the overlay cannot
 * attach to is the case this exists for: rather than leaving "Waiting for game"
 * on screen for minutes, restart the overlay, which reruns discovery with a
 * clean runtime cache. */
static void supervise_overlay(DWORD expected_game_pid) {
    int attempts = 0;
    int hold_logged = 0;
    for (;;) {
        OVERLAY ov;
        if (!launch_overlay(&ov)) return;   /* fail() already reported it */

        DWORD launched = GetTickCount();
        OVERLAY_STATE st;
        int attached = 0;
        int exited = 0;

        for (;;) {
            DWORD elapsed = GetTickCount() - launched;
            read_overlay_status(launched, &st);
            if (st.attached) { attached = 1; break; }
            if (WaitForSingleObject(ov.proc, 0) == WAIT_OBJECT_0) { exited = 1; break; }
            if (elapsed >= (DWORD)g_attach_timeout * 1000u) {
                if (!game_visible(expected_game_pid)) {
                    if (!hold_logged) {
                        log_add(L"game window minimized or absent; holding the reattach");
                        hold_logged = 1;
                    }
                    launched = GetTickCount();
                    pump();
                    Sleep(500);
                    continue;
                }
                break;
            }
            ui_status(L"Overlay started. Waiting for game data...  %lu s",
                      (unsigned long)(elapsed / 1000));
            pump();
            Sleep(500);
        }

        if (attached) {
            log_add(L"overlay attached (game pid %lu)", (unsigned long)st.game_pid);
            if (expected_game_pid && st.game_pid && st.game_pid != expected_game_pid)
                log_add(L"warning: overlay attached to pid %lu, window owner is %lu",
                        (unsigned long)st.game_pid, (unsigned long)expected_game_pid);
            ui_status(L"Overlay attached.  F1 = menu, Insert = overlay on/off, End = quit.");
            CloseHandle(ov.thread);
            CloseHandle(ov.proc);
            Sleep(800);
            return;
        }

        /* A missing game is not something a restart can fix. */
        {
            DWORD pids[8];
            if (find_processes(GAME_EXE_NAME, pids, (int)_countof(pids)) == 0) {
                log_add(L"game exited; leaving the overlay alone");
                CloseHandle(ov.thread);
                CloseHandle(ov.proc);
                return;
            }
        }

        if (attempts >= g_reattach_attempts) {
            log_add(L"overlay did not attach after %d attempt(s); leaving it running%s",
                    attempts + 1, exited ? L" (last instance had exited)" : L"");
            ui_status(L"Overlay is running but has not found game data. See aio.log.");
            CloseHandle(ov.thread);
            CloseHandle(ov.proc);
            Sleep(2500);
            return;
        }

        ++attempts;
        log_add(L"no game data after %lu s; reattaching (%d/%d)%s%s",
                (unsigned long)((GetTickCount() - launched) / 1000),
                attempts, g_reattach_attempts,
                exited ? L", overlay had exited" : L"",
                (st.game_pid && expected_game_pid && st.game_pid != expected_game_pid)
                    ? L", attached to a different pid" : L"");
        if (!exited) {
            TerminateProcess(ov.proc, 1);
            WaitForSingleObject(ov.proc, 5000);
        }
        CloseHandle(ov.thread);
        CloseHandle(ov.proc);
        reset_overlay_state();
        ui_status(L"Reattaching the overlay...");
        pump();
        Sleep(1500);
    }
}

/* ----------------------------------------------------------------- main ---- */

/* Read an optional "--name <path>" argument. Quoted paths are accepted so a
 * folder with spaces works. Returns 1 when a non-empty path was parsed. */
static int parse_path_arg(const wchar_t* cmdline, const wchar_t* name,
                          wchar_t* out, size_t cap) {
    if (!cmdline) return 0;
    const wchar_t* p = wcsstr(cmdline, name);
    if (!p) return 0;
    p += wcslen(name);
    while (*p == L' ' || *p == L'\t') ++p;
    wchar_t quote = 0;
    if (*p == L'"' || *p == L'\'') { quote = *p; ++p; }
    size_t i = 0;
    while (*p && i + 1 < cap) {
        if (quote) {
            if (*p == quote) break;
        } else if (*p == L' ' || *p == L'\t') {
            break;
        }
        out[i++] = *p++;
    }
    out[i] = 0;
    return i > 0;
}

/* -------------------------------------------------------------- posture ---- */

/* --verify answers "which evasion layers are actually live on this machine",
 * not "the launcher started". Every line is read from the machine at run time;
 * nothing echoes a setting back as if it were a fact. Read-only: no driver
 * map, no game launch, no write. Output goes to aio.log and to the parent
 * console when one is attached, so a run can be captured from a terminal. */

static HANDLE g_console = NULL;

static void post(const wchar_t* fmt, ...) {
    va_list ap;
    wchar_t buf[600];
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    log_add(L"%s", buf);
    if (g_console) {
        DWORD wrote = 0;
        WriteConsoleW(g_console, buf, (DWORD)wcslen(buf), &wrote, NULL);
        WriteConsoleW(g_console, L"\r\n", 2, &wrote, NULL);
    }
}

/* NtCreateFile, resolved at run time so the launcher does not link ntdll. */
typedef NTSTATUS (NTAPI *pfn_ntcreatefile)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                           PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG,
                                           ULONG, ULONG, ULONG, PVOID, ULONG);

/* Open an NT path directly. Used to prove a name is ABSENT, so a failure is the
 * expected answer and the status is what gets reported. */
static NTSTATUS nt_open(const wchar_t* path, HANDLE* out) {
    HMODULE nd = GetModuleHandleW(L"ntdll.dll");
    pfn_ntcreatefile pCF = nd ? (pfn_ntcreatefile)GetProcAddress(nd, "NtCreateFile") : NULL;
    wchar_t copy[80];
    UNICODE_STRING un;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK ios;

    *out = NULL;
    if (!pCF) return (NTSTATUS)0xC0000002L;   /* STATUS_NOT_IMPLEMENTED */
    wcsncpy_s(copy, _countof(copy), path, _TRUNCATE);
    un.Buffer = copy;
    un.Length = (USHORT)(wcslen(copy) * sizeof(wchar_t));
    un.MaximumLength = (USHORT)(un.Length + sizeof(wchar_t));
    InitializeObjectAttributes(&oa, &un, 0, NULL, NULL);
    return pCF(out, GENERIC_READ | GENERIC_WRITE, &oa, &ios, NULL, 0,
               FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, 0, NULL, 0);
}

/* One "key=value" line out of a small ini-style file. Returns 1 when found. */
static int ini_str(const wchar_t* path, const char* key, wchar_t* out, size_t cap) {
    FILE* f = _wfopen(path, L"r");
    char line[256];
    size_t klen = strlen(key);
    out[0] = 0;
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, klen) != 0 || line[klen] != '=') continue;
        char* v = line + klen + 1;
        char* e = strpbrk(v, "\r\n");
        if (e) *e = 0;
        if (MultiByteToWideChar(CP_ACP, 0, v, -1, out, (int)cap) <= 0) {
            out[0] = 0;
            fclose(f);
            return 0;
        }
        fclose(f);
        return out[0] != 0;
    }
    fclose(f);
    return 0;
}

/* The legacy device leaf to probe for absence. Returns 1 when a value exists,
 * 0 when the key or value is absent: an older build wrote it, the mailbox
 * build does not, so a value here means an earlier image is still resident
 * this boot and the probe below is worth running. */
static int posture_leaf(wchar_t* out, size_t cap) {
    HKEY hk = NULL;
    wchar_t buf[24] = { 0 };
    DWORD sz = (DWORD)(sizeof(buf) - sizeof(wchar_t)), ty = 0;
    int found = 0;

    out[0] = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\KpPod", 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return 0;
    if (RegQueryValueExW(hk, L"Dev", NULL, &ty, (LPBYTE)buf, &sz) == ERROR_SUCCESS &&
        ty == REG_SZ && buf[0]) {
        wcsncpy_s(out, cap, buf, _TRUNCATE);
        found = 1;
    }
    RegCloseKey(hk);
    return found;
}

/* Membership of BUILTIN\Administrators, evaluated on the current token.
 *
 * TokenElevation answers "is this token elevated", which a filtered token can
 * satisfy while the Administrators SID is deny-only - the state where the map
 * then fails with a bare access-denied. Checking the group's enabled bit is the
 * condition that actually decides whether SeLoadDriverPrivilege and the kernel
 * writes will be permitted. */
static int is_admin_member(void) {
    SID_IDENTIFIER_AUTHORITY nt = { SECURITY_NT_AUTHORITY };
    PSID admins = NULL;
    BOOL member = FALSE;
    int result = 0;

    if (!AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins))
        return 0;
    if (CheckTokenMembership(NULL, admins, &member) && member)
        result = 1;
    FreeSid(admins);
    return result;
}

static void posture_report(void) {
    int admin = 0;
    wchar_t path[MAX_PATH * 2];
    wchar_t leaf[24];
    wchar_t cur[80], saved[80];
    char hex[65];
    HANDLE h;
    NTSTATUS st;

    if (AttachConsole(ATTACH_PARENT_PROCESS))
        g_console = GetStdHandle(STD_OUTPUT_HANDLE);

    /* Membership of BUILTIN\Administrators, not TokenElevation. A filtered
     * token can report "elevated" while the Administrators SID is deny-only,
     * which is the state where the map fails with a bare access-denied. */
    admin = is_admin_member();

    post(L"---- posture ----");
    post(L"folder      : %s", g_workdir);
    post(L"elevation   : %s", admin ? L"administrator" : L"NOT elevated - the map will fail");

    /* The embedded driver is what the mapper will map. Hashing the payload
     * folder instead reported a stale copy left by an earlier run, which is
     * exactly the case a build check exists to catch. */
    {
        HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(AIO_RCDATA_DRIVER), RT_RCDATA);
        HGLOBAL glob = res ? LoadResource(NULL, res) : NULL;
        void* data = glob ? LockResource(glob) : NULL;
        DWORD size = res ? SizeofResource(NULL, res) : 0;
        if (!sha256_mem(data, size, hex))
            post(L"driver image: embedded resource unreadable");
        else
            post(L"driver image: %hs (%lu bytes)%s", hex, (unsigned long)size,
                 _stricmp(hex, KNOWN_BAD_SHA256) == 0
                     ? L"  REJECTED: 0x50 crash build" : L"");
    }

    /* Mapped state, then the two absences this design depends on. The image
     * creates no device and no DOS link, so both names must fail to open: a
     * success means an older image with an object namespace is still resident
     * this boot and is the thing a detector can enumerate. */
    if (!driver_token()) {
        post(L"driver      : not mapped (no session key published)");
    } else if (!driver_proto() ||
               (driver_boot_id() && current_boot_id() &&
                driver_boot_id() != current_boot_id())) {
        /* The value survives reboots and nothing clears it. Reporting it as a
         * live image is the failure that made every command report "no
         * backend" for a whole boot, so it is named as stale. */
        post(L"driver      : STALE  key 0x%08lX, proto %lu, BootId %lu "
             L"(this boot is %lu), stage %lu - leftover values from an older "
             L"build, not a live image; the mapper will run over them",
             (unsigned long)driver_token(), (unsigned long)driver_proto(),
             (unsigned long)driver_boot_id(), (unsigned long)current_boot_id(),
             (unsigned long)driver_stage());
    } else {
        post(L"driver      : live, key 0x%08lX, proto %lu, stage %lu, "
             L"boot state 0x%08lX",
             (unsigned long)driver_token(), (unsigned long)driver_proto(),
             (unsigned long)driver_stage(), (unsigned long)driver_init_status());
        /* Stage is a fact, not a setting: 2 = the worker exists, 3 = it has
         * answered a request. A published client with stage 2 means the
         * handshake never completed, which is the difference between "mapped"
         * and "working". */
        {
            DWORD client = 0;
            reg_dword(L"SYSTEM\\KpPod", L"ClientPid", &client);
            if (!client)
                post(L"client      : none attached (stage 2 is expected here)");
            else if (driver_stage() >= 3)
                post(L"client      : attached (pid %lu), serving",
                     (unsigned long)client);
            else
                post(L"client      : attached (pid %lu) but stage %lu - the "
                     L"handshake did not complete",
                     (unsigned long)client, (unsigned long)driver_stage());
        }
    }
    /* Object-namespace absence. The mailbox driver creates nothing, so the
     * only name that can exist is one an OLDER build left behind; Dev holds
     * that name when such an image is resident this boot. */
    if (!posture_leaf(leaf, _countof(leaf))) {
        post(L"device obj  : absent - no legacy leaf, nothing created");
        post(L"dos link    : absent - no legacy leaf, nothing created");
    } else {
        post(L"legacy leaf : %s (written by an older build)", leaf);
        _snwprintf_s(path, _countof(path), _TRUNCATE, L"\\Device\\%s", leaf);
        h = NULL;
        st = nt_open(path, &h);
        if (h) {
            CloseHandle(h);
            post(L"device obj  : PRESENT - an older image with a device is resident");
        } else {
            post(L"device obj  : absent (0x%08lX) - mailbox transport", (unsigned long)st);
        }
        _snwprintf_s(path, _countof(path), _TRUNCATE, L"\\??\\%s", leaf);
        h = NULL;
        st = nt_open(path, &h);
        if (h) {
            CloseHandle(h);
            post(L"dos link    : PRESENT - an older image is still resident");
        } else {
            post(L"dos link    : absent (0x%08lX)", (unsigned long)st);
        }
    }

    /* The overlay this build will run is the embedded one: --verify returns
     * before extraction, so a payload-folder check would report MISSING on a
     * perfectly good build. Hash the resource, then note the extracted copy
     * separately because that is the file the game actually gets. */
    {
        HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(AIO_RCDATA_OVERLAY), RT_RCDATA);
        HGLOBAL glob = res ? LoadResource(NULL, res) : NULL;
        void* data = glob ? LockResource(glob) : NULL;
        DWORD size = res ? SizeofResource(NULL, res) : 0;
        if (!sha256_mem(data, size, hex))
            post(L"overlay     : embedded resource unreadable");
        else
            post(L"overlay     : %hs (%lu bytes embedded)", hex, (unsigned long)size);
    }
    path_join(g_workdir, OVERLAY_EXE, path, _countof(path));
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
        post(L"overlay exe : not extracted yet (written on a real run)");
    else if (sha256_file(path, hex))
        post(L"overlay exe : %hs", hex);
    path_join(g_workdir, L"CoreRR.cfg", path, _countof(path));
    ini_str(path, "stream_proof", cur, _countof(cur));
    post(L"capture     : %s", cur[0] == L'0' ? L"stream_proof=0, overlay IS captured"
                                            : L"stream_proof on, WDA_EXCLUDEFROMCAPTURE");

    /* Identity: the undo record is the only proof of what the machine started
     * as. rr_hwid writes it beside the executable that applied the spoof, which
     * is the launcher, not the payload folder - so both are checked. Looking
     * only in the payload folder reported "no undo record" while the machine
     * was still spoofed, which is the one wrong answer that matters here. */
    reg_get_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid",
               cur, _countof(cur));
    {
        wchar_t exedir[MAX_PATH * 2];
        exe_dir(exedir, _countof(exedir));
        path_join(exedir, L"hwid_orig.ini", path, _countof(path));
        if (!ini_str(path, "guid", saved, _countof(saved))) {
            path_join(g_workdir, L"hwid_orig.ini", path, _countof(path));
            if (!ini_str(path, "guid", saved, _countof(saved)))
                saved[0] = 0;
        }
    }
    if (!saved[0])
        post(L"identity    : no hwid_orig.ini - nothing spoofed, no undo record");
    else if (!_wcsicmp(cur, saved))
        post(L"identity    : restored (MachineGuid matches the saved original)");
    else
        post(L"identity    : SPOOFED  now %s  original %s", cur, saved);

    /* EOS device id: the value a device ban follows. */
    {
        wchar_t low[MAX_PATH] = L"";
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", low, _countof(low));
        if (n && n < _countof(low)) {
            path_join(low, L"Epic Games\\Epic Online Services\\MainService\\startup-config.json",
                      path, _countof(path));
            post(L"eos device  : %s",
                 GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES
                     ? L"absent (wiped)" : L"present - device id still on disk");
        }
    }

    /* The two facts that decide whether a map is even possible. */
    check_virtualization(1, 1);

    {
        DWORD g = find_process(GAME_EXE_NAME);
        post(L"game        : %s", g ? L"running - close it before mapping" : L"not running");
    }
    post(L"masquerade  : %d (%s)", g_masquerade,
         g_masquerade ? L"%TEMP% copy, needs a Defender exclusion"
                      : L"in place, no %TEMP% copy");
    post(L"wipe mode   : %d", g_wipe_mode);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, LPWSTR cmdline, int show) {
    (void)prev;
    (void)show;

    int ignore_vbs = cmdline && wcsstr(cmdline, L"--ignore-vbs");
    /* --selftest extracts the payload and reports the VBS state, then exits
     * without mapping a driver or waiting for the game. Useful after a rebuild. */
    int selftest = cmdline && wcsstr(cmdline, L"--selftest");
    /* --verify reports which evasion layers are live on this machine and exits.
     * Read-only: it maps nothing, starts nothing and writes nothing. */
    int verify = cmdline && wcsstr(cmdline, L"--verify");
    g_verify_only = verify;
    wchar_t payload_arg[MAX_PATH * 2];
    int has_payload_arg = parse_path_arg(cmdline, L"--payload", payload_arg,
                                         _countof(payload_arg));
    parse_path_arg(cmdline, L"--overlay", g_overlay_override,
                   _countof(g_overlay_override));

    /* --dry-run exercises detection and timing without a driver or an overlay:
     * useful to tune menu_delay without touching the kernel. */
    int dry_run = cmdline && wcsstr(cmdline, L"--dry-run");
    /* --no-map skips mapping but still starts the overlay (diagnostics). */
    int no_map = cmdline && wcsstr(cmdline, L"--no-map");

    /* Settings are needed before the masquerade decision, and --ini lets the
     * renamed copy read the original ini. */
    parse_path_arg(cmdline, L"--ini", g_ini_path, _countof(g_ini_path));
    load_launcher_ini();

    /* --wipe-id drops the per-identity files and prefs, for the first launch on
     * a new account. Off unless asked, because it also clears game settings. */
    if (cmdline && wcsstr(cmdline, L"--wipe-id")) g_wipe_mode = 2;
    if (cmdline && wcsstr(cmdline, L"--no-wipe")) g_wipe_mode = 0;
    /* The wipe itself runs later, once the payload log exists, so its findings
     * reach aio.log instead of being dropped. */

    int masq_child = cmdline && wcsstr(cmdline, L"--masq");

    /* Opt-in only. See rr_hwid_allow_volume for why this is not the default. */
    g_spoof_volume = cmdline && wcsstr(cmdline, L"--spoof-volume");

    /* The payload folder is needed before the masquerade decision, because the
     * %TEMP% copy must be told where the extracted files live. */
    if (has_payload_arg)
        use_workdir(payload_arg);
    else
        choose_workdir();

    /* A masquerade copy would relaunch this process and lose the report, so
     * --verify never takes that path. */
    if (g_masquerade && !masq_child && !selftest && !verify) {
        if (spawn_masquerade(cmdline)) return 0;
    }

    /* GetLastError must be read before anything else runs: log_add and the
     * other startup calls overwrite it, which turned the single-instance check
     * into a coin flip.
     *
     * --verify takes no mutex at all. It maps nothing and starts nothing, so
     * there is no second instance to collide with - and refusing to report
     * because a launcher happens to be running is the one time the report is
     * most useful (something is already mapped). */
    SetLastError(0);
    HANDLE single = verify ? NULL : CreateMutexW(NULL, TRUE, L"Global\\RobRunAIO");
    DWORD mtxErr = GetLastError();
    if (single && mtxErr == ERROR_ALREADY_EXISTS) {
        CloseHandle(single);
        MessageBoxW(NULL, L"Felonious Funnery is already running.", L"Felonious Funnery",
                    MB_ICONINFORMATION | MB_OK);
        return 0;
    }

    {
        wchar_t title[64];
        if (masq_child) {
            exe_base_name(title, _countof(title));
        } else {
            wcsncpy_s(title, _countof(title), L"Felonious Funnery  \u2014  Rob Run", _TRUNCATE);
        }
        create_window(inst, title);
    }
    log_add(L"Felonious Funnery  \u2014  Rob Run%s",
            selftest ? L" (selftest)" : (verify ? L" (verify)" : L""));

    /* The posture report is the whole point of --verify: it must not run the
     * mapper or touch the game, so it exits here. */
    if (verify) {
        posture_report();
        return 0;
    }

    /* Run after the payload folder exists so the findings land in aio.log. */
    check_virtualization(ignore_vbs, selftest);

    /* Ordering gate. The driver has to be live before the game's first
     * identity read, and the overlay attaches to a process that has already
     * initialised if the game came up first. Refuse instead of mapping late and
     * failing at attach with an unrelated-looking error. */
    if (!selftest && !dry_run) {
        DWORD early = find_process(GAME_EXE_NAME);
        if (early) {
            if (cmdline && wcsstr(cmdline, L"--allow-late"))
                log_add(L"WARNING: %s already running (pid %lu); --allow-late given",
                        GAME_EXE_NAME, (unsigned long)early);
            else
                fail(L"%s is already running (pid %lu).\n\n"
                     L"Close the game, then start this launcher first. The driver has\n"
                     L"to be mapped before the game starts, or the identity layer and\n"
                     L"the overlay attach both run too late.\n\n"
                     L"--allow-late skips this check.",
                     GAME_EXE_NAME, (unsigned long)early);
        }
    }

    log_add(L"settings: menu_delay=%d menu_wait_window=%d attach_timeout=%d "
            L"reattach_attempts=%d hide_launcher=%d masquerade=%d wipe_mode=%d",
            g_menu_delay, g_menu_wait_window, g_attach_timeout,
            g_reattach_attempts, g_hide_launcher, g_masquerade, g_wipe_mode);
    /* Read but unsupported: say so here, the first point a log file exists. */
    if (g_hide_launcher)
        log_add(L"hide_launcher=1 ignored: the mailbox transport has no "
                L"process-list operation, so the launcher stays visible");


    if (g_wipe_mode) {
        wipe_identity(g_wipe_mode >= 2);
        ui_status(L"Cleared the previous identity.");
    }

    /* --hwid-restore is terminal. Falling through used to run
     * prelaunch_hygiene, which spoofs again immediately, so the restore was
     * undone before the process exited - and auto_launch then started the
     * game with a fresh identity. Neither is what "restore" means. */
    if (cmdline && wcsstr(cmdline, L"--hwid-restore")) {
        int ok = rr_hwid_restore();
        log_add(ok ? L"hwid: originals restored; a volume serial lands after a reboot"
                   : L"hwid: restore failed (%S)", ok ? L"" : rr_hwid_error());
        if (ok)
            ui_status(L"Identity restored. Reboot for the volume serial.");
        else
            ui_status(L"Restore failed. See the log.");
        Sleep(ok ? 1500 : 4000);
        return ok ? 0 : 1;
    }
    /* Menu-wait settings: ini first, then command-line overrides. */
    {
        int v = 0;
        if (parse_int_arg(cmdline, L"--menu-delay", &v)) {
            g_menu_delay = v;
            log_add(L"--menu-delay %d", v);
        }
        if (cmdline && wcsstr(cmdline, L"--no-menu-wait")) {
            g_menu_delay = 0;
            g_menu_wait_window = 0;
            log_add(L"--no-menu-wait");
        }
        if (parse_int_arg(cmdline, L"--attach-timeout", &v)) {
            g_attach_timeout = (v < 5) ? 5 : v;
            log_add(L"--attach-timeout %d", g_attach_timeout);
        }
        if (parse_int_arg(cmdline, L"--reattach-attempts", &v)) {
            g_reattach_attempts = (v < 0) ? 0 : (v > 10 ? 10 : v);
            log_add(L"--reattach-attempts %d", g_reattach_attempts);
        }
    }

    ui_status(L"Extracting payload...");
    int ok = extract_resource(AIO_RCDATA_KD2, MAPPER_EXE) &&
             extract_resource(AIO_RCDATA_DRIVER, DRIVER_IMAGE) &&
             extract_resource(AIO_RCDATA_OVERLAY, OVERLAY_EXE) &&
             extract_resource(AIO_RCDATA_WEBVIEW2, WV2_LOADER);
    if (!ok)
        fail(L"The payload could not be extracted.\n\nFolder:\n%s", g_workdir);

    {
        wchar_t image[MAX_PATH * 2];
        char hex[65];
        path_join(g_workdir, DRIVER_IMAGE, image, _countof(image));
        if (sha256_file(image, hex)) {
            log_add(L"%s SHA256 %hs", DRIVER_IMAGE, hex);
            if (_stricmp(hex, KNOWN_BAD_SHA256) == 0)
                fail(L"The driver image is the build associated with the\n"
                     L"2026-11-07 0x50 crash.\n\n"
                     L"%s\n\nRebuild and redeploy the driver before mapping.",
                     image);
        } else {
            log_add(L"warning: could not hash the driver image");
        }
    }

    if (selftest) {
        log_add(L"SELFTEST OK");
        ui_status(L"Selftest passed. Payload is ready.");
        Sleep(600);
        return 0;
    }

    if (dry_run || no_map) {
        log_add(L"%s: skipping driver mapping",
                dry_run ? L"dry run" : L"--no-map");
    } else if (driver_ready()) {
        log_add(L"driver is already mapped in this session; skipping kd2.exe");
        ui_status(L"Driver already mapped.");
    } else if (driver_proto() && driver_stage() >= 1 && driver_stage() < 2 &&
               (!current_boot_id() || driver_boot_id() == current_boot_id())) {
        /* A Key from THIS boot is published but Stage is below 2: the image
         * initialised and stopped short of its worker. A second copy would add
         * a second worker on the same registry, so skip it and let
         * wait_for_driver() report the stage it stalled at.
         *
         * A key from an earlier boot fails this test and falls through to the
         * mapper below, which is what must happen: nothing clears the registry
         * value, so skipping on it would leave the machine with no backend. */
        log_add(L"driver key published but stage %lu is below 2 (worker not "
                L"running); skipping kd2.exe", (unsigned long)driver_stage());
        ui_status(L"Driver is initialising.");
    } else {
        if (!run_mapper()) {
            /* A failed mapper run is not fatal when an image is already live
             * from an earlier launch: the published Key and Stage matter. */
            if (!driver_ready()) {
                const wchar_t* why = mapper_cause();
                fail(L"Driver mapping failed.\n\n"
                     L"%s"
                     L"Check that:\n"
                     L"  - VBS, Memory Integrity and Hyper-V are disabled\n"
                     L"  - no previous mapping is stuck (reboot if unsure)\n\n"
                     L"The mapper's full output is in kd2.log beside the payload.",
                     why[0] ? why : L"kd2.exe returned a non-zero exit code.\n\n");
            }
            log_add(L"warning: mapper failed but the driver is live; continuing");
        }
    }

    if (!dry_run && !no_map) {
        wait_for_driver();
        /* The image is in kernel memory with its imports resolved, so neither
         * the mapper nor the .sys on disk is needed any more. Both are the
         * artefacts a disk scan finds, and neither can be deleted while the
         * map is still being attempted - hence here, after it succeeded. */
        if (driver_ready()) {
            wchar_t gone[MAX_PATH * 2];
            path_join(g_workdir, DRIVER_IMAGE, gone, _countof(gone));
            if (DeleteFileW(gone))
                log_add(L"removed %s from disk (image already mapped)", DRIVER_IMAGE);
            else
                log_add(L"warning: could not remove %s (0x%08lX)", DRIVER_IMAGE,
                        GetLastError());
            path_join(g_workdir, MAPPER_EXE, gone, _countof(gone));
            if (DeleteFileW(gone))
                log_add(L"removed %s from disk", MAPPER_EXE);
            else
                log_add(L"warning: could not remove %s (0x%08lX)", MAPPER_EXE,
                        GetLastError());
        }
    }
    if (!dry_run) prelaunch_hygiene(cmdline);
    wait_for_game();
    DWORD window_pid = wait_for_menu();

    if (dry_run) {
        log_add(L"DRY RUN OK");
        ui_status(L"Dry run finished: detection and menu timing verified.");
        Sleep(500);
        return 0;
    }

    g_expected_pid = window_pid;
    supervise_overlay(window_pid);
    log_add(L"done");
    return 0;
}

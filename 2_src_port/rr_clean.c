/* rr_clean.c - trace removal (usermode only).
 *
 * Contract lives in rr_clean.h. Only identity-bearing footprints are removed:
 *
 *   Unity PlayerPrefs  -> HKCU\Software\Kefir\ROB RUN
 *   Unity quality      -> HKCU\Software\Unity\UnityGraphicsQuality (value only,
 *                         and only when it is the key's sole content)
 *   DevToDev analytics -> LocalLow\Kefir\ROB RUN (current AND previous device ids)
 *   Unity analytics    -> LocalLow\Unity\Kefir_ROB RUN, LocalLow\Unity\Analytics
 *                         (that subtree only; LocalLow\Unity is shared)
 *   EOS device id      -> Local\Epic Games\Epic Online Services (whole subtree:
 *                         MainService\startup-config.json holds machine.id) and
 *                         Local\Epic Games\EOSOverlay
 *   Legacy EOS homes   -> %USERPROFILE%\EpicOnlineServices, Epic Online Services
 *   Sentry             -> %USERPROFILE%\Sentry, *.installation files
 *   Unity installer    -> %USERPROFILE%\.installation
 *   Steam cloud        -> userdata\<account>\4262460
 *   Temp               -> Local\Temp\Kefir
 *   Prefetch           -> this title's and this tool's own *.pf entries
 *
 * Shared parents are left in place: LocalLow\Kefir, HKCU\Software\Kefir,
 * LocalLow\Unity, HKCU\Software\Unity, the Epic Games store and the user's
 * Epic launcher are other software's data, and %USERPROFILE%\AppData\LocalLow
 * itself is never removed. No other application's temp or prefetch data is
 * touched.
 *
 * Every delete is best effort: a locked file is a failure count, never an
 * abort, because a partly-cleaned machine is still better than none.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "rr_clean.h"

#define CL_BUF          1024
#define CL_MAX_ROOTS    8
#define CL_MAX_ENTRIES  20000

static const WCHAR k_steam_app_id[] = L"4262460";

static int  g_removed = 0;
static int  g_failed  = 0;
static int  g_missing = 0;
static char g_summary[192] = "";

const char* rr_clean_error(void) { return ""; }
const char* rr_clean_summary(void) { return g_summary; }

static int elevated(void) {
    HANDLE tok = NULL;
    TOKEN_ELEVATION el = { 0 };
    DWORD got = 0;
    int admin = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenElevation, &el, sizeof el, &got))
            admin = el.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return admin;
}

/* dir + "\" + name into out; either part may be empty. */
static void join_path(WCHAR* out, size_t cap, const WCHAR* dir, const WCHAR* name) {
    size_t n;
    if (cap == 0) return;
    out[0] = 0;
    if (!dir || !dir[0]) return;
    wcsncpy(out, dir, cap - 1);
    out[cap - 1] = 0;
    n = wcslen(out);
    if (n && out[n - 1] != L'\\' && out[n - 1] != L'/') {
        if (n + 1 >= cap) return;
        out[n++] = L'\\';
        out[n] = 0;
    }
    if (name && name[0]) wcsncat(out, name, cap - n - 1);
}

static int delete_tree(const WCHAR* path) {
    WCHAR pattern[CL_BUF];
    WIN32_FIND_DATAW fd;
    HANDLE h;

    join_path(pattern, CL_BUF, path, L"*");
    h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            WCHAR child[CL_BUF];
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
                continue;
            join_path(child, CL_BUF, path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                /* A junction or symlink here would send the walk off-target;
                 * removing the link is the whole job, not its contents. */
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                    RemoveDirectoryW(child);
                else
                    delete_tree(child);
            } else {
                SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
    return RemoveDirectoryW(path) != FALSE;
}

static void remove_path(const WCHAR* path) {
    DWORD attrs = GetFileAttributesW(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        g_missing++;
        return;
    }
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
        if (delete_tree(path)) g_removed++; else g_failed++;
    } else {
        SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(path)) g_removed++; else g_failed++;
    }
}

/* Remove `path` only when it is empty: a vendor parent such as LocalLow\Kefir
 * must survive while another title still uses it. A populated folder is not
 * a failure, it is somebody else's data. */
static void remove_if_empty(const WCHAR* path) {
    if (RemoveDirectoryW(path)) g_removed++;
    else if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) g_missing++;
}

static void remove_reg_tree(HKEY root, const WCHAR* sub) {
    HKEY probe = NULL;
    if (RegOpenKeyExW(root, sub, 0, KEY_READ, &probe) != ERROR_SUCCESS) {
        g_missing++;
        return;
    }
    RegCloseKey(probe);
    if (RegDeleteTreeW(root, sub) == ERROR_SUCCESS) g_removed++; else g_failed++;
}

/* HKCU\Software\Unity is shared by the editor and every Unity title, so the
 * parent stays. UnityGraphicsQuality records the machine's graphics tier and
 * is part of the hardware fingerprint, but it is only ours to remove when it
 * is the key's entire content: one value and no subkeys. Anything else under
 * that key belongs to another product, so it is left alone. */
static void remove_unity_quality(void) {
    static const WCHAR k_key[] = L"Software\\Unity\\UnityGraphicsQuality";
    static const WCHAR k_val[] = L"UnityGraphicsQuality";
    HKEY k = NULL;
    DWORD subkeys = 0, values = 0, name_len;
    WCHAR name[256];

    if (RegOpenKeyExW(HKEY_CURRENT_USER, k_key, 0, KEY_READ, &k) != ERROR_SUCCESS) {
        g_missing++;
        return;
    }
    if (RegQueryInfoKeyW(k, NULL, NULL, NULL, &subkeys, NULL, NULL,
                         &values, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
        RegCloseKey(k);
        g_failed++;
        return;
    }
    if (subkeys != 0 || values > 1) {
        /* Another Unity install keeps its own state here. */
        RegCloseKey(k);
        return;
    }
    if (values == 1) {
        name_len = (DWORD)_countof(name);
        if (RegEnumValueW(k, 0, name, &name_len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS ||
            _wcsicmp(name, k_val) != 0) {
            RegCloseKey(k);
            return;
        }
    }
    RegCloseKey(k);
    if (values == 1) {
        if (RegDeleteValueW(HKEY_CURRENT_USER, k_val) == ERROR_SUCCESS)
            g_removed++;
        else
            g_failed++;
    }
    /* Only removes the key when it is now empty. */
    if (RegDeleteKeyW(HKEY_CURRENT_USER, k_key) == ERROR_SUCCESS && values == 0)
        g_removed++;
}

/* EOS keeps the device identity this title is registered under. The one that
 * matters is MainService\startup-config.json, whose "machine": {"id": ...}
 * value is what a device ban follows; data.json (jwt keys), the dynamic
 * config and the UI Helper's Chromium profile (Cookies, LocalPrefs, Network
 * Persistent State) sit in the same subtree. Both trees are EOS-only, so the
 * whole subtree goes. The Epic Games store and the Epic launcher are the
 * user's account, not this title's identity, and are never touched. */
static void remove_eos_trees(const WCHAR* local) {
    static const WCHAR* const rel[] = {
        L"Epic Games\\Epic Online Services",
        L"Epic Games\\EOSOverlay"
    };
    WCHAR p[CL_BUF];
    size_t i;
    for (i = 0; i < _countof(rel); i++) {
        join_path(p, CL_BUF, local, rel[i]);
        remove_path(p);
    }
}

/* Delete every file in `dir` whose name matches `mask`. Files only, and a
 * mask with no matches is not a finding: these are shared folders (Prefetch,
 * CrashDumps) where our entries are files and everything else stays. */
static void purge_files(const WCHAR* dir, const WCHAR* mask) {
    WCHAR pattern[CL_BUF];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int seen = 0;

    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return;
    join_path(pattern, CL_BUF, dir, mask);
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;

    do {
        WCHAR full[CL_BUF];
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
            continue;
        if (++seen > CL_MAX_ENTRIES)
            break;
        join_path(full, CL_BUF, dir, fd.cFileName);
        SetFileAttributesW(full, FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(full)) g_removed++; else g_failed++;
    } while (FindNextFileW(h, &fd));

    FindClose(h);
}

/* Steam writes SteamPath with forward slashes and VDF paths doubled, so
 * normalise before comparing or the same root lands twice. */
static void add_unique(WCHAR roots[CL_MAX_ROOTS][CL_BUF], int* count, const WCHAR* raw) {
    WCHAR p[CL_BUF];
    size_t i, n;
    if (!raw || !raw[0] || *count >= CL_MAX_ROOTS) return;

    wcsncpy(p, raw, CL_BUF - 1);
    p[CL_BUF - 1] = 0;
    for (i = 0; p[i]; i++) if (p[i] == L'/') p[i] = L'\\';
    n = wcslen(p);
    while (n > 3 && p[n - 1] == L'\\') p[--n] = 0;

    for (i = 0; i < (size_t)*count; i++)
        if (_wcsicmp(roots[i], p) == 0) return;
    wcscpy(roots[*count], p);
    (*count)++;
}

static int steam_roots(WCHAR roots[CL_MAX_ROOTS][CL_BUF]) {
    static const WCHAR* fallbacks[] = {
        L"C:\\Program Files (x86)\\Steam", L"C:\\Program Files\\Steam",
        L"D:\\Steam", L"D:\\SteamLibrary", L"E:\\Steam", L"E:\\SteamLibrary"
    };
    WCHAR cand[CL_MAX_ROOTS][CL_BUF];
    int n = 0, i, out = 0;
    HKEY k;

    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        WCHAR buf[CL_BUF];
        DWORD cb = sizeof buf, type = 0;
        if (RegQueryValueExW(k, L"SteamPath", NULL, &type, (LPBYTE)buf, &cb) == ERROR_SUCCESS &&
            type == REG_SZ)
            add_unique(cand, &n, buf);
        RegCloseKey(k);
    }
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam",
                      0, KEY_READ, &k) == ERROR_SUCCESS) {
        WCHAR buf[CL_BUF];
        DWORD cb = sizeof buf, type = 0;
        if (RegQueryValueExW(k, L"InstallPath", NULL, &type, (LPBYTE)buf, &cb) == ERROR_SUCCESS &&
            type == REG_SZ)
            add_unique(cand, &n, buf);
        RegCloseKey(k);
    }
    for (i = 0; i < (int)(sizeof fallbacks / sizeof fallbacks[0]); i++)
        add_unique(cand, &n, fallbacks[i]);

    for (i = 0; i < n; i++) {
        if (GetFileAttributesW(cand[i]) == INVALID_FILE_ATTRIBUTES) continue;
        wcscpy(roots[out], cand[i]);
        out++;
    }
    return out;
}

static void known_folder(REFKNOWNFOLDERID id, WCHAR* out, size_t cap) {
    PWSTR p = NULL;
    out[0] = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, NULL, &p)) && p) {
        wcsncpy(out, p, cap - 1);
        out[cap - 1] = 0;
        CoTaskMemFree(p);
    }
}

int rr_clean_wipe_eos(void) {
    WCHAR local[CL_BUF];
    int before = g_removed;
    known_folder(&FOLDERID_LocalAppData, local, CL_BUF);
    if (!local[0]) return 0;
    remove_eos_trees(local);
    return g_removed - before;
}

int rr_clean_traces(void) {
    WCHAR local[CL_BUF], profile[CL_BUF];
    WCHAR win[MAX_PATH];
    WCHAR buf[CL_BUF];
    WCHAR roots[CL_MAX_ROOTS][CL_BUF];
    int nroots, i;
    static const WCHAR* sentry_masks[] = { L".installation", L"*.installation", L"sentry*" };
    static const WCHAR* low_roots[] = {
        L"AppData\\LocalLow\\Kefir\\Rob Run",
        L"AppData\\LocalLow\\Kefir\\RobRun",
        L"AppData\\LocalLow\\Kefir\\Rob_Run"
    };
    /* Prefetch records are keyed by image name, so this title and this tool
     * are the only entries that can be ours. */
    static const WCHAR* own_pf[] = {
        L"ROB RUN*.pf", L"RobRunPort*.pf", L"RobRunAIO*.pf",
        L"kd2*.pf", L"FFLoader*.pf", L"WebView2Loader*.pf"
    };

    g_removed = g_failed = g_missing = 0;
    known_folder(&FOLDERID_LocalAppData, local, CL_BUF);
    known_folder(&FOLDERID_Profile, profile, CL_BUF);

    /* 1. Unity PlayerPrefs: this title's key only. The vendor's parent key
     * stays for the vendor's other titles. */
    remove_reg_tree(HKEY_CURRENT_USER, L"Software\\Kefir\\ROB RUN");

    /* 2. Unity's machine-wide quality value, only when nothing else shares
     * that key. */
    remove_unity_quality();

    /* 3. Sentry installation-id files, inside this title's own roots. */
    for (i = 0; i < 3; i++) {
        WCHAR base[CL_BUF];
        int m;
        join_path(base, CL_BUF, profile, low_roots[i]);
        for (m = 0; m < 3; m++) {
            WCHAR pattern[CL_BUF];
            WIN32_FIND_DATAW fd;
            HANDLE h;
            join_path(pattern, CL_BUF, base, sentry_masks[m]);
            h = FindFirstFileW(pattern, &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                join_path(buf, CL_BUF, base, fd.cFileName);
                remove_path(buf);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    /* 4. DevToDev analytics (current and previous device ids) and the Unity
     * analytics folders this title owns. Only LocalLow\Unity\Analytics, never
     * LocalLow\Unity itself: the engine's shared folder stays. */
    join_path(buf, CL_BUF, profile, low_roots[0]); remove_path(buf);
    join_path(buf, CL_BUF, profile, low_roots[1]); remove_path(buf);
    join_path(buf, CL_BUF, profile, low_roots[2]); remove_path(buf);
    join_path(buf, CL_BUF, profile, L"AppData\\LocalLow\\Unity\\Kefir_ROB RUN"); remove_path(buf);
    join_path(buf, CL_BUF, profile, L"AppData\\LocalLow\\Unity\\Analytics"); remove_path(buf);

    /* 5. EOS device identity. MainService\startup-config.json holds
     * machine.id, the value a device ban follows, plus the auth keys and the
     * UI Helper's Chromium profile; the legacy per-profile EOS homes are the
     * older layout of the same identity. %USERPROFILE%\EpicGamesLauncher (the
     * store's own launcher) is the user's account and stays. */
    remove_eos_trees(local);
    join_path(buf, CL_BUF, profile, L"EpicOnlineServices");     remove_path(buf);
    join_path(buf, CL_BUF, profile, L"Epic Online Services");   remove_path(buf);

    /* 6. Per-profile identity stores: the Sentry SDK's own queue, Unity's
     * editor analytics and the Unity installer's machine record. */
    join_path(buf, CL_BUF, profile, L"Sentry");                 remove_path(buf);
    join_path(buf, CL_BUF, profile, L"Unity\\Analytics");       remove_path(buf);
    join_path(buf, CL_BUF, profile, L".installation");          remove_path(buf);

    /* 7. The title's own temp folder. %TEMP% itself is left alone: other
     * applications' scratch files are not this tool's to delete. */
    join_path(buf, CL_BUF, local, L"Temp\\Kefir");  remove_path(buf);
    join_path(buf, CL_BUF, local, L"Temp\\RobRun"); remove_path(buf);

    /* 8. Crash dumps this title wrote into the shared dump folder. */
    join_path(buf, CL_BUF, local, L"CrashDumps");
    purge_files(buf, L"ROB RUN*.dmp");
    purge_files(buf, L"UnityCrashHandler*.dmp");

    /* 9. Steam cloud cache per account; userdata lives in the Steam root. */
    nroots = steam_roots(roots);
    for (i = 0; i < nroots; i++) {
        WCHAR userdata[CL_BUF], appdir[CL_BUF], pattern[CL_BUF];
        WIN32_FIND_DATAW fd;
        HANDLE h;
        join_path(userdata, CL_BUF, roots[i], L"userdata");
        join_path(pattern, CL_BUF, userdata, L"*");
        h = FindFirstFileW(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            join_path(appdir, CL_BUF, userdata, fd.cFileName);
            join_path(buf, CL_BUF, appdir, k_steam_app_id);
            remove_path(buf);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    /* 10. Prefetch entries for this title and for this tool. */
    if (GetWindowsDirectoryW(win, MAX_PATH)) {
        WCHAR pf[MAX_PATH];
        join_path(pf, _countof(pf), win, L"Prefetch");
        for (i = 0; i < (int)(sizeof own_pf / sizeof own_pf[0]); i++)
            purge_files(pf, own_pf[i]);
    }

    /* 11. Vendor parents that exist only because of this title. */
    join_path(buf, CL_BUF, local, L"Kefir"); remove_if_empty(buf);
    join_path(buf, CL_BUF, profile, L"AppData\\LocalLow\\Kefir"); remove_if_empty(buf);

    _snprintf(g_summary, sizeof g_summary, "removed %d, failed %d, absent %d%s",
              g_removed, g_failed, g_missing,
              (g_failed && !elevated()) ? " - run as admin for prefetch" : "");
    g_summary[sizeof g_summary - 1] = 0;
    return g_removed;
}

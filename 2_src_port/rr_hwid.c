/* rr_hwid.c - machine identity layer (usermode only).
 *
 * Contract and reversibility rules live in rr_hwid.h. This file only performs
 * the writes.
 *
 * Order of operations in rr_hwid_apply() matters: originals are captured
 * before the first write, and the capture is skipped when a backup already
 * exists, so a second apply cannot record the spoofed values as the truth.
 */
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "rr_hwid.h"

#define HWID_SERIAL_LEN   64
#define HWID_GUID_LEN     64
#define HWID_PRODUCT_LEN  40
#define HWID_BACKUP_NAME  L"hwid_orig.ini"
#define HWID_MAX_ADAPTERS 24

/* BIOS serials live in one volatile key that Windows rebuilds from firmware at
 * boot; the vendor tool writes the same three values. */
static const WCHAR* k_bios_key =
    L"HARDWARE\\DESCRIPTION\\System\\BIOS";
static const WCHAR* k_bios_values[3] = {
    L"SystemSerialNumber", L"BaseBoardSerialNumber", L"ChassisSerialNumber"
};
static const WCHAR* k_crypto_key =
    L"SOFTWARE\\Microsoft\\Cryptography";
/* ProductId sits beside MachineGuid and is read by the same queries; the
 * vendor profile carries it, so it is spoofed with the same lifetime. */
static const WCHAR* k_version_key =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
static const WCHAR* k_netclass_key =
    L"SYSTEM\\CurrentControlSet\\Control\\Class\\"
    L"{4d36e972-e325-11ce-bfc1-08002be10318}";

typedef struct HWID_IDENTITY {
    WCHAR sys[HWID_SERIAL_LEN];
    WCHAR bb[HWID_SERIAL_LEN];
    WCHAR chassis[HWID_SERIAL_LEN];
    WCHAR guid[HWID_GUID_LEN];
    WCHAR product[HWID_PRODUCT_LEN];
    DWORD volume;
    BYTE  mac[6];
} HWID_IDENTITY;

static HWID_IDENTITY g_id;
static int  g_have_id = 0;
static char g_error[256] = "";
static char g_summary[256] = "";

static void set_error(const char* what, DWORD code) {
    if (code)
        _snprintf(g_error, sizeof g_error, "%s (error %lu)", what, (unsigned long)code);
    else
        _snprintf(g_error, sizeof g_error, "%s", what);
    g_error[sizeof g_error - 1] = 0;
}

const char* rr_hwid_error(void) { return g_error; }
const char* rr_hwid_summary(void) { return g_summary; }

static void exe_dir(WCHAR* out, size_t cap) {
    DWORD n = GetModuleFileNameW(NULL, out, (DWORD)cap);
    if (n == 0 || n >= cap) { out[0] = 0; return; }
    while (n > 0 && out[n - 1] != L'\\' && out[n - 1] != L'/') n--;
    out[n] = 0;
}

static void backup_path(WCHAR* out, size_t cap) {
    WCHAR dir[MAX_PATH];
    exe_dir(dir, _countof(dir));
    _snwprintf(out, cap, L"%s%s", dir, HWID_BACKUP_NAME);
    out[cap - 1] = 0;
}

/* Random bytes without a crypto dependency: advapi32 exports RtlGenRandom as
 * SystemFunction036. Falls back to a QPC-derived stream, which is fine for an
 * identifier that only has to stop repeating. */
typedef BOOLEAN (NTAPI *PFN_GENRANDOM)(PVOID, ULONG);

static void rand_bytes(void* dst, size_t len) {
    static PFN_GENRANDOM fn = NULL;
    static int tried = 0;
    if (!tried) {
        HMODULE adv = LoadLibraryW(L"advapi32.dll");
        if (adv) fn = (PFN_GENRANDOM)GetProcAddress(adv, "SystemFunction036");
        tried = 1;
    }
    if (fn && fn(dst, (ULONG)len)) return;
    {
        LARGE_INTEGER q;
        unsigned char* p = (unsigned char*)dst;
        size_t i;
        QueryPerformanceCounter(&q);
        unsigned long long s = (unsigned long long)q.QuadPart ^
            ((unsigned long long)GetTickCount64() << 21) ^
            (unsigned long long)(ULONG_PTR)&q;
        for (i = 0; i < len; i++) {
            s ^= s << 13; s ^= s >> 7; s ^= s << 17;
            p[i] = (unsigned char)(s >> 24);
        }
    }
}

static void hex_upper(WCHAR* out, const BYTE* src, size_t bytes) {
    static const WCHAR d[] = L"0123456789ABCDEF";
    size_t i;
    for (i = 0; i < bytes; i++) {
        out[i * 2]     = d[src[i] >> 4];
        out[i * 2 + 1] = d[src[i] & 0xF];
    }
    out[bytes * 2] = 0;
}

int rr_hwid_regenerate(void) {
    BYTE raw[16];
    WCHAR buf[40];

    rand_bytes(raw, sizeof raw);
    hex_upper(g_id.sys, raw, 6);
    rand_bytes(raw, sizeof raw);
    hex_upper(g_id.bb, raw, 6);
    rand_bytes(raw, sizeof raw);
    hex_upper(g_id.chassis, raw, 6);

    /* Canonical 8-4-4-4-12 GUID text, version 4 variant bits set. */
    rand_bytes(raw, 16);
    raw[6] = (BYTE)((raw[6] & 0x0F) | 0x40);
    raw[8] = (BYTE)((raw[8] & 0x3F) | 0x80);
    _snwprintf(buf, _countof(buf),
        L"%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
        raw[8], raw[9], raw[10], raw[11], raw[12], raw[13], raw[14], raw[15]);
    buf[_countof(buf) - 1] = 0;
    wcsncpy(g_id.guid, buf, HWID_GUID_LEN - 1);
    g_id.guid[HWID_GUID_LEN - 1] = 0;
    /* ProductId shape the vendor profile uses: five-digit groups plus AA. */
    rand_bytes(raw, 16);
    _snwprintf(g_id.product, HWID_PRODUCT_LEN,
        L"%05u-%05u-%05u-AA%03u",
        (unsigned)((raw[0] << 8 | raw[1]) % 100000),
        (unsigned)((raw[2] << 8 | raw[3]) % 100000),
        (unsigned)((raw[4] << 8 | raw[5]) % 100000),
        (unsigned)((raw[6] << 8 | raw[7]) % 1000));
    g_id.product[HWID_PRODUCT_LEN - 1] = 0;


    rand_bytes(raw, 4);
    g_id.volume = *(DWORD*)raw;
    if (g_id.volume == 0) g_id.volume = 0x1A2B3C4D;

    /* Locally administered, unicast. */
    rand_bytes(g_id.mac, sizeof g_id.mac);
    g_id.mac[0] = (BYTE)((g_id.mac[0] & 0xFC) | 0x02);

    g_have_id = 1;
    _snprintf(g_summary, sizeof g_summary, "vol %08lX mac %02X:%02X:%02X:%02X:%02X:%02X",
        (unsigned long)g_id.volume, g_id.mac[0], g_id.mac[1], g_id.mac[2],
        g_id.mac[3], g_id.mac[4], g_id.mac[5]);
    g_summary[sizeof g_summary - 1] = 0;
    return 1;
}

/* ---------------------------------------------------------------- registry */

static int reg_read_sz(HKEY root, const WCHAR* key, const WCHAR* value, WCHAR* out, DWORD cap) {
    HKEY h;
    DWORD type = 0, bytes;
    LONG st;
    if (cap == 0) return 0;
    bytes = cap * sizeof(WCHAR);
    st = RegOpenKeyExW(root, key, 0, KEY_QUERY_VALUE, &h);
    if (st != ERROR_SUCCESS) return 0;
    st = RegQueryValueExW(h, value, NULL, &type, (LPBYTE)out, &bytes);
    RegCloseKey(h);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) return 0;
    out[cap - 1] = 0;
    return 1;
}

static int reg_write_sz(HKEY root, const WCHAR* key, const WCHAR* value, const WCHAR* data) {
    HKEY h;
    DWORD disp = 0;
    LONG st = RegCreateKeyExW(root, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &h, &disp);
    if (st != ERROR_SUCCESS) return 0;
    st = RegSetValueExW(h, value, 0, REG_SZ, (const BYTE*)data,
                        (DWORD)((wcslen(data) + 1) * sizeof(WCHAR)));
    RegCloseKey(h);
    return st == ERROR_SUCCESS;
}

static int reg_delete(HKEY root, const WCHAR* key, const WCHAR* value) {
    HKEY h;
    LONG st = RegOpenKeyExW(root, key, 0, KEY_SET_VALUE, &h);
    if (st != ERROR_SUCCESS) return 1; /* already gone */
    st = RegDeleteValueW(h, value);
    RegCloseKey(h);
    return st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND;
}

/* --------------------------------------------------------------- MAC layer */

/* NetworkAddress is consumed by the miniport at init, so the adapter must be
 * restarted (or the machine rebooted) before the value reaches NDIS. The
 * registry write itself is immediate. */
static int mac_apply_all(const BYTE* mac) {
    WCHAR text[16];
    WCHAR path[256];
    HKEY h;
    DWORD index = 0, wrote = 0;

    _snwprintf(text, _countof(text), L"%02X%02X%02X%02X%02X%02X",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    text[_countof(text) - 1] = 0;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, k_netclass_key, 0, KEY_ENUMERATE_SUB_KEYS, &h)
        != ERROR_SUCCESS) {
        set_error("cannot open the network adapter class key", GetLastError());
        return 0;
    }
    for (;;) {
        WCHAR name[64];
        DWORD len = _countof(name);
        WCHAR desc[128];
        if (RegEnumKeyExW(h, index++, name, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
        if (wcslen(name) != 4) continue;              /* numbered instances only */
        if (name[0] < L'0' || name[0] > L'9') continue;
        _snwprintf(path, _countof(path), L"%s\\%s", k_netclass_key, name);
        path[_countof(path) - 1] = 0;
        if (!reg_read_sz(HKEY_LOCAL_MACHINE, path, L"DriverDesc", desc, _countof(desc)))
            continue;
        if (reg_write_sz(HKEY_LOCAL_MACHINE, path, L"NetworkAddress", text))
            wrote++;
    }
    RegCloseKey(h);
    if (!wrote) {
        set_error("no network adapter accepted a NetworkAddress value", 0);
        return 0;
    }
    return 1;
}

static int mac_clear_all(void) {
    WCHAR path[256];
    HKEY h;
    DWORD index = 0;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, k_netclass_key, 0, KEY_ENUMERATE_SUB_KEYS, &h)
        != ERROR_SUCCESS)
        return 1;
    for (;;) {
        WCHAR name[64];
        DWORD len = _countof(name);
        if (RegEnumKeyExW(h, index++, name, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
        if (wcslen(name) != 4 || name[0] < L'0' || name[0] > L'9') continue;
        _snwprintf(path, _countof(path), L"%s\\%s", k_netclass_key, name);
        path[_countof(path) - 1] = 0;
        reg_delete(HKEY_LOCAL_MACHINE, path, L"NetworkAddress");
    }
    RegCloseKey(h);
    return 1;
}

/* ---------------------------------------------------------- volume serial */

/* The serial is the 4 bytes at a fixed BPB offset in sector 0. The offset is
 * taken from the filesystem signature, never assumed, so a misdetected volume
 * fails instead of overwriting boot code. */
static DWORD volume_serial_offset(const BYTE* boot) {
    if (!memcmp(boot + 0x03, "NTFS    ", 8)) return 0x48;
    if (!memcmp(boot + 0x03, "EXFAT   ", 8)) return 0x64;
    if (!memcmp(boot + 0x52, "FAT32   ", 8)) return 0x43;
    if (!memcmp(boot + 0x36, "FAT", 3))      return 0x27;
    return 0;
}

static WCHAR own_drive(void);
static WCHAR upper_drive(WCHAR c);
/* Set by rr_hwid_allow_volume; defined with the drive policy below. */
static int g_allow_volume;

static int volume_io(WCHAR letter, DWORD* serial, int write) {
    WCHAR dev[8];
    HANDLE h;
    BYTE boot[512];
    DWORD got = 0, offset, written = 0;
    BOOL ok;

    _snwprintf(dev, _countof(dev), L"\\\\.\\%c:", letter);
    h = CreateFileW(dev, GENERIC_READ | (write ? GENERIC_WRITE : 0),
                    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        set_error("cannot open the volume", GetLastError());
        return 0;
    }
    if (write) {
        DWORD unused = 0;
        WCHAR mine = own_drive();
        if (!g_allow_volume) {
            set_error("volume write disabled (pass --spoof-volume; it dismounts "
                      "the drive)", 0);
            CloseHandle(h);
            return 0;
        }
        /* Never dismount the volume this process is running from: the handles
         * it needs - its image, its logs, its database - are on that volume and
         * a dismount invalidates all of them. */
        if (mine && upper_drive(letter) == mine) {
            set_error("refusing to dismount the volume this program runs from", 0);
            CloseHandle(h);
            return 0;
        }
        /* Lock then dismount: the write lands in the boot sector of the live
         * volume, and an unlocked write is refused by the filesystem. */
        if (!DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &unused, NULL) ||
            !DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &unused, NULL)) {
            set_error("cannot lock/dismount the volume (something holds it open)", GetLastError());
            CloseHandle(h);
            return 0;
        }
    }
    ok = ReadFile(h, boot, sizeof boot, &got, NULL);
    if (!ok || got < sizeof boot) {
        set_error("cannot read the boot sector", GetLastError());
        CloseHandle(h);
        return 0;
    }
    offset = volume_serial_offset(boot);
    if (!offset) {
        set_error("unrecognised filesystem in the boot sector", 0);
        CloseHandle(h);
        return 0;
    }
    if (!write) {
        *serial = *(DWORD*)(boot + offset);
        CloseHandle(h);
        return 1;
    }
    *(DWORD*)(boot + offset) = *serial;
    SetFilePointer(h, 0, NULL, FILE_BEGIN);
    ok = WriteFile(h, boot, sizeof boot, &written, NULL) && written == sizeof boot;
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) {
        set_error("cannot write the boot sector", GetLastError());
        return 0;
    }
    return 1;
}

/* The volume serial that matters is the one on the disk the game is installed
 * on, which is not necessarily the disk this executable sits on: the overlay
 * ships in a payload folder, and the launcher runs from a %TEMP% copy. Resolve
 * it from the running game's image path, and fall back to "unknown" (0) rather
 * than rewrite the serial of whichever volume happens to hold this exe. A UNC
 * path has no volume serial, so it is skipped as well. */
static WCHAR g_drive_override;
static int   g_drive_forced;

/* The boot-sector write needs FSCTL_LOCK_VOLUME + FSCTL_DISMOUNT_VOLUME, and a
 * dismount invalidates every open handle on that volume. When the game and the
 * tooling live on the same drive - which is the normal case here, the game is
 * on G: and so is the agent's data directory - that dismount kills unrelated
 * processes mid-write. It also buys nothing during the current boot, because
 * Windows caches the volume serial at mount, so the new value only matters
 * after a reboot. It is therefore off unless the caller asks for it. */
void rr_hwid_allow_volume(int on) {
    g_allow_volume = on != 0;
}

static WCHAR upper_drive(WCHAR c) {
    return (c >= L'a' && c <= L'z') ? (WCHAR)(c - L'a' + L'A') : c;
}

/* Drive letter of the image this code is running from, 0 when unknown. */
static WCHAR own_drive(void) {
    WCHAR path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, path, _countof(path));
    if (!n || n >= _countof(path) || n < 3 || path[1] != L':')
        return 0;
    return upper_drive(path[0]);
}

void rr_hwid_set_volume_drive(WCHAR letter) {
    g_drive_override = letter;
    g_drive_forced = 1;
}

static WCHAR process_drive(const WCHAR* name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe;
    WCHAR img[MAX_PATH];
    DWORD chars;
    HANDLE proc;
    WCHAR letter = 0;

    if (snap == INVALID_HANDLE_VALUE) return 0;
    memset(&pe, 0, sizeof pe);
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name)) continue;
            proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!proc) continue;
            chars = _countof(img);
            if (QueryFullProcessImageNameW(proc, 0, img, &chars) && chars > 1 &&
                img[1] == L':')
                letter = img[0];
            CloseHandle(proc);
            break;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return letter;
}

static WCHAR game_drive(void) {
    if (g_drive_forced) return g_drive_override;
    return process_drive(L"ROB RUN.exe");
}

/* ------------------------------------------------------------------ backup */

static int backup_save(const HWID_IDENTITY* id) {
    WCHAR path[MAX_PATH];
    FILE* f;
    backup_path(path, _countof(path));
    f = _wfopen(path, L"w, ccs=UTF-8");
    if (!f) {
        set_error("cannot create hwid_orig.ini", GetLastError());
        return 0;
    }
    fwprintf(f, L"sys=%s\nbb=%s\nchassis=%s\nguid=%s\nproduct=%s\nvol=%08lX\n",
             id->sys, id->bb, id->chassis, id->guid, id->product,
             (unsigned long)id->volume);
    fclose(f);
    return 1;
}

static int backup_exists(void) {
    WCHAR path[MAX_PATH];
    backup_path(path, _countof(path));
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static int backup_load(HWID_IDENTITY* out) {
    WCHAR path[MAX_PATH];
    WCHAR line[512];
    FILE* f;
    int got = 0;

    memset(out, 0, sizeof *out);
    backup_path(path, _countof(path));
    f = _wfopen(path, L"r, ccs=UTF-8");
    if (!f) {
        set_error("hwid_orig.ini is missing, nothing to restore", GetLastError());
        return 0;
    }
    while (fgetws(line, _countof(line), f)) {
        WCHAR* eq = wcschr(line, L'=');
        WCHAR* nl;
        if (!eq) continue;
        *eq = 0;
        nl = wcschr(eq + 1, L'\n');
        if (nl) *nl = 0;
        if (!wcscmp(line, L"sys"))     { wcsncpy(out->sys, eq + 1, HWID_SERIAL_LEN - 1); got |= 1; }
        else if (!wcscmp(line, L"bb")) { wcsncpy(out->bb, eq + 1, HWID_SERIAL_LEN - 1); got |= 2; }
        else if (!wcscmp(line, L"chassis")) { wcsncpy(out->chassis, eq + 1, HWID_SERIAL_LEN - 1); got |= 4; }
        else if (!wcscmp(line, L"guid")) { wcsncpy(out->guid, eq + 1, HWID_GUID_LEN - 1); got |= 8; }
        /* Optional: an ini written before ProductId was spoofed has no key,
         * and then there is nothing to put back. */
        else if (!wcscmp(line, L"product")) { wcsncpy(out->product, eq + 1, HWID_PRODUCT_LEN - 1); got |= 32; }
        else if (!wcscmp(line, L"vol")) { out->volume = (DWORD)wcstoul(eq + 1, NULL, 16); got |= 16; }
    }
    fclose(f);
    if ((got & 31) != 31) {
        set_error("hwid_orig.ini is incomplete", 0);
        return 0;
    }
    return 1;
}

/* Capture what the machine has now, so restore can return to it. */
static int capture_originals(HWID_IDENTITY* out) {
    WCHAR letter;

    memset(out, 0, sizeof *out);
    if (!reg_read_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[0], out->sys, HWID_SERIAL_LEN))
        out->sys[0] = 0;
    if (!reg_read_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[1], out->bb, HWID_SERIAL_LEN))
        out->bb[0] = 0;
    if (!reg_read_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[2], out->chassis, HWID_SERIAL_LEN))
        out->chassis[0] = 0;
    if (!reg_read_sz(HKEY_LOCAL_MACHINE, k_crypto_key, L"MachineGuid", out->guid, HWID_GUID_LEN))
        out->guid[0] = 0;
    if (!reg_read_sz(HKEY_LOCAL_MACHINE, k_version_key, L"ProductId", out->product, HWID_PRODUCT_LEN))
        out->product[0] = 0;
    letter = game_drive();
    if (!letter || !volume_io(letter, &out->volume, 0))
        out->volume = 0;
    return 1;
}

/* -------------------------------------------------------------- entry points */

int rr_hwid_apply(void) {
    WCHAR letter;
    int ok = 1, mac_ok = 0, vol_ok = 0, has_drive;

    g_error[0] = 0;
    if (!g_have_id && !rr_hwid_regenerate()) return 0;

    if (!backup_exists()) {
        HWID_IDENTITY orig;
        capture_originals(&orig);
        if (!backup_save(&orig)) return 0;      /* refuse to write without an undo */
    }

    if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[0], g_id.sys)) {
        set_error("cannot write SystemSerialNumber", GetLastError());
        ok = 0;
    }
    if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[1], g_id.bb)) {
        if (ok) set_error("cannot write BaseBoardSerialNumber", GetLastError());
        ok = 0;
    }
    if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[2], g_id.chassis)) {
        if (ok) set_error("cannot write ChassisSerialNumber", GetLastError());
        ok = 0;
    }
    if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_crypto_key, L"MachineGuid", g_id.guid)) {
        if (ok) set_error("cannot write MachineGuid", GetLastError());
        ok = 0;
    }
    if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_version_key, L"ProductId", g_id.product)) {
        if (ok) set_error("cannot write ProductId", GetLastError());
        ok = 0;
    }
    /* The MAC override and the boot-sector write are best effort: an adapter
     * that ignores NetworkAddress or a volume that refuses the lock must not
     * turn a successful identity write into a reported failure. */
    mac_ok = mac_apply_all(g_id.mac);

    letter = game_drive();
    has_drive = letter != 0;
    if (has_drive) {
        DWORD v = g_id.volume;
        vol_ok = volume_io(letter, &v, 1);
    }

    if (ok) {
        _snprintf(g_summary, sizeof g_summary,
                  "serials, guid and product id written; mac %s; volume %s",
                  mac_ok ? "ok" : "no adapter accepted it",
                  !has_drive ? "no game drive found"
                             : (vol_ok ? "ok - reboot to remount"
                                       : (g_allow_volume ? "failed" : "skipped (dismount)")));
        g_summary[sizeof g_summary - 1] = 0;
    }
    return ok;
}

int rr_hwid_restore(void) {
    HWID_IDENTITY orig;
    WCHAR letter;
    int ok = 1;

    g_error[0] = 0;
    if (!backup_load(&orig)) return 0;

    /* An original that was absent must be removed, not skipped: this machine
     * ships without the three BIOS serial values at all, so skipping would
     * leave the spoofed serials in place forever. */
    if (!orig.sys[0]) {
        if (!reg_delete(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[0])) {
            set_error("cannot remove SystemSerialNumber", GetLastError());
            ok = 0;
        }
    } else if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[0], orig.sys)) {
        set_error("cannot restore SystemSerialNumber", GetLastError());
        ok = 0;
    }
    if (!orig.bb[0]) {
        if (!reg_delete(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[1])) {
            if (ok) set_error("cannot remove BaseBoardSerialNumber", GetLastError());
            ok = 0;
        }
    } else if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[1], orig.bb)) {
        if (ok) set_error("cannot restore BaseBoardSerialNumber", GetLastError());
        ok = 0;
    }
    if (!orig.chassis[0]) {
        if (!reg_delete(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[2])) {
            if (ok) set_error("cannot remove ChassisSerialNumber", GetLastError());
            ok = 0;
        }
    } else if (!reg_write_sz(HKEY_LOCAL_MACHINE, k_bios_key, k_bios_values[2], orig.chassis)) {
        if (ok) set_error("cannot restore ChassisSerialNumber", GetLastError());
        ok = 0;
    }
    if (orig.guid[0] && !reg_write_sz(HKEY_LOCAL_MACHINE, k_crypto_key, L"MachineGuid", orig.guid)) {
        if (ok) set_error("cannot restore MachineGuid", GetLastError());
        ok = 0;
    }
    if (orig.product[0] && !reg_write_sz(HKEY_LOCAL_MACHINE, k_version_key, L"ProductId", orig.product)) {
        if (ok) set_error("cannot restore ProductId", GetLastError());
        ok = 0;
    }
    mac_clear_all();

    letter = game_drive();
    if (letter && orig.volume) {
        DWORD v = orig.volume;
        if (!volume_io(letter, &v, 1)) ok = 0;
    }
    return ok;
}

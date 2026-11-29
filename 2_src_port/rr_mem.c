/* rr_mem.c - KpPod mailbox transport and target-module lookup.
 *
 * There is no device to open. The driver creates no object at all, so this
 * client allocates one page-aligned buffer, publishes its pid and address to
 * HKLM\SYSTEM\KpPod, and waits for the driver to lock that buffer and publish
 * a header. After that every request is a struct written into the buffer and a
 * flag the driver clears: no DeviceIoControl, no \Device handle, no dispatch
 * routine in any call stack.
 *
 * The module walker reads the target PEB and loader entries so callers can
 * locate DLLs independently of the main executable image.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "rr_mem.h"
#include "rr_build_stamp.h"

/* Must match 3_src_driver/wm.h byte for byte. */
#define WM_MAGIC        0x544D5752u
#define WM_STAGE_READY  3u
#define WM_BUF_SIZE     0x20000u
#define WM_REQ_OFF      0x00040u
#define WM_REPLY_LEN    0x00070u
#define WM_BODY_OFF     0x00080u
#define WM_BATCH_TAB    0x00080u
#define WM_BATCH_DATA   0x00480u
#define WM_BATCH_MAX    64
#define WM_BATCH_BUDGET 0xF000u
#define WM_MAX_TRANSFER 0x10000u

#define WM_OP_PING      0u
#define WM_OP_READ      1u
#define WM_OP_WRITE     2u
#define WM_OP_BASE      3u
#define WM_OP_PEB       4u
#define WM_OP_REGION    5u
#define WM_OP_BATCH     6u
#define WM_OP_ALLOC     8u
#define WM_OP_CONTEXT   9u
#define WM_OP_STOP      0xFFu

#pragma pack(push, 8)
typedef struct { ULONG magic, stage, session, reserved; } WM_HEAD;
typedef struct {
    ULONG   flag;
    ULONG   op;
    ULONG   key;
    ULONG   status;
    ULONG   pid;
    ULONG   count;
    ULONG64 address;
    ULONG   a;
    ULONG   b;
    ULONG64 c;
    ULONG   reply_len;
    ULONG   pad[3];
} WM_REQ;
typedef struct { ULONG offset, size; ULONG64 address; } WM_BATCH_ITEM;
typedef struct { ULONG tid, ok; ULONG64 rflags, rbp, rsp, rip; } WM_REGS;
typedef struct { ULONG state, protect, type, pad; ULONG64 base, size; } WM_REGION;
#pragma pack(pop)

#define WM_KEY_OFF      offsetof(WM_REQ, key)
#define WM_STATUS_OFF   offsetof(WM_REQ, status)

/* One request slot, and the scan path drives it from eight threads at once
 * (rr_game.c SCAN_THREADS). Without this lock two reads interleave their
 * request fields and both copy from the same reply body, so a read can return
 * another thread's bytes with a success status - silent wrong game memory. */
static SRWLOCK g_req_lock = SRWLOCK_INIT;

static uint8_t* g_buf   = NULL;   /* the shared buffer                    */
static WM_HEAD* g_head  = NULL;
static WM_REQ*  g_req   = NULL;
static uint32_t g_session = 0;
static uint64_t g_peb    = 0;
/* Small-read status belongs to the calling thread: roster scanning and frame
 * sampling run concurrently and must not overwrite one another's result. */
static __declspec(thread) int g_ok = 0;

uint32_t g_rr_pid = 0;

static volatile long g_calls = 0;
static volatile long g_bytes = 0;

long rr_stat_calls(void) { return g_calls; }
long rr_stat_bytes(void) { return g_bytes; }
void rr_stat_reset(void) { g_calls = 0; g_bytes = 0; }

/* The driver derives its session key from the boot id and publishes it. Derive
 * the same value locally so a stale registry Key from an aborted mapper run
 * cannot leave this client holding a key no live image knows. */
static ULONG rr_mix(ULONG seed) {
    ULONGLONG z = (ULONGLONG)seed + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= z >> 31;
    return (ULONG)(z ^ (z >> 32));
}

static ULONG compute_key(void) {
    HKEY hk = NULL;
    DWORD boot = 0, sz = sizeof(boot), ty = 0;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
        "SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management\\PrefetchParameters",
        0, KEY_READ, &hk) == ERROR_SUCCESS && hk) {
        RegQueryValueExA(hk, "BootId", NULL, &ty, (LPBYTE)&boot, &sz);
        RegCloseKey(hk);
    }
    if (!boot) return 0;
    ULONG k = rr_mix(boot ^ 0x7B2E45D1UL);
    return k ? k : 0x6C2D91E7UL;
}

/* Publish our buffer to the driver. Both values are what WmTryAttach reads. */
static int publish_client(void) {
    HKEY hk = NULL;
    LONG r;
    DWORD pid = GetCurrentProcessId();

    /* VOLATILE: the key lives only in memory and is never written to the
     * SYSTEM hive, so it disappears at reboot and leaves no on-disk record
     * that the tool ran. It is still visible to a reader while Windows is up -
     * volatility is about persistence, not visibility. A non-volatile key left
     * HKLM\\SYSTEM\\KpPod in the hive with the last session's pid and buffer
     * VA, readable long after the machine restarted. */
    r = RegCreateKeyExA(HKEY_LOCAL_MACHINE, "SYSTEM\\KpPod", 0, NULL,
                        REG_OPTION_VOLATILE, KEY_SET_VALUE, NULL, &hk, NULL);
    if (r != ERROR_SUCCESS || !hk) return 0;
    RegSetValueExA(hk, "ClientPid", 0, REG_DWORD, (const BYTE*)&pid, sizeof(pid));
    RegSetValueExA(hk, "ClientVa", 0, REG_QWORD, (const BYTE*)&g_buf, sizeof(g_buf));
    RegCloseKey(hk);
    return 1;
}

int rr_drv_open(void) {
    if (g_buf && g_session) return 1;             /* already open */
    if (!g_buf) {
        /* Page aligned and page sized: MmProbeAndLockPages requires both. */
        g_buf = (uint8_t*)VirtualAlloc(NULL, WM_BUF_SIZE, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_READWRITE);
        if (!g_buf) return 0;
        memset(g_buf, 0, WM_BUF_SIZE);
        g_head = (WM_HEAD*)g_buf;
        g_req  = (WM_REQ*)(g_buf + WM_REQ_OFF);
    }
    if (!publish_client()) return 0;

    ULONG derived = compute_key();
    DWORD deadline = GetTickCount() + 15000;
    for (;;) {
        if (g_head->magic == WM_MAGIC && g_head->stage == WM_STAGE_READY) {
            ULONG published = g_head->session;
            /* Trust the header over the registry: the image that mapped our
             * pages is the one that wrote it. */
            g_session = published ? published : derived;
            if (g_session) return 1;
        }
        if (GetTickCount() > deadline) break;
        Sleep(10);
    }
    /* A live image that never answered is worse than a clear failure: release
     * the buffer so a retry publishes a fresh address. */
    rr_drv_close();
    return 0;
}

void rr_drv_close(void) {
    if (g_buf) {
        VirtualFree(g_buf, 0, MEM_RELEASE);
        g_buf = NULL;
        g_head = NULL;
        g_req = NULL;
    }
    g_session = 0;
    g_peb = 0;
    g_ok = 0;
}

int rr_drv_live(void) { return g_ok; }

int rr_drv_ready(void) {
    return (g_buf && g_session && g_head->magic == WM_MAGIC &&
            g_head->stage == WM_STAGE_READY) ? 1 : 0;
}

/* One request round trip. Returns the driver's NTSTATUS and, on success,
 * stores the reply length in *replyLen. Every op goes through here so the
 * handshake lives in one place. */
static LONG mailbox(LONG* outStatus, ULONG* replyLen) {
    DWORD deadline;
    LONG status;
    ULONG len;

    if (!rr_drv_ready()) {
        if (outStatus) *outStatus = (LONG)0xC0000001L;
        if (replyLen) *replyLen = 0;
        return (LONG)0xC0000001L;
    }

    g_req->key = g_session;
    g_req->status = 0;
    g_req->reply_len = 0;
    InterlockedExchange((volatile LONG*)&g_req->flag, 1);

    deadline = GetTickCount() + 5000;
    for (;;) {
        if (InterlockedCompareExchange((volatile LONG*)&g_req->flag, 0, 0) == 0) break;
        if (GetTickCount() > deadline) {
            /* The driver is gone or wedged. Clear the flag so a later call is
             * not poisoned by this one, and report the timeout. */
            InterlockedExchange((volatile LONG*)&g_req->flag, 0);
            if (outStatus) *outStatus = (LONG)0xC00000B5L;
            if (replyLen) *replyLen = 0;
            return (LONG)0xC00000B5L;
        }
        YieldProcessor();
    }
    status = (LONG)g_req->status;
    len = g_req->reply_len;
    if (outStatus) *outStatus = status;
    if (replyLen) *replyLen = len;
    return status;
}

/* Veil (process list). */

int rr_drv_hide_process(uint32_t pid, int hide) {
    /* The mailbox transport has no process-list operation: unlinking
     * ActiveProcessLinks is cross-checked by PatchGuard and bugchecks. Report
     * the refusal instead of pretending, so a caller can log it. */
    UNREFERENCED_PARAMETER(pid);
    UNREFERENCED_PARAMETER(hide);
    return 0;
}

/* Allocate in the target. */

int rr_drv_alloc_remote(uint32_t pid, size_t size, uint32_t protect, uint64_t* out) {
    LONG status = 0;
    ULONG len = 0;

    if (out) *out = 0;
    if (!out || !pid || size == 0 || size > 0x2000000u) return 0;

    AcquireSRWLockExclusive(&g_req_lock);
    g_req->op = WM_OP_ALLOC;
    g_req->pid = pid;
    g_req->count = (ULONG)size;
    g_req->a = protect;
    g_req->address = 0;
    mailbox(&status, &len);
    g_calls++;
    if (status >= 0 && len == sizeof(uint64_t))
        memcpy(out, g_buf + WM_BODY_OFF, sizeof(uint64_t));
    ReleaseSRWLockExclusive(&g_req_lock);
    return *out != 0;
}

/* Thread context (read). */

long rr_drv_get_context(uint32_t thread_id, RR_THREAD_CTX* out) {
    LONG status = 0;
    ULONG len = 0;
    WM_REGS regs;

    if (out) memset(out, 0, sizeof(*out));
    if (!thread_id || !out) return -1;

    AcquireSRWLockExclusive(&g_req_lock);
    g_req->op = WM_OP_CONTEXT;
    g_req->pid = g_rr_pid;
    g_req->count = 0;
    g_req->a = thread_id;
    g_req->address = 0;
    mailbox(&status, &len);
    g_calls++;
    if (status >= 0 && len == sizeof(regs))
        memcpy(&regs, g_buf + WM_BODY_OFF, sizeof(regs));
    ReleaseSRWLockExclusive(&g_req_lock);
    if (status < 0) return (long)status;
    if (len != sizeof(regs)) return -1;
    out->rip = regs.rip;
    out->rsp = regs.rsp;
    out->rbp = regs.rbp;
    out->rflags = regs.rflags;
    out->tid = regs.tid;
    out->ok = regs.ok;
    return 0;
}

int rr_query_region(uint64_t addr, RR_REGION* out) {
    LONG status = 0;
    ULONG len = 0;
    WM_REGION region;

    if (!out) return 0;
    AcquireSRWLockExclusive(&g_req_lock);
    g_req->op = WM_OP_REGION;
    g_req->pid = g_rr_pid;
    g_req->count = 0;
    g_req->address = addr;
    mailbox(&status, &len);
    g_calls++;
    if (status >= 0 && len >= sizeof(region))
        memcpy(&region, g_buf + WM_BODY_OFF, sizeof(region));
    ReleaseSRWLockExclusive(&g_req_lock);
    if (status < 0 || len < sizeof(region)) return 0;
    out->state = region.state;
    out->protect = region.protect;
    out->type = region.type;
    out->base = region.base;
    out->size = region.size;
    return 1;
}

/* Batch. */

long g_batch_status = 0, g_batch_info = 0, g_batch_expected = 0;
int rr_read_batch(RR_RD_REQ* items, int n) {
    size_t total = 0;
    int head = 0;
    size_t acc = 0;
    int a, b;

    if (!rr_drv_ready() || !items || n <= 0 || n > WM_BATCH_MAX) return 0;

    for (int i = 0; i < n; i++) total += items[i].size;
    if (total == 0) return 0;

    /* Split batches that exceed the reply budget. Each returned item status
     * must still be checked before its bytes are used. */
    if (total > WM_BATCH_BUDGET) {
        while (head < n && acc + items[head].size <= WM_BATCH_BUDGET) acc += items[head].size, head++;
        if (head == 0) return 0;                 /* one item is over budget */
        if (head == n) return 0;                 /* no progress, refuse */
        a = rr_read_batch(items, head);
        b = rr_read_batch(items + head, n - head);
        if (a < 0 && b < 0) return -1;
        return (a > 0 ? a : 0) + (b > 0 ? b : 0);
    }

    {
    WM_BATCH_ITEM* tab = (WM_BATCH_ITEM*)(g_buf + WM_BATCH_TAB);
    uint8_t* data = g_buf + WM_BATCH_DATA;
    uint32_t off = 0;
    LONG status = 0;
    ULONG len = 0;
    int ok = 0;

    /* The descriptor table and the reply share the buffer, and the table is
     * only 0x400 bytes, so it is filled and consumed under the same lock that
     * serialises the slot. */
    AcquireSRWLockExclusive(&g_req_lock);
    for (int i = 0; i < n; i++) {
        tab[i].address = items[i].addr;
        tab[i].size = items[i].size;
        tab[i].offset = off;
        off += items[i].size;
    }

    g_req->op = WM_OP_BATCH;
    g_req->pid = g_rr_pid;
    g_req->count = (ULONG)n;
    g_req->address = 0;
    mailbox(&status, &len);
    g_calls++;

    g_batch_status = status;
    g_batch_info = (long)len;
    g_batch_expected = (long)(off + (ULONG)n);
    if (status >= 0 && len == off + (ULONG)n) {
        const uint8_t* flags = data + off;
        uint32_t dataOff = 0;
        for (int i = 0; i < n; i++) {
            if (flags[i]) {
                memcpy(items[i].dst, data + dataOff, items[i].size);
                ok++;
            }
            dataOff += items[i].size;
        }
    }
    ReleaseSRWLockExclusive(&g_req_lock);
    g_bytes += (long)off;
    if (status < 0 || len != off + (ULONG)n) return -1;
    return ok > 0 ? ok : -1;
    }
}

/* Read. */

int rr_read(uint64_t addr, void* out, size_t n) {
    LONG status = 0;
    ULONG len = 0;

    if (!out || n == 0 || n > WM_MAX_TRANSFER) return 0;
    AcquireSRWLockExclusive(&g_req_lock);
    g_req->op = WM_OP_READ;
    g_req->pid = g_rr_pid;
    g_req->count = (ULONG)n;
    g_req->address = addr;
    mailbox(&status, &len);
    g_calls++;
    g_bytes += (long)n;
    if (status >= 0 && len == n) {
        memcpy(out, g_buf + WM_BODY_OFF, n);
        ReleaseSRWLockExclusive(&g_req_lock);
        g_ok = 1;
        return 1;
    }
    ReleaseSRWLockExclusive(&g_req_lock);
    return 0;
}

int rr_write(uint64_t addr, const void* in, size_t n) {
    LONG status = 0;

    if (!in || n == 0 || n > WM_MAX_TRANSFER) return 0;
    AcquireSRWLockExclusive(&g_req_lock);
    memcpy(g_buf + WM_BODY_OFF, in, n);
    g_req->op = WM_OP_WRITE;
    g_req->pid = g_rr_pid;
    g_req->count = (ULONG)n;
    g_req->address = addr;
    mailbox(&status, NULL);
    g_calls++;
    g_bytes += (long)n;
    ReleaseSRWLockExclusive(&g_req_lock);
    return status >= 0;
}

int rr_ok(void) { return g_ok; }

uint64_t rr_u64(uint64_t a) { uint64_t v = 0; g_ok = 0; rr_read(a, &v, 8); return v; }
uint32_t rr_u32(uint64_t a) { uint32_t v = 0; g_ok = 0; rr_read(a, &v, 4); return v; }
int32_t  rr_i32(uint64_t a) { int32_t  v = 0; g_ok = 0; rr_read(a, &v, 4); return v; }
float    rr_f32(uint64_t a) { float    v = 0; g_ok = 0; rr_read(a, &v, 4); return v; }

/* Process. */

typedef struct _RR_PE32 { DWORD dwSize, cntUsage, th32ProcessID; ULONG_PTR th32DefaultHeapID;
    DWORD th32ModuleID, cntThreads, th32ParentProcessID; LONG pcPriClassBase; DWORD dwFlags;
    CHAR szExeFile[MAX_PATH]; } RR_PE32;

int rr_process_visible(uint32_t pid) {
    if (!pid) return 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    RR_PE32 e;
    e.dwSize = sizeof(e);
    typedef BOOL (WINAPI* F)(HANDLE, RR_PE32*);
    F first = (F)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "Process32First");
    F next  = (F)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "Process32Next");
    int found = 0;
    if (first && first(snap, &e)) {
        do {
            if (e.th32ProcessID == pid) { found = 1; break; }
        } while (next && next(snap, &e));
    }
    CloseHandle(snap);
    return found;
}

static uint32_t g_forced_pid = 0;

void rr_force_pid(uint32_t pid) { g_forced_pid = pid; }

int rr_attach(const char* exe_name) {
    if (g_forced_pid) { g_rr_pid = g_forced_pid; return 1; }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    RR_PE32 e;
    e.dwSize = sizeof(e);
    typedef BOOL (WINAPI* F)(HANDLE, RR_PE32*);
    F first = (F)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "Process32First");
    F next  = (F)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "Process32Next");
    int found = 0;
    if (first && first(snap, &e)) {
        do {
            if (!_stricmp(e.szExeFile, exe_name)) { g_rr_pid = e.th32ProcessID; found = 1; break; }
        } while (next && next(snap, &e));
    }
    CloseHandle(snap);
    return found;
}

static int mailbox_ptr(ULONG op, uint64_t* out) {
    LONG status = 0;
    ULONG len = 0;

    *out = 0;
    if (!rr_drv_ready()) return 0;
    AcquireSRWLockExclusive(&g_req_lock);
    g_req->op = op;
    g_req->pid = g_rr_pid;
    g_req->count = 0;
    g_req->a = 0;
    g_req->b = 0;
    g_req->c = 0;
    g_req->address = 0;
    mailbox(&status, &len);
    if (status >= 0 && len == sizeof(uint64_t))
        memcpy(out, g_buf + WM_BODY_OFF, sizeof(uint64_t));
    ReleaseSRWLockExclusive(&g_req_lock);
    return *out != 0;
}

uint64_t rr_image_base(void) {
    uint64_t b = 0;
    return mailbox_ptr(WM_OP_BASE, &b) ? b : 0;
}

uint64_t rr_peb(void) {
    uint64_t b = 0;
    if (g_peb) return g_peb;
    if (mailbox_ptr(WM_OP_PEB, &b)) g_peb = b;
    return g_peb;
}

/* Windows x64 PEB/LDR offsets used by this reader. Verify on other builds:
 *   PEB +0x10: ImageBaseAddress; +0x18: Ldr
 *   LDR +0x10: InLoadOrderModuleList head
 *   Entry +0x00: Flink; +0x30: DllBase; +0x40: SizeOfImage
 *   Entry +0x58: BaseDllName (counted UNICODE_STRING).
 */
#define PL(v) ((v) >= 0x10000ULL && (v) < 0x00007FFFFFFFFFFFULL)

int rr_module(const char* name, uint64_t* base, uint32_t* size) {
    *base = 0;
    if (size) *size = 0;
    uint64_t peb = rr_peb();
    if (!peb) return 0;

    uint64_t ldr = rr_u64(peb + 0x18);
    if (!PL(ldr)) return 0;
    uint64_t head = ldr + 0x10;
    uint64_t cur  = rr_u64(head);
    if (!PL(cur)) return 0;

    wchar_t want[64];
    MultiByteToWideChar(CP_ACP, 0, name, -1, want, 64);
    size_t want_len = wcslen(want);

    for (int i = 0; i < 512; i++) {
        if (cur == head || !PL(cur)) break;

        /* BaseDllName is a UNICODE_STRING at entry+0x58 */
        USHORT blen = (USHORT)rr_u32(cur + 0x58);
        uint64_t bbuf = rr_u64(cur + 0x60);
        if (blen > 0 && blen < 512 && PL(bbuf)) {
            wchar_t got[256];
            size_t chars = blen / 2;
            if (chars > 255) chars = 255;
            if (rr_read(bbuf, got, chars * 2)) {
                got[chars] = 0;
                if (_wcsicmp(got, want) == 0) {
                    *base = rr_u64(cur + 0x30);
                    if (size) *size = rr_u32(cur + 0x40);
                    return PL(*base) ? 1 : 0;
                }
            }
        }
        cur = rr_u64(cur);
    }
    return 0;
}

/* Target-build gate. The offsets in this binary belong to one game build; a
 * patch changes both the PE TimeDateStamp and SizeOfImage, so a live image
 * that disagrees would be read through stale offsets. A zero expected stamp
 * means the header was never generated and the gate stays out of the way. */
int rr_build_gate(char* detail, size_t detail_len) {
    uint64_t base = 0;
    uint32_t size = 0;
    uint8_t dos[0x40];
    /* SizeOfImage lives at NT + 0x50 (OptionalHeader + 0x38), so this buffer
     * must extend past 0x54. At 0x40 the memcpy below read uninitialised
     * stack, which made the gate reject every build and left the overlay with
     * no game data. */
    uint8_t nt[0x60];
    uint32_t lfanew, ts, image_size;
    uint16_t magic;

    if (detail && detail_len) detail[0] = 0;
    if (!rr_module("GameAssembly.dll", &base, &size)) return -1;
    if (!base || !rr_read(base, dos, sizeof(dos))) return -1;
    if (dos[0] != 'M' || dos[1] != 'Z') return -1;

    memcpy(&lfanew, dos + 0x3C, 4);
    if (lfanew < 0x40 || lfanew > 0x1000000u) return -1;
    if (!rr_read(base + lfanew, nt, sizeof(nt))) return -1;
    if (nt[0] != 'P' || nt[1] != 'E' || nt[2] != 0 || nt[3] != 0) return -1;
    /* OptionalHeader.Magic at NT + 0x18: PE32+ is 0x20B. */
    memcpy(&magic, nt + 0x18, 2);
    if (magic != 0x20Bu) return -1;

    memcpy(&ts, nt + 0x08, 4);          /* TimeDateStamp */
    memcpy(&image_size, nt + 0x50, 4);  /* SizeOfImage   */

    if (RR_EXPECT_PE_TS == 0) {
        if (detail && detail_len)
            _snprintf_s(detail, detail_len, _TRUNCATE, "stamp not generated");
        return 1;
    }
    if (ts == RR_EXPECT_PE_TS && image_size == RR_EXPECT_IMAGE_SIZE) {
        if (detail && detail_len)
            _snprintf_s(detail, detail_len, _TRUNCATE,
                        "build ok: ts=%08lX size=%08lX",
                        (unsigned long)ts, (unsigned long)image_size);
        return 1;
    }
    if (detail && detail_len)
        _snprintf_s(detail, detail_len, _TRUNCATE,
                    "build mismatch: live ts=%08lX size=%08lX, "
                    "expected ts=%08lX size=%08lX",
                    (unsigned long)ts, (unsigned long)image_size,
                    (unsigned long)RR_EXPECT_PE_TS,
                    (unsigned long)RR_EXPECT_IMAGE_SIZE);
    return 0;
}

/* Scan. */

int rr_modules(char* names, uint64_t* bases, uint32_t* sizes, int max) {
    if (!names || !bases || max <= 0) return 0;
    uint64_t peb = rr_peb();
    if (!peb) return 0;
    uint64_t ldr = rr_u64(peb + 0x18);
    if (!PL(ldr)) return 0;
    uint64_t head = ldr + 0x10;
    uint64_t cur = rr_u64(head);
    if (!PL(cur)) return 0;

    int n = 0;
    for (int i = 0; i < 512 && n < max; i++) {
        if (cur == head || !PL(cur)) break;
        USHORT blen = (USHORT)rr_u32(cur + 0x58);
        uint64_t bbuf = rr_u64(cur + 0x60);
        char* slot = names + (size_t)n * 64;
        slot[0] = 0;
        if (blen > 0 && blen < 512 && PL(bbuf)) {
            wchar_t got[256];
            size_t chars = blen / 2;
            if (chars > 255) chars = 255;
            if (rr_read(bbuf, got, chars * 2)) {
                got[chars] = 0;
                WideCharToMultiByte(CP_ACP, 0, got, -1, slot, 64, NULL, NULL);
            }
        }
        bases[n] = rr_u64(cur + 0x30);
        if (sizes) sizes[n] = rr_u32(cur + 0x40);
        if (slot[0]) n++;
        cur = rr_u64(cur);
    }
    return n;
}

int rr_scan(uint64_t start, uint64_t size, const uint8_t* pat, const char* mask,
            uint64_t* hits, int max_hits) {
    if (!size || !pat || !mask) return 0;
    size_t plen = strlen(mask);
    if (!plen || plen > 128 || size < plen) return 0;

    enum { CHUNK = 0x10000 };
    static uint8_t buf[CHUNK + 128];
    int found = 0;

    for (uint64_t off = 0; off + plen <= size; off += CHUNK) {
        size_t want = (size_t)((size - off) < CHUNK ? (size - off) : CHUNK);
        size_t read_n = want + plen - 1;
        if (read_n > sizeof(buf)) read_n = sizeof(buf);
        if (!rr_read(start + off, buf, read_n)) continue;

        for (size_t i = 0; i + plen <= read_n; i++) {
            size_t k = 0;
            for (; k < plen; k++) {
                if (mask[k] == 'x' && buf[i + k] != pat[k]) break;
            }
            if (k == plen) {
                if (found < max_hits) hits[found] = start + off + i;
                found++;
                if (found >= max_hits) return found;
            }
        }
    }
    return found;
}

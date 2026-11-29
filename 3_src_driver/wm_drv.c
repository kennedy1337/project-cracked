/* wm_drv.c - KpPod kernel transport, mailbox design.
 *
 * One worker thread serving requests posted in a client-owned buffer that the
 * driver locks with an MDL. There is no device object, no symbolic link and no
 * driver object: nothing in the object namespace, no IRP entry point, no
 * dispatch routine for an anti-cheat to find or to appear in a call stack.
 *
 * Layout
 *   wm.h       wire contract: buffer offsets, request header, ops
 *   wm_drv.c   session key, client attach, worker, memory helpers (this file)
 *
 * Loading
 *   DriverEntry queues one work item and returns. Object, registry and MDL
 *   work happens on that thread at PASSIVE_LEVEL, which separates
 *   initialisation from the mapper-supplied entry context.
 *
 * Compatibility
 *   wm.h must stay byte-compatible with 2_src_port/rr_mem.c. A mismatch shows
 *   up as an unanswered request, never as a clean error.
 */
/* ntifs.h is the superset that carries KAPC_STATE, KeStackAttachProcess,
 * ObOpenObjectByPointer, ZwAllocateVirtualMemory, ZwQueryVirtualMemory,
 * PsLookupThreadByThreadId, PsGetContextThread and MEMORY_BASIC_INFORMATION.
 * The minimal ntddk-only set does not, and hand-declaring them is how the
 * earlier build drifted from the real prototypes. */
#include <ntifs.h>   /* pulls wdm.h and ntddk's kernel types itself */
#include <intrin.h>

NTKERNELAPI
PPEB
PsGetProcessPeb(
    PEPROCESS Process
);

NTKERNELAPI
NTSTATUS
PsGetContextThread(
    PETHREAD Thread,
    PCONTEXT ThreadContext,
    KPROCESSOR_MODE PreviousMode
);

/* Not in the minimal wdm/ntddk include set this driver builds against. */
#ifndef PROCESS_QUERY_INFORMATION
#define PROCESS_QUERY_INFORMATION 0x0400
#endif
#ifndef PROCESS_VM_OPERATION
#define PROCESS_VM_OPERATION 0x0008
#endif
#ifndef MEM_COMMIT
#define MEM_COMMIT 0x1000
#endif
#ifndef MEM_RESERVE
#define MEM_RESERVE 0x2000
#endif
#ifndef MdlMappingNoExecute
#define MdlMappingNoExecute 0x80000000
#endif

#define WM_SALT 0x7B2E45D1UL

#include "wm.h"

/* How long the worker spins before it yields a millisecond. The client blocks
 * on the flag, so this is the whole request latency: a spin keeps it in the
 * tens of microseconds while the overlay is reading every frame, and the sleep
 * keeps an idle cheat off a core. */
#define WM_SPIN 40000UL

static ULONG    g_key = 0;
static volatile LONG g_stop = 0;

/* The one attached client. Held from attach until the process dies or a new
 * pid appears in the registry. */
static PEPROCESS g_client = NULL;
static PMDL      g_mdl = NULL;
static PVOID     g_map = NULL;
static ULONG     g_clientPid = 0;
/* Set on the first serviced request. Stage is published from it, so 3 means
 * end-to-end working rather than merely "a thread exists". */
static volatile LONG g_served = 0;
static ULONG64   g_clientVa = 0;
static LONGLONG  g_clientCreate = 0;

// ------------------------------------------------------------- registry ----

static NTSTATUS WmRegOpen(HANDLE* out, ACCESS_MASK access, BOOLEAN create) {
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    ULONG disposition = 0;

    *out = NULL;
    RtlInitUnicodeString(&path, WM_REG_PATH);
    InitializeObjectAttributes(&oa, &path,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (create)
        return ZwCreateKey(out, access, &oa, 0, NULL, REG_OPTION_VOLATILE, &disposition);
    return ZwOpenKey(out, access, &oa);
}

static void WmRegSet32(const WCHAR* name, ULONG value) {
    HANDLE key = NULL;
    UNICODE_STRING n;

    if (!NT_SUCCESS(WmRegOpen(&key, KEY_SET_VALUE, FALSE)) &&
        !NT_SUCCESS(WmRegOpen(&key, KEY_SET_VALUE, TRUE)))
        return;
    RtlInitUnicodeString(&n, name);
    ZwSetValueKey(key, &n, 0, REG_DWORD, &value, sizeof(value));
    ZwClose(key);
}

static BOOLEAN WmRegGet32(const WCHAR* name, PULONG out) {
    HANDLE key = NULL;
    UNICODE_STRING n;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)] = { 0 };
    ULONG length = 0;
    BOOLEAN ok = FALSE;

    if (!NT_SUCCESS(WmRegOpen(&key, KEY_READ, FALSE)))
        return FALSE;
    RtlInitUnicodeString(&n, name);
    if (NT_SUCCESS(ZwQueryValueKey(key, &n, KeyValuePartialInformation,
            buffer, sizeof(buffer), &length))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
        if (info->Type == REG_DWORD && info->DataLength >= sizeof(ULONG)) {
            *out = *(ULONG*)info->Data;
            ok = TRUE;
        }
    }
    ZwClose(key);
    return ok;
}

static BOOLEAN WmRegGet64(const WCHAR* name, PULONG64 out) {
    HANDLE key = NULL;
    UNICODE_STRING n;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG64)] = { 0 };
    ULONG length = 0;
    BOOLEAN ok = FALSE;

    if (!NT_SUCCESS(WmRegOpen(&key, KEY_READ, FALSE)))
        return FALSE;
    RtlInitUnicodeString(&n, name);
    if (NT_SUCCESS(ZwQueryValueKey(key, &n, KeyValuePartialInformation,
            buffer, sizeof(buffer), &length))) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
        if (info->Type == REG_QWORD && info->DataLength >= sizeof(ULONG64)) {
            RtlCopyMemory(out, info->Data, sizeof(ULONG64));
            ok = TRUE;
        }
    }
    ZwClose(key);
    return ok;
}

// ------------------------------------------------------------ session key ---

/* SplitMix64 finaliser: a different derivation from the earlier transport. */
static ULONG WmMix(ULONG seed) {
    ULONGLONG z = (ULONGLONG)seed + 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= z >> 31;
    return (ULONG)(z ^ (z >> 32));
}

static NTSTATUS WmReadBootId(PULONG bootId) {
    UNICODE_STRING keyPath, valueName;
    OBJECT_ATTRIBUTES attributes;
    HANDLE keyHandle = NULL;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)] = { 0 };
    ULONG length = 0;
    NTSTATUS status;
    ULONG result = 0;

    RtlInitUnicodeString(&keyPath,
        L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Control\\Session Manager"
        L"\\Memory Management\\PrefetchParameters");
    RtlInitUnicodeString(&valueName, L"BootId");
    InitializeObjectAttributes(&attributes, &keyPath,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    status = ZwOpenKey(&keyHandle, KEY_READ, &attributes);
    if (!NT_SUCCESS(status))
        return status;
    status = ZwQueryValueKey(keyHandle, &valueName, KeyValuePartialInformation,
        buffer, sizeof(buffer), &length);
    if (NT_SUCCESS(status)) {
        PKEY_VALUE_PARTIAL_INFORMATION info = (PKEY_VALUE_PARTIAL_INFORMATION)buffer;
        if (info->DataLength >= sizeof(ULONG))
            result = *(ULONG*)info->Data;
        else
            status = STATUS_BUFFER_TOO_SMALL;
    }
    ZwClose(keyHandle);
    *bootId = result;
    return status;
}

/* KUSER_SHARED_DATA+0x14 is the tick count, which changes every millisecond
 * and is identical in every process on the machine. Mixing it in means the
 * session key differs per boot even when the registry BootId is unreadable,
 * and it costs no registry round trip. */
#define WM_KUSER_TICK (*(volatile ULONG*)(0xFFFFF78000000014ULL))

static ULONG WmComputeKey(VOID) {
    ULONG bootId = 0;
    ULONG tick = WM_KUSER_TICK;
    if (!NT_SUCCESS(WmReadBootId(&bootId)) || bootId == 0) {
        LARGE_INTEGER systemTime;
        KeQuerySystemTime(&systemTime);
        bootId = systemTime.LowPart ^ systemTime.HighPart;
    }
    ULONG key = WmMix(bootId ^ tick ^ WM_SALT);
    return (key == 0) ? 0x6C2D91E7UL : key;
}

// ------------------------------------------------------- CR3 walk / copy ---
/*
 * Transcription of the reference driver's memory path. Nothing added.
 *
 * Source: kernel-mode.sys
 *   sha256 4f8024b147b276d0c29b4236d195ac7b3010a7b4d8a8859bf756dfd6e3b5c777
 *   FUN_140001370  resolves the _KPROCESS.DirectoryTableBase offset
 *   FUN_1400029A0  walks PML4 -> PDPT -> PD -> PT, returns a physical address
 *   DAT_140006080  is MmCopyMemory, resolved through MmGetSystemRoutineAddress
 *
 * Two details are the entire mechanism and both are reproduced literally:
 *
 *  1. FUN_140001370 compares each EPROCESS qword against the CR3 register
 *     value. It never dereferences the candidate. A DirectoryTableBase is a
 *     PHYSICAL address; dereferencing it as a pointer faults.
 *  2. FUN_1400029A0 reads every page-table entry with
 *     MmCopyMemory(MM_COPY_MEMORY_PHYSICAL) into a local qword. It never
 *     dereferences a table page. Same reason.
 *
 * An earlier revision of this file did both of those by dereference and
 * bugchecked the machine with KMODE_EXCEPTION_NOT_HANDLED (0x1E).
 */

/* Reference call shape at 0x29A0:
 *   MmCopyMemory(TargetBuffer, SourcePhysicalAddress, NumberOfBytes, Flags,
 *                &NumberOfBytesReturned) */
typedef NTSTATUS (NTAPI *WM_MM_COPY_MEMORY)(
    PVOID TargetBuffer, ULONG_PTR SourcePhysicalAddress, SIZE_T NumberOfBytes,
    ULONG Flags, PSIZE_T NumberOfBytesReturned);

#define WM_MM_COPY_PHYSICAL 1

static WM_MM_COPY_MEMORY g_mmCopyMemory = NULL;

/* 0x22CA in the reference: resolve MmCopyMemory once, by name. */
static NTSTATUS WmResolveCopyMemory(VOID) {
    UNICODE_STRING name;

    if (g_mmCopyMemory)
        return STATUS_SUCCESS;
    RtlInitUnicodeString(&name, L"MmCopyMemory");
    g_mmCopyMemory = (WM_MM_COPY_MEMORY)MmGetSystemRoutineAddress(&name);
    return g_mmCopyMemory ? STATUS_SUCCESS : STATUS_PROCEDURE_NOT_FOUND;
}

/* One physical qword, read the way the reference reads every table entry. */
static NTSTATUS WmReadPhysicalQword(ULONG_PTR address, PULONG_PTR out) {
    SIZE_T returned = 0;
    NTSTATUS status = g_mmCopyMemory(out, address, sizeof(ULONG_PTR),
                                     WM_MM_COPY_PHYSICAL, &returned);
    if (!NT_SUCCESS(status))
        return status;
    return returned == sizeof(ULONG_PTR) ? STATUS_SUCCESS : STATUS_PARTIAL_COPY;
}

/* FUN_140001370: scan the current EPROCESS from 0x10 for the field that
 * equals CR3, using the reference's 0xFFFFFFFFFF000 mask, and fall back to
 * 0x28 when the scan reaches 0x400. */
static ULONG_PTR WmResolveDtbOffset(VOID) {
    ULONG_PTR process = (ULONG_PTR)IoGetCurrentProcess();
    ULONG_PTR cr3 = (ULONG_PTR)__readcr3();
    ULONG_PTR offset;

    for (offset = 0x10; offset < 0x400; offset += 8) {
        ULONG_PTR field = *(ULONG_PTR*)(process + offset);
        if (((cr3 ^ field) & 0x000FFFFFFFFFF000ULL) == 0)
            return offset;
    }
    return 0x28;
}

/* FUN_1400029A0: translate a virtual address in the process described by
 * `dtb` to a physical address. 1 GB and 2 MB leaves use the reference's
 * masks. Returns 0xC0000225 (STATUS_PARTIAL_COPY) on a missing entry. */
static NTSTATUS WmTranslate(ULONG_PTR dtb, ULONG_PTR va, PULONG_PTR out) {
    ULONG_PTR entry = 0;
    NTSTATUS status;
    ULONG_PTR next;

    *out = 0;

    /* PML4 */
    next = (((va >> 39) & 0x1FF) << 3) | (dtb & 0x000FFFFFFFFFF000ULL);
    status = WmReadPhysicalQword(next, &entry);
    if (!NT_SUCCESS(status) || (entry & 1) == 0)
        return STATUS_PARTIAL_COPY;

    /* PDPT */
    next = (((va >> 30) & 0x1FF) << 3) | (entry & 0x000FFFFFFFFFF000ULL);
    status = WmReadPhysicalQword(next, &entry);
    if (!NT_SUCCESS(status) || (entry & 1) == 0)
        return STATUS_PARTIAL_COPY;
    if (entry & 0x8000000000000000ULL) {
        *out = (entry & 0x000FFFFFC0000000ULL) | (va & 0x3FFFFFFFULL);
        return STATUS_SUCCESS;
    }

    /* PD */
    next = (((va >> 21) & 0x1FF) << 3) | (entry & 0x000FFFFFFFFFF000ULL);
    status = WmReadPhysicalQword(next, &entry);
    if (!NT_SUCCESS(status) || (entry & 1) == 0)
        return STATUS_PARTIAL_COPY;
    if (entry & 0x8000000000000000ULL) {
        *out = (entry & 0x000FFFFFFFE00000ULL) | (va & 0x1FFFFFULL);
        return STATUS_SUCCESS;
    }

    /* PT */
    next = (((va >> 12) & 0x1FF) << 3) | (entry & 0x000FFFFFFFFFF000ULL);
    status = WmReadPhysicalQword(next, &entry);
    if (!NT_SUCCESS(status) || (entry & 1) == 0)
        return STATUS_PARTIAL_COPY;

    *out = (entry & 0x000FFFFFFFFFF000ULL) | (va & 0xFFF);
    return STATUS_SUCCESS;
}

/* Read `size` bytes of `pid` into a kernel buffer: per-page translate, then
 * one physical copy per page. This is the reference's 0x1CC0 shape. */
static NTSTATUS WmReadPhysical(ULONG pid, ULONG_PTR address,
    PVOID kernelBuffer, SIZE_T size) {
    PEPROCESS process = NULL;
    NTSTATUS status;
    ULONG_PTR dtb;
    ULONG_PTR pa;
    SIZE_T done = 0;

    status = WmResolveCopyMemory();
    if (!NT_SUCCESS(status))
        return status;

    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &process);
    if (!NT_SUCCESS(status))
        return status;

    dtb = *(ULONG_PTR*)((PUCHAR)process + WmResolveDtbOffset());

    while (done < size) {
        SIZE_T chunk = 0x1000 - ((address + done) & 0xFFF);
        SIZE_T returned = 0;
        if (chunk > size - done)
            chunk = size - done;
        status = WmTranslate(dtb, address + done, &pa);
        if (!NT_SUCCESS(status)) {
            ObDereferenceObject(process);
            return status;
        }
        status = g_mmCopyMemory((PUCHAR)kernelBuffer + done, pa, chunk,
                                WM_MM_COPY_PHYSICAL, &returned);
        if (!NT_SUCCESS(status) || returned != chunk) {
            ObDereferenceObject(process);
            return NT_SUCCESS(status) ? STATUS_PARTIAL_COPY : status;
        }
        done += chunk;
    }
    ObDereferenceObject(process);
    return STATUS_SUCCESS;
}

/* Write side, 0x2C40 shape: translate, map the page, copy, unmap. */
typedef PVOID (NTAPI *WM_MM_MAP_IO_SPACE)(ULONG_PTR PhysicalAddress, SIZE_T Length,
                                          ULONG CacheType);
typedef VOID  (NTAPI *WM_MM_UNMAP_IO_SPACE)(PVOID BaseAddress, SIZE_T Length);
static WM_MM_MAP_IO_SPACE   g_mmMapIoSpace = NULL;
static WM_MM_UNMAP_IO_SPACE g_mmUnmapIoSpace = NULL;

static NTSTATUS WmResolveMapIoSpace(VOID) {
    UNICODE_STRING name;

    if (g_mmMapIoSpace && g_mmUnmapIoSpace)
        return STATUS_SUCCESS;
    RtlInitUnicodeString(&name, L"MmMapIoSpace");
    g_mmMapIoSpace = (WM_MM_MAP_IO_SPACE)MmGetSystemRoutineAddress(&name);
    RtlInitUnicodeString(&name, L"MmUnmapIoSpace");
    g_mmUnmapIoSpace = (WM_MM_UNMAP_IO_SPACE)MmGetSystemRoutineAddress(&name);
    if (!g_mmMapIoSpace || !g_mmUnmapIoSpace)
        return STATUS_PROCEDURE_NOT_FOUND;
    return STATUS_SUCCESS;
}

static NTSTATUS WmWritePhysical(ULONG pid, ULONG_PTR address,
    PVOID kernelBuffer, SIZE_T size) {
    PEPROCESS process = NULL;
    NTSTATUS status;
    ULONG_PTR dtb;
    ULONG_PTR pa;
    SIZE_T done = 0;

    status = WmResolveCopyMemory();
    if (!NT_SUCCESS(status))
        return status;
    status = WmResolveMapIoSpace();
    if (!NT_SUCCESS(status))
        return status;

    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &process);
    if (!NT_SUCCESS(status))
        return status;

    dtb = *(ULONG_PTR*)((PUCHAR)process + WmResolveDtbOffset());

    while (done < size) {
        SIZE_T chunk = 0x1000 - ((address + done) & 0xFFF);
        PVOID mapped;
        if (chunk > size - done)
            chunk = size - done;
        status = WmTranslate(dtb, address + done, &pa);
        if (!NT_SUCCESS(status)) {
            ObDereferenceObject(process);
            return status;
        }
        mapped = g_mmMapIoSpace(pa, chunk, MmNonCached);
        if (!mapped) {
            ObDereferenceObject(process);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        __try {
            RtlCopyMemory(mapped, (PUCHAR)kernelBuffer + done, chunk);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            g_mmUnmapIoSpace(mapped, chunk);
            ObDereferenceObject(process);
            return STATUS_UNSUCCESSFUL;
        }
        g_mmUnmapIoSpace(mapped, chunk);
        done += chunk;
    }
    ObDereferenceObject(process);
    return STATUS_SUCCESS;
}

// ---------------------------------------------------------------- memory ---

static NTSTATUS WmReadRemote(ULONG pid, ULONG_PTR address,
    PVOID kernelBuffer, SIZE_T size) {
    return WmReadPhysical(pid, address, kernelBuffer, size);
}

static NTSTATUS WmWriteRemote(ULONG pid, ULONG_PTR address,
    PVOID kernelBuffer, SIZE_T size) {
    return WmWritePhysical(pid, address, kernelBuffer, size);
}

/* Used only for the PEB field read and the batch path, which the reference
 * also routes through its own walk; kept as the virtual copy for those two
 * call sites because both already hold a PEPROCESS. */
static NTSTATUS WmCopyAcross(PEPROCESS sourceProcess, ULONG_PTR sourceAddress,
    PEPROCESS targetProcess, ULONG_PTR targetAddress, SIZE_T size, PSIZE_T transferred) {
    UNICODE_STRING name;
    typedef NTSTATUS (NTAPI *WM_MM_COPY_VIRTUAL)(PEPROCESS, PVOID, PEPROCESS,
        PVOID, SIZE_T, KPROCESSOR_MODE, PSIZE_T);
    static WM_MM_COPY_VIRTUAL fn = NULL;

    if (!fn) {
        RtlInitUnicodeString(&name, L"MmCopyVirtualMemory");
        fn = (WM_MM_COPY_VIRTUAL)MmGetSystemRoutineAddress(&name);
    }
    if (!fn)
        return STATUS_PROCEDURE_NOT_FOUND;
    return fn(sourceProcess, (PVOID)sourceAddress, targetProcess,
        (PVOID)targetAddress, size, KernelMode, transferred);
}

static NTSTATUS WmAllocRemote(ULONG pid, SIZE_T size, ULONG protect,
    PULONG_PTR outAddress) {
    PEPROCESS process = NULL;
    HANDLE hProc = NULL;
    NTSTATUS status;
    PVOID base = NULL;
    SIZE_T region;

    *outAddress = 0;
    if (size == 0 || size > 0x2000000) return STATUS_INVALID_PARAMETER;
    /* No PAGE_EXECUTE_READWRITE: an RWX private region inside the game is the
       loudest allocation signature a reader can leave. Executable regions must
       be requested RX. */
    if (protect != PAGE_READWRITE && protect != PAGE_EXECUTE_READ)
        return STATUS_INVALID_PARAMETER;

    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &process);
    if (!NT_SUCCESS(status)) return status;

    status = ObOpenObjectByPointer(process, OBJ_KERNEL_HANDLE, NULL,
                                   PROCESS_VM_OPERATION, *PsProcessType,
                                   KernelMode, &hProc);
    if (NT_SUCCESS(status)) {
        region = size;
        status = ZwAllocateVirtualMemory(hProc, &base, 0, &region,
                                         MEM_COMMIT | MEM_RESERVE, protect);
        ZwClose(hProc);
    }
    ObDereferenceObject(process);

    if (!NT_SUCCESS(status)) return status;
    if (!base) return STATUS_UNSUCCESSFUL;
    *outAddress = (ULONG_PTR)base;
    return STATUS_SUCCESS;
}

/* Read a thread's registers and return errors through the request status.
 * This operation requests no suspension or register changes. */
static NTSTATUS WmThreadRegs(ULONG threadId, PWM_REGS out) {
    PETHREAD thread = NULL;
    CONTEXT ctx;
    NTSTATUS status;

    RtlZeroMemory(out, sizeof(*out));
    out->tid = threadId;

    status = PsLookupThreadByThreadId((HANDLE)(ULONG_PTR)threadId, &thread);
    if (!NT_SUCCESS(status)) return status;

    RtlZeroMemory(&ctx, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;

    status = PsGetContextThread(thread, &ctx, KernelMode);
    if (NT_SUCCESS(status)) {
        out->rip = (ULONG64)ctx.Rip;
        out->rsp = (ULONG64)ctx.Rsp;
        out->rbp = (ULONG64)ctx.Rbp;
        out->rflags = (ULONG64)ctx.EFlags;
        out->ok = 1;
    }
    ObDereferenceObject(thread);
    return status;
}

static NTSTATUS WmImageBaseOf(ULONG pid, PULONG_PTR imageBase) {
    PEPROCESS process = NULL;
    NTSTATUS status;
    PPEB peb;
    SIZE_T transferred = 0;

    *imageBase = 0;
    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &process);
    if (!NT_SUCCESS(status))
        return status;

    peb = PsGetProcessPeb(process);
    if (!peb) {
        ObDereferenceObject(process);
        return STATUS_UNSUCCESSFUL;
    }

    status = WmCopyAcross(process, (ULONG_PTR)peb + 0x10,
        PsGetCurrentProcess(), (ULONG_PTR)imageBase, sizeof(ULONG_PTR), &transferred);
    ObDereferenceObject(process);

    if (NT_SUCCESS(status) && transferred != sizeof(ULONG_PTR))
        return STATUS_PARTIAL_COPY;
    return status;
}

static NTSTATUS WmPebOf(ULONG pid, PULONG_PTR outPeb) {
    PEPROCESS process = NULL;
    NTSTATUS status;
    PPEB peb;

    *outPeb = 0;
    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &process);
    if (!NT_SUCCESS(status))
        return status;
    peb = PsGetProcessPeb(process);
    ObDereferenceObject(process);
    if (!peb)
        return STATUS_UNSUCCESSFUL;
    *outPeb = (ULONG_PTR)peb;
    return STATUS_SUCCESS;
}

static NTSTATUS WmRegionOf(ULONG pid, ULONG_PTR address, PWM_REGION out) {
    PEPROCESS process = NULL;
    HANDLE h = NULL;
    NTSTATUS status;
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T ret = 0;

    RtlZeroMemory(out, sizeof(*out));
    status = PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &process);
    if (!NT_SUCCESS(status))
        return status;
    status = ObOpenObjectByPointer(process, OBJ_KERNEL_HANDLE, NULL,
        PROCESS_QUERY_INFORMATION, *PsProcessType, KernelMode, &h);
    ObDereferenceObject(process);
    if (!NT_SUCCESS(status))
        return status;

    RtlZeroMemory(&mbi, sizeof(mbi));
    status = ZwQueryVirtualMemory(h, (PVOID)address, 0 /* MemoryBasicInformation */,
                                  &mbi, sizeof(mbi), &ret);
    ZwClose(h);
    if (!NT_SUCCESS(status))
        return status;

    out->state = mbi.State;
    out->protect = mbi.Protect;
    out->type = mbi.Type;
    out->base = (ULONG_PTR)mbi.BaseAddress;
    out->size = mbi.RegionSize;
    return STATUS_SUCCESS;
}

// ------------------------------------------------------------ client attach -

static void WmSleep(ULONG ms) {
    LARGE_INTEGER interval;
    interval.QuadPart = -(LONGLONG)ms * 10000LL;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}
/* Delete the values the client published. Without this the registry keeps
 * naming a buffer that no longer exists, and the next attach locks a VA the
 * process may have re-used for something else. */
static void WmClearPublished(void) {
    HANDLE key = NULL;
    UNICODE_STRING n;

    if (!NT_SUCCESS(WmRegOpen(&key, KEY_SET_VALUE, FALSE)))
        return;
    RtlInitUnicodeString(&n, L"ClientPid");
    ZwDeleteValueKey(key, &n);
    RtlInitUnicodeString(&n, L"ClientVa");
    ZwDeleteValueKey(key, &n);
    ZwClose(key);
}


static void WmReleaseClient(void) {
    if (g_map) {
        /* Clear the handshake first: a client that is still spinning must not
         * read a ready header for a buffer that is about to be unmapped. */
        ((WM_HEAD*)g_map)->stage = 0;
        ((WM_HEAD*)g_map)->magic = 0;
        KeMemoryBarrier();
        MmUnmapLockedPages(g_map, g_mdl);
        g_map = NULL;
    }
    if (g_mdl) {
        MmUnlockPages(g_mdl);
        IoFreeMdl(g_mdl);
        g_mdl = NULL;
    }
    if (g_client) {
        ObDereferenceObject(g_client);
        g_client = NULL;
    }
    g_clientPid = 0;
    g_clientVa = 0;
    g_clientCreate = 0;
    WmClearPublished();
    /* The worker is still running, so 2 is the honest state; the exit path
     * publishes 0 after this returns. */
    InterlockedExchange(&g_served, 0);
    if (InterlockedCompareExchange(&g_stop, 1, 1) == 0)
        WmRegSet32(L"Stage", 2);
}

/* Look the published client up, lock its buffer and publish the handshake.
 * Called at PASSIVE_LEVEL only. Every failure leaves nothing held. */
static void WmTryAttach(void) {
    ULONG pid = 0;
    ULONG64 va = 0;
    PEPROCESS process = NULL;
    KAPC_STATE apc;
    PMDL mdl = NULL;
    PVOID map = NULL;

    if (!WmRegGet32(L"ClientPid", &pid) || pid == 0)
        return;
    if (!WmRegGet64(L"ClientVa", &va) || va == 0)
        return;
    /* The published pair is the identity. Comparing the pid alone meant a
     * client that freed its buffer and published a new one was never
     * re-probed (every later request timed out), and a reused pid inherited a
     * dead client's mapping. */
    if (pid == g_clientPid && va == g_clientVa && g_map)
        return;                       /* already ours, nothing to do */
    if (g_map)
        WmReleaseClient();

    if (!NT_SUCCESS(PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)pid, &process)))
        return;

    KeStackAttachProcess(process, &apc);
    mdl = IoAllocateMdl((PVOID)(ULONG_PTR)va, WM_BUF_SIZE, FALSE, FALSE, NULL);
    if (mdl) {
        __try {
            MmProbeAndLockPages(mdl, UserMode, IoModifyAccess);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            IoFreeMdl(mdl);
            mdl = NULL;
        }
    }
    KeUnstackDetachProcess(&apc);

    if (mdl) {
        map = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                           NormalPagePriority | MdlMappingNoExecute);
        if (!map) {
            MmUnlockPages(mdl);
            IoFreeMdl(mdl);
            mdl = NULL;
        }
    }
    if (!map) {
        ObDereferenceObject(process);
        return;
    }

    g_client = process;
    g_clientPid = pid;
    g_clientVa = va;
    g_clientCreate = PsGetProcessCreateTimeQuadPart(process);
    g_mdl = mdl;
    g_map = map;

    {
        WM_HEAD* head = (WM_HEAD*)g_map;
        WM_REQ* req = (WM_REQ*)((PUCHAR)g_map + WM_REQ_OFF);

        req->flag = 0;
        req->status = 0;
        req->reply_len = 0;
        head->session = g_key;
        KeMemoryBarrier();
        head->magic = WM_MAGIC;
        head->stage = WM_STAGE_READY;
    }
}

// ------------------------------------------------------------------ serve ---

/* Run one request. The reply body and WM_REPLY_LEN are written by the caller
 * after this returns, so a failure still yields a well-formed reply. */
static NTSTATUS WmRunOp(WM_REQ* req, PULONG replyLen) {
    PUCHAR body = (PUCHAR)g_map + WM_BODY_OFF;

    *replyLen = 0;

    switch (req->op) {
    case WM_OP_PING:
        return STATUS_SUCCESS;

    case WM_OP_READ:
        if (req->count == 0 || req->count > WM_MAX_TRANSFER)
            return STATUS_INVALID_PARAMETER;
        if (!NT_SUCCESS(WmReadRemote(req->pid, (ULONG_PTR)req->address,
                                     body, req->count)))
            return STATUS_PARTIAL_COPY;
        *replyLen = req->count;
        return STATUS_SUCCESS;

    case WM_OP_WRITE:
        if (req->count == 0 || req->count > WM_MAX_TRANSFER)
            return STATUS_INVALID_PARAMETER;
        return WmWriteRemote(req->pid, (ULONG_PTR)req->address, body, req->count);

    case WM_OP_BASE: {
        ULONG_PTR base = 0;
        NTSTATUS st = WmImageBaseOf(req->pid, &base);
        if (NT_SUCCESS(st)) {
            *(ULONG64*)body = (ULONG64)base;
            *replyLen = sizeof(ULONG64);
        }
        return st;
    }

    case WM_OP_PEB: {
        ULONG_PTR peb = 0;
        NTSTATUS st = WmPebOf(req->pid, &peb);
        if (NT_SUCCESS(st)) {
            *(ULONG64*)body = (ULONG64)peb;
            *replyLen = sizeof(ULONG64);
        }
        return st;
    }

    case WM_OP_REGION: {
        WM_REGION region;
        NTSTATUS st = WmRegionOf(req->pid, (ULONG_PTR)req->address, &region);
        if (NT_SUCCESS(st)) {
            RtlCopyMemory(body, &region, sizeof(region));
            *replyLen = sizeof(region);
        }
        return st;
    }

    case WM_OP_BATCH: {
        /* The descriptors and the reply share the buffer, so the table is
         * copied out before any data is written back. */
        WM_BATCH_ITEM items[WM_BATCH_MAX];
        PUCHAR data = (PUCHAR)g_map + WM_BATCH_DATA;
        PUCHAR flags;
        ULONG total = 0;
        ULONG i;

        if (req->count == 0 || req->count > WM_BATCH_MAX)
            return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(items, (PUCHAR)g_map + WM_BATCH_TAB,
                      req->count * sizeof(WM_BATCH_ITEM));

        for (i = 0; i < req->count; i++) {
            if (items[i].size == 0 || items[i].size > WM_BATCH_BUDGET)
                return STATUS_INVALID_PARAMETER;
            if (items[i].offset > WM_BATCH_BUDGET ||
                items[i].size > WM_BATCH_BUDGET - items[i].offset)
                return STATUS_INVALID_PARAMETER;
            total += items[i].size;
        }
        if (total > WM_BATCH_BUDGET)
            return STATUS_INVALID_PARAMETER;

        flags = data + total;
        RtlZeroMemory(data, (SIZE_T)total + req->count);

        /* Each descriptor goes through the same physical path as a single
         * read, so the batch op leaves the same footprint as one read. */
        for (i = 0; i < req->count; i++) {
            NTSTATUS one = WmReadRemote(req->pid, (ULONG_PTR)items[i].address,
                data + items[i].offset, (SIZE_T)items[i].size);
            if (NT_SUCCESS(one))
                flags[i] = 1;
            else
                RtlZeroMemory(data + items[i].offset, items[i].size);
        }
        *replyLen = total + req->count;
        return STATUS_SUCCESS;
    }

    case WM_OP_ALLOC: {
        ULONG_PTR allocated = 0;
        NTSTATUS st = WmAllocRemote(req->pid, (SIZE_T)req->count, req->a, &allocated);
        if (NT_SUCCESS(st)) {
            *(ULONG64*)body = (ULONG64)allocated;
            *replyLen = sizeof(ULONG64);
        }
        return st;
    }

    case WM_OP_CONTEXT: {
        WM_REGS regs;
        NTSTATUS st = WmThreadRegs(req->a, &regs);
        if (NT_SUCCESS(st)) {
            RtlCopyMemory(body, &regs, sizeof(regs));
            *replyLen = sizeof(regs);
        }
        return st;
    }

    default:
        return STATUS_NOT_IMPLEMENTED;
    }
}

/* Returns 1 when a request was serviced, 0 when the flag was already clear. */
static int WmService(void) {
    WM_REQ* req = (WM_REQ*)((PUCHAR)g_map + WM_REQ_OFF);
    NTSTATUS status;
    ULONG replyLen = 0;
    ULONG op;

    if (InterlockedCompareExchange((volatile LONG*)&req->flag, 1, 1) == 0)
        return 0;

    op = req->op;
    if (req->key != g_key) {
        status = STATUS_ACCESS_DENIED;
    } else if (op == WM_OP_STOP) {
        status = STATUS_SUCCESS;
    } else {
        status = WmRunOp(req, &replyLen);
    }

    req->status = status;
    req->reply_len = replyLen;
    KeMemoryBarrier();
    if (op == WM_OP_STOP && req->key == g_key)
        InterlockedExchange(&g_stop, 1);
    InterlockedExchange((volatile LONG*)&req->flag, 0);
    return 1;
}

// ---------------------------------------------------------------- worker ----

static VOID WmWorker(PVOID context) {
    ULONG idle = 0;
    ULONG tick = 0;

    UNREFERENCED_PARAMETER(context);

    for (;;) {
        if (InterlockedCompareExchange(&g_stop, 1, 1))
            break;

        if (!g_map) {
            WmTryAttach();
            if (!g_map) {
                WmSleep(10);
                continue;
            }
        }

        if (WmService()) {
            idle = 0;
            /* First answered request: publish 3, once. */
            if (InterlockedExchange(&g_served, 1) == 0)
                WmRegSet32(L"Stage", 3);
        }

        /* Detect a dead client now and then instead of on every idle pass:
         * the lookup is cheap but not free, and the overlay dying must release
         * the MDL rather than leave the pages locked until reboot. */
        if (((++tick) & 0x3FF) == 0 && g_clientPid) {
            PEPROCESS probe = NULL;
            if (!NT_SUCCESS(PsLookupProcessByProcessId((HANDLE)(ULONG_PTR)g_clientPid, &probe))) {
                WmReleaseClient();
            } else {
                /* Same pid, different process: the buffer belonged to a dead
                 * client, and keeping it mapped would pin its pages until
                 * reboot and block the next client. */
                if (PsGetProcessCreateTimeQuadPart(probe) != g_clientCreate)
                    WmReleaseClient();
                else
                    ObDereferenceObject(probe);
            }
            if (!g_map)
                continue;
        }

        if (++idle < WM_SPIN) {
            _mm_pause();
            continue;
        }
        idle = 0;
        WmSleep(1);
    }

    WmReleaseClient();
    WmRegSet32(L"Stage", 0);
}

// ---------------------------------------------------------------- startup ---

static VOID WmStartup(PVOID context) {
    HANDLE thread = NULL;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(context);

    {
        /* Publish the boot id this image actually used, not just the key it
         * derived from it. The launcher then compares one number against the
         * registry BootId instead of re-deriving the key, so a value left by
         * an earlier boot can be told apart from a live image without the two
         * derivations having to stay in step. */
        ULONG bootId = 0;
        if (!NT_SUCCESS(WmReadBootId(&bootId)))
            bootId = 0;
        WmRegSet32(L"BootId", bootId);
    }
    /* Protocol marker. An image that predates the mailbox publishes Key but
     * never this, so the launcher can tell "an older build is still resident"
     * from "a mailbox image of this boot is live" without guessing. */
    WmRegSet32(L"Proto", 1);
    g_key = WmComputeKey();
    WmRegSet32(L"Key", g_key);
    WmRegSet32(L"SessionId", g_key);
    WmRegSet32(L"BootState", 0);
    WmRegSet32(L"Stage", 1);

    status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                  WmWorker, NULL);
    if (!NT_SUCCESS(status)) {
        WmRegSet32(L"BootState", (ULONG)status);
        return;
    }
    ZwClose(thread);
    WmRegSet32(L"Stage", 2);
}

// ---------------------------------------------------------------- entry -----

/* Keep the mapped entry point limited to queueing initialisation work. */
NTSTATUS DriverEntry(PVOID parameterOne, PVOID parameterTwo) {
    static WORK_QUEUE_ITEM initItem;
    UNREFERENCED_PARAMETER(parameterOne);
    UNREFERENCED_PARAMETER(parameterTwo);

    /* A work item instead of doing the work here: object and registry calls
       need PASSIVE_LEVEL and a real thread context, which DriverEntry does not
       have under the mapper's entry invocation.

       Honest limitation: WmStartup then calls PsCreateSystemThread with WmWorker
       as the start address, so this image DOES appear as a thread start address
       outside every loaded module. That is the one remaining enumerable trace
       (NtQuerySystemInformation SystemProcessInformation -> thread start
       address). Removing it needs a callback or a hijacked kernel thread, both
       of which cost more than they hide. The reference build has the same
       trace; do not claim otherwise. */
    ExInitializeWorkItem(&initItem, WmStartup, NULL);
    ExQueueWorkItem(&initItem, DelayedWorkQueue);
    return STATUS_SUCCESS;
}

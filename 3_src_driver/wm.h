#ifndef WM_H
#define WM_H

/*
 * Wire contract for the KpPod transport.
 *
 * There is no device and no IOCTL. The driver creates no object at all: no
 * IoCreateDevice, no symbolic link, no IoCreateDriver, no IofCompleteRequest.
 * That is the whole point of this design - there is no IRP surface to
 * enumerate, no \Device entry to open and no dispatch routine in any call
 * stack.
 *
 * Transport:
 *   1. The client VirtualAllocs one WM_BUF_SIZE buffer (page aligned, RW).
 *   2. It writes ClientPid (DWORD) and ClientVa (QWORD) to
 *      HKLM\SYSTEM\KpPod, the same key that carries the session key.
 *   3. The driver looks the pid up, attaches to the process, locks the buffer
 *      with an MDL and maps it into kernel space. It then writes the header:
 *      magic 'RWMT', stage WM_STAGE_READY, session id.
 *   4. The client posts requests in the buffer itself and spins on the flag.
 *
 * Keep this file, 2_src_port/rr_mem.c and 2_src_port/aio_launcher.c in step: a
 * mismatch shows up as an unanswered request, and a successful call alone does
 * not prove compatibility.
 */

#define WM_MAGIC        0x544D5752u   /* 'RWMT' in the shared header          */
#define WM_STAGE_READY  3u            /* header.stage once the MDL is mapped  */

#define WM_BUF_SIZE     0x20000u      /* the whole shared buffer              */
#define WM_HEAD_OFF     0x00000u
#define WM_REQ_OFF      0x00040u
#define WM_REPLY_LEN    0x00070u      /* ULONG: bytes written to the body     */
#define WM_BODY_OFF     0x00080u      /* reply / write payload                */
#define WM_BATCH_TAB    0x00080u      /* 64 * 16 = 0x400 bytes of descriptors */
#define WM_BATCH_DATA   0x00480u      /* past the 64 descriptors: 0x80 + 0x400 */

#define WM_MAX_TRANSFER 0x10000u
#define WM_BATCH_MAX    64
#define WM_BATCH_BUDGET 0xF000u

/* Offset 0. Written by the driver once the buffer is locked. */
typedef struct _WM_HEAD {
    ULONG magic;
    ULONG stage;
    ULONG session;
    ULONG reserved;
} WM_HEAD, *PWM_HEAD;

/* Offset 0x40. The flag is the handshake: the client stores 1, the driver
 * clears it to 0 when the request has been fully serviced (status and reply
 * body already written), so a zero flag always means "the reply is valid". */
typedef struct _WM_REQ {
    ULONG   flag;
    ULONG   op;
    ULONG   key;        /* must equal the session key, else 0xC0000022 */
    ULONG   status;     /* out: NTSTATUS                              */
    ULONG   pid;
    ULONG   count;      /* size in bytes, or batch entry count        */
    ULONG64 address;
    ULONG   a;
    ULONG   b;
    ULONG64 c;
    ULONG   reply_len;  /* offset 0x70 == WM_REPLY_LEN; driver writes it */
    ULONG   pad[3];
} WM_REQ, *PWM_REQ;

/* One batch descriptor, read from WM_BATCH_TAB. offset is the destination
 * offset inside the reply data area at WM_BATCH_DATA. */
typedef struct _WM_BATCH_ITEM {
    ULONG   offset;
    ULONG   size;
    ULONG64 address;
} WM_BATCH_ITEM, *PWM_BATCH_ITEM;

/* WM_OP_REGION reply, written at WM_BODY_OFF. */
typedef struct _WM_REGION {
    ULONG   state;
    ULONG   protect;
    ULONG   type;
    ULONG   pad;
    ULONG64 base;
    ULONG64 size;
} WM_REGION, *PWM_REGION;

/* WM_OP_CONTEXT reply, written at WM_BODY_OFF. */
typedef struct _WM_REGS {
    ULONG   tid;
    ULONG   ok;
    ULONG64 rflags;
    ULONG64 rbp;
    ULONG64 rsp;
    ULONG64 rip;
} WM_REGS, *PWM_REGS;

/* Operations. */
#define WM_OP_PING      0u
#define WM_OP_READ      1u    /* pid, address, count -> body                  */
#define WM_OP_WRITE     2u    /* pid, address, count, body ->                 */
#define WM_OP_BASE      3u    /* pid -> u64 image base at body                */
#define WM_OP_PEB       4u    /* pid -> u64 PEB at body                       */
#define WM_OP_REGION    5u    /* pid, address -> WM_REGION at body            */
#define WM_OP_BATCH     6u    /* pid, count, table at WM_BATCH_TAB            */
#define WM_OP_ALLOC     8u    /* pid, count, a=protect -> u64 at body         */
#define WM_OP_CONTEXT   9u    /* a=tid -> WM_REGS at body                     */
#define WM_OP_STOP      0xFFu /* terminate the worker; replies, then stops    */

/* Registry key the launcher creates before mapping and the driver publishes
 * into: Key (DWORD), SessionId (DWORD), Stage (DWORD), BootState (DWORD),
 * ClientPid (DWORD, client), ClientVa (QWORD, client). */
#define WM_REG_PATH     L"\\Registry\\Machine\\SYSTEM\\KpPod"

#endif /* WM_H */

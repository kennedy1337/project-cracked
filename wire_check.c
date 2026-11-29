/* wire_check.c - prove the driver's wm.h and the client's hand-declared
 * structs describe the same bytes. Compile and run; any mismatch exits 1.
 *
 * The client cannot include wm.h (it is ntddk-only), so the two declarations
 * are copied here verbatim from 2_src_port/rr_mem.c and compared field by
 * field against the driver header. A silent disagreement between them is the
 * failure this exists to catch: the request would be answered with the wrong
 * fields and no error.
 */
#include <stdio.h>
#include <stddef.h>

/* ---- driver side: 3_src_driver/wm.h, types reduced to plain C ---- */
typedef unsigned long  U32;
typedef unsigned long long U64;

#define WM_BUF_SIZE     0x20000u
#define WM_HEAD_OFF     0x00000u
#define WM_REQ_OFF      0x00040u
#define WM_REPLY_LEN    0x00070u
#define WM_BODY_OFF     0x00080u
#define WM_BATCH_TAB    0x00080u
#define WM_BATCH_DATA   0x00480u
#define WM_BATCH_MAX    64
#define WM_BATCH_BUDGET 0xF000u
#define WM_MAX_TRANSFER 0x10000u

typedef struct _D_HEAD { U32 magic, stage, session, reserved; } D_HEAD;
typedef struct _D_REQ {
    U32 flag, op, key, status, pid, count;
    U64 address;
    U32 a, b;
    U64 c;
    U32 reply_len;
    U32 pad[3];
} D_REQ;
typedef struct _D_ITEM { U32 offset, size; U64 address; } D_ITEM;
typedef struct _D_REGION { U32 state, protect, type, pad; U64 base, size; } D_REGION;
typedef struct _D_REGS { U32 tid, ok; U64 rflags, rbp, rsp, rip; } D_REGS;

/* ---- client side: 2_src_port/rr_mem.c, copied verbatim ---- */
#pragma pack(push, 8)
typedef struct { U32 magic, stage, session, reserved; } C_HEAD;
typedef struct {
    U32   flag;
    U32   op;
    U32   key;
    U32   status;
    U32   pid;
    U32   count;
    U64   address;
    U32   a;
    U32   b;
    U64   c;
    U32   reply_len;
    U32   pad[3];
} C_REQ;
typedef struct { U32 offset, size; U64 address; } C_ITEM;
typedef struct { U32 state, protect, type, pad; U64 base, size; } C_REGION;
typedef struct { U32 tid, ok; U64 rflags, rbp, rsp, rip; } C_REGS;
#pragma pack(pop)

static int fails;
static void eq(const char* what, size_t a, size_t b) {
    if (a != b) { printf("MISMATCH %-34s driver=%zu client=%zu\n", what, a, b); fails++; }
    else        printf("ok       %-34s %zu\n", what, a);
}

int main(void) {
    printf("-- struct sizes --\n");
    eq("sizeof HEAD",   sizeof(D_HEAD),   sizeof(C_HEAD));
    eq("sizeof REQ",    sizeof(D_REQ),    sizeof(C_REQ));
    eq("sizeof ITEM",   sizeof(D_ITEM),   sizeof(C_ITEM));
    eq("sizeof REGION", sizeof(D_REGION), sizeof(C_REGION));
    eq("sizeof REGS",   sizeof(D_REGS),   sizeof(C_REGS));

    printf("-- REQ field offsets --\n");
    eq("flag",      offsetof(D_REQ, flag),      offsetof(C_REQ, flag));
    eq("op",        offsetof(D_REQ, op),        offsetof(C_REQ, op));
    eq("key",       offsetof(D_REQ, key),       offsetof(C_REQ, key));
    eq("status",    offsetof(D_REQ, status),    offsetof(C_REQ, status));
    eq("pid",       offsetof(D_REQ, pid),       offsetof(C_REQ, pid));
    eq("count",     offsetof(D_REQ, count),     offsetof(C_REQ, count));
    eq("address",   offsetof(D_REQ, address),   offsetof(C_REQ, address));
    eq("a",         offsetof(D_REQ, a),         offsetof(C_REQ, a));
    eq("b",         offsetof(D_REQ, b),         offsetof(C_REQ, b));
    eq("c",         offsetof(D_REQ, c),         offsetof(C_REQ, c));
    eq("reply_len", offsetof(D_REQ, reply_len), offsetof(C_REQ, reply_len));

    printf("-- buffer layout invariants --\n");
    /* Absolute offsets inside the shared buffer, not struct-relative ones. */
    eq("REQ ends at BODY",   WM_REQ_OFF + sizeof(D_REQ), WM_BODY_OFF);
    eq("reply_len at 0x70",  WM_REQ_OFF + offsetof(D_REQ, reply_len), WM_REPLY_LEN);
    eq("HEAD ends before REQ", 1, sizeof(D_HEAD) <= WM_REQ_OFF);
    eq("table starts at BODY+", WM_BATCH_TAB, WM_BODY_OFF);
    /* The batch table is 64*16 and must end before the data area. */
    eq("table end <= data",  WM_BATCH_TAB + WM_BATCH_MAX * sizeof(D_ITEM), WM_BATCH_DATA);
    /* Worst-case reply must fit in the buffer. */
    if (WM_BATCH_DATA + WM_BATCH_BUDGET + WM_BATCH_MAX > WM_BUF_SIZE) {
        printf("MISMATCH batch reply overruns the buffer\n"); fails++;
    } else {
        printf("ok       batch reply fits                %u\n",
               (unsigned)(WM_BATCH_DATA + WM_BATCH_BUDGET + WM_BATCH_MAX));
    }

    printf(fails ? "\nWIRE_FAIL (%d)\n" : "\nWIRE_OK\n", fails);
    return fails ? 1 : 0;
}

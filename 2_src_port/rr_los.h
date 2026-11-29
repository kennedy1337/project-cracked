/* rr_los.h - Lifecycle and three-state line-of-sight query interface. */
#ifndef RR_LOS_H
#define RR_LOS_H
#include "rr_game.h"
#include "rr_los_geom.h"
/* Reader-owned background worker; returns UNKNOWN while snapshots are stale. */
int rr_los_start(void);
void rr_los_stop(void);
int rr_los_check(RR_V3 start, RR_V3 end);

/* Capture worker counters, for a status dump or a debugger. Reading them costs
 * nothing and nothing is logged per frame. */
typedef struct {
    unsigned static_attempts,static_ok,static_fail;
    unsigned runtime_attempts,runtime_ok,runtime_fail,refresh_ok,refresh_fail;
    unsigned static_ms,runtime_ms;   /* duration of the last capture */
    int ready;                       /* last published telemetry state 0/1/2 */
    int static_nodes,static_bodies;  /* sizes of the published snapshots */
    int runtime_static_nodes,runtime_items,runtime_bodies;
} RR_LOS_DIAG;
void rr_los_diag(RR_LOS_DIAG* out);
#endif

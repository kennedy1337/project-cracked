/* rr_aim.h - Target-region selection and bounded mouse-steering math. */
#ifndef RR_AIM_H
#define RR_AIM_H
#include "rr_game.h"
/* Profile IDs 0..6 retain their saved-setting meanings. Each full-rig area
 * chooses among real joints; ties use renderer order.
 */
enum { RR_AIM_HEAD, RR_AIM_NECK, RR_AIM_CHEST, RR_AIM_PELVIS,
       RR_AIM_CLOSEST, RR_AIM_ARMS, RR_AIM_LEGS, RR_AIM_FACE,
       RR_AIM_HANDS, RR_AIM_FEET, RR_AIM_GROUP_COUNT };
int rr_aim_bone_in_group(int group, int bone);
int rr_aim_point(const RR_PLAYER* player, int group, const RR_CAMERA* camera,
                 int width, int height, RR_V3* out);
/* When choosing among points, prefer the closest one whose ray is clear. */
int rr_aim_visible_point(const RR_PLAYER* player, int group, const RR_CAMERA* camera,
                         int width, int height, RR_V3* out, int (*clear)(RR_V3, RR_V3));

struct BR_Config;
typedef struct {
    const RR_PLAYER* player;
    RR_V3 point;
    float dx, dy;
} RR_AIM_PICK;

/* A held lock restricts selection to the original player, even outside the acquisition ring. */
RR_AIM_PICK rr_aim_pick(const RR_PLAYER* players, int count, const RR_CAMERA* camera,
                       int width, int height, const struct BR_Config* config,
                       uint64_t locked_addr, int32_t locked_id, int (*clear)(RR_V3, RR_V3));

/* Per-axis steering state. cal is only a starting guess: each tick compares the
 * error it was given with the error the next snapshot reports, and learns how
 * many mouse counts this game really needs per pixel. est is that learned
 * ratio in counts per reference pixel (1080p / 60 degrees vertical).
 */
typedef struct {
    float carry;    /* sub-count remainder carried into the next tick */
    float est;      /* counts per reference pixel, 0 until measured */
    float prev_err; /* scaled error the previous step was computed from */
    float prev_out; /* mouse counts that step emitted */
    unsigned char have;
} RR_AIM_AXIS;

typedef struct { RR_AIM_AXIS x, y; unsigned char snap; } RR_AIM_STEER;
/* Convert a fresh projected error into bounded mouse counts.
 * cal is 100 times the mouse counts per reference pixel at 1080p and 60-degree
 * vertical FOV. Measure it with --aimtest after changing game sensitivity.
 * A value of 100 assumes one mouse count per reference pixel. It seeds the
 * first step only; a wrong value costs one extra tick, not a permanent lag.
 */
void rr_aim_step(RR_AIM_STEER* state, float dx, float dy, float fov, int height,
                 int smooth, int cal, unsigned elapsed_ms, int firing, int* mx, int* my);
/* Humanized targeting. A real player does not hold one joint forever: each
 * acquired target gets a bone rolled from a weighted mix (head, neck, upper
 * chest), and the aim point drifts by a few pixels instead of sitting exactly
 * on the same joint at zero variance for a whole session. The state is keyed
 * by the target, so the bone is stable for the life of the lock and only
 * re-rolls when a different player is acquired. */
typedef struct {
    uint64_t addr;
    int32_t id;
    int group;          /* aim group chosen for the current lock */
    int have;           /* a lock has been rolled; group 0 (head) is valid */
    float jx, jy;       /* eased tremor, -1..1 of the amplitude */
    float tx, ty;       /* tremor target, -1..1 */
    unsigned rolled_at; /* last tremor re-roll, ms */
    unsigned seed;
} RR_AIM_HUMAN;

/* Bone for this target: a new lock rolls the weighted mix, an existing lock
 * keeps the bone it already chose. head_pct is the head share, 0..100; the
 * remainder splits between neck and upper chest. Returns RR_AIM_HEAD,
 * RR_AIM_NECK or RR_AIM_CHEST. */
int rr_aim_human_group(RR_AIM_HUMAN* h, uint64_t addr, int32_t id, int head_pct);

/* Point on that bone, using the same joints the group names (full rig when the
 * game has a skeleton, estimated anchors otherwise). Returns 0 when the joint
 * is unavailable, so the caller keeps the point it already had. */
int rr_aim_human_point(const RR_PLAYER* p, int group, const RR_CAMERA* cam,
                       int width, int height, RR_V3* out);

/* Drifting hand tremor in screen pixels, added to the steering error. The
 * offset is eased toward a new random target every ~220 ms: a per-frame random
 * value is jitter, a drifting one is a hand. */
void rr_aim_human_jitter(RR_AIM_HUMAN* h, int amplitude_px, unsigned now_ms,
                         float* dx, float* dy);


/* lead_ms is the network latency the shot must be led by: on a distant server
 * the shot is resolved against where the target was one round trip ago, so the
 * local smoothing delay is not the only lag that has to be extrapolated. */
/* Frames kept for the velocity fit. Six frames span ~100 ms at the loop rate,
 * enough to average out replication jitter without lagging a direction change. */
#define RR_AIM_HIST 6

/* Velocity from a position history, in metres per second, plus a 0..1
 * confidence so a stationary or erratic target does not get flung. */
int rr_aim_velocity(const RR_V3* pos, const unsigned* at, int n,
                    float* out_vx, float* out_vz, float* out_conf);

/* Lead a point by a fitted velocity across the total delay: filter lag,
 * snapshot age, network latency and projectile flight all at once.
 * max_lead_m bounds the extrapolation: a torso-width cap keeps shots on the
 * body at low latency, but a distant server asks for a larger lead, so the
 * caller sets the cap rather than having it fixed here. */
int rr_aim_lead_point(RR_V3 point, float vx, float vz, float conf,
                      unsigned sample_anchor_ms, unsigned now_ms,
                      int smooth, int lead_ms, float flight_ms,
                      float max_lead_m, RR_V3* out);

int rr_aim_motion_point(RR_V3 point, RR_V3 position, RR_V3 previous,
                        unsigned sample_ms, unsigned age_ms, int smooth, int lead_ms,
                        float flight_ms, RR_V3* out);
#endif

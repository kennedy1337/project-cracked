/* rr_aim.c - Select target points and convert projected errors to mouse counts.
 * Selection uses snapshot data; the caller decides whether to send input.
 */
#include "rr_aim.h"
#include "rr_cham_anchors.h"
#include "rr_body_joints.h"
#include "menu_bridge.h"
#include <math.h>

RR_AIM_PICK rr_aim_pick(const RR_PLAYER* players, int count, const RR_CAMERA* camera,
                       int width, int height, const BR_Config* config,
                       uint64_t locked_addr, int32_t locked_id, int (*clear)(RR_V3, RR_V3)) {
    RR_AIM_PICK best = {0};
    float best_priority = INFINITY, best_d2 = INFINITY;
    float cx = width * 0.5f, cy = height * 0.5f;
    float radius = (float)(config->aa_fov_px > 0 ? config->aa_fov_px : 150);
    float limit = locked_addr ? INFINITY : radius * radius;
    int group = config->aa_bone;
    for (int i = 0; i < count; ++i) {
        const RR_PLAYER* p = &players[i];
        if (locked_addr && (p->addr != locked_addr || p->id != locked_id)) continue;
        if (!p->addr || !p->valid || p->dead || p->is_vehicle || p->is_loot || p->local || p->hidden_in_object) continue;
        if (!rr_relationship_allowed(p->relationships, config->aa_target_clan, config->aa_target_police)) continue;
        if (!isfinite(p->dist) || (config->aa_dist > 0 && p->dist > (float)config->aa_dist)) continue;

        float sx, sy;
        RR_V3 point;
        if (!rr_aim_point(p, group, camera, width, height, &point) ||
            !game_w2s(camera, &point, width, height, &sx, &sy)) continue;
        float dx = sx - cx, dy = sy - cy;
        float d2 = dx*dx + dy*dy;
        if (!isfinite(d2) || d2 > limit) continue;
        /* Keep acquisition outside the FOV cheap. If the nearest member is
         * blocked, search the same area for another visible joint. */
        if (clear && !clear(camera->pos,point)) {
            if (!rr_aim_visible_point(p,group,camera,width,height,&point,clear) ||
                !game_w2s(camera,&point,width,height,&sx,&sy)) continue;
            dx=sx-cx; dy=sy-cy; d2=dx*dx+dy*dy;
            if (!isfinite(d2) || d2>limit) continue;
        }
        /* Deadzone: inside this radius the crosshair is close enough that more
         * steering only jitters. The target still counts as acquired, so the
         * pick reports it and autofire can fire, but the step below is skipped. */
        if (config->aa_deadzone > 0 && sqrtf(d2) < (float)config->aa_deadzone) {
            /* Report the target but request no correction: the caller still
             * sees an acquisition (autofire keeps working) while the crosshair
             * stays put instead of dithering around the bone. */
            best = (RR_AIM_PICK){p, point, 0.0f, 0.0f};
            best_d2 = d2;
            break;
        }
        float priority = config->aa_closest_first ? p->dist : d2;
        if (priority < best_priority || (priority == best_priority && d2 < best_d2)) {
            best = (RR_AIM_PICK){p, point, dx, dy};
            best_priority = priority;
            best_d2 = d2;
        }
        if (locked_addr) break;
    }
    return best;
}

static float aim_response_ms(int smooth) {
    /* Closed-loop time constant of the steering filter, and the lag the motion
     * lead compensates. The range is bounded at the top so that at the loop's
     * 15 ms minimum tick the exponential share stays above the floor below;
     * when the floor does not bind, the lead cancels the lag exactly instead
     * of over-leading a moving target.
     */
    return 10.0f + 2.5f * fmaxf(1.0f, fminf(10.0f, (float)smooth));
}

/* Least-squares velocity over the recent samples.
 *
 * A single pair of frames gives speed with an error of jitter/sample_ms, which at
 * 16 ms is metres per second: useless. Fitting a line through 3-6 samples cuts
 * that error by an order of magnitude and also yields a residual, which is used
 * as the confidence. A target that is standing still fits a flat line with a
 * tiny residual, so it reports near-zero velocity and gets no lead at all; a
 * turning target has a large residual and has its lead faded out, because
 * extrapolating a turn is how you miss.
 */
int rr_aim_velocity(const RR_V3* pos, const unsigned* at, int n,
                    float* out_vx, float* out_vz, float* out_conf) {
    if (out_vx) *out_vx = 0.0f;
    if (out_vz) *out_vz = 0.0f;
    if (out_conf) *out_conf = 0.0f;
    if (!pos || !at || n < 2) return 0;
    if (n > RR_AIM_HIST) n = RR_AIM_HIST;

    double st = 0.0, stt = 0.0, sx = 0.0, sz = 0.0, stx = 0.0, stz = 0.0;
    int used = 0;
    for (int i = 0; i < n; ++i) {
        if (!isfinite(pos[i].x) || !isfinite(pos[i].z)) continue;
        double t = (double)at[i] * 0.001;
        st += t; stt += t * t;
        sx += pos[i].x; sz += pos[i].z;
        stx += t * pos[i].x; stz += t * pos[i].z;
        ++used;
    }
    if (used < 2) return 0;
    double den = used * stt - st * st;
    if (fabs(den) < 1e-9) return 0;
    double vx = (used * stx - st * sx) / den;
    double vz = (used * stz - st * sz) / den;

    /* Residual: how well a straight line explains the samples. */
    double bx = (sx - vx * st) / used;
    double bz = (sz - vz * st) / used;
    double resid = 0.0, span = 0.0;
    for (int i = 0; i < n; ++i) {
        if (!isfinite(pos[i].x) || !isfinite(pos[i].z)) continue;
        double t = (double)at[i] * 0.001;
        double ex = pos[i].x - (bx + vx * t), ez = pos[i].z - (bz + vz * t);
        resid += ex * ex + ez * ez;
    }
    resid = sqrt(resid / used);

    double speed = hypot(vx, vz);
    /* Fade in over the noise floor, fade out as the path stops being a line. */
    double conf = (speed - 0.35) / 1.2;
    if (conf < 0.0) conf = 0.0; if (conf > 1.0) conf = 1.0;
    /* resid is in metres; above ~0.25 m of scatter per sample the fit is
     * describing a turn or noise, not travel, so lead is scaled down. */
    double quality = 1.0 - resid * 2.0;
    if (quality < 0.0) quality = 0.0; if (quality > 1.0) quality = 1.0;
    conf *= quality;

    (void)span;
    if (out_vx) *out_vx = (float)vx;
    if (out_vz) *out_vz = (float)vz;
    if (out_conf) *out_conf = (float)conf;
    return 1;
}

int rr_aim_lead_point(RR_V3 point, float vx, float vz, float conf,
                      unsigned sample_anchor_ms, unsigned now_ms,
                      int smooth, int lead_ms, float flight_ms,
                      float max_lead_m, RR_V3* out) {
    if (!out) return 0;
    *out = point;
    if (!isfinite(vx) || !isfinite(vz) || !(conf > 0.0f)) return 0;
    if (conf > 1.0f) conf = 1.0f;
    unsigned age = now_ms >= sample_anchor_ms ? now_ms - sample_anchor_ms : 0;
    if (age > 200) age = 200;
    float lead = lead_ms > 0 ? (float)lead_ms : 0.0f;
    if (lead > 300.0f) lead = 300.0f;
    if (!isfinite(flight_ms) || flight_ms < 0.0f) flight_ms = 0.0f;
    if (flight_ms > 1200.0f) flight_ms = 1200.0f;
    /* Every millisecond between the server sampling this position and the round
     * arriving moves the target; the lead must cover all of them. */
    float seconds = (aim_response_ms(smooth) + (float)age + lead + flight_ms) * 0.001f;
    if (seconds > 1.20f) seconds = 1.20f;
    seconds *= conf;
    /* The lead has to stay inside the target at low latency: a 175 ms ping
     * against a 5 m/s player asks for 0.87 m while a torso is ~0.44 m wide, and
     * an unclamped prediction puts the crosshair beside them. That reasoning
     * only holds while the cap is smaller than the true lead though - on a
     * distant server the required lead exceeds it and the cap becomes a
     * guaranteed miss, so it is a setting rather than a constant. */
    float lead_x = vx * seconds, lead_z = vz * seconds;
    float lead_m = hypotf(lead_x, lead_z);
    if (!isfinite(max_lead_m) || max_lead_m <= 0.0f) max_lead_m = 0.22f;
    if (max_lead_m > 5.0f) max_lead_m = 5.0f;
    if (lead_m > max_lead_m) {
        float k = max_lead_m / lead_m;
        lead_x *= k;
        lead_z *= k;
    }
    out->x = point.x + lead_x;
    out->z = point.z + lead_z;
    return 1;
}

int rr_aim_motion_point(RR_V3 point, RR_V3 position, RR_V3 previous,
                        unsigned sample_ms, unsigned age_ms, int smooth, int lead_ms,
                        float flight_ms, RR_V3* out) {
    if (!out || sample_ms < 8 || sample_ms > 120 || age_ms > 80) return 0;
    float mx = position.x - previous.x;
    float mz = position.z - previous.z;
    float moved = hypotf(mx, mz);
    /* A standing character still jitters by a few millimetres between samples.
     * Over an 8 ms sample that reads as metres per second, and leading it would
     * push the crosshair off a target that is not moving at all. Require a
     * displacement only real locomotion produces. */
    if (!(moved >= 0.02f)) return 0;
    float speed = moved * 1000.0f / (float)sample_ms;
    if (!(speed >= 0.6f && speed <= 20.0f)) return 0;
    /* Fade the lead in across 0.6..2 m/s. The bottom of that band is where
     * residual position noise lives, and a marginal velocity must not move the
     * aim at all. */
    float confidence = (speed - 0.6f) / 1.4f;
    if (confidence > 1.0f) confidence = 1.0f;

    /* Lead through the whole smoothing delay, not just part of it, plus the
     * age of the snapshot the point came from. At equilibrium that cancels the
     * lag of an exponential follow, so a constant-velocity target settles on
     * the crosshair instead of trailing behind it. The cap bounds the
     * extrapolation error when a target changes direction mid-lead. */
    /* Network latency is a real part of the lag: the server resolves this shot
     * against the state it had one round trip ago, so a target running at 5 m/s
     * is ~0.9 m further on than the local snapshot shows at 180 ms. The cap is
     * raised above the old 200 ms so a slow smoothing setting on a distant
     * server is not silently clipped back to no-lead. */
    float lead = lead_ms > 0 ? (float)lead_ms : 0.0f;
    if (lead > 300.0f) lead = 300.0f;
    /* Projectile flight: a round that takes 250 ms to reach a 200 m target lands
     * where the target has since moved, which at range dwarfs the network term.
     * Clamped so an unreasonable speed or distance cannot extrapolate wildly. */
    if (!isfinite(flight_ms) || flight_ms < 0.0f) flight_ms = 0.0f;
    if (flight_ms > 1200.0f) flight_ms = 1200.0f;
    float seconds = (aim_response_ms(smooth) + (float)age_ms + lead + flight_ms) * 0.001f;
    seconds = fminf(seconds, 1.20f) * confidence;
    float per_ms = seconds * 1000.0f / (float)sample_ms;
    *out = (RR_V3){ point.x + mx * per_ms, point.y, point.z + mz * per_ms };
    return 1;
}

/* One axis of the steering loop.
 *
 * error_px is the projected offset in screen pixels, scale converts it to
 * reference pixels (1080p / 60 degrees), and calib seeds counts-per-pixel.
 * The step is deadbeat against the learned ratio: emit the counts that null
 * the error, scaled by fraction. The ratio is re-measured every tick from the
 * error change the previous step actually produced, which is what makes the
 * loop converge when cal does not match the game's real sensitivity.
 */
static int aim_axis(RR_AIM_AXIS* a, float error_px, float scale, float calib,
                    float fraction, float limit) {
    float e = error_px * scale;
    /* est is mouse counts per reference pixel; one count is 1/est pixels. */
    float est = a->est > 0.0f ? a->est : (calib > 0.0f ? calib : 1.0f);
    /* Never chase an error smaller than one mouse count can express. Half a
     * count would be the rounding limit, but the carried remainder can round
     * that up to a whole count, which then overshoots to the other side and
     * rings; stopping at a full count leaves the aim inside one count of the
     * target and the loop quiet. */
    /* Quarter of a count, not a whole one. A whole count short of the target
     * is a visible offset at range; a quarter still cannot ring because the
     * carried remainder rounds it up on the next tick. */
    float dead = fmaxf(0.30f, 0.6f / est);
    if (!isfinite(e) || fabsf(e) <= dead) {
        a->carry = 0.0f;
        a->prev_err = 0.0f;
        a->prev_out = 0.0f;
        a->have = 0;
        return 0;
    }

    /* Re-measure counts-per-pixel from the movement the previous step
     * produced: that step asked the error to shrink by fraction*|prev_err|,
     * and the view actually moved `actual`. A ratio above one means this game
     * needs more counts than est assumed, which is what a stale or guessed
     * aa_aim_cal looks like. Only multi-count steps chasing a clearly
     * resolvable error are measured, and never a step the ceiling clipped:
     * a rate-limited step says nothing about calibration.
     */
    if (a->have && fabsf(a->prev_out) >= 2.0f && fabsf(a->prev_err) > 3.0f &&
        fabsf(a->prev_out) < limit - 0.5f) {
        float desired = fraction * fabsf(a->prev_err);
        int flip = a->prev_err * e < 0.0f;
        /* Crossed zero: the view moved further than the whole error, so the
         * overshoot distance is the sum of both magnitudes. Same side: the
         * error only shrank by the difference. */
        float actual = flip ? fabsf(a->prev_err) + fabsf(e)
                            : fabsf(a->prev_err) - fabsf(e);
        if (actual > 0.25f) {
            float ratio = desired / actual;
            if (flip)
                est *= fminf(fmaxf(ratio, 0.35f), 1.0f);   /* overshoot */
            else if (actual < desired)
                est *= fminf(fmaxf(ratio, 1.0f), 1.8f);    /* under-move */
            else if (actual > 1.5f * desired && fabsf(a->prev_out) >= 4.0f)
                est *= fmaxf(ratio, 0.7f);                 /* moved more than asked */
        }
    }
    est = fminf(fmaxf(est, 0.02f), 80.0f);
    float want = e * est * fraction;
    if (fabsf(want) > limit) want = want > 0.0f ? limit : -limit;
    /* Outside the dead zone the loop must keep making progress even when the
     * estimate rounds the step away; a stalled axis never aims. */
    if (fabsf(want) < 1.0f) want = e > 0.0f ? 1.0f : -1.0f;

    /* A direction change means the last step overshot: drop the remainder
     * rather than add it to the correction that is undoing it. */
    if (a->prev_err * e < 0.0f) a->carry = 0.0f;
    float total = want + a->carry;
    int counts = (int)(total >= 0.0f ? total + 0.5f : total - 0.5f);
    a->carry = total - (float)counts;
    if (a->carry > 0.9f) a->carry = 0.9f;
    if (a->carry < -0.9f) a->carry = -0.9f;
    a->prev_err = e;
    a->prev_out = (float)counts;
    a->have = 1;
    return counts;
}

/* Learned counts-per-reference-pixel, falling back to the configured seed.
 * Shared by the smoothed loop and the instant-snap path so both use the same
 * estimate instead of the snap path restarting from  every tick. */
static float aim_counts_per_px(const RR_AIM_STEER* s, float calib) {
    float est = s->x.est > 0.0f ? s->x.est : s->y.est;
    if (est > 0.0f) return fminf(fmaxf(est, 0.02f), 80.0f);
    return calib > 0.0f ? calib : 1.0f;
}

void rr_aim_step(RR_AIM_STEER* state, float dx, float dy, float fov, int height,
                 int smooth, int cal, unsigned elapsed_ms, int firing, int* mx, int* my) {
    if (!state || !mx || !my) return;
    *mx = *my = 0;
    if (!isfinite(dx) || !isfinite(dy) || !(fov > 10.0f && fov < 170.0f) || height < 16) {
        *state = (RR_AIM_STEER){0};
        return;
    }
    /* Project to the equivalent error at 1080p / 60 degrees. The same
     * angular error should produce the same correction at a different zoom. */
    float scale = (1080.0f / height) * (tanf(fov * 3.14159265f / 360.0f) / 0.57735027f);
    if (!(cal > 0)) cal = 100;
    float calib = (float)cal / 100.0f;
    /* Share of the remaining error removed this tick. The exponential makes it
     * frame-rate independent; the floor keeps a high smooth setting from
     * turning convergence into a crawl; the cap keeps a deadbeat step from
     * ringing around the target.
     */
    float dt = (float)(elapsed_ms > 48 ? 48 : elapsed_ms);
    if (dt < 1.0f) dt = 1.0f;
    float fraction = 1.0f - expf(-dt / aim_response_ms(smooth));
    if (fraction < 0.35f) fraction = 0.35f;
    if (fraction > 0.90f) fraction = 0.90f;
    /* Near-target gain.
     *
     * The residual error is what decides whether a shot lands, and an
     * exponential fraction deliberately leaves a share of it behind every
     * tick. Close to the crosshair that is the wrong trade: the step is a
     * few counts, overshoot cannot cross the target, and leaving 65% of a
     * 10 px error uncorrected is exactly the "not quite on the head" miss.
     * So a small error is corrected almost completely, while a large one
     * keeps the gentle fraction that stops a sweep ringing.
     */
    {
        float mag = sqrtf(dx * dx + dy * dy);
        if (isfinite(mag)) {
            if (mag <= 12.0f) fraction = 0.88f;
            else if (mag <= 40.0f) fraction = 0.75f;
            else if (mag <= 90.0f) fraction = 0.55f;
        }
    }
    /* A single gain while firing. The previous 1.15x vertical boost was meant
     * to counter recoil, which this game does not apply, so it only made the
     * view overshoot vertically and bounce on every shot. */
    (void)firing;
    float vertical = fraction;
    /* Ceiling on one tick, so a target across the screen is swept in a few
     * ticks instead of teleporting the view. 160 counts is already a large
     * flick; the learned counts-per-pixel decides everything below it, so a
     * low-sensitivity game is not rate-limited by its calibration value. */
    float limit = 160.0f;
    if (state->snap) {
        /* Instant snap: remove the whole error this tick. It still goes through
         * aim_axis, because that is the only place the counts-per-pixel estimate
         * is learned - the earlier version computed the step itself and so never
         * updated est, leaving it pinned at the seeded 1.0 and overshooting the
         * target on every tick. A fraction of 1.0 asks for full correction while
         * keeping the learning, the dead zone and the one-count floor. */
        *mx = aim_axis(&state->x, dx, scale, calib, 1.0f, 1200.0f);
        *my = aim_axis(&state->y, dy, scale, calib, 1.0f, 1200.0f);
        return;
    }
    *mx = aim_axis(&state->x, dx, scale, calib, fraction, limit);
    *my = aim_axis(&state->y, dy, scale, calib, vertical, limit);
}

int rr_aim_bone_in_group(int group, int bone) {
    if (bone<0 || bone>=RR_CHAM_BONES) return 0;
    switch (group) {
    case RR_AIM_HEAD: return bone>=RR_RIG_M_HEAD_1_JNT && bone<=RR_RIG_M_TONGUE_3_JNT;
    case RR_AIM_NECK: return bone==RR_RIG_M_NECK_JNT || bone==RR_RIG_L_ARM_0_JNT || bone==RR_RIG_R_ARM_0_JNT;
    case RR_AIM_CHEST: return bone==RR_RIG_M_SPINE_2_JNT || bone==RR_RIG_M_SPINE_3_JNT;
    case RR_AIM_PELVIS: return bone==RR_RIG_M_SPINE_1_JNT || bone==RR_RIG_L_LEG_1_JNT || bone==RR_RIG_R_LEG_1_JNT;
    case RR_AIM_ARMS: return (bone>=RR_RIG_L_ARM_0_JNT && bone<=RR_RIG_L_ARM_3_JNT) ||
                            (bone>=RR_RIG_R_ARM_0_JNT && bone<=RR_RIG_R_ARM_3_JNT) ||
                            bone==RR_RIG_L_ARMTWIST_JNT || bone==RR_RIG_R_ARMTWIST_JNT;
    case RR_AIM_LEGS: return (bone>=RR_RIG_L_LEG_1_JNT && bone<=RR_RIG_L_LEG_3_JNT) ||
                            (bone>=RR_RIG_R_LEG_1_JNT && bone<=RR_RIG_R_LEG_3_JNT);
    case RR_AIM_FACE: return bone>=RR_RIG_L_EYELIDUP_JNT && bone<=RR_RIG_M_TONGUE_3_JNT;
    case RR_AIM_HANDS: return (bone>=RR_RIG_L_ARM_3_JNT && bone<=RR_RIG_L_THUMB_3_JNT) ||
                             (bone>=RR_RIG_R_ARM_3_JNT && bone<=RR_RIG_R_THUMB_3_JNT);
    case RR_AIM_FEET: return (bone>=RR_RIG_L_LEG_3_JNT && bone<=RR_RIG_L_FOOT_2_JNT) ||
                            (bone>=RR_RIG_R_LEG_3_JNT && bone<=RR_RIG_R_FOOT_2_JNT);
    case RR_AIM_CLOSEST: return rr_rig_is_body_joint(bone);
    default: return 0;
    }
}

static int full_rig_point(const RR_PLAYER* p, int group, const RR_CAMERA* cam,
                          int width, int height, RR_V3* out, int (*clear)(RR_V3, RR_V3)) {
    if (!cam || !cam->valid || width<1 || height<1 || p->nbones!=RR_CHAM_BONES) return 0;
    int found=0; float best=INFINITY;
    for (int bone=0;bone<RR_CHAM_BONES;++bone) {
        if (!rr_aim_bone_in_group(group,bone)) continue;
        RR_V3 point={p->bone[bone][0],p->bone[bone][1],p->bone[bone][2]};
        float dx=point.x-p->pos.x,dy=point.y-p->pos.y,dz=point.z-p->pos.z,x,y;
        if (!isfinite(dx) || !isfinite(dy) || !isfinite(dz) || dx*dx+dy*dy+dz*dz>36.0f ||
            !game_w2s(cam,&point,width,height,&x,&y) || !isfinite(x) || !isfinite(y)) continue;
        float sx=x-width*.5f,sy=y-height*.5f,score=sx*sx+sy*sy;
        if (score>=best || !isfinite(score) || (clear && !clear(cam->pos,point))) continue;
        *out=point; best=score; found=1;
    }
    return found;
}

static int mesh_anchor(const RR_PLAYER* p, int index, RR_V3* out) {
    if (!p->cham_valid || index<0 || index>=12) return 0;
    const RR_CHAM_ANCHOR* a=&rr_cham_anchors[index];
    const float* m=p->cham_skin[a->bone];
    out->x=m[0]*a->p[0]+m[1]*a->p[1]+m[2]*a->p[2]+m[3];
    out->y=m[4]*a->p[0]+m[5]*a->p[1]+m[6]*a->p[2]+m[7];
    out->z=m[8]*a->p[0]+m[9]*a->p[1]+m[10]*a->p[2]+m[11];
    float dx=out->x-p->pos.x,dy=out->y-p->pos.y,dz=out->z-p->pos.z;
    return isfinite(dx) && isfinite(dy) && isfinite(dz) && dx*dx+dy*dy+dz*dz<36.0f;
}

static RR_V3 group_point(const RR_PLAYER* p, int group) {
    RR_V3 joint;
    if (mesh_anchor(p,group,&joint)) return joint;
    int idx = p->bone_group[group];
    if (p->nbones > 0 && p->nbones <= RR_MAX_BONES && idx >= 0 && idx < p->nbones) {
        RR_V3 v = { p->bone[idx][0], p->bone[idx][1], p->bone[idx][2] };
        return v;
    }
    /* When the game has not created the skeleton, estimate from the character
     * origin. These are position estimates, not measured bone transforms. */
    static const float standing[4] = { 1.65f, 1.48f, 1.20f, 0.88f };
    static const float crouched[4] = { 1.00f, 0.90f, 0.72f, 0.48f };
    RR_V3 v = p->pos;
    v.y += p->crouch == 1 ? crouched[group] : standing[group];
    return v;
}

static int limb_point(const RR_PLAYER* p, int group, const RR_CAMERA* cam, int width, int height,
                      RR_V3* out, int (*clear)(RR_V3, RR_V3)) {
    int start=group==5?4:8,found=0; float best=0;
    for (int side=0;side<2;++side) {
        RR_V3 a,b; float x,y;
        if (!mesh_anchor(p,start+side*2,&a) || !mesh_anchor(p,start+side*2+1,&b)) continue;
        RR_V3 mid={(a.x+b.x)*0.5f,(a.y+b.y)*0.5f,(a.z+b.z)*0.5f};
        if (!game_w2s(cam,&mid,width,height,&x,&y)) continue;
        float dx=x-width*0.5f,dy=y-height*0.5f,dist=dx*dx+dy*dy;
        if ((!found || dist<best) && (!clear || clear(cam->pos,mid))) {
            *out=mid;best=dist;found=1;
        }
    }
    return found;
}

int rr_aim_visible_point(const RR_PLAYER* p, int group, const RR_CAMERA* cam,
                         int width, int height, RR_V3* out, int (*clear)(RR_V3, RR_V3)) {
    if (!p || !out || (clear && !cam)) return 0;
    if (group < 0 || group >= RR_AIM_GROUP_COUNT) group = RR_AIM_HEAD;
    if (p->full_rig) return full_rig_point(p,group,cam,width,height,out,clear);
    if (group>=RR_AIM_FACE) return 0;
    if (group>=5) return limb_point(p,group,cam,width,height,out,clear);
    if (group != 4) {
        *out = group_point(p, group);
        if (!clear || clear(cam->pos,*out)) return 1;
        /* The requested joint is behind cover while the rest of the body is
         * not. Giving up here is what made someone standing behind a
         * waist-high counter untargetable: the chest ray grazed the counter
         * while the head and shoulders were wide open. Fall through to the
         * visible-joint search instead of reporting failure. */
    }
    int found = 0; float best = 0;
    for (int i = 0; i < 6; ++i) {
        RR_V3 point; float x, y;
        if (i<4) point=group_point(p,i);
        else if (!limb_point(p,i+1,cam,width,height,&point,clear)) continue;
        if (!game_w2s(cam, &point, width, height, &x, &y)) continue;
        float dx = x - width * 0.5f, dy = y - height * 0.5f;
        float d = dx*dx + dy*dy;
        if ((!found || d < best) && (i >= 4 || !clear || clear(cam->pos,point))) {
            *out = point; best = d; found = 1;
        }
    }
    return found;
}

int rr_aim_point(const RR_PLAYER* p, int group, const RR_CAMERA* cam,
                 int width, int height, RR_V3* out) {
    return rr_aim_visible_point(p,group,cam,width,height,out,0);
}

/* xorshift32. Not a security primitive: the only requirement is that two
 * locks do not produce the same bone sequence, and a fixed table would.
 */
static unsigned human_rand(unsigned* s) {
    unsigned x = *s ? *s : 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *s = x;
    return x;
}

int rr_aim_human_group(RR_AIM_HUMAN* h, uint64_t addr, int32_t id, int head_pct) {
    if (!h) return RR_AIM_HEAD;
    if (head_pct < 0) head_pct = 0;
    if (head_pct > 100) head_pct = 100;
    if (!h->have || h->addr != addr || h->id != id) {
        /* New lock. Fold the target identity into the seed so the bone mix
         * differs between players instead of following one global sequence. */
        h->seed ^= (unsigned)addr ^ (unsigned)(addr >> 32) ^ (unsigned)id * 2654435761u;
        h->addr = addr;
        h->id = id;
        h->have = 1;
        if (head_pct >= 100) {
            h->group = RR_AIM_HEAD;
        } else if ((int)(human_rand(&h->seed) % 100u) < head_pct) {
            h->group = RR_AIM_HEAD;
        } else if ((int)(human_rand(&h->seed) % 100u) < 62) {
            h->group = RR_AIM_NECK;
        } else {
            h->group = RR_AIM_CHEST;
        }
    }
    return h->group;
}

int rr_aim_human_point(const RR_PLAYER* p, int group, const RR_CAMERA* cam,
                       int width, int height, RR_V3* out) {
    if (!p || !cam || !out) return 0;
    if (group != RR_AIM_HEAD && group != RR_AIM_NECK && group != RR_AIM_CHEST) return 0;
    /* No clear() here on purpose: the pick that produced this target already
     * tested the line of sight for its own joint, and a bone that is one
     * vertebra lower is not a different decision about whether to shoot. */
    return rr_aim_visible_point(p, group, cam, width, height, out, 0);
}

void rr_aim_human_jitter(RR_AIM_HUMAN* h, int amplitude_px, unsigned now_ms,
                         float* dx, float* dy) {
    if (!h || !dx || !dy || amplitude_px <= 0) return;
    if (!h->rolled_at || now_ms - h->rolled_at >= 220u) {
        h->rolled_at = now_ms;
        h->tx = (float)(human_rand(&h->seed) % 2001u) / 1000.0f - 1.0f;
        h->ty = (float)(human_rand(&h->seed) % 2001u) / 1000.0f - 1.0f;
    }
    h->jx += (h->tx - h->jx) * 0.15f;
    h->jy += (h->ty - h->jy) * 0.15f;
    *dx += h->jx * (float)amplitude_px;
    *dy += h->jy * (float)amplitude_px;
}

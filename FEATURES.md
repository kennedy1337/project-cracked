# ROB RUN — Feature Implementation Spec

Implementation reference for the external overlay in `2_src_port/`. Aim,
visuals, world, radar, style. **No** driver loading, mapping, handle hygiene or
identity work — that lives in `EVASION.md` and is out of scope here.

This document is written so another agent can rebuild the feature layer against
a different game without reading the source. Every algorithm below is stated as
the code actually computes it, with the constants and the reason each one is
that value. Where the original has a trap, the trap is called out.

Two ground rules that shape everything else:

1. **The renderer never touches live game objects.** One producer thread walks
   the game and publishes a flat `RR_PLAYER[]` snapshot. Draw and aim only read
   that array. A frame can therefore never block on an object being replaced
   mid-walk, and every consumer sees one coherent world state.
2. **Distances in settings are centimetres; positions in the snapshot are
   metres.** The conversion happens at the comparison site (`/ 100.0f`), never
   stored pre-divided.

---

## 1. Architecture

### 1.1 Threads and ownership

| thread | owns | period |
|---|---|---|
| discovery | module/class/instance resolution | on demand, retried |
| snapshot | `RR_PLAYER[]` roster, positions, rigs | ~4–8 ms (125–250 Hz) |
| LOS capture | private copy of physics data | static: on identity change; runtime: refresh |
| LOS query | segment tests against that copy | on demand, caller's thread |
| render | GPU device, swapchain, frame emission | vsync / composition |
| aim | target selection, mouse emission | ~15 ms |

Nothing is shared by pointer across threads except the snapshot, which is
copy-in under a critical section (`g_cs`) at the top of the draw and aim ticks.

### 1.2 The snapshot record

Every consumer works from this. Field meanings are load-bearing — a wrong
`occluded` or `hidden_in_object` changes aim behaviour, not just colour.

```
RR_PLAYER
  bone[94][3]        reconstructed skeleton, world space, metres
  nbones             number of valid joints; ==94 for a full rig
  bone_group[4]      resolved indices for head, neck, chest, pelvis
  mesh_bones         1 = joints came from live mesh transforms
  full_rig           1 = renderer-order palette complete; absent joints are NaN
  cham_valid         1 = skinned shared-body matrices are usable
  cham_sample_at     timeGetTime of the last complete pose
  cham_rig           identity of the mapped rig root
  cham_skin[94][12]  3x4 skin matrices, row-major
  inveh              seated in a vehicle
  vehicle_id         replicated vehicle entity id, or -1
  occupants          players observed in this vehicle
  occupants_known    seat data supplied the count (never guess)
  vehicle_rendered   position came from the live marker
  vehicle_cham_valid vehicle pose usable
  vehicle_pose[12]   vehicle pivot to world, row-major 3x4
  veh[20]            vehicle type name when seated
  addr, id           BattleCharacterModel* and replicated id — the identity pair
  pos                feet, metres
  head               resolved head joint, or estimated head position
  dist               metres from camera
  rot_yaw            degrees; NOT usable for facing (see trap 6.1)
  look_x, look_z     horizontal unit-ish look vector components
  dead, local        flags
  relationships      bitmask: RR_REL_CLAN = 1, RR_REL_POLICE = 2
  valid
  hidden_in_object   1 confirmed, 2 inferred from last sighting
  is_vehicle         1 car, 2 helicopter; never a player target
  is_loot            1 loose, 2 node, 3 container, 4 door, 5 dropped, 6 vehicle
  loot_rarity        0 none, 1 common … 6 exotic, -1 unknown
  loot_slots         inventory slots the server exposed; 0 = unopened
  loot_value         summed sell value
  health             -1 unavailable
  armor              -1 unknown, 0 none, 1 has armour
  crouch             -1 unknown, 0 standing, 1 crouched
  role[20], weapon[20], name[40]
  occluded           0 untested, 1 clear, 2 occluded — filled by render thread
```

`RR_MAX_PLAYERS` is 320. `RR_CHAM_BONES` is 94.

### 1.3 Relationship filter

One function gates every draw and aim path. A player in both groups must pass
both switches:

```c
int rr_relationship_allowed(unsigned flags, int clan, int police) {
    unsigned allowed = (clan ? RR_REL_CLAN : 0) | (police ? RR_REL_POLICE : 0);
    return (flags & ~allowed) == 0;
}
```

Call it with the *draw* switches for markers and the *aim* switches for
acquisition. They are separate settings on purpose: you usually want to see your
clan but not aim at them.

### 1.4 Projection

Every marker and every aim point goes through one function. Implement it exactly:

```
game_w2s(cam, world, w, h, &sx, &sy) -> 0 if behind camera or degenerate

fwd   = normalize(cam.fwd)
right = normalize(cam.right)   // use the camera's own basis, NOT world up
up    = normalize(cam.up)
if right or up is not unit-length (0.5..1.5), rebuild both from fwd x worldUp
d     = world - cam.pos
cx = dot(d, right); cy = dot(d, up); cz = dot(d, fwd)
if cz <= 0.05 -> return 0                      // behind or at the near plane
aspect = w / h
scale  = 1 / tan(fov * pi / 360)               // vertical
sx = w/2 + (cx / cz) * scale * (h/2) / aspect  // horizontal uses height/aspect
sy = h/2 - (cy / cz) * scale * (h/2)
```

**Trap 1.1** — deriving `right`/`up` from world-up ignores camera roll and skews
every marker when the view tilts. Use the camera's own `+0x48` / `+0x54` basis
when it is unit-length, and only fall back to a world-up cross product when it
is not.

**Trap 1.2** — the near-plane test is `cz <= 0.05`, not `cz <= 0`. A point just
behind the plane produces a huge finite projection rather than an obviously
wrong one, and one such point will draw a box across the whole screen.

---

## 2. Aim

### 2.1 Tick order

The aim thread runs this sequence every tick. Order matters: the lock is decided
before the point is chosen, and the point is chosen before lead is applied.

```
1. held = aa_on && GetAsyncKeyState(aa_key)
2. if !held -> clear lock, clear steering state, emit nothing, return
3. gate: menu_open, game not foreground, camera invalid, no roster,
   snapshot age > 30 ms  ->  clear steering state, return
4. pick = rr_aim_pick(roster, camera, locked_addr, locked_id)
5. if pick.player -> locked_addr/locked_id = that player's identity
   else            -> clear lock, release, return
6. group = aa_human ? rr_aim_human_group(...) : aa_bone
7. point = rr_aim_human_point(...) or rr_aim_point(...)
8. predicted = rr_aim_lead_point(point, velocity, conf, ...)
9. error = project(predicted) - screen_centre
10. jitter = rr_aim_human_jitter(...) added to error
11. rr_aim_step(error) -> (mx, my); aa_move_mouse(mx, my)
12. autofire / silent-aim dispatch
```

Aim is **hold-to-aim only**. `aa_activation` and `aa_mode` exist in the schema
and are never read (see §8.1). Do not implement always-on or toggle paths
without also removing those controls.

### 2.2 Target selection

```
rr_aim_pick(players, camera, locked_addr, locked_id) -> { player, point, dx, dy }

radius = aa_fov_px (default 150), centre = screen centre
limit  = locked_addr ? INFINITY : radius^2      // a lock survives leaving the ring

for each p in players:
    skip if !p.addr || !p.valid || p.dead || p.is_vehicle || p.is_loot || p.local
    skip if p.hidden_in_object
    skip if !relationship_allowed(p, aa_target_clan, aa_target_police)
    skip if aa_dist > 0 && p.dist > aa_dist
    if locked: skip unless (p.addr == locked_addr && p.id == locked_id)

    point = aim_point(p, group)
    if !project(point) -> skip
    d2 = squared distance from centre
    if d2 > limit -> skip

    if los_required && !clear(cam.pos, point):
        point = aim_visible_point(p, group)     // nearest clear joint
        if none -> skip

    if aa_deadzone > 0 && sqrt(d2) < aa_deadzone:
        return { p, point, dx=0, dy=0 }         // acquired, no correction

    priority = aa_closest_first ? p.dist : d2
    keep the minimum priority (ties: smaller d2)
    if locked: break
```

The deadzone returns an acquisition with **zero** correction rather than no
target. That distinction is what keeps autofire working while the crosshair
stops dithering around a bone it is already on.

### 2.3 Bone groups

Ten groups, selected by index. `rr_aim_bone_in_group(group, bone)` is a
membership test over the 94-joint rig.

| id | group | joints | menu |
|---|---|---|---|
| 0 | Head | `M_HEAD_1` … `M_TONGUE_3` | Head |
| 1 | Neck | `M_NECK`, both `ARM_0` | Neck |
| 2 | Chest | `M_SPINE_2`, `M_SPINE_3` | Chest |
| 3 | Pelvis | `M_SPINE_1`, both `LEG_1` | Pelvis |
| 4 | Body | every body joint (excludes face/finger detail) | Body |
| 5 | Arms | `ARM_0`–`ARM_3` both sides, both twist joints | — |
| 6 | Legs | `LEG_1`–`LEG_3` both sides | — |
| 7 | Face | `L_EYELIDUP` … `M_TONGUE_3` | — |
| 8 | Hands | `ARM_3` … `THUMB_3` both sides | — |
| 9 | Feet | `LEG_3` … `FOOT_2` both sides | — |

`aa_bone` exposes only 0–4. Groups 5–9 exist for the picker and are reachable
only by writing the config directly.

Point selection inside a group: project every member joint, reject any more than
6 m from the player's feet (a rig that exploded), and take the one nearest the
camera that lands on screen. When the full rig is unavailable — seated, or the
mesh transform has not been sampled yet — fall back to estimated anchors.

**Trap 2.1** — do not require a clear line of sight for the bone you pick when
the picker already tested its own joint. A point one vertebra lower is not a
different decision about whether to shoot, and re-testing costs a segment query
per candidate per tick.

### 2.4 Humanized aim

Two independent behaviours, both keyed to the target so they are stable for the
life of a lock.

**Bone roll** (`aa_human`, `aa_head_pct` 40–100, default 75):

```
on new lock (addr or id changed):
    seed ^= lo32(addr) ^ hi32(addr) ^ id * 2654435761
    if head_pct >= 100            -> HEAD
    else if rand()%100 < head_pct -> HEAD
    else if rand()%100 < 62       -> NECK
    else                          -> CHEST
keep the group until the target changes
```

Folding the identity into the seed means two players get different bones instead
of following one global sequence — otherwise a lobby looks like everyone is
being aimed at the same joint.

**Tremor** (`aa_jitter` 0–20 px, default 2):

```
every 220 ms: tx, ty = rand()%2001/1000 - 1     // -1..1
each tick:    jx += (tx - jx) * 0.15
              jy += (ty - jy) * 0.15
              error += j * amplitude
```

The 0.15 easing is the whole point: a per-frame random value is jitter, an eased
drift toward a new target is a hand. Add the amplitude to the autofire tolerance
too, or the wobble will keep breaking its own fire gate.

### 2.5 Steering math

`rr_aim_step` converts a screen-space error into integer mouse counts. This is
the part most ports get wrong, so it is specified in full.

```
rr_aim_step(state, dx, dy, fov, height, smooth, cal, elapsed_ms, firing)

reject: !finite, fov outside 10..170, height < 16  -> zero state, return 0

// normalise the error to 1080p / 60 deg vertical FOV
scale = (1080 / height) * (tan(fov*pi/360) / 0.57735027)   // 0.5773 = tan(30 deg)
calib = cal / 100                       // aa_aim_cal is 100x counts-per-pixel

// frame-rate independent response
dt = clamp(elapsed_ms, 1, 48)
fraction = 1 - exp(-dt / aim_response_ms(smooth))
fraction = clamp(fraction, 0.35, 0.90)
aim_response_ms(s) = 10 + 2.5 * clamp(s, 1, 10)

// near-target gain: a small error is corrected almost fully
mag = hypot(dx, dy)
if mag <= 12 -> fraction = 0.88
elif mag <= 40 -> fraction = 0.75
elif mag <= 90 -> fraction = 0.55

limit = 160 counts per tick      // a flick, not a teleport
if state.snap:
    mx = aim_axis(dx, scale, calib, 1.0, 1200)   // full correction, still learns
    my = aim_axis(dy, scale, calib, 1.0, 1200)
else:
    mx = aim_axis(dx, scale, calib, fraction, 160)
    my = aim_axis(dy, scale, calib, fraction, 160)
```

`aim_axis` is where calibration is learned, and it must be used even for snap —
a snap that computes its own step never updates the estimate and overshoots
forever.

```
aim_axis(a, error_px, scale, calib, fraction, limit):
    e   = error_px * scale
    est = a->est > 0 ? a->est : calib          // counts per reference pixel
    dead = max(0.30, 0.6 / est)

    if !finite(e) || |e| <= dead:
        clear carry/prev/have; return 0

    // learn from what the previous step actually did
    if a->have && |a->prev_out| >= 2 && |a->prev_err| > 3 && |a->prev_out| < limit - 0.5:
        desired = fraction * |a->prev_err|
        flip    = sign(a->prev_err) != sign(e)
        actual  = flip ? |a->prev_err| + |e| : |a->prev_err| - |e|
        if actual > 0.25:
            ratio = desired / actual
            if flip                        est *= clamp(ratio, 0.35, 1.0)   // overshoot
            else if actual < desired       est *= clamp(ratio, 1.0, 1.8)    // under-move
            else if actual > 1.5*desired && |a->prev_out| >= 4
                                           est *= max(ratio, 0.7)           // over-move
    est = clamp(est, 0.02, 80)

    want = e * est * fraction
    if |want| > limit: want = sign(e) * limit
    if |want| < 1:     want = sign(e) * 1       // never stall outside the dead zone

    if sign(a->prev_err) != sign(e): a->carry = 0   // direction change = overshoot
    total  = want + a->carry
    counts = round(total)
    a->carry = clamp(total - counts, -0.9, 0.9)
    a->prev_err = e; a->prev_out = counts; a->have = 1
    return counts
```

Why each constant:

| constant | value | reason |
|---|---|---|
| `dead` | `max(0.30, 0.6/est)` | a whole count short is a visible offset at range; a quarter cannot ring because the carry rounds it up |
| response floor | `0.35` | a high smooth setting must not turn convergence into a crawl |
| response cap | `0.90` | a deadbeat step rings around the target |
| `dt` cap | `48` ms | a stalled thread must not emit one enormous correction |
| near gain 12/40/90 px | `.88/.75/.55` | close in, overshoot cannot cross the target, so correct nearly all of it |
| `limit` | `160` counts | already a large flick; the learned ratio decides everything below it |
| `est` clamp | `0.02 … 80` | guards a division from a near-zero measurement |
| carry clamp | `±0.9` | a larger remainder would add a whole count on the next tick |

**Trap 2.2** — do not boost the vertical axis while firing. The original did
`1.15x` to counter recoil; this game applies no recoil to the view, so it only
made every shot bounce vertically.

### 2.6 Velocity and lead

Velocity is a least-squares fit over six samples (`RR_AIM_HIST = 6`, ~100 ms at
the loop rate), not a two-point delta. A pair of frames gives speed with an
error of `jitter / sample_ms`, which at 60 Hz is larger than the speed itself.

```
rr_aim_velocity(pos[], at[], n):
    fit x(t) and z(t) by least squares over n <= 6 finite samples, t in seconds
    resid = rms residual in metres
    speed = hypot(vx, vz)
    conf  = clamp((speed - 0.35) / 1.2, 0, 1)      // fade in above the noise floor
    conf *= fade_out_as_resid_grows(above ~0.25 m)  // fade out as it stops being a line
```

Lead covers every millisecond between the server sampling the position and the
round arriving:

```
rr_aim_lead_point(point, vx, vz, conf, sample_at, now, smooth, lead_ms, flight_ms, cap)

age   = clamp(now - sample_at, 0, 200)
lead  = clamp(lead_ms, 0, 300)          // 0 means "use the game's reported ping"
flight= clamp(flight_ms, 0, 1200)
secs  = min(aim_response_ms(smooth) + age + lead + flight, 1200) * 0.001
secs *= conf
delta = (vx, vz) * secs
if |delta| > cap: scale to cap          // cap from aa_lead_cap, default 0.22 m
out = point + delta (x, z only)
```

**Trap 2.3** — the lead cap is a setting, not a constant. It exists because at
low latency an unclamped prediction puts the crosshair beside a running player
(175 ms ping × 5 m/s = 0.87 m against a 0.44 m torso). But on a distant server
the required lead *exceeds* the cap, and then the cap is a guaranteed miss.
`aa_lead_cap` is exposed for exactly that reason.

**Trap 2.4** — `aa_lead_ms = 0` must mean auto, not zero. Read the ping from the
game's own state; a hard zero under-leads every shot on a remote server.

### 2.7 Silent aim

Writes the shot direction into the game instead of moving the view.

```
if aa_silent:
    own selection inside aa_silent_fov (default 400 px), measured from centre,
    independent of aa_fov_px; nearest valid target wins
    own bone-roll state (can hold a different player than the mouse lock)
    write only while VK_LBUTTON is physically held
    hard cap 400 ms on any single application
    release immediately when the trigger is not held
```

**Trap 2.5** — the third-person camera derives its **origin** from the same look
model this writes, so a write held while merely aiming orbits the view
continuously. It must be gated on the trigger and released after, with the 400 ms
cap as a backstop against a stuck trigger or a missed release.

Two write paths, `aa_silent_mode`:

- `0` — write the derived `LookDirectionModel`.
- `1` — write the engine's own input payload (`BattleInputData`).

Both exist so they can be compared in game; neither is strictly better.

### 2.8 Autofire

`aa_autofire` (default 0) clicks when the crosshair is on target.

```
want_fire = (aa_autofire && on_target)
         || (aa_silent && target && trigger_held)
aa_fire(want_fire)
```

Dispatch through **one** call site. The original dispatched from inside the
silent-aim branch, so any change to that branch silently disabled autofire — the
gate could pass while the click never happened. Track whether the button held is
ours, and never release a real press.

### 2.9 FOV circle

`aa_show_fov` (default 1) draws a 1 px outline of radius `aa_fov_px` at screen
centre — the same radius that defines acquisition, so what is drawn is what is
acquired. It is an outline only; `aa_fill`/`aa_opacity` are not read (§8.1).

---

## 3. Visuals (ESP)

Master switch `enabled` (default 1).

### 3.1 Per-player draw

```
for each p in snapshot:
    skip if drawn >= RR_MAX_PLAYERS
    skip if !p.valid
    skip if p.local && !show_self
    skip if !relationship_allowed(p, show_clan, show_police)
    skip if max_distance > 0 && p.dist > max_distance/100

    // loot and vehicles branch off before any player geometry
    if p.is_loot   -> draw_loot; continue
    if p.is_vehicle-> vehicle marker; continue

    // substitute the skinned pose when it is usable
    if p.cham_valid && p.cham_rig && p.cham_sample_at && (!p.inveh || p.full_rig):
        pos, head, bone = cham pose anchors

    top = p.head
    if p.inveh && !p.mesh_bones: top = p.pos + (0, 1.45, 0)   // seated estimate
    feet_ok = project(p.pos);  head_ok = project(top)
    skip if neither projects or any component is non-finite

    bh = max(|fy - hy|, 4.0)
    if p.inveh: bh = min(bh, 420.0)
    bw = bh * (p.inveh ? 1.30 : 0.52) + |hx - fx|
    box = (min(hx,fx)+max... ) as described below
    skip if the box is entirely off screen (200 px margin)
```

Box geometry is derived from the projected feet and head, never from a fixed
size, so it tracks the body at any range:

```
bh = height in pixels between head and feet, floored at 4
bw = bh * 0.52 (standing) or * 1.30 (seated), plus the horizontal head/feet skew
bx = (fx + hx)/2 - bw/2
by = min(hy, fy)
```

The `+ |hx - fx|` term widens the box when the player is not facing the camera,
which is what stops a turned player's box from cutting through their shoulders.

### 3.2 Markers

| setting | default | draws |
|---|---|---|
| `show_box` | 1 | 2-D box, `line_w` px stroke |
| `show_skeleton` | 1 | bone chain, only inside `skel_distance` |
| `show_head` | 1 | dot on the resolved head joint |
| `show_name` | 1 | name, only for near players |
| `show_distance` | 1 | metres, integer |
| `show_weapon` | 1 | weapon name when non-empty |
| `show_armor` | 1 | indicator when `armor == 1` |
| `show_health` | 0 | raw value when `health >= 0` |
| `show_crouch` | 0 | indicator when `crouch == 1` |
| `line_w` | 1 | 1–4 |

`show_name` is gated on a near-player test in addition to the distance limit:
the name is drawn only when `dist < 220` m, because a name at 250 m is
unreadable and still costs a text draw.

Skeleton joints are drawn only where the joint is finite. A full rig marks
unavailable optional joints as NaN rather than omitting them, so the check is
`isfinite`, not a count.

### 3.3 Filters and distances

- `show_self` default 0, `show_clan` default 1, `show_police` default 1.
- `max_distance` 0–200000 cm, default 30000 (300 m) — box, name, labels.
- `skel_distance` 0–200000 cm, default 15000 — skeleton.
- `cham_distance` 0–200000 cm, default 9000 — skinned body.

Three limits, not one, because they cost different amounts. The cham is the
expensive one: the body mesh is ~3200 triangles skinned per vertex, and a
20-player lobby pushed the draw path past 10 ms. Past `cham_distance` the box and
skeleton still mark the player, which is all that is legible at that size.

### 3.4 Chams

`cham_on` (default 0) draws the real skinned body rather than a wireframe. The
pose comes from the game's shared-body matrices (`cham_skin`, 94 × 12 floats), so
the silhouette is the actual animated body.

Three passes over one projection, each pushing the same silhouette along the
per-vertex outward direction. **Order matters**: the rim is drawn first because
it is the pass that carries the silhouette, and the other two are embellishments
that may be dropped.

| order | offset | tint | purpose | droppable |
|---|---|---|---|---|
| 1 | `+1.0 × glow` | rim `0xE0` | saturated rim — the silhouette | never |
| 2 | `−1.8 × glow` | `0x42` | translucent volume; the game stays readable | yes |
| 3 | `+3.2 × glow` | `0x22` | bloom bleeding off the body | yes |

`glow = clamp(span_y / 200, 0.35, 1.0)` — the offsets scale with how large the
character appears, so a distant player does not get a rim wider than their body.

Pass count degrades with distance and with a frame-wide budget:

```
want = 3
if dist > 70 m -> want = 1        // rim only
elif dist > 35 m -> want = 2      // rim + volume
want = min(want, frame_passes_left)
if want < 1 -> draw nothing for this player
frame_passes_left -= want
```

`frame_passes_left` is a whole-frame allowance in passes, reset at the start of
each cham phase. It exists because pass count used to depend on distance alone:
a crowded scene drew all three passes for everyone in range and the draw path
reached 12–31 ms, so frame rate swung with how many chams happened to be
visible. Budgeting makes the cost of a dense scene independent of player count.

A per-pixel blur would cost far more than this; the whole effect is two extra
triangle emissions per character plus one 94-point projection.

**Trap 3.1** — only draw a pose that is identity-stable: same `cham_rig` root and
the same joint set as the previous sample. A pose captured while the game
replaces the rig produces a torn silhouette that is worse than drawing nothing.
Keep a small history of the last few poses and validate before use.

**Trap 3.2** — `r_fill_triangles` silently drops everything past a 400000-vertex
mesh cap, and the failure is invisible: nothing draws, no error is raised. Three
passes per character means a full lobby can reach it, so two things are
required:

- **Flush between characters.** Call the mesh flush after each cham so the cap
  applies per character rather than to the accumulated frame. Without this the
  tail of the roster disappears.
- **Sort nearest-first.** The budget is finite, so the order decides who keeps
  the full glow. A near character fills far more of the screen than a distant
  one. Drawing in roster order would let whoever happened to be indexed first
  consume the budget regardless of where they are. Insertion sort is enough —
  the roster is a few dozen entries.

Colour selection (`cham_vis_color`, default 1):

```
if occluded == 1 -> BR_COLOR_CHAM_VISIBLE  (green: shootable)
if occluded == 2 -> BR_COLOR_CHAM_HIDDEN   (red: round hits geometry)
else             -> role colour (citizen / cop / criminal / vehicle)
```

Vehicle chams (`vehicle_chams`, default 0) use `vehicle_pose`, a row-major 3x4
pivot-to-world matrix, against the vehicle hull mesh. Draw them **before**
player chams and flush in between, so a vehicle never occludes a player's glow
and the two do not share a vertex budget.

**Inconsistency to be aware of** — vehicle chams are gated by `max_distance`,
while player chams use `cham_distance`. At defaults that means vehicles are
drawn out to 300 m and players only to 90 m. If you rebuild this, gate vehicles
on `cham_distance` too; the hull is cheaper than the body but the two limits
disagreeing is a bug, not a feature.

### 3.5 Occlusion

`aa_los_on` (default 0) — "Aim + Colors: Visible Only":

- the aim picker only acquires targets whose ray is clear;
- markers are recoloured to `BR_COLOR_OCCLUDED` when the ray is blocked.

`occluded` is computed by the **render** thread (0 untested, 1 clear, 2 occluded)
so the draw path never takes the LOS capture lock itself. Fill it per frame
before drawing, from a snapshot of the capture already held.

---

## 4. World

### 4.1 Loot

`is_loot` distinguishes six kinds, each with its own switch, all default 0:

| value | kind | switch |
|---|---|---|
| 1 | loose loot | `show_loot` |
| 2 | loot node | `show_loot_nodes` |
| 3 | container | `show_containers` |
| 4 | door | `show_doors` |
| 5 | dropped loot | `show_dropped_loot` |
| 6 | vehicle loot | `show_vehicle_loot` |

Loose loot is additionally filtered by rarity. All seven tier switches default 1:
`loot_tier_none`, `_common`, `_uncommon`, `_rare`, `_epic`, `_legendary`,
`_exotic`. Rarity `-1` (unknown) and `0` use the `none` bucket.

Tier colours: none/unknown `(230,230,230)`, common `(230,230,230)`,
uncommon `(111,232,145)`, rare `(105,178,255)`, epic `(211,155,255)`,
legendary `(255,190,92)`, exotic `(255,113,149)`.

Label formats:

```
container, opened:   "Container [N] value $X (D m)"
container, no price: "Container [N] no price (D m)"
container, unopened: "Container [empty] (D m)"
node:                "Node: <name> / <rarity> (D m)"
loose:               "<name> / <rarity> (D m)"
```

A node draws a 1.5 px outlined circle; everything else a filled 4 px dot.

**Trap 4.1** — `loot_slots == 0` is meaningful, not a read failure. It is what an
unopened container looks like, and the label must say so rather than reporting a
zero.

**Fast Reveal** (`fast_reveal`, default 1) collapses the per-slot reveal timers
so every slot of a body or container appears at once. It only has work to do
while an inventory UI is on screen — a container's updaters do not exist
otherwise — so the pass must be cheap when nothing is open: resolve the class
once, then sweep instances, dropping any whose class word no longer matches
(recycled or closed).

### 4.2 Vehicles

- `show_vehicle_markers` (default 0) — dot at `pos` with label
  `<name> (<dist> m)`, name falling back to `Car` / `Helicopter` by `is_vehicle`.
- `show_vehicle_occupants` (default 0) — append `[N]` **only when**
  `occupants_known`. Never guess a seat count.
- `radar_world` (default 0) — include vehicles and world markers on the radar.

Seat data feeds the player records too: a seated player's box is widened 1.30×
and height-capped at 420 px so it does not extend past the vehicle roof.

---

## 5. Radar

`radar_on` (default 1). Drawn over the game's own top-left minimap.

```
w = min(vh * 210/1080, vw * 0.25)
h = min(vh * 180/1080, vw * 0.25)
cx = vh * 148/1080 ; cy = vh * 130/1080        // calibrated at 1920x1080
if no local player, or w < 70, or h < 70, or range <= 0 -> skip

heading = normalize(cam.fwd.xz)
          fallback to (sin(local.rot_yaw), cos(local.rot_yaw)) if degenerate

for each p:
    skip if !valid || p.local
    vehicles: skip unless radar_world && show_vehicle_markers
    loot:     skip unless radar_world && world_marker_visible(p)
    players:  skip unless relationship_allowed(p, show_clan, show_police)
    d = p.pos - local.pos
    lateral = d.x * heading.z - d.z * heading.x
    forward = d.x * heading.x + d.z * heading.z
    // SQUARE clamp, not radial: the radar is a box, so both components
    // are tested against range independently
    skip unless |lateral| <= range && |forward| <= range
    x = cx + lateral * (plot_x / range)
    y = cy - forward * (plot_y / range)
    dot radius: vehicle 2.8, loot 2.3, dead player 3.1, player 4.0
```

`plot_x = w/2 - 6`, `plot_y = h/2 - 6` — the 6 px inset keeps dots inside the
border. Note the clamp is per-axis: a target at 45° and 1.4×range in Euclidean
distance is still drawn, because the box corner is further out than its edge.
Radial clamping would silently drop the corners.

`radar_range` is 25–500 m, default 150. Position and size scale with render
height so the overlay tracks the HUD at any resolution; the centre is left
transparent so the game's own map and icons stay visible.

### 5.1 Out-of-FOV arrows

`show_oof` (default 0), `oof_range` 0–200000 cm default 30000. A value of 0
falls back to 30000 — it does not disable the arrows; `show_oof` does that.

```
skip if already projected on screen (the ESP marker is enough)
bearing = (lateral, -forward) normalised
t = min(halfw / |bearing.x|, halfh / |bearing.y|)      // intersection with the border
tip = centre + bearing * t
triangle: tip, tip - bearing*3 ± perpendicular*5.5
```

Only the horizontal bearing is used, so the arrow stays stable when the camera
pitches, and a target directly behind resolves to a side rather than an
arbitrary corner.

---

## 6. Style

Seventeen RGB slots. 0–9 general, 10–16 role and state.

| slot | name | default | consumer |
|---|---|---|---|
| 0 | player | 86,168,255 | default marker colour |
| 1 | target | 255,86,86 | |
| 2 | visible | 120,255,140 | |
| 3 | accent | 86,255,246 | |
| 4 | dim | 158,158,158 | |
| 5 | dead | 255,255,255 | dead players |
| 6–9 | spare | 255,255,255 | |
| 10 | citizen chams | 255,255,255 | `BR_COLOR_CITIZEN_CHAMS` |
| 11 | vehicle chams | 120,255,140 | `BR_COLOR_VEHICLE_CHAMS` |
| 12 | cop chams | 255,176,66 | `BR_COLOR_COP_CHAMS` |
| 13 | criminal chams | 139,92,246 | `BR_COLOR_CRIMINAL_CHAMS` |
| 14 | occluded | 220,220,220 | occluded markers, FOV circle |
| 15 | cham visible | 120,255,140 | green = shootable |
| 16 | cham hidden | 255,86,86 | red = round hits geometry |

Slot 5 is also the dead-player colour, so a corpse reads as "not a target"
without a separate setting.

---

## 7. Hotkeys and input

Four sources feed one dispatcher: `WH_KEYBOARD_LL`, raw input with
`RIDEV_INPUTSINK`, `RegisterHotKey`, and `GetAsyncKeyState` polling.

| key | id | action |
|---|---|---|
| F4 | 1 | toggle menu |
| Insert | 2 | toggle overlay |
| End | 3 | quit |
| `aa_key` | — | aim while held |

The redundancy is deliberate: a single source dies when the game owns raw input.
A 300 ms per-id latch turns a held key into one action. Log which source
delivered each action — a key that does nothing is otherwise untraceable.

---

## 8. Configuration

`CoreRR.cfg` beside the overlay: one `key=value` per line. Unknown keys ignored,
out-of-range values clamped by the schema. Deleting it restores defaults.
Colours as `color<N>=r,g,b`.

The schema (`BR_SETTINGS` in `menu_bridge.h`) drives the WebView UI, the parser
and the writer from one list, so a control cannot exist without a validation
rule. If you rebuild this, keep that single-source property — the alternative is
a menu that offers values the parser rejects.

### 8.1 Settings present but not wired

These are in the schema, appear in the menu, and round-trip through the config
file, but **no code reads them**. Listed so a dead toggle is not mistaken for a
bug elsewhere:

| setting | menu label | actual behaviour |
|---|---|---|
| `aa_mode` | Mode (Mouse / Controller) | always mouse |
| `aa_activation` | Activation (Always / Hold / Toggle) | always hold |
| `aa_fill` | Fill Circle | outline only |
| `aa_gradient_fill` | — | unused |
| `aa_opacity` | Opacity | unused |
| `aa_spin` | — | unused |
| `aa_spin_speed` | — | unused |
| `aa_camera_fov` | — | unused |

Either implement them or remove the controls. Do not leave a menu that lies.

### 8.2 CLI modes

| flag | purpose |
|---|---|
| `--menu` | settings menu standalone |
| `--demo` | synthetic players, no game — exercises the whole draw path |
| `--probe` | module resolution and roster health |
| `--aimtest` | inject a known movement, print counts-per-degree, write `aa_aim_cal` |
| `--selftest` | configuration and projection assertions |
| `--ctxread` | thread contexts |
| `--classscan` | class enumeration |
| `--lootdump` / `--lootset` | read / rewrite container slots |
| `--objlist`, `--gomlist`, `--chain`, `--gomdiag` | discovery diagnostics |
| `--exe <name>` | retarget the attached process |

`--demo` is the one to build first. It renders a synthetic roster through the
real draw path, so layout, colours, radar placement and text metrics can all be
verified with no game attached and no risk.

`--aimtest` exists because the aim maths is wrong on any machine with a
different sensitivity: it injects 20 × (+8 px), measures the yaw delta and prints
`counts per degree`, then tells you the `aa_aim_cal` value to write. Without it,
`aa_aim_cal` is a guess and every correction is scaled wrong.

---

## 9. Build order for a new target

1. **Snapshot only.** Resolve the process, module, world and camera; publish
   `RR_PLAYER[]` with `pos`, `head`, `dist`, `id`. Prove it with `--probe`.
2. **Projection.** Implement `game_w2s` and verify with `--demo`, then with a
   single box on a real player. This is where camera basis and near-plane bugs
   surface.
3. **Boxes and distance.** The minimum useful visual.
4. **Roster breadth.** Role, weapon, health, armour, crouch, relationships.
5. **Skeleton.** Requires the rig walk; the hardest part of the snapshot.
6. **Aim without lead.** Pick, step, move. Calibrate with `--aimtest` before
   tuning smoothing.
7. **Lead.** Velocity fit, then the delay sum.
8. **Chams.** Needs skin matrices; the most expensive and most fragile.
9. **LOS.** Capture, then segment queries, then the `occluded` verdict.
10. **Loot and vehicles.**
11. **Radar and arrows.** Cheap once projection and the local player are right.
12. **Silent aim.** Last, because it writes to the game and is the only feature
    that can move the camera on its own.

### 9.1 Acceptance criteria

- `--demo` renders a full roster with correct layout at three resolutions.
- A standing player's box contains the body at 5 m, 50 m and 200 m.
- `--aimtest` reports a stable counts-per-degree across three runs (±5%).
- Holding `aa_key` converges on a stationary target in under 200 ms and stops
  moving once inside the deadzone.
- A moving target at 5 m/s is hit at 150 ms latency with lead enabled, and the
  same target is missed with lead disabled — that difference is the feature
  working.
- Toggling `cham_vis_color` changes a behind-wall player's cham from green to
  red.
- Turning off every loot switch removes every loot label; `fast_reveal` off
  restores one-slot-at-a-time reveal.
- No setting in the menu is unwired (§8.1) or the control is removed.

---

## 10. Source map

| file | role |
|---|---|
| `rr_game.c` / `.h` | discovery, snapshot, roster, loot, vehicles, `game_w2s` |
| `rr_aim.c` / `.h` | selection, bone groups, steering, velocity, lead, humanization |
| `rr_draw.c` | projection consumers, boxes, skeleton, labels, radar, arrows, chams |
| `rr_esp.c` | entry point, hotkeys, aim dispatch, mode handling, `--demo` |
| `rr_los.c`, `rr_los_capture.c`, `rr_los_geom.c` | physics capture and segment queries |
| `rr_cham_model.h`, `rr_cham_types.h`, `rr_cham_anchors.h`, `rr_body_joints.h` | rig order, mesh, fallback anchors, body-joint set |
| `rr_viewpatch.c` | weapon-side writes (spread, recoil, reveal) |
| `menu_bridge.h` | schema, defaults, clamps, colour slots |
| `menu.html`, `menu_webview.cpp` | settings UI and bridge |
| `gpu.cpp` | D3D11 / composition swapchain, primitive batching |
| `robrun_offsets.h`, `robrun_sdk_offsets.h` | managed field offsets |

# Fork notes — KpPod

This is a private fork of the public RRTool source snapshot. Upstream is kept
as the git remote `upstream`; do not push there.

Everything below is a deliberate divergence from upstream. When merging
upstream, re-apply these; they are what keeps this build from being
byte-identical to a release thousands of other people already run.

## 1. Transport identity

| Item | Upstream | This fork |
|---|---|---|
| IOCTL type | `0x29` | `0x3D` |
| Read | `0x8A1` | `0x91C` |
| Image base | `0x8A2` | `0x91D` |
| Unload | `0x8A3` | `0x91E` |
| Write | `0x8A4` | `0x91F` |
| PEB | `0x8A5` | `0x920` |
| Region | `0x8A6` | `0x921` |
| Batch | `0x8A7` | `0x922` |
| Veil | `0x8A8` | `0x923` |
| Alloc | `0x8A9` | `0x924` |
| Context | `0x8AD` | `0x925` |
| Key salt | `0x5D3A17C9` | `0x7B2E45D1` |
| Device | `\Device\WmPort` | `\Device\KpPod` |
| Driver object | `\Driver\WmPort` | `\Driver\KpPod` |
| DOS link | `\??\WmPort` | `\??\KpPod` |
| Registry | `SYSTEM\WmPort` | `SYSTEM\KpPod` |
| Pool tag | `WmpK` | `KpPd` |

`3_src_driver/wm.h` is the single source of truth for the numbers;
`2_src_port/rr_mem.c` mirrors them in `MKCTL`, and `aio_launcher.c` has its own
`AIO_MKCTL` copy for the veil request. A mismatch does not fail loudly at
build time — it shows up as every request returning `STATUS_INVALID_PARAMETER`,
so change all three together and re-run the selftest.

The session key is `SplitMix64(BootId ^ salt)`, published by the driver under
`SYSTEM\KpPod\Key` and read back by the client. The salt appears in exactly two
places (`WmComputeKey`, `compute_key`) and they must stay equal.

## 2. Mapper

`Start = 4` is written to the service key before `NtLoadDriver`. Upstream omits
it, which makes a key left behind by a crash default to boot-start and reload
the signed Intel driver at the next boot. `SERVICE_DISABLED` keeps the key
inert; `NtLoadDriver` still loads it on demand.

## 3. Build-stamp gate

`2_src_port/rr_build_stamp.h` pins the PE `TimeDateStamp` and `SizeOfImage` of
the `GameAssembly.dll` the offsets were generated from. `rr_build_gate()` in
`rr_mem.c` compares the live image against it at `game_init()` and refuses to
attach on a mismatch, rather than reading garbage through stale offsets.

Regenerate after every patch:

```
python tools/gen_offsets.py --root "<game>" --dump <dumpdir> --header 2_src_port/robrun_offsets.h
python tools/gen_build_stamp.py "<game>/GameAssembly.dll"
```

A zero stamp means "not generated" and the gate passes — that is deliberate so
a fresh clone is usable, not so a shipped build can skip the check.

## 4. Performance

Three changes, all verified by measurement rather than intuition:

- **Frame signature** (`rr_esp.c`, `RenderThread`) hashes every bone and cham
  matrix of every player. It used to run on every ~1 ms tick: 84 µs per call at
  60 players, 445 µs at 320, i.e. 8–44% of a core doing nothing. It now runs
  once per published snapshot, behind the `g_snapshot_seq` gate, at most once
  per display refresh.
- **Snapshot copy** is 5,944 bytes per player and used to run every tick while
  holding `g_cs` against the sampler. It now runs only when the sequence
  changes. Both publish sites (game and `--demo`) must bump `g_snapshot_seq`;
  the demo path did not, which would have frozen its render.
- **GPU state**: the back-buffer RTV and the D2D bitmap that wraps it are
  created once per size change instead of per frame; DWrite formats and D2D
  brushes are cached in fixed tables instead of being rebuilt per label.

`status.log` now carries `io=<n>` — IOCTLs per snapshot. That is the number to
watch; the read path dominates at high player counts.

## 5. Known limits

- Device suffix probing is 64 on the driver and 8 on the client. After eight
  device collisions in one boot the client can bind a stale device and read
  nothing. Not fixed; a restart clears it.
- The class-name cache in `rr_unity.c` is thread-local and generation-gated.
  Any new thread that calls `u_is()` gets its own cache; bump the generation
  from `game_reattach_reset()` when the target restarts.
- `build_bones()` still returns 0 for a real 94-joint rig because its scratch
  buffer holds 128 floats. The mesh path in `build_mesh_bones()` is what
  actually supplies skeleton data.

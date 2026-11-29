# project-cracked

External overlay for **ROB RUN** (Steam AppID 4262460). C/C++.

No DLL injected into the game. No inline hook, no trampoline, no patching
`.text`. The game's address space stays untouched — the only thing that
reaches into it is a kernel driver doing reads and writes over IOCTL.

That architecture is the whole point. Anything that lives inside the game
process is a signature waiting to be scanned. This lives outside it.

Source only. No prebuilt binaries — build it yourself, otherwise you're
trusting a stranger's compiler.

---

## How it actually works

Four stages, in order:

**1. Transport.** User mode sends an IOCTL to the driver, the driver copies
target bytes into its buffered reply. Request layout is in `wm.h`; client side
is `rr_mem.c`. One request caps at 64 KiB. Batches take up to 64 items and get
split past a `0xF000` budget.

**2. Discovery.** A worker walks IL2CPP structures — class pointers, field
offsets, pointer chains — to find the world, the roster, and the slower caches.
Everything is validated: class names, counts, plausible coordinates, object
links. A failed read is *unknown*, not *empty*. This distinction matters more
than any offset in the codebase.

**3. Snapshot.** The sampler copies published cache entries under a lock,
reads current transforms and rigs, publishes an immutable snapshot. The
renderer reads that snapshot and nothing else. Lock protects publication, not
the whole scan.

**4. Draw.** D2D/DWrite for boxes and text. Character meshes rasterized on CPU,
uploaded as textures. D3D11 + DirectComposition for the transparent surface.
Frame signature unchanged or compositor backed up → skip present, save the GPU.

Reality check: this is not an atomic snapshot of Unity. The game mutates
between requests. Identity rechecks, capacity bounds, pose retention and
retries cut down the garbage — they can't make another process's writes atomic.
Anybody telling you otherwise hasn't shipped one.

---

## Folders

| Path | What's in it |
|---|---|
| `2_src_port/` | Overlay, reader, renderer, menu, build script |
| `3_src_driver/` | KpPod kernel driver + build script |
| `4_src_mapper/` | Mapper (third-party lineage, own terms) |
| `5_src_loader/` | Loader and branding |
| `offsets/` | Managed field defs and rig provenance (JSON) |
| `tools/` | Offset generation and audit scripts |
| `docs/` | Screenshots |

Build output is `RobRunPort.exe`. You'll see older names like `RobRunESP` and
`RobRunAIO` in strings and logs — leftovers from earlier iterations, not extra
targets.

---

## Build

See **[BUILD.md](BUILD.md)**. Short version: MSVC + WDK/SDK `10.0.26100.0`,
run `build_port.bat` in `2_src_port`. Driver needs the WDK, `build_driver.bat`.

Warnings you'll see and can ignore: `overlay_draw_frame` undefined, C4267 on
`rr_mem.c`, C4005 in `gpu.cpp`. They've been there since before this fork.

---

## Controls

| Key | Action |
|---|---|
| `F1` | Settings menu |
| `Insert` | Toggle overlay |
| `End` | Quit |
| aim key | Hold to aim, when enabled |

Settings live in `CoreRR.cfg` next to the exe. Schema, defaults and limits are
in `menu_bridge.h`. Aim calibration is 100× counts-per-pixel at 1080p and
60° vertical FOV — it's tied to your in-game sensitivity, so recalibrate when
you change it.

---

## Two things that will waste your afternoon

**The masquerade copy gets eaten by Defender.** The launcher copies itself and
the overlay into `%TEMP%` under a benign name on every start. Defender
quarantines it instantly unless you exclude the folder. Without the exclusion
you'll find `masquerade: copy to ... failed (0x...)` in the log and the thing
running under its real name — which is the exact signal the feature exists to
remove. Exclude once, elevated:

```powershell
Add-MpPreference -ExclusionPath $env:TEMP
Add-MpPreference -ExclusionPath '<path-to-this-repo>'
```

**Driver protocol has to match the client.** `wm.h`, `rr_mem.c` and the
launcher must agree on request numbers and struct field order. Change one,
change all three. A request that returns success still doesn't prove the reply
was parsed correctly — the struct order is deliberately different from the
upstream transport so old clients can't silently agree with this driver.

---

## Failure table

| Symptom | Look at |
|---|---|
| Self-test fails | The assertion it names — config, layout, parser or projection |
| Blank menu | WebView2 Runtime, loader DLL, `wv2_error.log` |
| Key does nothing | `hotkeys.log` input-source lines, window state |
| No world / nonsense roster | Attachment identity, current scene, offset audit |
| Skeleton flickers | Joint mapping, optional joints, pose age |
| LOS stuck UNKNOWN | Capture freshness, world identity, unsupported shape |
| Vanished silently | `crash.log`. No log ≠ clean exit |

---

## Ground truth

The driver needs a matching game build. Offset dumps age fast — one patch and
half your field offsets point at garbage. Regenerate from a fresh dump, don't
guess.

Privileged code can destabilize Windows. If a mapped image has no unload path,
it stays resident until you reboot — that's not a bug, that's how manual
mapping works, and it means "it still behaves weird after I closed it" has an
answer.

And the obvious one: using this live is against the game's rules and they ban
for it. Their own announcements say they ban retroactively from long-period
analysis. Local cleanup doesn't touch what was already reported.

Read `EVASION.md` and `FEATURES.md` for the rest. The code comments are the
real documentation.

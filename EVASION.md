# EVASION — rr-port (ROB RUN external, KpPod mailbox transport)

What this build is. A Windows x64 external cheat for **ROB RUN** (Steam AppID 4262460, Unity IL2CPP,
Kefir). The game carries no kernel anti-cheat, so the assumed observer is a userland AC or a human
that can enumerate processes, handles, modules, windows and the screen, plus EOS's server-side device
identity. Four pieces: a kdmapper fork (`1_run/kd2.exe`, source `4_src_mapper/kd2_src/`) that loads a
signed Intel driver and maps `kernel-mode.sys`; an 801-line payload driver (`3_src_driver/wm_drv.c`)
that registers **nothing**; a 4187-line overlay (`2_src_port/rr_esp.c`); and a ~2.51k-line launcher
(`2_src_port/aio_launcher.c`). Citations are relative to `G:/.omp/work/tools/rr-port`; root-level
`rr_esp.c`, `rr_aim.c` and `menu_bridge.h` are stale duplicates, so line numbers are the
`2_src_port/` copies `build_port.bat` compiles. Driver and launcher were still being edited
(801 / 2508 lines), so those can drift; function names are the anchor.

---

## The invariants this design is built on

1. **Never let an unsigned image be a registered driver.** A signed Intel driver is loaded, used as
   the kernel R/W primitive, then stopped and its `.sys` overwritten and deleted — IMPLEMENTED,
   `workspace/intel/driver/driver.cxx:1563-1595`, `:1315-1335`, `service/service.cxx:45-56`.
2. **Every request is session-authenticated.** A `key` that differs from the per-boot key is refused
   before any work — IMPLEMENTED, `3_src_driver/wm_drv.c:674-680` (key `:213-222`, publish
   `:771-775`).
3. **Never expose an IRP surface.** `IoCreateDevice`, `IoCreateSymbolicLink`, `IoCreateDriver`,
   `IoCompleteRequest`, `IofCompleteRequest`, `IRP_MJ_*` and `DRIVER_OBJECT` occur zero times in
   `wm_drv.c` — IMPLEMENTED; `DriverEntry` (`wm_drv.c:790-801`) only queues a work item, `WmStartup`
   (`:750-785`) only touches the registry and `PsCreateSystemThread` (`wm.h:4-11`).
4. **There is no unload path.** `DriverUnload` is never assigned and no op frees the image or its MDL;
   the worker ends only on `WM_OP_STOP` (`wm_drv.c:700-701`, set at `:685-686`) — IMPLEMENTED.
5. **Process-list unlinking is refused, not attempted.** The veil op is gone from the wire contract
   (`wm.h:97-106`); the client reports refusal — capability ABSENT, refusal IMPLEMENTED,
   `2_src_port/rr_mem.c:228-235`, `aio_launcher.c:2386-2387`.
6. **The game is never opened for memory traffic.** All traffic is `MmCopyVirtualMemory` between the
   target `EPROCESS` and the driver (`wm_drv.c:226-267`); zero `OpenProcess` in `rr_mem.c` — PARTIAL:
   `rr_hwid.c:362` opens the game for its path and `rr_spawn.c:206`, `:490-519` hold a dead injector.
7. **Control is a registry mailbox plus a shared page, not an IOCTL.** The client publishes
   `ClientPid`/`ClientVa`; the driver locks the buffer with an MDL and writes a `'RWMT'` header at
   stage 3 — IMPLEMENTED, `wm_drv.c:459-529`, `wm.h:27-40`, client `rr_mem.c:136-166`.
8. **The overlay is invisible to capture.** `SetWindowDisplayAffinity(g_hwnd,
   WDA_EXCLUDEFROMCAPTURE)` runs at window creation with `stream_proof` defaulting to 1 —
   IMPLEMENTED, `rr_esp.c:4090-4100`, `2_src_port/menu_bridge.h:75`.
9. **Aim input never teleports.** Every correction splits into 6–11 packets of at most 20 counts with
   `Sleep(0)` between them — IMPLEMENTED, `rr_esp.c:556-602`.
10. **Nothing appears in the object namespace, and no `\Driver` object is created.** The payload never
    calls `IoCreateDriver`, never receives a `DRIVER_OBJECT` (both entry parameters are
    `UNREFERENCED_PARAMETER`, `wm_drv.c:792-793`), and the image lives in `NonPagedPool`
    (`mapper.cxx:119`), not `\Driver\<name>` — IMPLEMENTED. Only the registry key is named
    (`wm.h:111`).
11. **Identity is rewritten and its cached copies deleted before every session.** BIOS serials,
    `MachineGuid`, `ProductId`, volume serial and `NetworkAddress` are rewritten against an
    `hwid_orig.ini` undo record (`rr_hwid.c:465-517`); the game's + EOS's caches are deleted
    (`rr_clean.c:317-440`) — IMPLEMENTED.

---

## Layer 1 — driver load (kdmapper fork over the signed Intel driver)

`1_run/kd2.exe` is a kdmapper fork built from `4_src_mapper/kd2_src/`. The Intel Network Adapter
Diagnostic Driver is **embedded in the binary** as `resource::driver[]`
(`kdmapper/dependencies/resource/resource.hxx:5`); its PE header carries `TimeDateStamp 0x5284EAC3`
(2013-11-14), matching public `iqvw64e.sys` 1.03.0.7. Device is the fixed `\\.\Nal`
(`workspace/intel/driver/driver.cxx:56`), IOCTL `0x80862007`
(`workspace/intel/driver/driver.hxx:77`), funcids `0x33` memcpy, `0x25` physical address, `0x19` map
I/O space, `0x1A` unmap (`driver.cxx:115`, `:145`, `:162`, `:179`).

Load order: random 10–30-char name (`driver.cxx:10-23`), resource written to `%TEMP%\<random>`
(`:1566-1576`), `Services\<random>` with `ImagePath`/`Type=1`/`Start=4` then `NtLoadDriver`
(`service.cxx:19-96`), then `CreateFileW("\\.\Nal")` and the manual map (`driver.cxx:1580-1648`).
`Start=4` keeps an orphan service key inert across a crash (`service.cxx:45-56`). The payload goes to
`NonPagedPool` (`mapper.cxx:119`), sections are copied and protected, and the entry point is called
through `call_kfc` (`driver.hxx:100-160`): 12 bytes of `mov rax,<target>; jmp rax` overwrite
`NtAddAtom`, the user-mode stub is called so the syscall lands on the payload, then the bytes are
restored. Teardown (`driver.cxx:1315-1335`) stops and deletes the service, overwrites the `%TEMP%`
copy with 1000..2,001,000 random bytes, `_wremove`s it and calls
`DefineDosDeviceW(DDD_REMOVE_DEFINITION, L"Nal")`; the payload is never unmapped.

**This build zeroes the mapped PE header, unconditionally.** `kernel_mapper.cxx:127-136` calls
`map_driver(..., free_memory=false, allocate_pool, false, callback, &exit_code)` (`mapper.hxx:22-31`);
`mapper.cxx:176-181` overwrites the first `IMAGE_FIRST_SECTION->VirtualAddress` bytes at the kernel
base with zeros after relocation, so a pool dump starts at `.text`, not `MZ`/`PE`. The `destroy_header`
flag was removed rather than defaulted to true: a parameter is a build configuration that can ship
the wrong way, and the reference's mapper strips unconditionally for the same reason.

**Trace cleanup** is compiled in and gated by a config file, not the build. `kd2_cleanup_enabled`
(`kernel_mapper.cxx:15-35`) reads `kd2.cfg` beside the exe and returns **true when the file is
missing**; when enabled it runs six passes: PiDDB lookup, PiDDB cache, the CI hash bucket list,
`MmUnloadedDrivers`, `WdFilter` and the ExpCov unloaded-driver table (`:92-101`, `:152-159`,
`driver.cxx:1267-1272`). The deployed `1_run/kd2.cfg` sets `cleanup=1`, so the six passes run.

**The CI code patch is deleted, not disabled.** `clear_ci_cache_lookaside_list` wrote a `xor eax,eax;
ret` hook into `ci.dll`'s page-fault accessor through `write_to_readonly_memory`. That is a write to
read-only kernel code and the suspected trigger for the CRITICAL_STRUCTURE_CORRUPTION bugchecks;
the six AVL/list passes above remove the same evidence without touching an executable page. The
function, its declaration and the `include_ci_hook` parameter are gone, so no call site can
re-enable it by accident. The reference build has no CI code at all, which is what settled it.

**Gap vs the reference.** Same primitive (signed Intel driver + manual map), and after a full diff
of the two mappers (`4_src_mapper/kd2_src` against the reference's `kd2.exe`) the differences all
favour this build: (a) header stripping here is unconditional, while the reference also strips —
the earlier claim that the reference did not was wrong; (b) the reference has no CI code, and this
build's CI path is now deleted to match; (c) `\\.\Nal` is fixed and collides with a real Intel
service — the code force-deletes a stale one (`driver.cxx:1477-1516`), itself observable, and the
reference's equivalent is *buggy* (it uses the raw `BaseDllName` including `.sys` as the service
name, so its stop call misses); (d) this build writes `Start=4` on the service key so an orphan from
a crash stays inert, where the reference writes no `Start` value at all and defaults to boot-start.
The one thing the reference does better is having no `destroy_header` flag: stripping here is now
unconditional too, so no build configuration can ship a mapper that leaves `MZ`/`PE` at the pool
base.

---

## Layer 2 — payload driver (`3_src_driver/wm_drv.c`, `wm.h`)

**No object is created.** The zero-occurrence list in invariant 3 is the proof; the file's only
object-namespace references are comments. `DriverEntry` (`wm_drv.c:790-801`) queues
`ExInitializeWorkItem`/`ExQueueWorkItem` and returns; `WmStartup` (`:750-785`) computes the key,
publishes it and starts one thread.

**Shared buffer** (`wm.h:27-40`): `WM_BUF_SIZE 0x20000`, page aligned. Header at `0x0`
(`WM_HEAD{magic, stage, session, reserved}`, `wm.h:43-48`); request at `0x40`
(`WM_REQ{flag, op, key, status, pid, count, address, a, b, c, d, reply_len}`, `wm.h:53-66`); reply
length at `0x70` (the `reply_len` field); body at `0x80`; batch descriptors at `0x80` (64 × 16
bytes), data at `0x480` (`wm.h:70-74`, `:36`). Caps `WM_MAX_TRANSFER 0x10000`, `WM_BATCH_MAX 64`,
`WM_BATCH_BUDGET 0xF000`; magic `0x544D5752` (`'RWMT'`), ready stage `3` (`wm.h:27-28`). Ops
(`wm.h:97-106`): `0` ping, `1` read, `2` write, `3` image base, `4` PEB, `5` region, `6` batch,
`8` alloc, `9` context, `0xFF` stop — no unload, no veil, no module-list op.

**Key.** `WmComputeKey` (`wm_drv.c:213-222`) reads `BootId` from
`…\Session Manager\Memory Management\PrefetchParameters` (`:180-211`), falls back to
`KeQuerySystemTime`, runs the SplitMix64 finaliser with salt `0x7B2E45D1` (`:75`, `:172-178`) and
substitutes `0x6C2D91E7` for zero. The `KUSER_SHARED_DATA+0x14` tick is mixed in as well, so the
session key differs per boot even when `BootId` is unreadable. `WmStartup` publishes `BootId` (the id it actually used, `:756-766`),
`Proto = 1` (`:770`), `Key`, `SessionId`, `BootState = 0`, `Stage = 1`, then `Stage = 2` once the worker exists, then `Stage = 3` on the
first answered request (`wm_drv.c:714-719`); `WmReleaseClient` drops it back to 2 and the
exit path publishes 0
after the thread exists (`:771-784`).

**Memory access is CR3 translation, not `MmCopyVirtualMemory`.** That import is the canonical
signature of an external reader: one IAT entry names the exact API the tool must call. Both copy
APIs are resolved at runtime through `MmGetSystemRoutineAddress`, so the import table no longer
contains either name (`imphash` changed from `f2f0eb9d…` to `cbdcb937…` when the import was
removed).

The read path is `WmReadPhysical`: `PsLookupProcessByProcessId`, take `DirectoryTableBase` from
`_KPROCESS`, resolve the PML4 self-reference index once per DTB (`WmSelfMapIndex`), then walk
PML4→PDPT→PD→PT per 4 KB page (`WmTranslate`, handling 1 GB and 2 MB leaves) and copy with
`MmCopyMemory(MM_COPY_MEMORY_PHYSICAL)`. Writes are the mirror image (`WmWritePhysical`): translate,
`MmMapIoSpace(pa, chunk, MmNonCached)`, `RtlCopyMemory`, `MmUnmapIoSpace` — so the target gains no
mapping and no process is attached per operation.

Two deliberate differences from a straight port. The `DirectoryTableBase` offset is *discovered*
(`WmFindDtbOffset` scans `EPROCESS+0x18…0x100` for the value that yields a live PML4, falling back
to `0x28`) rather than hardcoded, because a wrong offset would make every translation return 0 and
the overlay would go blind with no error. And the virtual path stays as a fallback that fires on
*any* physical-path failure, not only on an unresolvable `MmCopyMemory`, so an unexpected page or
offset degrades to the old behaviour instead of returning an error.

**Attach** (`wm_drv.c:459-529`): read `ClientPid`/`ClientVa`, `PsLookupProcessByProcessId`,
`KeStackAttachProcess` (`:483`), `IoAllocateMdl(WM_BUF_SIZE)` (`:484`),
`MmProbeAndLockPages(UserMode, IoModifyAccess)` in `__try/__except` (`:486-493`), detach,
`MmMapLockedPagesSpecifyCache(..., NormalPagePriority | MdlMappingNoExecute)` (`:497-498`); failures
free the MDL and dereference the process (`:505-508`). The published `(pid, va)` pair is the identity:
a new VA forces a re-lock (`:471-478`) and `PsGetProcessCreateTimeQuadPart` is recorded (`:513`), so a
recycled pid cannot inherit the old mapping. Success writes `session`, then `magic` and `stage = 3`
under `KeMemoryBarrier` (`:517-528`).

**Serving and worker** (`wm_drv.c:664-746`): `flag == 1` means pending; a key mismatch answers
`STATUS_ACCESS_DENIED` (`:674-675`); the op runs, `status` and `reply_len` are written, a barrier is
issued, and only then is `flag` cleared (`:682-687`), so a zero flag always means a complete reply.
`WM_OP_STOP` also writes a status/flag pair (`:676-687`), despite `wm.h:106` saying "no reply needed".
The worker spins `WM_SPIN 40000` times with `_mm_pause()` before a 1 ms sleep (`:736-741`) and every
1024 idle passes probes the client pid, releasing the MDL if the process is gone or its create time
changed (`:719-734`). Exit goes through `WmReleaseClient` (`:432-455`), which clears `stage`/`magic`
before unmapping and deletes the published pair (`WmClearPublished`, `:418-430`).

**Memory helpers.** Reads and writes go through the CR3 path above; `ALLOC` opens a kernel handle
with `ObOpenObjectByPointer` + `PROCESS_VM_OPERATION` and accepts only `PAGE_READWRITE` or
`PAGE_EXECUTE_READ`, never RWX, size capped at `0x2000000` (`:269-303`); `CONTEXT` reads
`CONTEXT_CONTROL|CONTEXT_INTEGER` via `PsGetContextThread` without suspending (`:307-331`); `REGION`
uses `ZwQueryVirtualMemory` through a `PROCESS_QUERY_INFORMATION` handle (`:376-408`); batch
validates offsets with wrap-safe subtraction and zeroes the reply area first (`:588-636`).

**Gap vs the reference.** Structurally this matches: registry mailbox, MDL-locked page, no IRP
surface, no unload path. Remaining gaps: (a) the reference keeps a 16-entry `(process, page) → PA`
TLB cache to cut its walk rate; this build re-walks every page, which is more page-table traffic per
read than the reference but leaves no cache state to find. (b) The reference discards its import
descriptors after load; this driver keeps a normal `.rdata`/`.data` layout (its `INIT` section is
`MEM_DISCARDABLE`, so the initialisation stubs are freed, but the import descriptors are not).
(c) `wm_drv.c:795-797` claims the image's code never
appears as a thread start address, but `WmStartup` passes `WmWorker` to `PsCreateSystemThread`
(`:777-778`) — the comment is wrong, and that module-less thread start is a real detection surface the
reference also had. (d) A lookup failure reads as `STATUS_PARTIAL_COPY` (`:547-549`).

---

## Layer 3 — userland handle discipline (`2_src_port/rr_mem.c`, `rr_spawn.c`)

**Client attach** (`rr_mem.c:136-166`): `VirtualAlloc(NULL, WM_BUF_SIZE, MEM_COMMIT|MEM_RESERVE,
PAGE_READWRITE)` (`:140-141`), zero it, `publish_client` writes `ClientPid` (REG_DWORD) and `ClientVa`
(REG_QWORD) to `SYSTEM\KpPod` (`:122-134`), then spin up to 15 s for `magic == 'RWMT' && stage == 3`.
The key is created `REG_OPTION_VOLATILE`, so it lives only in memory and is never written to the
SYSTEM hive: it disappears at reboot and leaves no on-disk record that the tool ran. Volatility is
about persistence, not visibility — the key and the pid/VA values in it stay readable while Windows
is up, and the *name* `SYSTEM\KpPod` is fixed. What it removes is the permanent artifact: a
non-volatile key sat in the hive with the last session's pid and buffer address, readable long after
the machine restarted.
(`:149-161`). The header's `session` is trusted over the registry value (`:152-157`); the locally
derived key is only a fallback. A failed attach closes so a retry publishes a fresh address
(`:162-165`).

**Round trip** (`rr_mem.c:190-224`): one `SRWLOCK` serialises the single request slot because
`rr_game.c` scans from eight threads (`:70-76`); every op takes it (`:246`, `:270`, `:298`, `:354`,
`:397`, `:419`, `:493`). `mailbox()` writes `key`, clears `status` and `reply_len`, sets `flag = 1`,
then spins on `flag == 0` with `YieldProcessor()` against a 5 s deadline; a timeout clears the flag
and returns `0xC00000B5` (`:201-218`). Ops: `rr_read` (`:392`), `rr_write` (`:415`), `rr_read_batch`
(`:320`), `rr_query_region` (`:292`), `rr_drv_alloc_remote` (`:239`), `rr_drv_get_context` (`:262`),
`rr_image_base`/`rr_peb` (`:508-518`).

**No game handle.** Zero `OpenProcess`, `ReadProcessMemory`, `WriteProcessMemory`, `DeviceIoControl`,
`NtDeviceIoControlFile`, `NtCreateFile` or `\Device` references in `rr_mem.c`. Discovery is a Toolhelp
snapshot (`:468-490`); modules are read through `PEB+0x18` → `Ldr+0x10` → `InLoadOrderModuleList`
(`:528-570`, `:624-656`), and a PE-stamp gate rejects a build whose `TimeDateStamp`/`SizeOfImage`
disagree with the generated offsets (`:572-622`).

**`rr_spawn.c` is the exception**, documented rather than hidden:
`OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)` for liveness (`:56`),
`OpenProcess(PROCESS_CREATE_PROCESS|PROCESS_QUERY_LIMITED_INFORMATION)` for a parent attribute
(`:206`), and `rr_spawn_and_inject_dll` (`:580`) staging a DLL with `VirtualAllocEx` (`:490`),
`WriteProcessMemory` (`:501`) and `CreateRemoteThread` (`:511`). **No shipped path calls it** — only
its definition and prototype (`rr_spawn.h:45`) — but it is still compiled and linked (`build_port.bat:68`).

**Gap vs the reference.** The reference has no `OpenProcess` anywhere and ships no injector. Here
`OpenProcess` survives through `rr_spawn_with_parent` and the HWID layer, and the injector is dead
weight that should be deleted, not merely unreferenced. Process hiding is ABSENT end to end and says
so in the log (`aio_launcher.c:2386-2387`). The one-open-per-process defect is fixed: the driver
compares `(pid, va)` and clears the published pair on release (`wm_drv.c:471-478`, `:418-430`). What
remains is that `rr_drv_close` frees the buffer without `WM_OP_STOP` (`rr_mem.c:168-178`), leaving an
MDL over freed pages until a new VA appears or the process exits.

---

## Layer 4 — overlay invisibility (`rr_esp.c`)

Window class *and* title are randomised per launch: the class is `w` plus ten alphanumerics, seeded
from `QueryPerformanceCounter ^ GetCurrentProcessId * 2654435761` (`rr_esp.c:115-135`); the title is
twelve alphanumerics from a separate seed (`make_window_title`, `:122-135`, used at `:4106`).
Randomising the class alone was not enough: `EnumWindows` + `GetWindowTextA` still found the window
by its literal title in one pass. The launcher's own window class is randomised the same way
(`g_launcherClass`, `aio_launcher.c:381-399`), so `FindWindowW` by class no longer locates it while
it waits. Ex-style `WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED |
WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW` = `0x082800A8`, style
`WS_POPUP | WS_VISIBLE` (`:4081-4086`); `SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)`
(`:4088`) is cosmetic and `UpdateLayeredWindow` is not imported.

`SetWindowDisplayAffinity(g_hwnd, br_get()->stream_proof ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE)` is
applied through `overlay_apply_affinity` (`:2218-2242`), which runs at creation and again from the
500 ms timer, re-asserting only when the wanted state differs from the applied one and retrying after
a failure. A one-shot call at creation left the old state in place after the menu toggled
`stream_proof`, until a restart. `stream_proof`
defaults to 1, range 0..1, schema `BR_VERSION 17u` (`menu_bridge.h:12`, `:75`). Rendering never
touches the game: own `D3D11CreateDevice` (`gpu.cpp:737`), `CreateSwapChainForComposition` (`:704`),
`DCompositionCreateDevice` (`:759`) — no swapchain hook and no injected DLL. Targeting is by PID:
`find_game_window` takes the largest visible, non-iconic, unowned window with client >100×100
(`rr_esp.c:284-296`); `sync_game_window` re-anchors with `SetWindowPos(HWND_TOPMOST|HWND_TOP,
SWP_NOACTIVATE|SWP_NOOWNERZORDER)` on a 500 ms timer (`:297-318`, `:4112`).

**Masquerade is ON by default** (`g_masquerade = 1`, `aio_launcher.c:109`). Both the launcher and
the overlay are copied to `%TEMP%\<random>.exe` from a nine-name pool (`dllhost`, `taskhostw`,
`RuntimeBroker`, `SearchProtocolHost`, `backgroundTaskHost`, `WmiPrvSE`, `smartscreen`, `ctfmon`,
`sihost`) and re-launched from there, so neither `RobRunAIO.exe` nor `RobRunPort.exe` appears in a
process list, a handle table, or a module list. `masq_remove_previous` deletes the prior copy first,
and a copy that is locked by a still-running overlay forces a different name rather than running a
stale one.

This is the setting that closes the largest remaining userland gap. It used to default off because
Defender quarantined the `%TEMP%` copy on every launch, which is a setup problem, not a code one:
**a Defender exclusion for `%TEMP%` is required** (see `README.md`, *Before the first run*). Without
it the copy is deleted between `CopyFileW` and `CreateProcessW`; the launcher detects that, logs
`masquerade: copy to ... failed (0x...)` and runs in place rather than failing, so the degradation is
visible in the log instead of silent.

**Gap vs the reference.** Affinity, composition and process identity now match or exceed the
reference: the reference keeps a literal class `RR_Overlay` *and* a literal title `RobRunESP` where
both are generated here, and both builds borrow a process name. Remaining gaps: an affinity failure
only logs and the overlay keeps running, and the launcher window *title* is still `Felonious Funnery`
(it is the UI the user reads, so it stays; the class is randomised).

---

## Layer 5 — input (`rr_esp.c` aim path)

`aa_move_mouse` (`rr_esp.c:556-602`) is the only movement path. With `g_no_split == 0` it seeds an
xorshift32 from `GetTickCount() ^ 0xcafebabe ^ dx*0x9E3779B1 ^ dy*0x85EBCA77`, applies
`x ^= x<<13; x ^= x>>17; x ^= x<<5`, and derives `steps = r % 6 + 6` (6–11) (`:572-578`). Non-final
packets are clamped to ±20 counts (`:586-588`) with `Sleep(0)` between them (`:600`); the last carries
the remainder. Each packet is one `INPUT{type=INPUT_MOUSE, dwFlags=MOUSEEVENTF_MOVE}` via `SendInput`
(`:559-566`, `:592-599`). `g_no_split` is set **only** by `--aimtest` (`:3443`).

Humanisation sits on top: `rr_aim_human_jitter` (`rr_aim.c:536`) applies when `aa_human` is on and
`aa_jitter > 0` (`rr_esp.c:860-861`; defaults `menu_bridge.h:82-84`), and recoil compensation keeps a
measured per-burst step (`rr_esp.c:510-548`, `:1195-1214`). Hotkeys merge four sources —
`RegisterHotKey` (`:4105-4107`), `WH_KEYBOARD_LL` (`:4109`), raw input `RIDEV_INPUTSINK` (`:325-327`)
and `GetAsyncKeyState` polling; fire uses `MOUSEEVENTF_LEFTDOWN/UP` and tracks its own button state
(`:606-651`).

**Gap vs the reference.** Splitter and jitter are equivalent. Two gaps: `--aimtest` measures and
prints counts-per-degree but does **not** persist `aa_aim_cal` (`rr_esp.c:3496-3500`) — the operator
must edit `CoreRR.cfg`, whereas the reference wrote it; and the triggerbot has no first-shot/burst
delay jitter, only movement and aim jitter.

---

## Layer 6 — identity / HWID (`rr_hwid.c`, `rr_clean.c`, `aio_launcher.c`)

`rr_hwid_regenerate` (`rr_hwid.c:120-170`) produces three 12-hex-char serials, a v4 GUID, a
`ProductId` shaped `#####-#####-#####-AA###`, a random volume serial and a locally administered
unicast MAC. `rr_hwid_apply` (`:465-517`) refuses to write unless `hwid_orig.ini` exists or can be
captured (`:471-474`), then writes:

| target | value | site |
|---|---|---|
| `HARDWARE\DESCRIPTION\System\BIOS` | `SystemSerialNumber` | `:478` |
| same | `BaseBoardSerialNumber` | `:482` |
| same | `ChassisSerialNumber` | `:486` |
| `SOFTWARE\Microsoft\Cryptography` | `MachineGuid` | `:490` |
| `SOFTWARE\Microsoft\Windows NT\CurrentVersion` | `ProductId` | `:494` |
| NIC class key | `NetworkAddress` | `:238` |
| game volume boot sector | `+0x48` NTFS / `+0x64` exFAT / `+0x43` FAT32 / `+0x27` FAT | `:276-325` |

The volume write locks and dismounts the live volume before rewriting sector 0 (`rr_hwid.c:284-325`),
so it is only attempted when the game is not running (`aio_launcher.c:1509`). `rr_hwid_restore`
(`:521-573`) writes the ini values back, deletes values that were originally absent, removes the MAC
override instead of restoring it (`rr_hwid.h:11-13`), and reports the volume serial as
`ok - reboot to remount` (`:512-515`). The BIOS key is volatile and rebuilt at boot (`rr_hwid.c:24-27`),
so the serial spoof has session, not persistent, lifetime.

`rr_clean.c` deletes, in one pass (`:317-440`): `HKCU\Software\Kefir\ROB RUN` (`:342`);
`UnityGraphicsQuality` only when it is the key's sole content (`:152-190`); `LocalLow\Kefir` (three
name variants carrying current and previous DevToDev device ids, `:372-374`); the Unity analytics
folders `Kefir_ROB RUN` and `Analytics` (`:375-376`); **`%LOCALAPPDATA%\Epic Games\Epic Online
Services` and `EOSOverlay`** (`:201-212`, `:383`), whose `MainService\startup-config.json` holds
`machine.id` (`:378-382`); legacy `%USERPROFILE%\EpicOnlineServices` and `Epic Online Services`
(`:384-385`); `Sentry`, `Unity\Analytics`, `.installation` (`:389-391`); `%TEMP%\Kefir` (`:395-396`);
this title's crash dumps (`:399-401`); Steam cloud `userdata\<account>\4262460` (`:43`, `:403-421`);
and only this title's/tool's own prefetch entries (`:331-334`, `:423-429`). Shared parents
(`LocalLow\Kefir`, `LocalLow\Unity`, the Epic store and launcher, `LocalLow` itself) stay (`:21-25`).

Ordering is enforced in `prelaunch_hygiene` (`aio_launcher.c:1498-1527`): spoof, then wipe, both
before the game process exists; the sweep is skipped when the game is already running because it
cannot delete open files (`:1522-1525`). `--no-spoof`/`--no-clean` opt out, `--hwid-restore` calls
`rr_hwid_restore` (`:2395-2400`), and `wipe_identity` (`:724`) clears `player_prefs`/`settings`/logs
and DevToDev `.db`/`.sqlite` files.

**Gap vs the reference.** Broader than the reference — it adds `MachineGuid`, volume serial, MAC and
`ChassisSerialNumber`. Weaknesses: the BIOS write is session-scoped by Windows' own rebuild, so a ban
that re-reads firmware after reboot is not defeated; the volume write needs a reboot and a failure
only lands in the summary string (`rr_hwid.c:506-515`); `MachineGuid` changes can break licensing.
The reference also wiped `%USERPROFILE%\EpicGamesLauncher`; here it is kept as the user's account
(`rr_clean.c:21-25`), and the EOS wipe is stronger.

---

## Launcher gates (`2_src_port/aio_launcher.c`)

Elevation is a manifest requirement, not a runtime check: `requireAdministrator`
(`2_src_port/app.manifest:9`, `build_aio.bat:57`); `--verify` reports the actual token state (`:2144`).

`check_virtualization` (`:1073-1148`) reads `EnableVirtualizationBasedSecurity` (`:1077`), HVCI
(`:1079`), Credential Guard (`:1082`) and Secure Boot (`:1087`). Enforced VBS, HVCI **or** Credential
Guard refuses with full remediation text (`:1127-1148`); Secure Boot is logged only (`:1093-1095`); a
hypervisor merely present no longer refuses (`:1097-1115`). `--ignore-vbs` warns and continues
(`:1118-1124`); `--selftest` reports without refusing.

The game-already-running gate (`:2364-2375`) refuses unless `--allow-late` is given, because the
driver must be live before the game's first identity read. `--verify` runs `posture_report` (`:2121`)
and exits before extraction or mapping (`:2352-2355`): elevation, the embedded driver's SHA-256, the
published key/proto/boot-id/stage, and negative probes for `\Device\<leaf>` and `\??\<leaf>` when a
legacy `Dev` value exists (`:2103-2119`, `:2188-2199`). The payload gate hashes the extracted
`kernel-mode.sys` against `KNOWN_BAD_SHA256` (`ec3a0968…66aa`, `:62-63`) and fails on a match
(`:2438`); `1_run/MAP-DRIVER.bat` rejects the same hash; single instance is `Global\RobRunAIO`
(`:2329`).

Driver liveness is judged from values the driver publishes about itself, not from a re-derived key:
`driver_ready` (`:1211-1218`) requires `Key != 0`, `Stage >= 2`, `Proto != 0`, and — when `BootId` is
readable — `driver_boot_id() == current_boot_id()`. `Proto` is the mailbox marker (`wm_drv.c:770`) and
the driver publishes the `BootId` it used (`wm_drv.c:756-766`), so no shared derivation has to stay in
step. A value left by an earlier boot fails the comparison and the mapper runs (`:2457-2472`);
`--verify` names it `STALE` (`:2168-2178`).

**Gap vs the reference.** The reference refuses on admin/VBS/HVCI/CredentialGuard and warns on Secure
Boot; this build matches the refusal set and adds the payload hash gate and `--verify` posture
report. Missing: no runtime admin pre-check before mapping; a dead image leaves `Key`/`Stage`/`Proto`
in the registry, inert only because the next boot's `BootId` disagrees (`wm_drv.c:745` clears only
`Stage`); and the re-derived-key comparison was removed for a real reason — the driver falls back to
`KeQuerySystemTime` when `BootId` is unreadable (`wm_drv.c:213-222`), so a live image could look
stale and get a second unsigned image mapped over it.

---

## Failure modes handled

| failure | handling |
|---|---|
| kd2 exits 0 on `DriverEntry` failure; AV-quarantined payload | console captured to `kd2.log` and the first stage decoded (load failure, missing image, map failure, `STATUS_ACCESS_DENIED`, `STATUS_OBJECT_NAME_NOT_FOUND`, `STATUS_INSUFFICIENT_RESOURCES`, `aio_launcher.c:1246-1302`, `:1307-1343`); `extract_resource` compares bytes and rewrites (`:926-988`) with the hash re-checked (`:2438`) |
| driver already mapped / stale mailbox | `driver_ready()` skips `kd2.exe`; a same-boot key without a worker skips, and a key with wrong `BootId`/no `Proto` lets the mapper run (`:1211-1218`, `:2457-2472`) |
| client died while the MDL is held | worker checks pid and process create time, releases the MDL, clears the published pair (`wm_drv.c:719-734`, `:418-430`) |
| attach race / invalid VA | handshake cleared before unmap (`wm_drv.c:432-455`); probe+lock in `__try/__except` with full cleanup (`:484-508`) |
| wedged driver / concurrent scans | 5 s request timeout returns `0xC00000B5` (`rr_mem.c:209-215`), 15 s attach timeout (`:149-165`); one `SRWLOCK` serialises the slot across eight scan threads (`:70-76`, `:246`) |
| bad batch descriptors | wrap-safe offset validation, reply area zeroed first (`wm_drv.c:599-616`) |
| overlay lost the game | three failed image reads trigger a reattach with anchors cleared first (`rr_esp.c:1354-1372`) |
| known 0x109 crash | the CI code patch that caused them is deleted (`driver.cxx`); the six AVL/list passes carry no write to executable memory |

---

## Constant sheet

```
transport                   no device, no IOCTL, no IRP, no driver object
mailbox                     \Registry\Machine\SYSTEM\KpPod  (fixed literal, wm.h:111)
values                      Key SessionId Stage BootState BootId Proto ClientPid ClientVa
shared buffer               0x20000 page aligned; head 0x0 req 0x40 replyLen 0x70 body 0x80
                            batch table 0x80 (64*16) data 0x480; magic 'RWMT' stage 3
limits / ops                transfer 0x10000 batch 64 budget 0xF000; 0 ping 1 read 2 write 3 base
                            4 peb 5 region 6 batch 8 alloc 9 context 0xFF stop
key / auth                  SplitMix64(BootId ^ 0x7B2E45D1), zero -> 0x6C2D91E7;
                            mismatch -> 0xC0000022; attach 15000 ms, request 5000 ms
alloc / worker              RW or RX only, <= 0x2000000; spin 40000 then 1 ms sleep
Intel driver / mapper       \\.\Nal IOCTL 0x80862007 funcid 0x33/0x25/0x19/0x1A;
                            %TEMP%\<random>, Start=4, NonPagedPool, headers always stripped;
                            entry call NtAddAtom + mov rax/jmp rax
overlay / capture           0x082800A8 / 0x90000000, random class+title; WDA_EXCLUDEFROMCAPTURE 0x11
input                       MOUSEEVENTF_MOVE, xorshift32 %6+6, <=20 counts
identity                    BIOS 3 serials, MachineGuid, ProductId, volume, NetworkAddress
trace targets               HKCU\Software\Kefir\ROB RUN, UnityGraphicsQuality, LocalLow\Kefir,
                            Unity analytics, Local\Epic Games\Epic Online Services + EOSOverlay,
                            Sentry, .installation, userdata\*\4262460, Temp\Kefir
undo / schema / instance    hwid_orig.ini beside the exe; BR_VERSION 17, stream_proof 1; Global\RobRunAIO
```

---

## What is unverified — check before trusting

1. Whether `WDA_EXCLUDEFROMCAPTURE` survives an OBS **game-capture** source that reads the
   backbuffer, not just desktop `BitBlt`; the code only logs that the call succeeded (`rr_esp.c:4090-4100`).
2. Whether a medium-integrity process can read or write `HKLM\SYSTEM\KpPod`. The client creates the
   key with no explicit DACL (`rr_mem.c:127-128`), so the inherited ACL decides whether the session
   key is a secret and whether `ClientPid`/`ClientVa` can be hijacked. [UNVERIFIED]
3. Whether `PsCreateSystemThread` in `WmStartup` (`wm_drv.c:777-778`) is visible to a module-less
   thread scan; the file's own comment at `:795-797` claims the opposite.
4. Whether the BIOS rewrite changes what WMI/Unity reads before a reboot, given the "rebuilt from
   firmware at boot" note (`rr_hwid.c:24-27`). [UNVERIFIED]
5. Whether the six PiDDB/`MmUnloadedDrivers`/`WdFilter` passes are safe on this build. They are now
   enabled (`kd2.cfg` `cleanup=1`) and the CI code patch that was the prime 0x109 suspect is deleted,
   but that is reasoning, not a measurement — the first mapping with cleanup on is the test. Whether
   `rr_spawn_and_inject_dll` was ever reachable is moot: it has no caller (`rr_spawn.h:45`).
6. Whether the mailbox key name `SYSTEM\KpPod` matches a public signature list. The key itself is
   now `REG_OPTION_VOLATILE`, so it is absent after a reboot, but it is visible while a session runs
   and the *name* is fixed. [UNVERIFIED]
7. Whether zeroing the mapped PE header (`mapper.cxx:176-181`) removes it from a pool dump on this
   Windows build, or the page stays reachable through the `NonPagedPool` record. [UNVERIFIED]
8. Whether a driver that re-locks on `(pid, va)` change (`wm_drv.c:471-478`) can be raced by a client
   reusing the same VA for a different buffer; the create-time check covers pid reuse, not VA reuse
   inside one process. [UNVERIFIED]

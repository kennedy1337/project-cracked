#!/usr/bin/env python3
"""verify_evasion.py - check the evasion design against the code and the machine.

Two halves, both read-only:

  static   every invariant the design claims is anchored to a concrete line in
           the source. A claim with no anchor fails, so this cannot drift.

  runtime  runs the built launcher with --verify (no map, no game, no write)
           and asserts each reported layer. Skipped when the binary is missing
           or the run needs elevation that is not available.

Exit code 0 only when every check passes. Run from the project root:

    python verify_evasion.py
    python verify_evasion.py --skip-runtime

Encoding: the launcher emits UTF-8 into a file we read as UTF-8. Python 3.10 on
this host defaults to cp1252 for subprocess text, which silently returns None on
the first non-ASCII byte, so every child is captured as bytes and decoded here.
"""
import argparse
import os
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
PORT = os.path.join(ROOT, "2_src_port")
DRV = os.path.join(ROOT, "3_src_driver")
RUN = os.path.join(ROOT, "1_run")

failures = []
passes = 0


def ok(name, detail=""):
    global passes
    passes += 1
    print("  PASS  %-46s %s" % (name, detail))


def bad(name, detail):
    failures.append((name, detail))
    print("  FAIL  %-46s %s" % (name, detail))


def read_tree(rel, pattern):
    """True when any file under rel matches pattern. Directories are walked
    because a mapper source tree has no single file to name."""
    rx = re.compile(pattern)
    for base, _dirs, files in os.walk(os.path.join(ROOT, rel)):
        for name in files:
            try:
                with open(os.path.join(base, name), "r", encoding="utf-8",
                          errors="replace") as f:
                    if rx.search(f.read()):
                        return os.path.join(base, name)
            except OSError:
                continue
    return None


def read(rel):
    path = os.path.join(ROOT, rel)
    try:
        with open(path, "r", encoding="utf-8", errors="replace", newline="") as f:
            return f.read()
    except OSError as e:
        bad("read " + rel, str(e))
        return ""


def must(name, rel, pattern, why, flags=re.M):
    """Assert `pattern` appears in `rel`. Reports the first matching line."""
    text = read(rel)
    if not text:
        return
    m = re.search(pattern, text, flags)
    if m:
        line = text.count("\n", 0, m.start()) + 1
        ok(name, "%s:%d" % (rel, line))
    else:
        bad(name, "%s: /%s/ not found - %s" % (rel, pattern, why))


def must_not(name, rel, pattern, why, flags=re.M):
    text = read(rel)
    if not text:
        return
    m = re.search(pattern, text, flags)
    if m:
        line = text.count("\n", 0, m.start()) + 1
        bad(name, "%s:%d matches /%s/ - %s" % (rel, line, pattern, why))
    else:
        ok(name, "%s: absent" % rel)


# ------------------------------------------------------------------ static --

def static_checks():
    print("\n[static] invariants anchored to source")

    # 1. No unsigned image is registered: the mapper loads a signed one.
    # The mapper reaches the Intel diagnostic driver through its DOS name and
    # carries the signed image as a byte array, so both anchors are needed:
    # the name proves the load path, the array proves the bytes ship inside.
    hit_name = read_tree("4_src_mapper", r"\bNal\b")
    hit_img = read_tree("4_src_mapper", r"resource::driver")
    if hit_name and hit_img:
        ok("mapper loads the signed Intel driver",
           "%s + embedded image" % os.path.relpath(hit_name, ROOT))
    else:
        bad("mapper loads the signed Intel driver",
            "Nal name %s, embedded image %s - the load chain is not the signed one"
            % ("found" if hit_name else "MISSING", "found" if hit_img else "MISSING"))

    # 1b. The mapper strips the PE headers of the mapped image, so a memory
    # dump has no readable import table or section table to rebuild from.
    # This used to be a `destroy_header` argument, which meant a build
    # configuration could ship a mapper leaving MZ/PE at the pool base. The
    # parameter is gone; the zeroing site is unconditional now.
    must_not("mapper zeroes the PE headers",
             "4_src_mapper/kd2_src/kdmapper/workspace/framework/mapper/mapper.cxx",
             r"bool\s+destroy_header",
             "header stripping must not be an optional parameter")
    must("mapper zeroes the PE headers unconditionally",
         "4_src_mapper/kd2_src/kdmapper/workspace/framework/mapper/mapper.cxx",
         r"if \( header_region_size > 0 \)",
         "the zeroing block must run whenever a header region exists")


    # 2a. Memory traffic must not name the copy API in the import table.
    # MmCopyVirtualMemory is the canonical "this is an external reader" import;
    # the physical path resolves MmCopyMemory at runtime instead. The virtual
    # fallback stays, but it is also resolved dynamically.
    must_not("driver does not import MmCopyVirtualMemory",
             "3_src_driver/wm_drv.c",
             r"^\s*MmCopyVirtualMemory\s*\(",
             "a direct call puts the reader signature in the import table")
    must("driver resolves the copy API at runtime",
         "3_src_driver/wm_drv.c",
         r"L\"MmCopyMemory\"[\s\S]{0,200}?MmGetSystemRoutineAddress",
         "MmCopyMemory must be resolved through MmGetSystemRoutineAddress")
    must("driver walks the page tables",
         "3_src_driver/wm_drv.c",
         r"static NTSTATUS WmTranslate\(ULONG_PTR dtb, ULONG_PTR va, PULONG_PTR out\)",
         "reads go through CR3 translation, not a per-op attach")
    must("driver resolves the DTB offset by CR3 comparison",
         "3_src_driver/wm_drv.c",
         r"static ULONG_PTR WmResolveDtbOffset",
         "the offset must be resolved, not hardcoded")
    # The bugcheck cause: page-table pages are PHYSICAL. They must be read
    # through MmCopyMemory, never dereferenced as pointers.
    must_not("driver never dereferences a physical table page",
             "3_src_driver/wm_drv.c",
             r"\((ULONG_PTR\*|PVOID\*)\s*(dtb|pml4|pdpt|pd)\b",
             "a physical address dereferenced as a pointer is a 0x1E bugcheck")
    must("driver reads table entries through MmCopyMemory",
         "3_src_driver/wm_drv.c",
         r"WmReadPhysicalQword[\s\S]{0,300}?WM_MM_COPY_PHYSICAL",
         "table entries must be read as physical memory")
    # 2. The payload driver creates NO object at all: no device, no link, no
    # driver object. That is the whole "no IRP surface" invariant.
    must_not("driver creates no device object",
             "3_src_driver/wm_drv.c", r"IoCreateDevice\s*\(",
             "a device object is an enumerable IRP surface")
    must_not("driver creates no symbolic link",
             "3_src_driver/wm_drv.c",
             r"IoCreate(Symbolic|UnprotectedSymbolic)Link",
             "a \\DosDevices entry is enumerable from userland")
    must_not("driver creates no driver object",
             "3_src_driver/wm_drv.c", r"IoCreateDriver\s*\(",
             "IoCreateDriver publishes a \\Driver entry for the mapped image")
    must_not("driver installs no IRP dispatch",
             "3_src_driver/wm_drv.c", r"MajorFunction\s*\[",
             "a dispatch routine is the IRP surface this design removes")
    must("driver locks a client buffer with an MDL", "3_src_driver/wm_drv.c",
         r"MmProbeAndLockPages", "the shared page is the transport")
    must("client publishes its buffer", "2_src_port/rr_mem.c",
         r"ClientVa", "the driver cannot find the buffer without it")
    must_not("driver has no unload routine",
             "3_src_driver/wm_drv.c",
             r"DriverObject->DriverUnload\s*=",
             "an AC can invoke DriverUnload on a mapped image")

    # 3. Session key is the only authentication surface.
    must("driver refuses a bad session key", "3_src_driver/wm_drv.c",
         r"key\s*!=\s*g_key[\s\S]{0,120}STATUS_ACCESS_DENIED",
         "an unauthenticated request would reach the memory ops")
    must("unlink is refused, not attempted", "2_src_port/rr_mem.c",
         r"rr_drv_hide_process[\s\S]{0,500}return 0",
         "ActiveProcessLinks unlinking trips PatchGuard 0x109")

    # 4. Userland opens the device by NT path, never by Win32 name.
    must_not("client opens no device", "2_src_port/rr_mem.c",
             r"NtCreateFile|CreateFileW\s*\(.*Device",
             "the transport is a buffer, not a device")
    must_not("no Win32 device fallback", "2_src_port/rr_mem.c",
             r"\\\\\\\\\.\\\\\\\\",
             "a \\.\<name> open cannot succeed without a DOS link")
    must_not("no Win32 device fallback (launcher)", "2_src_port/aio_launcher.c",
             r'\\\\\\\\.\\\\%ls',
             "the launcher must not try the dead path either")

    # 5. No handle to the game for memory traffic.
    must_not("rr_mem.c opens no process handle", "2_src_port/rr_mem.c",
             r"\b(OpenProcess|ReadProcessMemory|WriteProcessMemory|"
             r"NtReadVirtualMemory|MapViewOfSection)\s*\(",
             "memory traffic must be kernel-side only")
    # rr_spawn.c no longer opens any other process: the injector that used it
    # had no caller and is removed, so this is now an absence check.
    must_not("rr_spawn.c opens no other process", "2_src_port/rr_spawn.c",
             r"\bOpenProcess\s*\(",
             "nothing in this build may hold a handle on another process")

    # 6. Overlay is capture-invisible.
    must("overlay sets WDA_EXCLUDEFROMCAPTURE", "2_src_port/rr_esp.c",
         r"SetWindowDisplayAffinity\s*\(\s*g_hwnd", "capture would show the overlay")
    must("WDA constant defined locally", "2_src_port/rr_esp.c",
         r"define\s+WDA_EXCLUDEFROMCAPTURE", "older SDKs do not ship the value")
    must("capture mode is configurable", "2_src_port/menu_bridge.h",
         r"X\(stream_proof,", "the setting must exist in the schema")

    # 6a. The mailbox key must not survive a reboot. A non-volatile key left
    # HKLM\SYSTEM\<name> on disk with the last session's pid and buffer VA.
    must("mailbox key is volatile", "2_src_port/rr_mem.c",
         r"REG_OPTION_VOLATILE", "a persistent key is a forensic artifact")
    must_not("mailbox key is not persistent", "2_src_port/rr_mem.c",
             r"REG_OPTION_NON_VOLATILE", "the key must be deleted at boot")

    # 6b. The overlay window title must not be a literal. Once the class name
    # is random, EnumWindows + GetWindowText still finds the title.
    must("overlay title is generated", "2_src_port/rr_esp.c",
         r"static void make_window_title", "a fixed title is enumerable")
    must_not("overlay title is not a literal at creation",
             "2_src_port/rr_esp.c",
             r'CreateWindowExA\([\s\S]{0,200}?"RobRunESP"',
             "the title must come from the generator, not a string")
    must("launcher window class is generated", "2_src_port/aio_launcher.c",
         r"g_launcherClass", "a fixed class name defeats a random process name")
    # Affinity must follow the setting, not only the creation moment.
    must("capture affinity is re-applied", "2_src_port/rr_esp.c",
         r"static void overlay_apply_affinity[\s\S]{0,900}?want == applied",
         "a one-shot call leaves a toggled setting unapplied")

    # 6c. The process name must not be the tool's own. Masquerade is the only
    # mechanism that removes RobRunAIO.exe / RobRunPort.exe from a process
    # list, so it must default on; the ini overrides the code default, so both
    # have to agree.
    must("masquerade defaults on", "2_src_port/aio_launcher.c",
         r"static int g_masquerade = 1;",
         "a default-off masquerade leaves the real process name visible")
    must("shipped ini enables masquerade", "1_run/RobRunAIO.ini",
         r"^masquerade=1", "the ini overrides the code default")
    must("masquerade failure is logged", "2_src_port/aio_launcher.c",
         r"masquerade: copy to[\s\S]{0,120}running in place",
         "a quarantined copy must be visible, not silent")
    must("masquerade needs an exclusion documented", "README.md",
         r"Add-MpPreference -ExclusionPath",
         "the %TEMP% copy is quarantined without it")

    # 7. Input never teleports.
    must("mouse movement is split", "2_src_port/rr_esp.c",
         r"%\s*6u?\s*\)?\s*\+\s*6", "one INPUT with the full delta is a signature")
    must("split uses xorshift32", "2_src_port/rr_esp.c",
         r"\w+\s*\^=\s*\w+\s*<<\s*13", "a fixed split is a signature too")
    must("per-step cap", "2_src_port/rr_esp.c",
         r">\s*20\s*\?", "a step over 20 counts is still a jump")
    must("aimtest keeps single events", "2_src_port/rr_esp.c",
         r"g_no_split\s*=\s*1", "calibration measures per-event counts")

    # 8. Identity layer has an undo record.
    # A dismount invalidates every handle on the drive. Default-off is the only
    # safe setting when the game and the tooling share a volume.
    must("volume write is opt-in", "2_src_port/rr_hwid.c",
         r"if \(!g_allow_volume\)",
         "an unconditional dismount kills anything else on the game's drive")
    must("never dismount our own volume", "2_src_port/rr_hwid.c",
         r"refusing to dismount the volume this program runs from",
         "the second guard, for a caller that did pass --spoof-volume")
    must("hwid saves originals first", "2_src_port/rr_hwid.c",
         r"hwid_orig\.ini", "a spoof with no undo is permanent")
    must("apply aborts without a backup", "2_src_port/rr_hwid.c",
         r"backup_save[\s\S]{0,400}return 0", "must refuse rather than write blind")
    must("trace wipe covers the EOS device id", "2_src_port/rr_clean.c",
         r"startup-config\.json|Epic Online Services",
         "machine.id is what a device ban follows")

    # 9. Launcher gates.
    must("VBS/HVCI refusal", "2_src_port/aio_launcher.c",
         r"HypervisorEnforcedCodeIntegrity", "a map under HVCI cannot work")
    must("secure boot is reported only", "2_src_port/aio_launcher.c",
         r"UEFISecureBootEnabled", "refusing on it locks out valid machines")
    must("game-already-running gate", "2_src_port/aio_launcher.c",
         r"--allow-late", "mapping after the game is up fails at attach")
    must("payload hash gate", "2_src_port/aio_launcher.c",
         r"KNOWN_BAD_SHA256", "the 0x50 crash build must never map again")
    # Reference parity: no injector anywhere, admin by group membership, and
    # the mapper + .sys removed from disk once the image is live.
    must_not("no injector in the tree", "2_src_port/rr_spawn.c",
             r"\b(VirtualAllocEx|WriteProcessMemory|CreateRemoteThread)\s*\(",  # code, not comments
             "a callerless injector is still the first thing a reviewer finds")
    must("admin check is group membership", "2_src_port/aio_launcher.c",
         r"CheckTokenMembership",
         "TokenElevation accepts a filtered token that cannot load a driver")
    must("mapper and image deleted after map", "2_src_port/aio_launcher.c",
         r"DeleteFileW\(gone\)",
         "the .sys and kd2.exe on disk are the artefacts a scan finds")
    must("posture report exists", "2_src_port/aio_launcher.c",
         r"posture_report\s*\(\s*\)", "there must be a way to see the real state")


# ----------------------------------------------------------------- runtime --

def binary_checks():
    """Facts only the built image can prove, not the source."""
    print("\n[binary] shipped images")
    drv = os.path.join(RUN, "kernel-mode.sys")
    if not os.path.exists(drv):
        bad("binary: driver image present", "1_run\\kernel-mode.sys missing")
        return
    with open(drv, "rb") as f:
        blob = f.read()
    ok("binary: driver image present", "%d bytes" % len(blob))

    # An imported name is what an AC enumerates: if the image never imports the
    # object-creating routines, no device can exist whatever the source says.
    for api in (b"IoCreateDevice", b"IoCreateSymbolicLink", b"IoCreateDriver",
                b"IofCompleteRequest", b"IoDeleteSymbolicLink"):
        if api in blob:
            bad("binary: no %s import" % api.decode(), "string present in the image")
        else:
            ok("binary: no %s import" % api.decode(), "absent")

    for api in (b"MmProbeAndLockPages", b"MmMapLockedPagesSpecifyCache",
                b"IoAllocateMdl", b"RWMT"):
        if api in blob:
            ok("binary: has %s" % api.decode(), "present")
        else:
            bad("binary: has %s" % api.decode(), "missing - transport incomplete")

    ov = os.path.join(RUN, "RobRunPort.exe")
    if not os.path.exists(ov):
        bad("binary: overlay present", "1_run\\RobRunPort.exe missing")
        return
    with open(ov, "rb") as f:
        exe = f.read()
    # The old transport imported these; the mailbox must not.
    for api in (b"NtDeviceIoControlFile", b"NtCreateFile"):
        if api in exe:
            bad("binary: overlay has no %s" % api.decode(),
                "old device transport still linked")
        else:
            ok("binary: overlay has no %s" % api.decode(), "absent")


def build_checks():
    """The shipped artifact, not the source: is the AIO actually this build?"""
    print("\n[build] artifact integrity")
    aio_path = os.path.join(RUN, "RobRunAIO.exe")
    if not os.path.exists(aio_path):
        bad("build: launcher present", "1_run\\RobRunAIO.exe missing")
        return
    with open(aio_path, "rb") as f:
        aio = f.read()
    ok("build: launcher present", "%d bytes" % len(aio))

    # Every payload must be embedded byte-identically to the file that was just
    # built. A stale embed is the failure that ships old code with a new name.
    for name in ("kd2.exe", "kernel-mode.sys", "RobRunPort.exe",
                 "WebView2Loader.dll"):
        p = os.path.join(RUN, name)
        if not os.path.exists(p):
            bad("build: embed %s" % name, "file missing")
            continue
        with open(p, "rb") as f:
            blob = f.read()
        if aio.find(blob) >= 0:
            ok("build: embed %s" % name, "%d bytes" % len(blob))
        else:
            bad("build: embed %s" % name,
                "the exe does not contain this file - rebuild build_aio.bat")

    # The image the mapper loads must be the one the driver build produced.
    a = os.path.join(ROOT, "3_src_driver", "driver.sys")
    b = os.path.join(RUN, "kernel-mode.sys")
    if os.path.exists(a) and os.path.exists(b):
        with open(a, "rb") as f:
            da = f.read()
        with open(b, "rb") as f:
            db = f.read()
        if da == db:
            ok("build: driver.sys == kernel-mode.sys", "identical")
        else:
            bad("build: driver.sys == kernel-mode.sys",
                "stale copy - run build_driver.bat then build_aio.bat")
    else:
        bad("build: driver.sys == kernel-mode.sys", "a copy is missing")

    # PE shape: GUI + requireAdministrator for the launcher, NATIVE for the
    # driver. A wrong subsystem is a silent behavioural change.
    def peinfo(d):
        lfa = struct.unpack_from("<I", d, 0x3C)[0]
        return (struct.unpack_from("<H", d, lfa + 24)[0],
                struct.unpack_from("<H", d, lfa + 24 + 68)[0])
    magic, subsys = peinfo(aio)
    if magic == 0x20B and subsys == 2:
        ok("build: launcher PE32+ GUI", "magic=0x20b subsystem=2")
    else:
        bad("build: launcher PE32+ GUI", "magic=%#x subsystem=%d" % (magic, subsys))
    if b"requireAdministrator" in aio:
        ok("build: launcher requires admin", "manifest present")
    else:
        bad("build: launcher requires admin", "no requireAdministrator manifest")

    # Every driver import must exist on THIS kernel: kdmapper resolves them
    # through MmGetSystemRoutineAddress and a miss fails the map with no reason.
    r = subprocess.run([sys.executable, os.path.join(ROOT, "check_imports.py")],
                       capture_output=True, timeout=300)
    out = (r.stdout or b"").decode("utf-8", "replace")
    if r.returncode == 0:
        line = next((l for l in out.splitlines() if l.startswith("imports")), "")
        ok("build: driver imports resolve", line.strip())
    else:
        miss = [l.strip() for l in out.splitlines() if "UNRESOLVED" in l]
        bad("build: driver imports resolve", "; ".join(miss[:4]) or "check_imports failed")


def run_verify():
    exe = os.path.join(RUN, "RobRunAIO.exe")
    if not os.path.exists(exe):
        bad("runtime: launcher present", "1_run\\RobRunAIO.exe missing - build first")
        return
    ok("runtime: launcher present", "1_run\\RobRunAIO.exe")

    # The launcher logs beside the extracted payload, not in 1_run itself.
    logs = [os.path.join(RUN, "payload", "aio.log"), os.path.join(RUN, "aio.log")]
    log = next((p for p in logs if os.path.exists(p)), logs[0])
    before = os.path.getmtime(log) if os.path.exists(log) else 0

    # --verify is read-only. It still asks for elevation because the manifest
    # requires it; a non-elevated shell gets a UAC prompt instead of a run.
    ps = ("$p = Start-Process -FilePath '%s' -ArgumentList '--verify' "
          "-WorkingDirectory '%s' -Verb RunAs -PassThru -Wait; "
          "'exit=' + $p.ExitCode") % (exe, RUN)
    try:
        r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                           capture_output=True, timeout=180)
    except subprocess.TimeoutExpired:
        bad("runtime: --verify finished", "timed out after 180 s")
        return
    out = (r.stdout or b"").decode("utf-8", "replace")
    m = re.search(r"exit=(-?\d+)", out)
    if not m:
        bad("runtime: --verify finished",
            "no exit code (elevation refused?): %s" % out.strip()[:200])
        return
    if m.group(1) != "0":
        bad("runtime: --verify finished", "exit " + m.group(1))
        return
    ok("runtime: --verify finished", "exit 0")

    if not os.path.exists(log) or os.path.getmtime(log) <= before:
        bad("runtime: report written", "%s did not change" % log)
        return
    with open(log, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()

    start = text.rfind("---- posture ----")
    if start < 0:
        bad("runtime: posture block", "no '---- posture ----' in aio.log")
        return
    block = text[start:]
    ok("runtime: posture block", "%d lines" % block.count("\n"))

    def layer(name, pattern, want_absent=False, why=""):
        m = re.search(pattern, block)
        if want_absent:
            if m:
                bad("runtime: " + name, "%s - %s" % (m.group(0)[:80], why))
            else:
                ok("runtime: " + name, "clean")
            return
        if m:
            ok("runtime: " + name, m.group(0)[:78])
        else:
            bad("runtime: " + name, "/%s/ not in report - %s" % (pattern, why))

    layer("elevation", r"elevation\s*:\s*administrator",
          why="the map needs an elevated process")
    # A driver mapped before the mailbox build was installed has no mailbox:
    # stage 3 from the old WmTrace looks identical to the new handshake, so the
    # only honest check is the session key, which the old image also published.
    # The report is required to name the stage so a stale image is visible.
    layer("driver stage reported",
          r"driver\s*:\s*(live,.*stage \d+|STALE.*stage \d+|not mapped)",
          why="a stale image must be identifiable, not silently accepted")
    layer("driver image accepted",
          r"driver image:\s*[0-9a-f]{64} \(\d+ bytes\)(?!.*REJECTED)",
          why="the embedded image must not be the crash build")
    # Stage is a fact about work done, so a published client with stage 2 is a
    # broken handshake and must fail here rather than read as "mapped".
    m = re.search(r"client\s*:\s*attached.*but stage", block)
    if m:
        bad("runtime: handshake completed", m.group(0)[:100])
    elif re.search(r"client\s*:\s*(attached .*serving|none attached)", block):
        ok("runtime: handshake completed",
           re.search(r"client\s*:.*", block).group(0)[:78])
    else:
        bad("runtime: handshake completed", "no client line in the report")

    layer("no DOS link", r"dos link\s*:\s*absent",
          why="a live link means an older image is still resident")
    layer("no device object", r"device obj\s*:\s*absent",
          why="a device object is the IRP surface this design removes")
    layer("overlay embedded", r"overlay\s*:\s*[0-9a-f]{64} \(\d+ bytes embedded\)",
          why="the overlay this build runs must be identifiable")
    layer("capture mode", r"capture\s*:\s*stream_proof on",
          why="the overlay must be excluded from capture")
    layer("identity state readable", r"identity\s*:\s*(SPOOFED|restored|no hwid_orig)",
          why="the undo record must be visible")
    layer("virtualization gate ran", r"virtualization check passed|VBS registry",
          why="the gate must report, not stay silent")
    layer("masquerade state", r"masquerade\s*:\s*\d", why="must be reported")

    # A mapped driver with a bad key is the failure mode that reads as "no data".
    if re.search(r"driver\s*:\s*mapped", block) and re.search(r"key 0x00000000", block):
        bad("runtime: driver key", "mapped with a zero session key")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--skip-runtime", action="store_true")
    args = ap.parse_args()

    print("verify_evasion.py - %s" % ROOT)
    static_checks()
    binary_checks()
    build_checks()
    if args.skip_runtime:
        print("\n[runtime] skipped")
    else:
        print("\n[runtime] launcher --verify (read-only, needs elevation)")
        run_verify()

    print("\n%d passed, %d failed" % (passes, len(failures)))
    for name, detail in failures:
        print("  - %s: %s" % (name, detail))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

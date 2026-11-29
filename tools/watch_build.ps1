<#
.SYNOPSIS
  Report whether the installed ROB RUN build still matches the offsets baked
  into the overlay.

.DESCRIPTION
  Compares GameAssembly.dll's PE TimeDateStamp and SizeOfImage with the
  RR_EXPECT_PE_TS / RR_EXPECT_IMAGE_SIZE values in 2_src_port/rr_build_stamp.h.
  Exit 0 = match, 1 = mismatch (regenerate offsets), 2 = inputs missing.

  Run it after every game patch, before a session. A mismatch means the
  overlay's field offsets were generated for a different image, so the build
  gate in game_init() will refuse to attach.

.PARAMETER GameDir
  ROB RUN install folder. Defaults to the Steam library path below.

.PARAMETER Quiet
  Print only the verdict line.
#>
[CmdletBinding()]
param(
    [string]$GameDir = 'C:\Program Files (x86)\Steam\steamapps\common\ROB RUN',
    [switch]$Quiet
)

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $PSCommandPath
$stampHeader = Join-Path $here '..\2_src_port\rr_build_stamp.h'

function Get-PeStamp([string]$path) {
    $fs = [System.IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try {
        $br = New-Object System.IO.BinaryReader($fs)
        if ($br.ReadUInt16() -ne 0x5A4D) { throw "$path is not a PE image" }
        $fs.Position = 0x3C
        $lfanew = $br.ReadUInt32()
        $fs.Position = $lfanew
        if ($br.ReadUInt32() -ne 0x00004550) { throw "$path has no PE signature" }
        $fs.Position = $lfanew + 0x18
        if ($br.ReadUInt16() -ne 0x20B) { throw "$path is not PE32+" }
        $fs.Position = $lfanew + 0x8
        $ts = $br.ReadUInt32()
        $fs.Position = $lfanew + 0x18 + 0x38
        $sizeOfImage = $br.ReadUInt32()
        [pscustomobject]@{ TimeDateStamp = $ts; SizeOfImage = $sizeOfImage }
    } finally {
        $fs.Dispose()
    }
}

function Get-Expected([string]$header) {
    if (-not (Test-Path -LiteralPath $header)) { throw "missing $header" }
    $text = Get-Content -LiteralPath $header -Raw
    $ts = [regex]::Match($text, 'RR_EXPECT_PE_TS\s+(0x[0-9A-Fa-f]+)u')
    $sz = [regex]::Match($text, 'RR_EXPECT_IMAGE_SIZE\s+(0x[0-9A-Fa-f]+)u')
    if (-not $ts.Success -or -not $sz.Success) { throw "could not parse defines in $header" }
    [pscustomobject]@{
        TimeDateStamp = [Convert]::ToUInt32($ts.Groups[1].Value, 16)
        SizeOfImage   = [Convert]::ToUInt32($sz.Groups[1].Value, 16)
    }
}

$dll = Join-Path $GameDir 'GameAssembly.dll'
if (-not (Test-Path -LiteralPath $dll)) {
    Write-Output "MISSING $dll"
    Write-Output 'Pass -GameDir with the ROB RUN install folder.'
    exit 2
}

$live = Get-PeStamp $dll
$want = Get-Expected $stampHeader

if ($want.TimeDateStamp -eq 0) {
    Write-Output 'STAMP NOT GENERATED'
    Write-Output 'Run: python tools/gen_build_stamp.py "<GameAssembly.dll>" then rebuild the overlay.'
    exit 2
}

$match = ($live.TimeDateStamp -eq $want.TimeDateStamp) -and ($live.SizeOfImage -eq $want.SizeOfImage)

if (-not $Quiet) {
    Write-Output ("game    {0}" -f $dll)
    Write-Output ("live    ts=0x{0:X8} size=0x{1:X8}" -f $live.TimeDateStamp, $live.SizeOfImage)
    Write-Output ("expect  ts=0x{0:X8} size=0x{1:X8}" -f $want.TimeDateStamp, $want.SizeOfImage)
}

if ($match) {
    Write-Output 'MATCH - offsets are current for this build.'
    exit 0
}

Write-Output 'STALE - the game was patched. Regenerate before playing:'
Write-Output '  1. dump the new GameAssembly.dll + global-metadata.dat (il2cpp dumper)'
Write-Output '  2. python tools/gen_offsets.py --dump <dump-dir> --header 2_src_port/robrun_offsets.h'
Write-Output '  3. python tools/gen_build_stamp.py "<GameAssembly.dll>"'
Write-Output '  4. 2_src_port\build_port.bat then build_aio.bat'
exit 1

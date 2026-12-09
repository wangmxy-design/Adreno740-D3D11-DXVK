# build_umd.ps1 - build the UKE (Xiaomi Pad 7 / Adreno 732) D3D11 UMD:
#   adreno740_d3d11umd.dll       ARM64X hybrid (native ARM64 + ARM64EC: required for x64-emulated apps)
#   adreno740_d3d11umd_x86.dll   x86 WOW64
#
# Requirements: llvm-mingw (aarch64 + i686 targets), GNU make + POSIX sh (llvm-mingw ships busybox),
# Python 3, a glslangValidator (or pre-generated shader headers), WDK Include tree (public SDK/WDK).
# The DXVK WDDM UMD source tree is external; see the pinned dependency in README.md.
#
# Example:
#   powershell -ExecutionPolicy Bypass -File tools/build_umd.ps1 `
#       -DxvkPath C:\src\dxvk-umd -WdkInc 'C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0' `
#       -LlvmMingwBin C:\llvm-mingw\bin -Glslang C:\llvm-mingw\bin\glslangValidator.exe
param(
    [Parameter(Mandatory = $true)][string]$DxvkPath,
    [Parameter(Mandatory = $true)][string]$WdkInc,
    [string]$LlvmMingwBin = '',
    [string]$Glslang = 'glslangValidator',
    [string]$Python = 'python',
    [string]$Make = 'make',
    [string]$OutDir = '',
    [int]$Jobs = 8,
    [switch]$SkipPatch,
    [switch]$DryRun
)
$ErrorActionPreference = 'Continue'
$Repo = Split-Path -Parent $PSScriptRoot
if (-not $OutDir) { $OutDir = Join-Path $Repo 'out' }

if (-not (Test-Path $DxvkPath)) { throw "DXVK source tree not found: $DxvkPath (see README.md: anonymix007/dxvk branch 'umd')" }
if (-not (Test-Path $WdkInc)) { throw "WDK Include tree not found: $WdkInc" }

$candidates = @()
if ($LlvmMingwBin) { $candidates += $LlvmMingwBin }
if ($env:LLVM_MINGW_BIN) { $candidates += $env:LLVM_MINGW_BIN }
$candidates += @('C:\llvm-mingw\bin', (Join-Path $env:ProgramFiles 'llvm-mingw\bin'), (Join-Path $Repo '..\llvm-mingw\bin'))
$TC = $null
foreach ($c in $candidates) {
    if ($c -and (Test-Path (Join-Path $c 'aarch64-w64-mingw32-clang.exe')) -and (Test-Path (Join-Path $c 'i686-w64-mingw32-clang.exe'))) { $TC = (Resolve-Path $c).Path; break }
}
if (-not $TC -and -not $DryRun) { throw 'llvm-mingw not found. Pass -LlvmMingwBin <path to bin> or set LLVM_MINGW_BIN.' }
$env:PATH = "$TC;$env:PATH"
function Norm([string]$p) { if (-not $p) { return $p }; return ($p -replace '\\','/') }
$DxvkPath = Norm $DxvkPath
$WdkInc = Norm $WdkInc
$Glslang = Norm $Glslang
$Python = Norm $Python
$busybox = Join-Path (Split-Path $TC -Parent) 'busybox\bin'
if (Test-Path (Join-Path $busybox 'make.exe')) { $env:PATH = "$busybox;$env:PATH" }
if (-not (Get-Command $Make -ErrorAction SilentlyContinue)) { throw "make not found on PATH (llvm-mingw bundled busybox is used automatically when present)" }
if (-not (Get-Command $Python -ErrorAction SilentlyContinue)) { throw "python not found on PATH; pass -Python <path>" }

function Invoke-Step([string]$name, [string]$exe, [string[]]$argv, [string]$workDir) {
    $cmdText = $exe + ' ' + ($argv -join ' ')
    if ($DryRun) { Write-Host ("[dry-run] " + $name + ": " + $cmdText); return }
    Write-Host ("== " + $name)
    Push-Location $workDir
    try {
        & $exe @argv 2>&1 | ForEach-Object { Write-Host ("  " + $_) }
        if ($LASTEXITCODE -ne 0) { throw "$name failed rc=$LASTEXITCODE" }
    } finally { Pop-Location }
}

if (-not $SkipPatch) {
    Invoke-Step 'apply DXVK Adreno patches' $Python @((Join-Path $Repo 'apply_dxvk_adreno740.py'), $DxvkPath) $Repo
}

$buildA64X = Join-Path $OutDir 'build-arm64x'
$buildX86 = Join-Path $OutDir 'build-x86'
$common = @(
    "BUILD_DIR=$(Norm $buildA64X)",
    "DXVK_PATH=$DxvkPath",
    "WDK_INC=$WdkInc",
    "GLSLANG=$Glslang",
    "PYTHON=$Python"
)
Invoke-Step 'ARM64X UMD' $Make ($common + @("EXTRA_FLAGS=-marm64x", "-j$Jobs")) $Repo

$commonX86 = @(
    "BUILD_DIR=$(Norm $buildX86)",
    "DXVK_PATH=$DxvkPath",
    "WDK_INC=$WdkInc",
    "GLSLANG=$Glslang",
    "PYTHON=$Python",
    "PREFIX=i686-w64-mingw32",
    "UMD_NAME=adreno740_d3d11umd_x86",
    "DEF_FILE=adreno740_d3d11umd_x86.def"
)
Invoke-Step 'x86 WOW64 UMD' $Make ($commonX86 + @("EXTRA_LDFLAGS=-Wl,--kill-at", "-j$Jobs")) $Repo

if ($DryRun) { Write-Host '[dry-run] done'; return }

New-Item -ItemType Directory -Force -Path (Join-Path $OutDir 'dist') | Out-Null
$pairs = @(
    @{ src = (Join-Path $buildA64X 'dist\adreno740_d3d11umd.dll'); dst = (Join-Path $OutDir 'dist\adreno740_d3d11umd.dll'); want = 'ARM64X' },
    @{ src = (Join-Path $buildX86 'dist\adreno740_d3d11umd_x86.dll'); dst = (Join-Path $OutDir 'dist\adreno740_d3d11umd_x86.dll'); want = 'I386' }
)
$readobj = Join-Path $TC 'llvm-readobj.exe'
foreach ($p in $pairs) {
    if (-not (Test-Path $p.src)) { throw ("missing build output: " + $p.src) }
    Copy-Item $p.src $p.dst -Force
    $fh = & $readobj --file-headers $p.dst 2>&1
    $machine = ($fh | Select-String -Pattern 'Machine: (.*)').Matches.Groups[1].Value.Trim()
    $fi = Get-Item $p.dst
    Write-Host ("RESULT {0} size={1} machine={2}" -f (Split-Path -Leaf $p.dst), $fi.Length, $machine)
    if ($p.want -eq 'ARM64X' -and $machine -notmatch 'ARM64X') { throw 'ARM64X build is not an ARM64X hybrid image (x64-emulated apps cannot load it)' }
    if ($p.want -eq 'I386' -and $machine -notmatch 'I386') { throw 'x86 build is not an x86 PE32 image' }
}
Write-Host ('UMD build OK: ' + (Join-Path $OutDir 'dist'))

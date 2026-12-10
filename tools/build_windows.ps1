<#
.SYNOPSIS
  Build Q2PRO-X (Windows x64) from this repository and assemble a runnable dist/.

.DESCRIPTION
  Everything is relative to the repository root; nothing outside it is written
  except the paths you pass. Steps:
    1. toolchain check (MinGW-w64 GCC 14 multilib, Meson, Ninja, Python 3);
    2. pinned dependencies (tools/fetch_dependencies.py, unless -SkipFetch);
    3. Meson configure/compile with the shipped client profile;
    4. build-profile gates (config.h) and the required-product-feature guard;
    5. the two 32-bit helpers (game-DLL bridge, OpenAL32 bridge) with their gates;
    6. dist/ layout = binaries + third-party DLLs + runtime resources + menus/presets.
  dist/ is a client folder without the commercial Quake II data: copy pak0.pak
  (and the other stock paks) of your own Quake II into dist/baseq2, or copy
  dist/ into your Quake II folder.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\build_windows.ps1
.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\build_windows.ps1 -Jobs 4 -SkipFetch
#>
[CmdletBinding()]
param(
    [string]$BuildDir = 'build-win64',
    [string]$DistDir = 'dist',
    [switch]$SkipFetch,
    [switch]$NoDist,
    [int]$Jobs = 0
)
$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
Set-Location -LiteralPath $Root
function Abs([string]$p) { if ([IO.Path]::IsPathRooted($p)) { $p } else { Join-Path $Root $p } }
$BuildDir = Abs $BuildDir
$DistDir = Abs $DistDir

function Need([string]$name) {
    $c = Get-Command $name -ErrorAction SilentlyContinue
    if (-not $c) { throw "Required tool not found on PATH: $name (see docs/BUILD.md)" }
    return $c.Source
}
function Get-PEMachine([string]$path) {
    $b = [IO.File]::ReadAllBytes($path); $pe = [BitConverter]::ToInt32($b, 0x3C)
    return [BitConverter]::ToUInt16($b, $pe + 4)
}
function Run([string]$exe, [string[]]$arguments) {
    # Windows PowerShell 5.1 turns native stderr into terminating errors under
    # 'Stop'; native tools are judged by their exit code instead.
    $ErrorActionPreference = 'Continue'
    & $exe @arguments 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw "Failed ($LASTEXITCODE): $exe $($arguments -join ' ')" }
}
function Capture([string]$exe, [string[]]$arguments) {
    $ErrorActionPreference = 'Continue'
    return (& $exe @arguments 2>&1 | ForEach-Object { "$_" } | Out-String)
}

# 1. Toolchain -----------------------------------------------------------------
$cc64 = Need 'x86_64-w64-mingw32-gcc'
$gccDir = Split-Path -Parent $cc64
$gcc = Join-Path $gccDir 'gcc.exe'
$objdump = Join-Path $gccDir 'objdump.exe'
foreach ($t in @($gcc, $objdump)) { if (-not (Test-Path -LiteralPath $t)) { throw "Missing next to the compiler: $t" } }
$gccVersion = (Capture $cc64 @('-dumpfullversion')).Trim()
if ($gccVersion -notmatch '^14\.') { throw "MinGW-w64 GCC 14.x is required (found $gccVersion); the prebuilt LiveKit libraries are GCC 14 objects" }
$threads = Capture $cc64 @('-v')
if ($threads -notmatch 'Thread model: win32') { Write-Warning 'The LiveKit libraries were built with the win32 thread model; a posix-thread GCC may fail to link them' }
$python = (Get-Command python -ErrorAction SilentlyContinue).Source
if (-not $python) { $python = Need 'py' }
$meson = Need 'meson'
$null = Need 'ninja'
Write-Host "GCC $gccVersion at $gccDir"

# 2. Dependencies --------------------------------------------------------------
if (-not $SkipFetch) { Run $python @('-X', 'utf8', (Join-Path $Root 'tools\fetch_dependencies.py')) }
else { Run $python @('-X', 'utf8', (Join-Path $Root 'tools\fetch_dependencies.py'), '--verify') }

# 3. Configure and compile -------------------------------------------------------
$ffmpeg = Join-Path $Root 'third_party\ffmpeg'
$options = @('--cross-file', (Join-Path $Root 'my-win64.txt'),
    '-Dbuildtype=release', '-Ddebug=false', '-Doptimization=3', '-Dwrap_mode=forcefallback',
    '-Dsdl2=disabled', '-Davcodec=enabled', "-Dffmpeg-root=$ffmpeg", '-Dmapgen=false', '-Dvariable-fps=true')
if (Test-Path -LiteralPath (Join-Path $BuildDir 'build.ninja')) {
    Run $meson (@('setup', '--reconfigure', $BuildDir, $Root) + $options)
} else {
    Run $meson (@('setup', $BuildDir, $Root) + $options)
}
$compile = @('compile', '-C', $BuildDir)
if ($Jobs -gt 0) { $compile += @('-j', "$Jobs") }
Run $meson ($compile + @('Q2PRO-X', 'gamex86_64', 'q2proded'))

# 4. Profile gates ---------------------------------------------------------------
$config = Get-Content -LiteralPath (Join-Path $BuildDir 'config.h') -Raw
$required = [ordered]@{ USE_MAPGEN = 0; USE_FPS = 1; USE_AVCODEC = 1; USE_OPENAL = 1; USE_WIN32EGL = 1; USE_CURL = 1; USE_PNG = 1; USE_JPG = 1; USE_ZLIB = 1; USE_UI = 1; USE_MVD_CLIENT = 1; USE_DBGHELP = 1 }
foreach ($k in $required.Keys) {
    if ($config -notmatch "(?m)^#define $k $($required[$k])\s*$") { throw "Build profile gate: $k must be $($required[$k])" }
}
$exe = Join-Path $BuildDir 'Q2PRO-X.exe'
$gameDll = Join-Path $BuildDir 'gamex86_64.dll'
foreach ($f in @($exe, $gameDll)) { if ((Get-PEMachine $f) -ne 0x8664) { throw "Not an x64 PE: $f" } }
Run $python @('-X', 'utf8', (Join-Path $Root 'tools\check_q2prox_required_product_features.py'), '--repo', $Root, '--binary', $exe)

# 5. 32-bit helpers --------------------------------------------------------------
$helpers = Join-Path $BuildDir 'helpers32'
New-Item -ItemType Directory -Force -Path $helpers | Out-Null
$bridge = Join-Path $helpers 'q2pro-x-bridge32.exe'
Run $gcc @('-m32', '-O2', '-Wall', '-Wextra', '-I', (Join-Path $Root 'src\server'), '-I', (Join-Path $Root 'inc'),
    '-DUSE_LITTLE_ENDIAN=1', '-DUSE_NEW_GAME_API=1', '-DUSE_PROTOCOL_EXTENSIONS=0',
    (Join-Path $Root 'src\server\game32_host.c'), (Join-Path $Root 'src\common\pmove\old.c'),
    (Join-Path $Root 'src\common\pmove\common.c'), (Join-Path $Root 'src\shared\shared.c'),
    '-o', $bridge, '-lkernel32')
if ((Get-PEMachine $bridge) -ne 0x014C) { throw 'Bridge helper is not an i386 PE' }

$alInc = Get-ChildItem -LiteralPath (Join-Path $Root 'subprojects') -Directory -Filter 'openal-soft-*' | Select-Object -First 1
if (-not $alInc) { throw 'OpenAL Soft headers missing (subprojects/openal-soft-*, unpacked by meson setup)' }
$openal32 = Join-Path $helpers 'q2pro-x-openal32.exe'
$probe = Join-Path $helpers 'qalb-proto-report-x64.exe'
Run $gcc @('-m32', '-O2', '-Wall', '-Wextra', '-Wno-unused-parameter', '-municode', '-static', '-static-libgcc',
    '-I', (Join-Path $alInc.FullName 'include'), (Join-Path $Root 'src\windows\openal32_helper.c'), '-o', $openal32, '-lwinmm')
Run $gcc @('-m64', '-O2', '-Wall', (Join-Path $Root 'tools\openal_hf1\proto_report.c'), '-o', $probe)
if ((Get-PEMachine $openal32) -ne 0x014C) { throw 'OpenAL32 helper is not an i386 PE' }
$allowedImports = @('KERNEL32.dll', 'msvcrt.dll', 'WINMM.dll')
$imports = @((Capture $objdump @('-p', $openal32)) -split "`n" | Select-String -Pattern 'DLL Name:\s*(\S+)' | ForEach-Object { $_.Matches[0].Groups[1].Value })
if ($imports.Count -eq 0) { throw 'Cannot read the OpenAL32 helper import table' }
foreach ($name in $imports) { if (-not ($allowedImports | Where-Object { $_ -ieq $name })) { throw "OpenAL32 helper imports a non-system DLL: $name" } }
$helperLine = (Capture $openal32 @('--self-report')).Trim()
$clientLine = (Capture $probe @()).Trim()
if (-not $helperLine.StartsWith('q2pro-x-openal32 protocol ') -or $helperLine -ne $clientLine) {
    throw "OpenAL32 helper protocol differs from the x64 client: '$helperLine' vs '$clientLine'"
}
Write-Host "OpenAL32 helper: $helperLine"

& (Join-Path $Root 'tools/client_update/build.ps1') -Output (Join-Path $BuildDir 'Q2PRO-X-Update.exe')

if ($NoDist) { Write-Host 'Build complete (no dist).'; return }

# 6. dist/ -----------------------------------------------------------------------
Run $python @('-X', 'utf8', (Join-Path $Root 'tools\assemble_dist.py'), '--build', $BuildDir, '--dist', $DistDir)
Write-Host "Done: $DistDir"

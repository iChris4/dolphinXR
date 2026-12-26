<#
.SYNOPSIS
Builds a StaticRecomp module (g<GAMEID>_recomp) from your own disc, on Windows, for this PC or for
a Meta Quest. The Windows counterpart of build-module.sh (macOS and Vision Pro).

.DESCRIPTION
DolRecomp turns the game's code (main.dol and its .rel modules) into C, then module-template
compiles it with GXRuntime's CPU helpers into the native module Dolphin's StaticRecomp CPU core
loads. What the module does not cover runs on Dolphin's interpreter.

The module contains recompiled game code: build it from your own disc, do not redistribute it.

Needs Visual Studio 2022 (or its Build Tools) with "C++ Clang Compiler for Windows" and "C++ CMake
tools for Windows", Python 3, Git, and for the Quest the Android NDK (r27 or later).

.EXAMPLE
.\Tools\StaticRecomp\build-module.ps1 -Image "D:\Games\Super Mario Sunshine.iso" -Install

.EXAMPLE
.\Tools\StaticRecomp\build-module.ps1 -Image "D:\Games\Mario Kart Wii.iso" -Platform quest -Install

.PARAMETER Image
The disc image (any format Dolphin reads). -Dol with -GameId, -MovableRel or -Rel replace it.
.PARAMETER Platform
windows (default) or quest.
.PARAMETER Install
Copies the module where Dolphin looks for it: <user folder>\StaticRecompModules, or that folder of
the app on the connected Quest (-Package).
.PARAMETER Remove
Deletes the installed module of -GameId instead of building one.
.PARAMETER Package
The app on the Quest. Default: every DolphinXR app installed there (release and debug).
.PARAMETER UserDir
Dolphin's user folder, for -Install on this PC.
.PARAMETER WorkDir
Where the tools and the builds go (about 1 GB per game). Default: %LOCALAPPDATA%\DolphinXR\StaticRecomp.
.PARAMETER CodeStyle
fast: each function also gets a copy that keeps the guest's registers in the processor's, and that
Dolphin's fastmem serves (locals.py). Default for Windows, not possible yet with movable .rel files or
for games whose Dolphin settings maintain FPRF.
plain: DolRecomp's code, the default otherwise.
exact: fast's code without its shortcuts, for STATICRECOMP_LOCKSTEP.
.PARAMETER Clean
Deletes the game's C code and object files once the module is built.
.PARAMETER Rel
A .rel the game always loads at the same address (-RelBase, and -RelBss for its BSS when the game
allocates it apart). The Agent Server's list_modules shows both for a running game.
.PARAMETER MovableRel
.rel files the game links wherever its allocator says. Default with -Image: every .rel on the disc,
unless recipes\<GAMEID>.json says otherwise.
.PARAMETER RelSymbols
Function symbols of the modules (dtk's <module>.txt), so that functions only called through pointers
are compiled as functions of their own.
#>
[CmdletBinding()]
param(
  [string]$Image,
  [ValidateSet("windows", "quest")][string]$Platform = "windows",
  [switch]$Install,
  [string]$UserDir,
  [switch]$Remove,
  [string]$Package,
  [string]$WorkDir,
  [string]$GameId,
  [string]$Dol,
  [ValidateSet("", "gekko", "broadway")][string]$Cpu = "",
  [string]$Rel,
  [string]$RelBase,
  [string]$RelBss,
  [string[]]$MovableRel,
  [string]$RelSymbols,
  [string]$DolRecomp,
  [string]$DolphinTool,
  [string]$Ndk,
  [string]$Adb,
  [int]$Jobs = 0,
  [ValidateSet("", "fast", "plain", "exact")][string]$CodeStyle = "",
  [switch]$Clean
)

$ErrorActionPreference = "Stop"

# The tree this script is in: a source checkout, or the StaticRecompKit folder next to Dolphin.exe,
# which has the same layout.
$here = $PSScriptRoot
$root = (Resolve-Path (Join-Path $here "..\..")).Path

# DolRecomp's commit. It is on none of its branches: it is fetched by its hash.
$dolrecompUrl = "https://github.com/aharonahdoot/DolRecomp.git"
$dolrecompCommit = "fa0cf619e8d7eb8cba7eaf55267a12caaebb46aa"
$dolrecompPatch = Join-Path $here "patches\dolrecomp-wii-rel.patch"

function Write-Step([string]$Text) { Write-Host "== $Text" }

function Stop-Build([string]$Text) {
  Write-Host "ERROR: $Text"
  exit 1
}

# Runs a program and stops the build if it fails.
function Invoke-Tool([string]$What, [string]$Exe, [string[]]$Arguments) {
  & $Exe @Arguments
  if ($LASTEXITCODE -ne 0) { Stop-Build "$What failed (exit code $LASTEXITCODE)." }
}

function Find-First([string[]]$Paths) {
  foreach ($path in $Paths) {
    if ($path -and (Test-Path -LiteralPath $path)) { return (Resolve-Path -LiteralPath $path).Path }
  }
  return $null
}

function Find-OnPath([string]$Name) {
  $command = Get-Command $Name -CommandType Application -ErrorAction SilentlyContinue |
    Select-Object -First 1
  if ($command) { return $command.Source }
  return $null
}

function Get-TextHash([string]$Text) {
  $sha = [System.Security.Cryptography.SHA256]::Create()
  $bytes = $sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($Text))
  return ([System.BitConverter]::ToString($bytes) -replace "-", "").ToLowerInvariant()
}

function Get-ContentHash([string]$Path) {
  return (Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash.ToLowerInvariant()
}

# Whether what a step makes is there and was made from the same inputs.
function Test-Stamp([string]$Path, [string]$Value) {
  return (Test-Path -LiteralPath $Path) -and
    ((Get-Content -LiteralPath $Path -Raw).Trim() -eq $Value)
}

function Set-Stamp([string]$Path, [string]$Value) {
  Set-Content -LiteralPath $Path -Value $Value -Encoding ascii
}

# Whether a file starts with the header of SaCompGC compression (after a 32-byte prefix, for some).
function Test-SaCompGC([string]$Path) {
  $stream = [System.IO.File]::OpenRead($Path)
  try {
    $bytes = New-Object byte[] 64
    $read = $stream.Read($bytes, 0, 64)
  } finally {
    $stream.Dispose()
  }
  return [System.Text.Encoding]::ASCII.GetString($bytes, 0, $read).Contains("SaCompGC")
}

function Reset-Folder([string]$Path) {
  if (Test-Path -LiteralPath $Path) { Remove-Item -LiteralPath $Path -Recurse -Force }
  New-Item -ItemType Directory -Force -Path $Path | Out-Null
}

function Get-DolphinUserDir {
  # As Dolphin finds it: a portable build's User folder, the registry, then Documents and AppData.
  $exeDir = Split-Path -Parent $script:DolphinTool
  if (Test-Path -LiteralPath (Join-Path $exeDir "portable.txt")) { return Join-Path $exeDir "User" }
  $key = Get-ItemProperty "HKCU:\Software\Dolphin Emulator" -ErrorAction SilentlyContinue
  if ($key -and $key.PSObject.Properties["LocalUserConfig"] -and $key.LocalUserConfig -eq "1") {
    return Join-Path $exeDir "User"
  }
  if ($key -and $key.PSObject.Properties["UserConfigPath"] -and $key.UserConfigPath) {
    return $key.UserConfigPath
  }
  $documents = Join-Path ([Environment]::GetFolderPath("MyDocuments")) "Dolphin Emulator"
  if (Test-Path -LiteralPath $documents) { return $documents }
  return Join-Path $env:APPDATA "Dolphin Emulator"
}

# --- Tools ---------------------------------------------------------------------------------------

if ($Remove) {
  if ($GameId -notmatch "^[A-Z0-9]{6}$") { Stop-Build "-Remove needs -GameId, a six-character disc ID." }
} elseif (-not $Image -and -not ($Dol -and $GameId)) {
  Stop-Build "Give -Image <disc image>, or -Dol <main.dol> with -GameId. See Get-Help $PSCommandPath."
}
foreach ($path in (@($Image, $Dol, $Rel) + $MovableRel)) {
  if ($path -and -not (Test-Path -LiteralPath $path -PathType Leaf)) { Stop-Build "$path does not exist." }
}
if ($Rel -and $MovableRel) { Stop-Build "-Rel and -MovableRel do not go together." }
if ($Rel -and -not $RelBase) { Stop-Build "-Rel needs -RelBase, the address the game loads it at." }

# The folders modules are installed in on the headset: one per DolphinXR app there.
function Get-QuestFolders {
  $packages = @($Package)
  if (-not $Package) {
    $listed = @(& $script:Adb shell pm list packages org.dolphinemu.dolphinemu.quest)
    if ($LASTEXITCODE -ne 0) {
      Stop-Build "No headset answers: connect the Quest by USB, turn it on and allow USB debugging in it."
    }
    $packages = @($listed | Where-Object { $_ -match "^package:(\S+)" } |
      ForEach-Object { ($_ -replace "^package:", "").Trim() })
    if ($packages.Count -eq 0) { Stop-Build "DolphinXR is not installed on the connected headset." }
  }
  return @($packages | ForEach-Object { "/sdcard/Android/data/$_/files/StaticRecompModules" })
}

if ($Platform -eq "quest" -and ($Install -or $Remove)) {
  $Adb = Find-First @($Adb, (Find-OnPath "adb.exe"), "$env:LOCALAPPDATA\Android\Sdk\platform-tools\adb.exe")
  if (-not $Adb) { Stop-Build "adb was not found (Android platform-tools, or -Adb <path>)." }
  # Before a build of several minutes.
  $questFolders = @(Get-QuestFolders)
}

$DolphinTool = Find-First @($DolphinTool, (Join-Path $root "..\DolphinTool.exe"),
  (Join-Path $root "Build-vs2022\Binaries\DolphinTool.exe"))
if ($Platform -eq "windows" -and ($Install -or $Remove) -and -not $UserDir) {
  if (-not $DolphinTool) { Stop-Build "Give -UserDir, Dolphin's user folder." }
  $UserDir = Get-DolphinUserDir
}

if ($Remove) {
  if ($Platform -eq "quest") {
    foreach ($folder in $questFolders) {
      Invoke-Tool "Removing the module" $Adb @("shell", "rm -f '$folder/g${GameId}_recomp.so'")
    }
  } else {
    $installed = Join-Path $UserDir "StaticRecompModules\g${GameId}_recomp.dll"
    if (-not (Test-Path -LiteralPath $installed)) {
      Write-Step "No module of $GameId is installed in $(Split-Path -Parent $installed)"
      exit 0
    }
    try {
      Remove-Item -LiteralPath $installed -Force -ErrorAction Stop
    } catch {
      Stop-Build "$installed could not be removed (does the game run?): $($_.Exception.Message)"
    }
  }
  Write-Step "Removed the module of $GameId"
  exit 0
}

if (-not $WorkDir) { $WorkDir = Join-Path $env:LOCALAPPDATA "DolphinXR\StaticRecomp" }
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
$WorkDir = (Resolve-Path -LiteralPath $WorkDir).Path
if ($Jobs -le 0) { $Jobs = [Math]::Max(1, [Environment]::ProcessorCount - 1) }

# The compilers this script starts inherit it: the PC stays usable during the build.
[System.Diagnostics.Process]::GetCurrentProcess().PriorityClass = "BelowNormal"

$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
$vsRoots = @()
if (Test-Path -LiteralPath $vswhere) {
  $vsRoots = @(& $vswhere -products * -sort -property installationPath)
}

$clang = Find-First (@($vsRoots | ForEach-Object { "$_\VC\Tools\Llvm\x64\bin\clang.exe" }) +
  @("$env:ProgramFiles\LLVM\bin\clang.exe", (Find-OnPath "clang.exe")))
$cmakeDir = "Common7\IDE\CommonExtensions\Microsoft\CMake"
$cmake = Find-First (@($vsRoots | ForEach-Object { "$_\$cmakeDir\CMake\bin\cmake.exe" }) +
  @((Find-OnPath "cmake.exe")))
$ninja = Find-First (@($vsRoots | ForEach-Object { "$_\$cmakeDir\Ninja\ninja.exe" }) +
  @((Find-OnPath "ninja.exe")))
$git = Find-First (@((Find-OnPath "git.exe"), "$env:ProgramFiles\Git\cmd\git.exe") +
  @($vsRoots | ForEach-Object {
    "$_\Common7\IDE\CommonExtensions\Microsoft\TeamFoundation\Team Explorer\Git\cmd\git.exe" }))

# "python.exe" on the PATH may be the Microsoft Store's stub: with arguments, it only fails.
$python = $null
foreach ($candidate in @(@("py.exe", "-3"), @("python3.exe"), @("python.exe"))) {
  $exe = Find-OnPath $candidate[0]
  if (-not $exe) { continue }
  $probe = @($candidate | Select-Object -Skip 1) + @("-c", "import sys; print(sys.executable)")
  $found = & $exe @probe
  if ($LASTEXITCODE -eq 0 -and $found) {
    $python = "$found".Trim()
    break
  }
}

$missing = @()
if (-not $clang) {
  $missing += "clang (Visual Studio Installer: 'C++ Clang Compiler for Windows', or LLVM from llvm.org)"
}
if (-not $cmake -or -not $ninja) {
  $missing += "CMake and Ninja (Visual Studio Installer: 'C++ CMake tools for Windows')"
}
if (-not $python) { $missing += "Python 3 (python.org)" }
if (-not $git -and -not $DolRecomp) { $missing += "Git (git-scm.com)" }
if ($clang -and $vsRoots.Count -eq 0) {
  $missing += "the Windows SDK and C++ libraries (Visual Studio 2022 or its Build Tools: 'Desktop development with C++')"
}

if ($Platform -eq "quest") {
  $ndkRoots = @($Ndk, $env:ANDROID_NDK_HOME, $env:ANDROID_NDK_ROOT)
  foreach ($folder in @("$env:LOCALAPPDATA\Android\android-ndk-*", "$env:LOCALAPPDATA\Android\Sdk\ndk\*")) {
    $ndkRoots += @(Get-ChildItem -Path $folder -Directory -ErrorAction SilentlyContinue |
      Sort-Object Name -Descending | ForEach-Object { $_.FullName })
  }
  $toolchain = Find-First @($ndkRoots | Where-Object { $_ } |
    ForEach-Object { "$_\build\cmake\android.toolchain.cmake" })
  if (-not $toolchain) { $missing += "the Android NDK (-Ndk <folder>, or ANDROID_NDK_HOME)" }
}

if (-not $DolphinTool -and $Image) { $missing += "DolphinTool.exe (-DolphinTool <path>)" }

if ($missing.Count -ne 0) {
  Stop-Build ("Missing on this PC:`n  - " + ($missing -join "`n  - "))
}

# Where CMake looks for clang's companions (llvm-rc, lld-link, llvm-ar).
$env:PATH = "$(Split-Path -Parent $clang);$env:PATH"
# Python text files as UTF-8 whatever the PC's code page.
$env:PYTHONUTF8 = "1"

# --- DolRecomp -----------------------------------------------------------------------------------

if (-not $DolRecomp) {
  $source = Join-Path $WorkDir "tools\DolRecomp"
  $DolRecomp = Join-Path $source "build\dolrecomp.exe"
  $stamp = Join-Path $WorkDir "tools\DolRecomp.stamp"
  # Hashed without its line ends: a checkout may have converted them.
  $patchText = (Get-Content -LiteralPath $dolrecompPatch -Raw) -replace "`r`n", "`n"
  $value = Get-TextHash "$dolrecompCommit $patchText"
  if (-not (Test-Stamp $stamp $value) -or -not (Test-Path -LiteralPath $DolRecomp)) {
    Write-Step "DolRecomp $($dolrecompCommit.Substring(0, 10))"
    Reset-Folder $source
    # The patch is applied with LF line ends, to files that have LF line ends.
    $patchCopy = Join-Path $WorkDir "tools\dolrecomp.patch"
    [System.IO.File]::WriteAllText($patchCopy, $patchText)
    Invoke-Tool "git init" $git @("-C", $source, "init", "-q")
    Invoke-Tool "git config" $git @("-C", $source, "config", "core.autocrlf", "false")
    Invoke-Tool "Downloading DolRecomp" $git @("-C", $source, "fetch", "-q", "--depth", "1",
      $dolrecompUrl, $dolrecompCommit)
    Invoke-Tool "git checkout" $git @("-C", $source, "checkout", "-q", "FETCH_HEAD")
    Invoke-Tool "Patching DolRecomp" $git @("-C", $source, "apply", "--whitespace=nowarn", $patchCopy)
    Invoke-Tool "Configuring DolRecomp" $cmake @("-S", $source, "-B", "$source\build", "-G", "Ninja",
      "-DCMAKE_MAKE_PROGRAM=$ninja", "-DCMAKE_C_COMPILER=$clang", "-DCMAKE_BUILD_TYPE=Release",
      "-DCMAKE_C_FLAGS=-D_CRT_SECURE_NO_WARNINGS")
    Invoke-Tool "Building DolRecomp" $cmake @("--build", "$source\build", "--target", "dolrecomp",
      "-j", "$Jobs")
    if (-not (Test-Path -LiteralPath $DolRecomp)) { Stop-Build "DolRecomp's build made no $DolRecomp." }
    Set-Stamp $stamp $value
  }
}

# --- The game's code -----------------------------------------------------------------------------

$recipe = $null
if ($Image) {
  $Image = (Resolve-Path -LiteralPath $Image).Path
  Write-Step "Reading $(Split-Path -Leaf $Image)"
  $disc = Join-Path $WorkDir "disc-$PID"
  Reset-Folder $disc
  try {
    Invoke-Tool "Extracting the game's code" $DolphinTool @("extract", "-i", $Image, "-o", $disc,
      "-g", "--system", "--suffix", ".rel", "-q")
    $data = $disc
    $discCpu = "gekko"
    if (Test-Path -LiteralPath (Join-Path $disc "DATA")) {
      $data = Join-Path $disc "DATA"
      $discCpu = "broadway"
    }
    $header = [System.IO.File]::ReadAllBytes((Join-Path $data "sys\boot.bin"))
    $discId = [System.Text.Encoding]::ASCII.GetString($header, 0, 6)
    if ($GameId -and $GameId -ne $discId) { Stop-Build "The disc is $discId, not $GameId." }
    $GameId = $discId
    $game = Join-Path $WorkDir "games\$GameId"
    New-Item -ItemType Directory -Force -Path $game | Out-Null
    if (Test-Path -LiteralPath "$game\disc") { Remove-Item -LiteralPath "$game\disc" -Recurse -Force }
    Move-Item -LiteralPath $data -Destination "$game\disc"
  } finally {
    if (Test-Path -LiteralPath $disc) { Remove-Item -LiteralPath $disc -Recurse -Force }
  }
  $Dol = "$game\disc\sys\main.dol"
  if (-not $Cpu) { $Cpu = $discCpu }

  $recipeFile = Join-Path $here "recipes\$GameId.json"
  if (Test-Path -LiteralPath $recipeFile) {
    $recipe = Get-Content -LiteralPath $recipeFile -Raw | ConvertFrom-Json
    Write-Step "Recipe: $($recipe.name)"
    if ($recipe.PSObject.Properties["note"]) { Write-Host "   $($recipe.note)" }
  }
} else {
  $Dol = (Resolve-Path -LiteralPath $Dol).Path
  $game = Join-Path $WorkDir "games\$GameId"
  New-Item -ItemType Directory -Force -Path $game | Out-Null
  if (-not $Cpu) { $Cpu = "gekko" }
}
if ($GameId -notmatch "^[A-Z0-9]{6}$") { Stop-Build "'$GameId' is not a six-character disc ID." }

# The .rel files: from the command line, the recipe, or all of the disc's.
$fromCommandLine = $Rel -or $MovableRel
if ($Image -and -not $fromCommandLine) {
  $discFiles = "$game\disc\files"
  $rels = @()
  if (Test-Path -LiteralPath $discFiles) {
    $rels = @(Get-ChildItem -LiteralPath $discFiles -Recurse -File -Filter "*.rel" |
      Sort-Object FullName | ForEach-Object { $_.FullName })
  }
  $mode = "movable"
  if ($recipe -and $recipe.PSObject.Properties["rels"]) { $mode = $recipe.rels }
  # Sonic Adventure DX's main modules are compressed; the game unpacks them before it links them.
  $packed = @($rels | Where-Object { Test-SaCompGC $_ })
  if ($packed.Count -ne 0) {
    Write-Step "Unpacking $($packed.Count) modules"
    $unpacker = Join-Path $WorkDir "tools\sacomp_unpack.exe"
    Invoke-Tool "Building sacomp_unpack" $clang @("-O2", "-D_CRT_SECURE_NO_WARNINGS", "-o", $unpacker,
      (Join-Path $here "sacomp_unpack.c"))
    Reset-Folder "$game\unpacked"
    $rels = @($rels | ForEach-Object {
      if ($packed -notcontains $_) { return $_ }
      $out = Join-Path "$game\unpacked" (Split-Path -Leaf $_)
      & $unpacker $_ $out | Out-Null
      if ($LASTEXITCODE -ne 0) { Stop-Build "$(Split-Path -Leaf $_) could not be unpacked." }
      $out
    })
  }
  if ($mode -eq "fixed") {
    $Rel = $rels | Where-Object { (Split-Path -Leaf $_) -eq $recipe.rel } | Select-Object -First 1
    if (-not $Rel) { Stop-Build "The disc has no $($recipe.rel), which its recipe names." }
    $RelBase = $recipe.relBase
    if ($recipe.PSObject.Properties["relBss"]) { $RelBss = $recipe.relBss }
  } elseif ($mode -eq "movable") {
    $MovableRel = $rels
  }
}
$MovableRel = @($MovableRel | Where-Object { $_ } | ForEach-Object { (Resolve-Path -LiteralPath $_).Path })
if ($Rel) { $Rel = (Resolve-Path -LiteralPath $Rel).Path }

# --- C code --------------------------------------------------------------------------------------

$commonFlags = @("--gamecube", "--cpu", $Cpu, "-j$Jobs")
# --gamecube only skips DolRecomp's title database; --cpu picks GameCube or Wii code.
$codeFlags = @("--direct-calls", "--inline-cache-ops", "--function-chunks")
# entries.py lets the compiler optimize across guest instructions.
$prune = Join-Path $here "entries.py"
# starts.py finds the functions that are only reached through pointers.
$findStarts = Join-Path $here "starts.py"
$generator = "$(Get-ContentHash $DolRecomp) $Cpu $($codeFlags -join ' ') $(Get-ContentHash $prune) " +
  "$(Get-ContentHash $findStarts)"

$codeImage = $Dol
$layoutFlags = @()
$inputs = "$generator $(Get-ContentHash $Dol)"
if ($MovableRel.Count -ne 0) {
  $relLink = Join-Path $here "rel_link.py"
  $inputs += " $(Get-ContentHash $relLink) $RelSymbols " +
    (($MovableRel | ForEach-Object { "$(Split-Path -Leaf $_)=$(Get-ContentHash $_)" }) -join " ")
}
$inputs = Get-TextHash $inputs
$generated = "$game\dolrecomp\generated"
$linked = "$game\link\main_rels.dol"
$fresh = (Test-Stamp "$game\dolrecomp.stamp" $inputs) -and (Test-Path -LiteralPath "$generated\generated.h")

if ($MovableRel.Count -ne 0) {
  $codeImage = $linked
  $layoutFlags = @("--rel-layout", "$linked.rels", "--rel-relocs", "$linked.relocs")
  if (-not $fresh -or -not (Test-Path -LiteralPath "$linked.rels")) {
    Write-Step "Linking $($MovableRel.Count) modules at canonical addresses"
    Reset-Folder "$game\link"
    $symbolFlags = @()
    if ($RelSymbols) { $symbolFlags = @("--symbols", $RelSymbols) }
    Invoke-Tool "rel_link.py" $python (@($relLink, $Dol, $linked) + $symbolFlags + $MovableRel)
  }
}
if (-not $fresh) {
  Write-Step "Recompiling $GameId to C ($Cpu)"
  if (Test-Path -LiteralPath "$game\dolrecomp.stamp") { Remove-Item -LiteralPath "$game\dolrecomp.stamp" }
  Reset-Folder "$game\dolrecomp"
  $startsFile = "$game\dolrecomp\main.funcs"
  if ($MovableRel.Count -ne 0) { Copy-Item -LiteralPath "$linked.funcs" -Destination $startsFile }
  Invoke-Tool "starts.py" $python @($findStarts, $codeImage, $startsFile, "--add")
  Invoke-Tool "DolRecomp" $DolRecomp ($commonFlags + $codeFlags + $layoutFlags +
    @("--function-starts", $startsFile) +
    @($codeImage, "$game\dolrecomp"))
  # module-template hashes the original code to verify each function at run time.
  Copy-Item -LiteralPath $codeImage -Destination "$generated\main.dol"
  if ($MovableRel.Count -ne 0) {
    Copy-Item -LiteralPath "$linked.rels" -Destination "$generated\rel_canon.rels"
    Copy-Item -LiteralPath "$linked.masks" -Destination "$generated\rel_canon.masks"
  }
  # Paired-single fast paths for the functions psfast\<GAMEID>.txt lists (NEON: Quest and Vision Pro).
  $psfastList = Join-Path $here "psfast\$GameId.txt"
  if (Test-Path -LiteralPath $psfastList) {
    $addresses = @(Get-Content -LiteralPath $psfastList | Where-Object { $_ -notmatch "^\s*#" } |
      ForEach-Object { $_ -split "\s+" } | Where-Object { $_ })
    Invoke-Tool "psfast.py" $python (@((Join-Path $here "psfast.py"), "--generated", $generated) +
      $addresses)
  }
  Invoke-Tool "entries.py" $python @($prune, "--generated", $generated, "--jobs", "$Jobs")
  Set-Stamp "$game\dolrecomp.stamp" $inputs
}

$relDefines = @("-DREL_GENERATED_DIR=")
$relInputs = ""
if ($Rel) {
  $relGenerated = "$game\dolrecomp-rel\generated"
  $relInputs = Get-TextHash "$inputs $(Get-ContentHash $Rel) $RelBase $RelBss"
  if (-not (Test-Stamp "$game\dolrecomp-rel.stamp" $relInputs) -or
      -not (Test-Path -LiteralPath "$relGenerated\rel_layout.txt")) {
    Write-Step "Recompiling $(Split-Path -Leaf $Rel) to C, at $RelBase"
    Reset-Folder "$game\dolrecomp-rel"
    $bssFlags = @()
    if ($RelBss) { $bssFlags = @("--rel-bss", $RelBss) }
    $startsFile = "$game\dolrecomp-rel\rel.funcs"
    Invoke-Tool "starts.py" $python @($findStarts, $Rel, $startsFile, "--base", $RelBase)
    # The module's calls into main.dol run directly too (--extern-chunks: main.dol's functions).
    Invoke-Tool "DolRecomp" $DolRecomp ($commonFlags + @("--rel-base", $RelBase) + $bssFlags +
      $codeFlags + @("--function-starts", $startsFile, "--extern-chunks", "$generated\generated.h", $Rel,
        "$game\dolrecomp-rel".Replace("\", "/")))
    # DolRecomp writes these next to the last slash of its output path, and it adds "\generated\"
    # itself on Windows: they end up in the game's folder.
    foreach ($file in @("rel_layout.txt", "rel_image.dol")) {
      Move-Item -LiteralPath "$game\$file" -Destination $relGenerated -Force
    }
    Invoke-Tool "entries.py" $python @($prune, "--generated", $relGenerated, "--jobs", "$Jobs")
    Set-Stamp "$game\dolrecomp-rel.stamp" $relInputs
  }
  $relDefines = @("-DREL_GENERATED_DIR=$relGenerated")
}

# --- Registers in local variables -----------------------------------------------------------------

# Games whose Dolphin settings maintain FPSCR[FPRF] get GXRuntime's inline FPRF and scalar single
# fast paths; the others are faster without them.
$fprf = "OFF"
$settings = Find-First @((Join-Path $root "Data\Sys\GameSettings"), (Join-Path $root "..\Sys\GameSettings"))
if ($settings) {
  foreach ($file in @("$settings\$($GameId.Substring(0, 3)).ini", "$settings\$GameId.ini")) {
    if ((Test-Path -LiteralPath $file) -and
        (Select-String -LiteralPath $file -Pattern "^\s*FPRF\s*=\s*True" -Quiet)) {
      $fprf = "ON"
    }
  }
}

# locals.py knows neither movable .rel files nor FPRF.
$plainOnly = ""
if ($MovableRel.Count -ne 0) { $plainOnly = "movable .rel files" }
if ($fprf -eq "ON") { $plainOnly = "games whose settings maintain FPRF" }
if (-not $CodeStyle) {
  # On the Quest, the core cannot serve the faults of the fast copies yet.
  $CodeStyle = "plain"
  if ($Platform -eq "windows" -and -not $plainOnly) { $CodeStyle = "fast" }
} elseif ($CodeStyle -ne "plain" -and $plainOnly) {
  Stop-Build "-CodeStyle $CodeStyle does not work with $plainOnly yet."
}
if ($CodeStyle -ne "plain") {
  # It rewrites both trees at once, as it follows the registers through the calls between them.
  $rewrite = Join-Path $here "locals.py"
  $rewritten = "$game\$CodeStyle"
  $rewriteInputs = Get-TextHash "$inputs $relInputs $(Get-ContentHash $rewrite) $CodeStyle"
  if (-not (Test-Stamp "$rewritten.stamp" $rewriteInputs) -or
      -not (Test-Path -LiteralPath "$rewritten\main\generated.h")) {
    Write-Step "Rewriting the C code with the registers in local variables"
    if (Test-Path -LiteralPath "$rewritten.stamp") { Remove-Item -LiteralPath "$rewritten.stamp" }
    Reset-Folder $rewritten
    Copy-Item -LiteralPath $generated -Destination "$rewritten\main" -Recurse
    $rewriteFlags = @("--generated", "$rewritten\main", "--jobs", "$Jobs")
    if ($Rel) {
      Copy-Item -LiteralPath $relGenerated -Destination "$rewritten\rel" -Recurse
      $rewriteFlags += @("--generated", "$rewritten\rel", "--rel", $Rel)
    }
    if ($CodeStyle -eq "exact") { $rewriteFlags += "--exact" }
    Invoke-Tool "locals.py" $python (@($rewrite) + $rewriteFlags)
    Set-Stamp "$rewritten.stamp" $rewriteInputs
  }
  $generated = "$rewritten\main"
  if ($Rel) { $relDefines = @("-DREL_GENERATED_DIR=$rewritten\rel") }
}

# --- The module ----------------------------------------------------------------------------------

$build = "$game\module-$Platform"
if ($Platform -eq "quest") {
  $module = "$build\g${GameId}_recomp.so"
  $platformDefines = @("-DCMAKE_TOOLCHAIN_FILE=$toolchain", "-DANDROID_ABI=arm64-v8a",
    "-DANDROID_PLATFORM=android-29", "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON")
} else {
  $module = "$build\g${GameId}_recomp.dll"
  $platformDefines = @("-DCMAKE_C_COMPILER=$clang")
}
Write-Step "Compiling g${GameId}_recomp for $Platform ($CodeStyle code, FPRF fast paths: $fprf)"
Invoke-Tool "Configuring the module" $cmake (@("-S", (Join-Path $here "module-template"), "-B", $build,
  "-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=$ninja", "-DCMAKE_BUILD_TYPE=Release", "-DGAME_ID=$GameId",
  "-DGENERATED_DIR=$generated", "-DMODULE_FAST_FPRF=$fprf", "-DPython3_EXECUTABLE=$python",
  "-DGXRUNTIME_DIR=$root\Externals\GXRuntime",
  "-DCHASSIS_ABI_DIR=$root\Source\Core\Core\PowerPC\StaticRecomp") + $platformDefines + $relDefines)
Invoke-Tool "Compiling the module" $cmake @("--build", $build, "-j", "$Jobs")
if (-not (Test-Path -LiteralPath $module)) { Stop-Build "The build made no $module." }
Write-Step ("Built {0} ({1:N0} MB)" -f $module, ((Get-Item -LiteralPath $module).Length / 1MB))

# --- Install -------------------------------------------------------------------------------------

if ($Install) {
  $name = Split-Path -Leaf $module
  if ($Platform -eq "windows") {
    $folder = Join-Path $UserDir "StaticRecompModules"
    New-Item -ItemType Directory -Force -Path $folder | Out-Null
    try {
      Copy-Item -LiteralPath $module -Destination (Join-Path $folder $name) -Force
    } catch {
      Stop-Build "The module could not be copied to $folder (does the game run?): $($_.Exception.Message)"
    }
    Write-Step "Installed in $folder"
  } else {
    # The app's folder is not writable by adb push on every version of the headset's system: through
    # Download, then a copy by the shell, readable by the app.
    $temporary = "/sdcard/Download/$name"
    Invoke-Tool "Copying to the headset" $Adb @("push", $module, $temporary)
    foreach ($folder in $questFolders) {
      Invoke-Tool "Installing on the headset" $Adb @("shell",
        "mkdir -p '$folder' && chmod 777 '$folder' && cp '$temporary' '$folder/$name' && chmod 666 '$folder/$name'")
      Write-Step "Installed on the headset, in $folder"
    }
    Invoke-Tool "Cleaning up on the headset" $Adb @("shell", "rm -f '$temporary'")
  }
}

if ($Clean) {
  Write-Step "Deleting the C code and object files"
  $keep = Join-Path $WorkDir "modules\$Platform"
  New-Item -ItemType Directory -Force -Path $keep | Out-Null
  Copy-Item -LiteralPath $module -Destination $keep -Force
  Remove-Item -LiteralPath $game -Recurse -Force
  Write-Step "The module is $(Join-Path $keep (Split-Path -Leaf $module))"
}
Write-Step "Done"

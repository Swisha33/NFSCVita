# One-step build of the VPK: finds the game, regenerates the recompiled code when needed, configures and builds.
# Usage: tools/build.ps1 [-Game <the game folder>] [-Config Release|Debug] [-Clean] [-Reconfigure] [-Jobs N]
#                        [-Regenerate | -NoRegenerate] [-Compiler clang|gcc] [-NoLto] [-PgoGenerate [-PgoList <file>]]
#                        [-PgoUse <profile>[,<profile>...]] [-NoPgo] [-FlagAudit]
# The game folder (with NFSC.exe) comes from -Game, then NFSU_GAME_DIR, then the folder used last time; it is
# remembered for the next run. Code is generated again when the executable, the audio banks (Sound/**/*.abk) or the
# recompiler changed (line endings do not count), or with -Regenerate; -NoRegenerate stops with exit code 5 and the
# changed inputs instead of regenerating by itself. Only what changed is rebuilt.
# The default compiler is clang with lld (NFSU_LLVM: the LLVM root) and ThinLTO (-NoLto: without), built into
# build-<config>-clang. -PgoUse optimises with a merged .profdata (build-<config>-clangpgo, README); without -PgoUse
# the profile named by NFSU_PGO_PROFILE is used when that file exists (-NoPgo: none). -PgoGenerate makes the
# instrumented build (build-<config>-pgogen; -PgoList: only the functions and sources a clang -fprofile-list file
# selects). -Compiler gcc builds with VitaSDK's gcc into build-<config>; there -PgoGenerate builds into
# build-<config>-gcov and -PgoUse takes one or more nfsu.gcov files from instrumented runs (build-<config>-pgo).
# -Census: the memory census build (NFSC_CENSUS, include/census.h) into build-<config>-<compiler>-census.
param(
    [string]$Game,
    [string]$Config = 'Release',
    [switch]$Clean,
    [switch]$Reconfigure,
    [switch]$Regenerate,
    [switch]$NoRegenerate,
    [switch]$FlagAudit,
    [int]$Jobs = [Environment]::ProcessorCount,
    [ValidateSet('gcc', 'clang')][string]$Compiler = 'clang',
    [switch]$NoLto,
    [switch]$PgoGenerate,
    [switch]$CsPgoGenerate,
    [switch]$Census,
    [string]$Variant,
    [string]$GameFlags,
    [string]$PgoList,
    [string[]]$PgoUse,
    [switch]$NoPgo,
    [int]$HotCallsite = 0,
    [string]$SymbolOrder
)
if ($NoPgo -and $PgoUse) { throw '-NoPgo and -PgoUse exclude each other' }
if ($NoLto -and $Compiler -ne 'clang') { throw '-NoLto needs -Compiler clang' }
if ($PgoList -and -not ($PgoGenerate -and $Compiler -eq 'clang')) { throw '-PgoList needs -Compiler clang -PgoGenerate' }
if ($PgoList) { $PgoList = (Resolve-Path $PgoList).Path -replace '\\', '/' }
if ($SymbolOrder) { $SymbolOrder = (Resolve-Path $SymbolOrder).Path -replace '\\', '/' }
if ($PgoGenerate -and $PgoUse) { throw '-PgoGenerate and -PgoUse exclude each other' }
if ($CsPgoGenerate -and -not ($PgoUse -and $Compiler -eq 'clang')) { throw '-CsPgoGenerate needs -Compiler clang -PgoUse' }
if ($PgoUse -and $Compiler -eq 'clang' -and $PgoUse.Count -ne 1) { throw '-PgoUse with clang takes one merged .profdata' }
$PgoUse = @($PgoUse | Where-Object { $_ } | ForEach-Object { (Resolve-Path $_).Path -replace '\\', '/' })

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'env.ps1')
if ($Compiler -eq 'clang') {
    if (-not $env:NFSU_LLVM -or -not (Test-Path (Join-Path $env:NFSU_LLVM 'bin/clang*'))) {
        if ($env:NFSU_LLVM) { Write-Host "NFSU_LLVM=$env:NFSU_LLVM has no bin/clang: using the pinned LLVM" }
        $env:NFSU_LLVM = Get-Dependency 'llvm'
    }
    # The profile of NFSU_PGO_PROFILE when no profile was given and none is being made.
    if (-not $PgoUse -and -not $PgoGenerate -and -not $NoPgo -and $env:NFSU_PGO_PROFILE) {
        if (Test-Path $env:NFSU_PGO_PROFILE) {
            $PgoUse = @((Resolve-Path $env:NFSU_PGO_PROFILE).Path -replace '\\', '/')
            Write-Host "PGO profile from NFSU_PGO_PROFILE: $($PgoUse[0])"
        } else {
            Write-Host "NFSU_PGO_PROFILE=$env:NFSU_PGO_PROFILE not found: building without a profile"
        }
    }
}
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if ($Compiler -eq 'clang') { $suffix = if ($PgoGenerate) { '-pgogen' } elseif ($CsPgoGenerate) { '-cspgogen' } elseif ($PgoUse) { '-clangpgo' } else { '-clang' } }
else { $suffix = if ($PgoGenerate) { '-gcov' } elseif ($PgoUse) { '-pgo' } else { '' } }
if ($Census) { $suffix += '-census' }
# Experiments: -Variant NAME builds into its own folder (build-<config>-...-NAME), -GameFlags "-Os" adds compiler
# options for the generated game code (several: separated by ';').
if ($Variant) { $suffix += "-$Variant" }
$build = Join-Path $repo "build-$($Config.ToLower())$suffix"
$generated = Join-Path $repo 'src/nfsc/generated'
$exeName = 'NFSC.exe'
$remembered = Join-Path $repo 'build-game-dir.txt'

function Resolve-GameDir {
    $candidates = @($Game, $env:NFSU_GAME_DIR)
    if (Test-Path $remembered) { $candidates += (Get-Content $remembered -Raw).Trim() }
    foreach ($dir in $candidates) {
        if (-not $dir) { continue }
        if (Test-Path (Join-Path $dir $exeName)) { return (Resolve-Path $dir).Path }
        if ($dir -eq $Game) { throw "$exeName not found in $Game (give the game folder)" }
    }
    return $null
}

# Fingerprint of the generator inputs: the executable, the audio banks and every recompiler source. Each input is
# "hash name"; the recompiler's text files are hashed without carriage returns, so a checkout with other line endings
# (CRLF vs LF) is the same input and never regenerates. Get-LegacyStamp is the byte-for-byte stamp of before
# 2026-12-05, accepted once so that the new format does not regenerate either.
function Get-GeneratorInputs([string]$gameDir) {
    $sound = Join-Path $gameDir 'Sound'
    $banks = if (Test-Path $sound) { @(Get-ChildItem $sound -Recurse -File -Filter '*.abk' | Sort-Object FullName) } else { @() }
    $recompiler = Join-Path $PSScriptRoot 'recompiler'
    $sources = @(Get-ChildItem $recompiler -Recurse -File -Include '*.py', '*.txt' |
                 Where-Object { $_.FullName -notmatch '__pycache__' } | Sort-Object FullName)
    $sha = [Security.Cryptography.SHA256]::Create()
    $lines = @()
    foreach ($f in @(Get-Item (Join-Path $gameDir $exeName)) + $banks) {
        $lines += "$((Get-FileHash $f.FullName -Algorithm SHA256).Hash) $($f.Name)"
    }
    foreach ($f in $sources) {
        $bytes = [IO.File]::ReadAllBytes($f.FullName)
        $text = [Text.Encoding]::UTF8.GetString($bytes).Replace("`r", '')
        $hash = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($text))) -replace '-', ''
        $lines += "$hash $($f.FullName.Substring($recompiler.Length + 1))"
    }
    if ($FlagAudit) { $lines += 'flag-audit' }
    return $lines
}

function Get-StampOf([string[]]$lines) {
    $sha = [Security.Cryptography.SHA256]::Create()
    return ([BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes(($lines -join "`n")))) -replace '-', '')
}

function Get-LegacyStamp([string]$gameDir) {
    $sound = Join-Path $gameDir 'Sound'
    $banks = if (Test-Path $sound) { @(Get-ChildItem $sound -Recurse -File -Filter '*.abk' | Sort-Object FullName) } else { @() }
    $files = @(Get-Item (Join-Path $gameDir $exeName)) + $banks +
             @(Get-ChildItem (Join-Path $PSScriptRoot 'recompiler') -Recurse -File -Include '*.py', '*.txt' |
               Where-Object { $_.FullName -notmatch '__pycache__' } | Sort-Object FullName)
    $lines = @($files | ForEach-Object { (Get-FileHash $_.FullName -Algorithm SHA256).Hash })
    if ($FlagAudit) { $lines += 'flag-audit' }
    return Get-StampOf $lines
}

$stampFile = Join-Path $generated '.stamp'
$haveCode = Test-Path (Join-Path $generated 'nfsc.cpp')
$gameDir = Resolve-GameDir
if ($gameDir) {
    Set-Content -Path $remembered -Value $gameDir -Encoding UTF8
    $inputs = Get-GeneratorInputs $gameDir
    $stamp = Get-StampOf $inputs
    $inputsFile = Join-Path $generated '.stamp.inputs'
    $current = if (Test-Path $stampFile) { (Get-Content $stampFile -Raw).Trim() } else { '' }
    if ($haveCode -and $current -and $stamp -ne $current -and $current -eq (Get-LegacyStamp $gameDir)) {
        # The same inputs under the old stamp format: take them over without regenerating.
        Write-Host 'Generator stamp: converted to the line-ending independent format (no regeneration).'
        Set-Content -Path $stampFile -Value $stamp -Encoding ASCII
        Set-Content -Path $inputsFile -Value $inputs -Encoding ASCII
        $current = $stamp
    }
    if ($Regenerate -or -not $haveCode -or $stamp -ne $current) {
        if (-not $Regenerate -and $haveCode -and $NoRegenerate) {
            # Say what changed and stop: a regeneration takes ~60 min and ~9 GB, so it only runs when asked for.
            $before = if (Test-Path $inputsFile) { @(Get-Content $inputsFile) } else { @() }
            $changed = @($inputs | Where-Object { $before -notcontains $_ } | ForEach-Object { ($_ -split ' ', 2)[1] })
            if (-not $before) { $changed = @('(no input list from the last generation: unknown)') }
            Write-Host "Generator inputs changed: $($changed -join ', ')"
            Write-Host 'NO-REGENERATE: not regenerating (-NoRegenerate); build with -Regenerate if the change is real.'
            exit 5
        }
        Write-Host "Generating the recompiled code from $(Join-Path $gameDir $exeName)..."
        & (Join-Path $PSScriptRoot 'generate.ps1') -Binaries $gameDir -FlagAudit:$FlagAudit
        Set-Content -Path $stampFile -Value $stamp -Encoding ASCII
        Set-Content -Path $inputsFile -Value $inputs -Encoding ASCII
    }
    elseif (-not (Test-Path $inputsFile)) {
        Set-Content -Path $inputsFile -Value $inputs -Encoding ASCII
    }
    # Icon and LiveArea images from the game's own logo and splash art (sce_sys/game, never committed).
    if (-not (Test-Path (Join-Path $repo 'sce_sys\game\icon0.png'))) {
        & python (Join-Path $PSScriptRoot 'vita\livearea_art.py') $gameDir
        if ($LASTEXITCODE -eq 0) { $Reconfigure = $true } else { Write-Warning 'LiveArea art not made: plain images' }
    }
} elseif (-not $haveCode) {
    throw "The game folder was not found: run tools/build.ps1 -Game '<the game folder with $exeName>'."
} else {
    Write-Host 'Game folder not found: building the existing generated code.'
}

# Native tools report failure through their exit code; Windows PowerShell 5.1 would stop on any stderr line.
$ErrorActionPreference = 'Continue'
if ($Clean -and (Test-Path $build)) { Remove-Item $build -Recurse -Force -ErrorAction Stop }

# Reconfigures when the compiler options (and the profiles' contents) differ from build-options.txt in the build folder.
$compilerOptions = @("-DNFSU_COMPILER=$Compiler", "-DNFSU_PGO_GENERATE=$(if ($PgoGenerate) { 'ON' } else { 'OFF' })",
                     "-DNFSU_PGO_USE=$($PgoUse -join ';')", "-DNFSU_CSPGO_GENERATE=$(if ($CsPgoGenerate) { 'ON' } else { 'OFF' })",
                     "-DNFSC_CENSUS=$(if ($Census) { 'ON' } else { 'OFF' })",
                     "-DNFSC_GAME_FLAGS=$GameFlags")
if ($Compiler -eq 'clang') {
    $compilerOptions += "-DNFSU_LTO=$(if ($NoLto) { 'OFF' } else { 'ON' })", "-DNFSU_PGO_LIST=$PgoList",
                        "-DNFSU_HOT_CALLSITE=$HotCallsite", "-DNFSU_SYMBOL_ORDER=$SymbolOrder"
    if (-not $env:NFSU_LLVM) { Write-Host 'NFSU_LLVM not set: clang from PATH' }
}
$stampLines = $compilerOptions + @(@($PgoUse) + @($PgoList) + @($SymbolOrder) | Where-Object { $_ } |
                                   ForEach-Object { (Get-FileHash $_ -Algorithm SHA256).Hash })
$optionsFile = Join-Path $build 'build-options.txt'
$previous = if (Test-Path $optionsFile) { (Get-Content $optionsFile -Raw).Trim() } else { '' }
$optionsChanged = $previous -ne ($stampLines -join ' ')
if ($Reconfigure -or -not (Test-Path (Join-Path $build 'build.ninja')) -or $optionsChanged) {
    $toolchain = if ($Compiler -eq 'clang') { "$repo/cmake/vita-clang.cmake" } else { "$env:VITASDK/share/vita.toolchain.cmake" }
    $options = @("-DCMAKE_TOOLCHAIN_FILE=$toolchain", "-DCMAKE_BUILD_TYPE=$Config") + $compilerOptions
    cmake -S $repo -B $build -G Ninja @options
    if ($LASTEXITCODE -ne 0) { throw 'configure failed' }
    Set-Content -Path $optionsFile -Value ($stampLines -join ' ') -Encoding UTF8
}

cmake --build $build --parallel $Jobs
if ($LASTEXITCODE -ne 0) { throw 'build failed' }
Write-Host "Output: $(Join-Path $build 'NFSCVita.vpk')"

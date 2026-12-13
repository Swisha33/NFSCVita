# Generates the C++ recompilation of the game into src/nfsu/generated with tools/recompiler.
# Usage: tools/generate.ps1 -Binaries <dir with Speed.exe> [-Out <dir>] [-Analysis <file.json>] [-FpuCheck]
#                           [-FlagAudit]
# Needs Python 3; capstone is fetched by tools/recompiler/bootstrap.py when it is missing. Only files whose content
# changed are replaced, so the build recompiles just those; generated files of earlier runs are deleted.
param(
    [Parameter(Mandatory = $true)][string]$Binaries,
    [string]$Out,
    [string]$Analysis,
    [switch]$FpuCheck,
    [switch]$FlagAudit
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $Out) { $Out = Join-Path $root '../src/nfsc/generated' }

# The first python on PATH that runs Python 3; the Microsoft Store's python alias only prints an install hint.
function Test-Python3([string]$exe) {
    $ErrorActionPreference = 'Continue'
    try { return (& $exe -c 'import sys; print(sys.version_info[0])' 2>$null) -eq '3' } catch { return $false }
}
$python = $null
foreach ($name in 'python', 'python3') {
    $command = Get-Command $name -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($command -and (Test-Python3 $command.Source)) { $python = $command; break }
}
if (-not $python) {
    throw ('Python 3 not found on PATH (https://www.python.org/downloads/). On Windows, the "python" app execution ' +
           'alias of the Microsoft Store is not Python: install Python, or turn the alias off in Settings.')
}

# Runs Python and returns its exit code; failure is judged by the exit code, since Windows PowerShell 5.1 would stop
# on any stderr line.
function Invoke-Python {
    $ErrorActionPreference = 'Continue'
    & $python.Source @args | Write-Host
    return $LASTEXITCODE
}

New-Item -ItemType Directory -Force $Out | Out-Null
$arguments = @((Join-Path $root 'recompiler/generate.py'), '--binaries', $Binaries, '--out', (Resolve-Path $Out).Path)
if ($Analysis) { $arguments += @('--analysis', $Analysis) }
if ($FpuCheck) { $arguments += '--fpu-check' }
if ($FlagAudit) { $arguments += '--flag-audit' }
# Recompiler optimizations (NFSUG2_VITA's passes, disasm/frames.py): stack slots no other code sees in C++ locals,
# .rdata loads as constants. v0.1.6: ~+6 % fps (runs 334 / 335). --separate-stack is left out: with it the game wrote
# through a null pointer and crashed (run 331). $env:NFSC_CODEGEN replaces the list ('none' = no optimizations), e.g.
# '--promote-stack-slots --fold-rdata --check-assumptions' to log where the facts behind them fail. The generator
# stamp does not include these options: run with -Regenerate after changing them. --x87-float (2026-12-12): x87
# locals as float where the PC holds floats (disasm/emit.py X87_FLOAT): off, no gain (runs x87ab_*: AI race 20.4 vs
# 20.2 fps, canyon 27.8 vs 27.2; one function 200 -> 180 instructions, but x87 math is a small share of the time).
$codegen = if ($env:NFSC_CODEGEN) { $env:NFSC_CODEGEN } else { '--promote-stack-slots --fold-rdata --float-align all --inline-ftol2 --pure-natives --native-writes' }
if ($codegen -ne 'none') { $arguments += ($codegen -split '\s+' | Where-Object { $_ }) }
if ((Invoke-Python @arguments) -ne 0) { throw 'generation failed' }

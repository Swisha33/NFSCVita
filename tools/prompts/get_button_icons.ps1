# NFSCVita button icons: downloads XtendedInput 1.22's Carbon pack (github.com/xan1242/NFS-XtendedInput, icon art by
# Aero_), checks it, and takes out its one icon file, GLOBAL\XtendedInputButtons.tpk. With that file in the game's
# GLOBAL folder on the Vita (ux0:data/NFSCVITA/GLOBAL/), the menus show PlayStation button prompts (setting
# button_prompts=console) instead of the PC's keys. The port does not ship the icons: their art has no stated
# licence, so each player fetches them from XtendedInput's own release.
#
# Start it with "Get button icons.bat" (double-click), or:
#   powershell -NoProfile -ExecutionPolicy Bypass -File get_button_icons.ps1 [-GameFolder <folder>] [-VitaIp <ip>]
#     -GameFolder  also copy the file into <folder>\GLOBAL (the Carbon folder you copy to the Vita)
#     -VitaIp      also upload it to ux0:data/NFSCVITA/GLOBAL/ over FTP (VitaShell's or vitacompanion's FTP server)
#     -Port        the FTP port (VitaShell 1337, the default)
# Without either, the file is left in this script's folder for a manual copy.
param(
    [string]$GameFolder = "",
    [string]$VitaIp = "",
    [int]$Port = 1337
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

# The same release and checks as the macOS port (refs: nfs-carbon-mac tools/setup_kit/package.py).
$ZipUrl = "https://github.com/xan1242/NFS-XtendedInput/releases/download/1.22/Release-Carbon-Pack.zip"
$ZipSha256 = "86c019cd79a1625c4061d5c7b1bd42cca5350c2d2271f8257ec612e752804001"
$Member = "GLOBAL/XtendedInputButtons.tpk"
$TpkSha256 = "8a2c6e4e131ceb66767677d8ff0425a5d10e3e656c4efaf06231c58482b05990"

function Say([string]$text, [string]$colour = "Gray") { Write-Host $text -ForegroundColor $colour }
function Stop-WithError([string]$text) { Say ""; Say "ERROR: $text" Red; exit 1 }
function Sha256([string]$path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant() }

$tpk = Join-Path $here "XtendedInputButtons.tpk"
if ((Test-Path -LiteralPath $tpk) -and (Sha256 $tpk) -eq $TpkSha256) {
    Say "XtendedInputButtons.tpk is already here and checked."
} else {
    $work = Join-Path ([System.IO.Path]::GetTempPath()) ("nfscvita_icons_" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        $zip = Join-Path $work "Release-Carbon-Pack.zip"
        Say "Downloading XtendedInput 1.22's Carbon pack..."
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        try { Invoke-WebRequest -Uri $ZipUrl -OutFile $zip -UseBasicParsing }
        catch { Stop-WithError "the download failed ($($_.Exception.Message))." }
        if ((Sha256 $zip) -ne $ZipSha256) { Stop-WithError "the download is not the expected file (SHA-256 differs)." }
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $archive = [System.IO.Compression.ZipFile]::OpenRead($zip)
        try {
            $entry = $archive.Entries | Where-Object { $_.FullName -replace '\\', '/' -eq $Member } | Select-Object -First 1
            if (-not $entry) { Stop-WithError "$Member is not in the pack." }
            [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $tpk, $true)
        } finally { $archive.Dispose() }
        if ((Sha256 $tpk) -ne $TpkSha256) {
            Remove-Item -LiteralPath $tpk -Force
            Stop-WithError "the icon file in the pack is not the expected one (SHA-256 differs)."
        }
        Say "XtendedInputButtons.tpk taken out of the pack and checked." Green
    } finally { Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue }
}

if ($GameFolder) {
    $global = Join-Path $GameFolder "GLOBAL"
    if (-not (Test-Path -LiteralPath $global)) { Stop-WithError "$GameFolder has no GLOBAL folder: is it the Carbon folder?" }
    Copy-Item -LiteralPath $tpk -Destination (Join-Path $global "XtendedInputButtons.tpk") -Force
    Say "Copied to $global." Green
}
if ($VitaIp) {
    $url = "ftp://${VitaIp}:$Port/ux0:/data/NFSCVITA/GLOBAL/XtendedInputButtons.tpk"
    Say "Uploading to the Vita ($url)..."
    & curl.exe -s -S --ftp-pasv -T $tpk $url
    if ($LASTEXITCODE -ne 0) { Stop-WithError "the upload failed (is the Vita's FTP server running at ${VitaIp}:$Port?)." }
    Say "Uploaded." Green
}
if (-not $GameFolder -and -not $VitaIp) {
    Say ""
    Say "Copy $tpk to ux0:data/NFSCVITA/GLOBAL/ on the Vita (VitaShell: FTP or USB)." Yellow
}
Say "The menus show PlayStation buttons from the next start (setting button_prompts=console)."

# NFSCVita movie converter: makes an H.264 copy (.mp4) of each of Need for Speed Carbon's movies (MOVIES\*.vp6), so
# the Vita's own video decoder can play them at full speed. Each .mp4 goes beside its .vp6 with the same name; the
# .vp6 files stay (the game reads its sound and timing from them). Nothing else in the game folder changes.
#
# Start it with "Convert movies.bat" (double-click), or:
#   powershell -NoProfile -ExecutionPolicy Bypass -File convert_movies.ps1 [-GameFolder <folder>] [-Force]
#     -GameFolder  the Carbon folder (with MOVIES in it) or the MOVIES folder itself; without it a folder picker opens
#     -Force       convert again even the movies that already have a checked .mp4
# The first run downloads ffmpeg 7.1.1 (Gyan's Windows build, ~90 MB, checked against its SHA-256) into an "ffmpeg"
# folder beside this script. Needs about 1 GB of free space for the .mp4 files.
param(
    [string]$GameFolder = "",
    [switch]$Force
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

$FfmpegUrl = "https://github.com/GyanD/codexffmpeg/releases/download/7.1.1/ffmpeg-7.1.1-essentials_build.zip"
$FfmpegSha256 = "04861d3339c5ebe38b56c19a15cf2c0cc97f5de4fa8910e4d47e5e6404e4a2d4"
# The sizes the Vita's decoder takes (the port's video.cpp): multiples of 16 up to 1280x720.
$MaxWidth = 1280
$MaxHeight = 720

function Say([string]$text, [string]$colour = "Gray") { Write-Host $text -ForegroundColor $colour }

function Stop-WithError([string]$text) {
    Say ""
    Say "ERROR: $text" Red
    Say "Nothing was changed apart from the .mp4 files already reported as done." Red
    exit 1
}

# ---- The game folder ----

function Pick-Folder {
    Add-Type -AssemblyName System.Windows.Forms
    $dialog = New-Object System.Windows.Forms.FolderBrowserDialog
    $dialog.Description = "Choose your Need for Speed Carbon folder (the one with NFSC.exe and the MOVIES folder)"
    $dialog.ShowNewFolderButton = $false
    if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { return "" }
    return $dialog.SelectedPath
}

if (-not $GameFolder) { $GameFolder = Pick-Folder }
if (-not $GameFolder) { Stop-WithError "No folder chosen." }
if (-not (Test-Path -LiteralPath $GameFolder -PathType Container)) { Stop-WithError "The folder '$GameFolder' does not exist." }
$GameFolder = (Resolve-Path -LiteralPath $GameFolder).Path
# The Carbon folder or its MOVIES folder.
if ((Split-Path -Leaf $GameFolder) -ieq "MOVIES") { $movies = $GameFolder } else { $movies = Join-Path $GameFolder "MOVIES" }
if (-not (Test-Path -LiteralPath $movies -PathType Container)) {
    Stop-WithError "'$GameFolder' has no MOVIES folder. Choose the Need for Speed Carbon folder (with NFSC.exe in it)."
}
$sources = @(Get-ChildItem -LiteralPath $movies -Filter "*.vp6" | Where-Object { -not $_.PSIsContainer } | Sort-Object Name)
if ($sources.Count -eq 0) { Stop-WithError "'$movies' has no .vp6 movies. Is this the Need for Speed Carbon folder?" }
Say "Movies: $movies ($($sources.Count) files)" Cyan

$drive = (Get-Item -LiteralPath $movies).PSDrive
if ($drive -and $drive.Free -lt 1.5GB) {
    Stop-WithError ("Only {0:N1} GB free on {1}: the .mp4 files need about 1 GB." -f ($drive.Free / 1GB), $drive.Name)
}

# ---- ffmpeg ----

$tools = Join-Path $here "ffmpeg"
$ffmpeg = Join-Path $tools "ffmpeg.exe"
$ffprobe = Join-Path $tools "ffprobe.exe"
if (-not (Test-Path $ffmpeg) -or -not (Test-Path $ffprobe)) {
    New-Item -ItemType Directory -Force -Path $tools | Out-Null
    $zip = Join-Path $tools "ffmpeg.zip"
    Say "Downloading ffmpeg 7.1.1 (about 90 MB, once)..." Cyan
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $ProgressPreference = "SilentlyContinue"
    try { Invoke-WebRequest -Uri $FfmpegUrl -OutFile $zip -UseBasicParsing }
    catch { Stop-WithError "The ffmpeg download failed ($($_.Exception.Message)). Check the internet connection and run it again." }
    $hash = (Get-FileHash -Algorithm SHA256 -LiteralPath $zip).Hash.ToLower()
    if ($hash -ne $FfmpegSha256) {
        Remove-Item -LiteralPath $zip -Force
        Stop-WithError "The ffmpeg download is not the expected file (SHA-256 $hash). Removed it; try again later."
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($zip)
    try {
        foreach ($entry in $archive.Entries) {
            if ($entry.FullName -match '/bin/(ffmpeg|ffprobe)\.exe$') {
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, (Join-Path $tools $entry.Name), $true)
            }
        }
    } finally { $archive.Dispose() }
    Remove-Item -LiteralPath $zip -Force
    if (-not (Test-Path $ffmpeg) -or -not (Test-Path $ffprobe)) { Stop-WithError "ffmpeg.exe was not in the download." }
}

# ---- Converting ----

# ffmpeg's EA reader stops at the first SCEl chunk (end of a sound stream) and drops the pictures after it, so a
# copy of the movie without those chunks is converted. Chunks: 4-byte tag, 4-byte little-endian size (header included).
function Write-WithoutAudioEnd([string]$source, [string]$target) {
    $data = [IO.File]::ReadAllBytes($source)
    $out = New-Object IO.FileStream($target, [IO.FileMode]::Create)
    try {
        $pos = 0
        while ($pos + 8 -le $data.Length) {
            $size = [BitConverter]::ToUInt32($data, $pos + 4)
            if ($size -lt 8 -or $pos + $size -gt $data.Length) { break }
            $tag = [Text.Encoding]::ASCII.GetString($data, $pos, 4)
            if ($tag -ne "SCEl") { $out.Write($data, $pos, [int]$size) }
            $pos += [int]$size
        }
    } finally { $out.Close() }
}

function Run([string]$exe, [string[]]$arguments) {
    # Windows PowerShell 5.1 turns every stderr line of a program into an error record, which "Stop" would make fatal
    # (ffmpeg prints harmless decoder warnings there): collect them as text and judge by the exit code only.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try { $lines = & $exe @arguments 2>&1 | ForEach-Object { "$_" } }
    finally { $ErrorActionPreference = $previous }
    return @{ Code = $LASTEXITCODE; Output = ($lines | Out-String).Trim() }
}

# Video frames and size of a file: "frames width height".
function Probe([string]$path) {
    $r = Run $ffprobe @("-v", "error", "-select_streams", "v:0", "-count_packets", "-show_entries",
                        "stream=nb_read_packets,width,height", "-of", "csv=p=0", $path)
    if ($r.Code -ne 0) { return $null }
    $parts = ($r.Output -split "`r?`n")[0] -split ","
    if ($parts.Count -lt 3) { return $null }
    return @{ Width = [int]$parts[0]; Height = [int]$parts[1]; Frames = [int]$parts[2] }
}

# Pictures ffmpeg can decode from a movie, when they are its first packets without a gap (the Vita pairs the .mp4's
# k-th picture with the movie's k-th packet): their count, or -1 when a packet in the middle does not decode. Some
# movies end with a packet ffmpeg rejects ("Invalid size"); on the Vita the last picture then just stays.
function Decodable-Frames([string]$path) {
    $r = Run $ffprobe @("-v", "error", "-select_streams", "v:0", "-show_entries", "frame=pts", "-of", "csv=p=0", $path)
    $pts = @($r.Output -split "`r?`n" | Where-Object { $_ -match '^\d+' } | ForEach-Object { [int]($_ -replace '[^\d].*$', '') })
    for ($i = 0; $i -lt $pts.Count; $i++) { if ($pts[$i] -ne $i) { return -1 } }
    return $pts.Count
}

$temp = Join-Path ([IO.Path]::GetTempPath()) "nfscvita_movies"
New-Item -ItemType Directory -Force -Path $temp | Out-Null
$done = 0; $skipped = 0; $failed = @()
$index = 0
foreach ($file in $sources) {
    $index++
    $name = [IO.Path]::GetFileNameWithoutExtension($file.Name)
    $mp4 = Join-Path $movies ($name + ".mp4")
    $marker = $mp4 + ".ok"
    $label = "[{0,2}/{1}] {2}" -f $index, $sources.Count, $name
    # A finished movie has its .mp4 and a marker with the source size it was made from.
    if (-not $Force -and (Test-Path -LiteralPath $mp4) -and (Test-Path -LiteralPath $marker) -and
        (Get-Content -LiteralPath $marker -Raw).Trim() -eq [string]$file.Length) {
        Say "$label already converted" DarkGray
        $skipped++
        continue
    }
    Remove-Item -LiteralPath $marker -Force -ErrorAction SilentlyContinue
    $stripped = Join-Path $temp ($name + ".vp6")
    Write-WithoutAudioEnd $file.FullName $stripped
    $source = Probe $stripped
    if (-not $source -or $source.Frames -le 0) {
        Say "$label cannot be read, skipped" Yellow
        $failed += $name; Remove-Item -LiteralPath $stripped -Force; continue
    }
    if ($source.Width % 16 -ne 0 -or $source.Height % 16 -ne 0 -or $source.Width -gt $MaxWidth -or $source.Height -gt $MaxHeight) {
        Say ("$label is {0}x{1}, a size the Vita's decoder does not take; skipped (it plays from the .vp6)" -f $source.Width, $source.Height) Yellow
        Remove-Item -LiteralPath $stripped -Force; continue
    }
    Say ("$label {0}x{1}, {2} frames..." -f $source.Width, $source.Height, $source.Frames)
    $partial = Join-Path $temp ($name + ".mp4")
    # Picture only (the game plays the sound from the .vp6), one H.264 frame per movie frame, no B-frames.
    $r = Run $ffmpeg @("-v", "error", "-y", "-i", $stripped, "-map", "0:v:0", "-an", "-c:v", "libx264", "-preset", "medium",
                       "-profile:v", "main", "-level", "3.1", "-pix_fmt", "yuv420p", "-bf", "0", "-crf", "20",
                       "-fps_mode", "passthrough", "-movflags", "+faststart", $partial)
    $result = $null
    if ($r.Code -eq 0) { $result = Probe $partial }
    $expected = $source.Frames
    if ($result -and $result.Frames -lt $expected) {
        # Only undecodable packets at the very end may be missing.
        $decodable = Decodable-Frames $stripped
        if ($decodable -eq $result.Frames) {
            Say ("$label   the last {0} of {1} packets do not decode (also in ffmpeg); the copy stops one picture early" -f ($expected - $decodable), $expected) DarkGray
            $expected = $decodable
        }
    }
    Remove-Item -LiteralPath $stripped -Force
    if (-not $result -or $result.Frames -ne $expected -or $result.Width -ne $source.Width -or $result.Height -ne $source.Height) {
        $why = if ($r.Code -ne 0) { $r.Output } elseif ($result) { "$($result.Frames) frames instead of $($source.Frames)" } else { "unreadable result" }
        Say "$label FAILED: $why" Red
        Remove-Item -LiteralPath $partial -Force -ErrorAction SilentlyContinue
        $failed += $name; continue
    }
    Move-Item -LiteralPath $partial -Destination $mp4 -Force
    Set-Content -LiteralPath $marker -Value $file.Length -Encoding ASCII
    $done++
}
Remove-Item -LiteralPath $temp -Recurse -Force -ErrorAction SilentlyContinue

Say ""
Say "Converted $done, already done $skipped, failed $($failed.Count)." Cyan
if ($failed.Count -gt 0) {
    Say ("Failed: " + ($failed -join ", ") + ". These play from the .vp6 (slower); run the converter again to retry.") Yellow
}
Say ""
Say "Next: copy the MOVIES folder" Green
Say "  $movies" Green
Say "to the Vita as ux0:data/NFSCVITA/MOVIES (replace/merge). It now holds a .mp4 beside each .vp6: keep both." Green

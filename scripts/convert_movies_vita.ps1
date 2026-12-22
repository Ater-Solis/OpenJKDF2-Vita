<#
.SYNOPSIS
    Batch-converts Jedi Knight: DF2 (.smk) and Mysteries of the Sith (.san) cutscenes
    into compact, PS Vita hardware-accelerated H.264/AAC .mp4 files for SceAvPlayer.

.EXAMPLE
    .\scripts\convert_movies_vita.ps1 -InputDir "C:\Games\JKDF2\resource\video" -OutputDir "C:\Games\JKDF2_Vita_Movies"
#>
param(
    [Parameter(Mandatory=$true)]
    [string]$InputDir,
    [Parameter(Mandatory=$true)]
    [string]$OutputDir,
    [string]$VideoBitrate = "800k",
    [string]$AudioBitrate = "128k"
)

$ErrorActionPreference = "Stop"

$ffmpeg = Get-Command ffmpeg -ErrorAction SilentlyContinue
if (-not $ffmpeg) {
    throw "ffmpeg not found in PATH! Install ffmpeg (e.g. 'winget install Gyan.FFmpeg') and re-run."
}

New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null

$files = Get-ChildItem -Path $InputDir -File | Where-Object {
    $_.Extension -match '^\.(smk|san)$'
}

if ($files.Count -eq 0) {
    Write-Warning "No .smk or .san files found in $InputDir"
    exit 0
}

Write-Host "Converting $($files.Count) cutscene(s) to PS Vita hardware-accelerated MP4..."
$sanExtractor = Join-Path $PSScriptRoot "san_extract_wav.exe"
$i = 0
foreach ($f in $files) {
    $i++
    $outFile = Join-Path $OutputDir ($f.BaseName + ".mp4")
    Write-Host "[$i/$($files.Count)] $($f.Name) -> $($f.BaseName).mp4"

    # PS Vita SceAvPlayer requirements:
    #  - H.264 Baseline/Main <= Level 3.1, yuv420p
    #  - Width and height divisible by 16
    #  - AAC-LC stereo @ 44.1 kHz
    #  - +faststart places moov atom at start of file for instant (<0.3s) playback
    # Note: FFmpeg's sanm demuxer skips LucasArts Smush (.san) IACT audio tracks,
    # so for .san files we extract audio via san_extract_wav.exe (libsmusher) and mux it in.
    $tmpWav = $null
    if ($f.Extension -ieq ".san" -and (Test-Path $sanExtractor)) {
        $tmpWav = Join-Path $OutputDir ($f.BaseName + ".tmp.wav")
        & $sanExtractor $f.FullName $tmpWav
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path $tmpWav)) {
            $tmpWav = $null
        }
    }

    if ($tmpWav) {
        & ffmpeg -y -loglevel error -i $f.FullName -i $tmpWav `
            -map 0:v:0 -map 1:a:0 `
            -vf "scale=trunc(iw/16)*16:trunc(ih/16)*16" `
            -c:v libx264 -profile:v baseline -level 3.1 -pix_fmt yuv420p -b:v $VideoBitrate `
            -c:a aac -ar 44100 -ac 2 -b:a $AudioBitrate `
            -shortest `
            -movflags +faststart `
            $outFile
        Remove-Item -Force -ErrorAction SilentlyContinue $tmpWav
    } else {
        & ffmpeg -y -loglevel error -i $f.FullName `
            -vf "scale=trunc(iw/16)*16:trunc(ih/16)*16" `
            -c:v libx264 -profile:v baseline -level 3.1 -pix_fmt yuv420p -b:v $VideoBitrate `
            -c:a aac -ar 44100 -ac 2 -b:a $AudioBitrate `
            -shortest `
            -movflags +faststart `
            $outFile
    }

    if ($LASTEXITCODE -ne 0) {
        Write-Warning "Failed to convert $($f.Name) (exit $LASTEXITCODE)"
    }
}

Write-Host "Done! Copy the generated .mp4 files into ux0:data/openjkdf2/resource/video/ (or openjkmots/resource/video/)."

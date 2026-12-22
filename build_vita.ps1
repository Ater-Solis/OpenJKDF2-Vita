param(
    [ValidateSet("all", "df2", "mots")]
    [string]$Target = "all"
)

$ErrorActionPreference = "Stop"

if (-not $env:VITASDK) {
    throw "VITASDK environment variable is not set."
}

$toolchain = Join-Path $env:VITASDK "share\vita.toolchain.cmake"
$env:OPENJKDF2_RELEASE_COMMIT = (git log -1 --format="%H")
$env:OPENJKDF2_RELEASE_COMMIT_SHORT = (git rev-parse --short=8 HEAD)

function Build-VitaVariant {
    param([string]$BuildDir, [string]$MotsFlag)
    Write-Host "=== Configuring $BuildDir (VITA_MOTS_BUILD=$MotsFlag) ==="
    cmake -S . -B $BuildDir -G Ninja `
        "-DCMAKE_TOOLCHAIN_FILE=$toolchain" `
        -DPLAT_VITA=TRUE `
        "-DVITA_MOTS_BUILD=$MotsFlag" `
        -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed for $BuildDir" }

    Write-Host "=== Building $BuildDir ==="
    cmake --build $BuildDir -j
    if ($LASTEXITCODE -ne 0) { throw "Build failed for $BuildDir" }
}

if ($Target -eq "all" -or $Target -eq "df2") {
    Build-VitaVariant -BuildDir "build_vita_df2" -MotsFlag "OFF"
}
if ($Target -eq "all" -or $Target -eq "mots") {
    Build-VitaVariant -BuildDir "build_vita_mots" -MotsFlag "ON"
}

Write-Host "=== Done! ==="

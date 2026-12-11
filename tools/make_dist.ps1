# Copies your own build of Trials.exe and the files it needs into dist\TrialsHD\, a folder to
# play from. The result contains code derived from the game: it is for your own use only,
# do not share it. Game files are not copied; set game_path in userdata\settings.ini (or put
# the game in dist\TrialsHD\game). An existing dist\TrialsHD\userdata (saves) is kept.
param([string]$Out = "")
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Out) { $Out = Join-Path $root "dist\TrialsHD" }
$build = Join-Path $root "build"
$files = "Trials.exe", "Trials.pdb", "avcodec-62.dll", "avutil-60.dll", "swresample-6.dll"
foreach ($f in $files) {
    if (-not (Test-Path (Join-Path $build $f))) { throw "missing build\$f - build the Trials target first (SETUP.md)" }
}
New-Item -ItemType Directory -Force $Out | Out-Null
foreach ($f in $files) { Copy-Item (Join-Path $build $f) $Out -Force }
Copy-Item (Join-Path $root "SETUP.md") $Out -Force
$game = Join-Path $root "game"
if ((Test-Path (Join-Path $game "default.xex")) -and -not (Test-Path (Join-Path $Out "game"))) {
    $settings = Join-Path $Out "userdata\settings.ini"
    if (-not (Test-Path $settings)) {
        New-Item -ItemType Directory -Force (Split-Path $settings) | Out-Null
        "game_path = $game" | Set-Content $settings
        "Set game_path to $game (the full defaults are added on first run)"
    }
}
"Copied to $Out (Trials.pdb is kept so crash reports name functions)"

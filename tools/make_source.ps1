# Packs the project's own files into dist\trials-recomp-src.zip: the runtime, tools, tests,
# config templates, patch and docs. Nothing derived from the game is included: no game/,
# ppc/ (generated code), build/, work/, userdata or generated config. XenonRecomp is not
# included either; SETUP.md clones it and applies tools\recomp_patches\xenonrecomp.patch.
param([string]$Out = "")
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Out) { $Out = Join-Path $root "dist\trials-recomp-src.zip" }
$include = @(
    "CMakeLists.txt", "regen.sh", "README.md", "SETUP.md", "PLAN.md", "LICENSE",
    "config\Trials.toml.in", "config\switch_hints.txt", "config\leaf_functions.txt",
    "runtime", "tools", "tests\insn\gen_tests.py", "tests\insn\runner.cpp", "tests\insn\run.bat"
)
$stage = Join-Path ([IO.Path]::GetTempPath()) ("trials-src-" + [guid]::NewGuid())
$top = Join-Path $stage "trials-recomp"
foreach ($rel in $include) {
    $src = Join-Path $root $rel
    if (-not (Test-Path $src)) { throw "missing $rel" }
    $dst = Join-Path $top $rel
    New-Item -ItemType Directory -Force (Split-Path $dst) | Out-Null
    if (Test-Path $src -PathType Container) {
        Copy-Item $src $dst -Recurse -Force
    } else { Copy-Item $src $dst -Force }
}
# Drop caches, local build output and anything that is not source.
Get-ChildItem $top -Recurse -Force -Include "__pycache__", "*.pyc", "*.obj", "*.exe", "*.pdb", "*.log", "build" |
    Remove-Item -Recurse -Force
New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
if (Test-Path $Out) { Remove-Item $Out -Force }
# Entries are written one by one with '/' separators: Compress-Archive and ZipFile in
# Windows PowerShell 5 write '\', which other unzip tools mishandle.
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$zip = [IO.Compression.ZipFile]::Open($Out, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($f in Get-ChildItem $top -Recurse -File) {
        $name = "trials-recomp/" + $f.FullName.Substring($top.Length + 1).Replace('\', '/')
        [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $f.FullName, $name, [IO.Compression.CompressionLevel]::Optimal)
    }
} finally { $zip.Dispose() }
$n = (Get-ChildItem $top -Recurse -File).Count
Remove-Item $stage -Recurse -Force
"Wrote $Out ($n files)"

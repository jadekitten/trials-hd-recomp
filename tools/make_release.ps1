# Builds the installer release zip: dist\TrialsHD-Installer-<version>.zip
#
# One folder, TrialsHD-Installer, with:
#   - the project at the committed HEAD (git archive: runtime, tools, installer, docs)
#   - XenonRecomp at the tested commit with its submodules, the Trials patch already applied
#     (marked by XenonRecomp\TRIALS_BUNDLED.txt, which the installer looks for)
#   - the FFmpeg LGPL shared build the project links against
#   - THIRD-PARTY-NOTICES.txt and READ-ME-FIRST.txt
# Nothing from the game is included: no game files, no generated ppc/ code, no build output.
# The build tools (Visual Studio Build Tools, Git, Python) are not redistributable or too
# large; the installer installs them through winget instead.
param(
    [string]$Version = "v0.1.0",
    [string]$Out = "",
    [switch]$AllowDirty     # build from HEAD even if the working tree has uncommitted changes
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Out) { $Out = Join-Path $root "dist\TrialsHD-Installer-$Version.zip" }
$xrSrc = Join-Path $root "XenonRecomp"
$xrCommit = "ddd128b"
$ffName = "ffmpeg-n8.1-latest-win64-lgpl-shared-8.1"
$ffSrc = Join-Path $root "thirdparty\ffmpeg\$ffName"
$patch = Join-Path $root "tools\recomp_patches\xenonrecomp.patch"

function Invoke-Git { & git @args; if ($LASTEXITCODE) { throw "git $args failed ($LASTEXITCODE)" } }

$dirty = Invoke-Git -C $root status --porcelain --untracked-files=no
if ($dirty -and -not $AllowDirty) { throw "Uncommitted changes in the project; commit them first (or pass -AllowDirty):`n$($dirty -join "`n")" }
if (-not (Test-Path (Join-Path $ffSrc "lib\avcodec.lib"))) { throw "FFmpeg not found at $ffSrc (see SETUP.md)" }
if (-not (Test-Path (Join-Path $xrSrc ".git"))) { throw "XenonRecomp checkout not found at $xrSrc (see SETUP.md)" }

$stage = Join-Path ([IO.Path]::GetTempPath()) ("trials-release-" + [guid]::NewGuid())
$top = Join-Path $stage "TrialsHD-Installer"
New-Item -ItemType Directory -Force $top | Out-Null
try {
    # Exports a commit of a repository into a folder.
    function Export-Git([string]$repo, [string]$rev, [string]$to) {
        New-Item -ItemType Directory -Force $to | Out-Null
        $tar = Join-Path $stage "export.tar"
        Invoke-Git -C $repo archive --format=tar -o $tar $rev
        & tar.exe -xf $tar -C $to
        if ($LASTEXITCODE) { throw "tar failed for $repo" }
        Remove-Item $tar -Force
    }

    # 1. The project at HEAD.
    $head = (Invoke-Git -C $root rev-parse --short HEAD).Trim()
    Export-Git $root HEAD $top
    "project $head"

    # 2. XenonRecomp and its submodules at their recorded commits, then the Trials patch.
    $xr = Join-Path $top "XenonRecomp"
    Export-Git $xrSrc $xrCommit $xr
    foreach ($line in (Invoke-Git -C $xrSrc submodule status --recursive)) {
        if ($line -notmatch '^[ +\-U]?([0-9a-f]{40}) (\S+)') { throw "unexpected submodule line: $line" }
        $sha = $Matches[1]; $path = $Matches[2]
        Export-Git (Join-Path $xrSrc $path) $sha (Join-Path $xr $path)
        "  submodule $path $($sha.Substring(0, 10))"
    }
    Push-Location $xr
    try { Invoke-Git apply --whitespace=nowarn $patch } finally { Pop-Location }
    # The patched files must match the tested local checkout.
    foreach ($f in "XenonRecomp\CMakeLists.txt", "XenonRecomp\main.cpp", "XenonRecomp\recompiler.cpp",
                   "XenonUtils\ppc_context.h", "XenonRecomp\insn_tests.cpp", "XenonRecomp\insn_tests.h") {
        $a = (Get-FileHash (Join-Path $xr $f)).Hash
        $b = (Get-FileHash (Join-Path $xrSrc $f)).Hash
        if ($a -ne $b) {
            # Allow line-ending differences only.
            $ta = [IO.File]::ReadAllText((Join-Path $xr $f)).Replace("`r`n", "`n")
            $tb = [IO.File]::ReadAllText((Join-Path $xrSrc $f)).Replace("`r`n", "`n")
            if ($ta -ne $tb) { throw "patched $f differs from the local XenonRecomp" }
        }
    }
    Set-Content -LiteralPath (Join-Path $xr "TRIALS_BUNDLED.txt") -Encoding ASCII -Value @(
        "XenonRecomp (https://github.com/hedge-dev/XenonRecomp) at commit $xrCommit with its submodules,",
        "with tools\recomp_patches\xenonrecomp.patch from the Trials HD project already applied.",
        "The Trials HD installer uses this folder instead of cloning XenonRecomp.")
    "XenonRecomp $xrCommit patched"

    # 3. FFmpeg.
    $ffDst = Join-Path $top "thirdparty\ffmpeg\$ffName"
    New-Item -ItemType Directory -Force (Split-Path $ffDst) | Out-Null
    Copy-Item $ffSrc $ffDst -Recurse
    $ffVer = (& (Join-Path $ffSrc "bin\ffmpeg.exe") -version 2>&1 | Select-Object -First 1)
    "FFmpeg: $ffVer"

    # 4. Notices and a short read-me.
    Set-Content -LiteralPath (Join-Path $top "READ-ME-FIRST.txt") -Encoding ASCII -Value @(
        "Trials HD for Windows (static recompilation), installer release $Version",
        "",
        "1. Unzip this folder somewhere with a short path and no spaces, for example C:\Games\TrialsHD-Installer.",
        "2. Double-click Install.bat.",
        "3. If tools are missing, press 'Install missing tools' (or use the Get it links), then 'Check again'.",
        "4. Choose your Trials HD package (and DLC packs) and the folder to install to, then press Install.",
        "",
        "You need your own copy of Trials HD for Xbox 360 (the XBLA package, title 5841095A).",
        "No game files are included or downloaded: the game is translated and compiled on your PC.",
        "The first build takes 15 to 30 minutes.",
        "",
        "Unofficial fan project, not affiliated with RedLynx, Ubisoft or Microsoft.",
        "More: README.md, SETUP.md and https://github.com/jadekitten/trials-hd-recomp")
    Set-Content -LiteralPath (Join-Path $top "THIRD-PARTY-NOTICES.txt") -Encoding ASCII -Value @(
        "Third-party software included in this release",
        "==============================================",
        "",
        "The Trials HD for Windows project itself is MIT licensed (LICENSE). It does not include",
        "any part of the game. The folders below keep their own licenses.",
        "",
        "XenonRecomp\  (source code)",
        "  XenonRecomp, https://github.com/hedge-dev/XenonRecomp, commit $xrCommit, MIT License",
        "  (XenonRecomp\LICENSE.md). Modified by tools\recomp_patches\xenonrecomp.patch.",
        "  Included libraries, each with its license file in its folder:",
        "    thirdparty\fmt           {fmt}, MIT License",
        "    thirdparty\libmspack     libmspack, GNU LGPL 2.1 (COPYING.LIB)",
        "    thirdparty\simde         SIMD Everywhere, MIT License",
        "    thirdparty\tiny-AES-c    tiny-AES-c, The Unlicense (public domain)",
        "    thirdparty\tomlplusplus  toml++, MIT License",
        "    thirdparty\xxHash        xxHash, BSD 2-Clause License",
        "    thirdparty\TinySHA1      TinySHA1, ISC-style license (see the file header)",
        "    thirdparty\disasm        PowerPC disassembler from GNU binutils, GNU GPL (see the file headers)",
        "",
        "thirdparty\ffmpeg\$ffName\  (prebuilt libraries)",
        "  FFmpeg, https://ffmpeg.org, GNU LGPL 2.1 or later (LICENSE.txt in that folder).",
        "  Build: $ffVer",
        "  Built by the BtbN/FFmpeg-Builds project (https://github.com/BtbN/FFmpeg-Builds), 'lgpl-shared'",
        "  variant. Source code: https://github.com/FFmpeg/FFmpeg (release/8.1 branch, tag n8.1.4 and",
        "  the commit in the version above) and the build scripts at the BtbN link.",
        "  The game links to the FFmpeg DLLs dynamically; they can be replaced with any compatible build.")

    # 5. Zip with '/' separators (Compress-Archive in Windows PowerShell 5 writes '\').
    New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
    if (Test-Path $Out) { Remove-Item $Out -Force }
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::Open($Out, [IO.Compression.ZipArchiveMode]::Create)
    $n = 0
    try {
        foreach ($f in Get-ChildItem $top -Recurse -File -Force) {
            $name = "TrialsHD-Installer/" + $f.FullName.Substring($top.Length + 1).Replace('\', '/')
            [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $f.FullName, $name, [IO.Compression.CompressionLevel]::Optimal)
            $n++
        }
    } finally { $zip.Dispose() }
    "Wrote $Out ($n files, $([Math]::Round((Get-Item $Out).Length / 1MB)) MB)"
} finally {
    Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
}

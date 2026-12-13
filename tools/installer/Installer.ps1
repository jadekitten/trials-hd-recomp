# Trials HD installer (started by Install.bat in the project folder).
#
# A window that checks the build tools, finds your Trials HD package and DLC, then gets the
# recompiler and FFmpeg, unpacks and translates the game, compiles it and installs it with
# shortcuts. Each step is skipped when its result is already there, so the installer can be
# run again after an update or a failure.
#
# Unattended use: Install.bat -Auto -Package <game package> -Dest <folder> [-ExitWhenDone]
#
# Missing build tools can be installed from the first page ("Install missing tools"): Visual
# Studio Build Tools (with clang-cl and CMake), Git for Windows and Python come from their
# official sources through winget, or the Visual Studio Installer adds missing components.
# In a release zip, XenonRecomp (patched) and FFmpeg are already included.
param(
    [string]$Package = "",
    [string]$Dest = "",
    [switch]$Auto,              # start installing at once (needs -Package; -Dest optional)
    [switch]$ExitWhenDone,      # close the window when finished; exit code 0 or 1
    [switch]$NoShortcuts,       # with -Auto: no desktop or Start menu shortcuts
    [string]$ShortcutDir = "",  # testing: put shortcuts here instead of the desktop/Start menu
    [string]$SnapDir = "",      # testing: save a PNG of the window on every page change
    [string]$PretendMissing = "", # testing: treat these tools as missing (vs,clang,cmake,git,python)
    [switch]$ToolsDryRun,       # testing: "Install missing tools" logs its commands instead of running them
    [string]$XenonRecompUrl = "https://github.com/hedge-dev/XenonRecomp.git",
    [string]$FfmpegUrl = "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip"
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName PresentationFramework, PresentationCore, WindowsBase, System.Windows.Forms
trap {
    # The console is hidden (Install.bat), so show startup errors in a message box.
    [void][System.Windows.MessageBox]::Show("The installer could not start:`n`n$($_.Exception.Message)`n`n$($_.InvocationInfo.PositionMessage)", "Trials HD Installer", "OK", "Error")
    exit 1
}

$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$script:exitCode = 0

# ---------------------------------------------------------------------------------------
# Packages, requirements
# ---------------------------------------------------------------------------------------

# Reads an STFS package header: magic, title id, content type and display name.
function Read-Package([string]$path) {
    if (-not $path -or -not (Test-Path -LiteralPath $path -PathType Leaf)) { return $null }
    try {
        $fs = [IO.File]::OpenRead($path)
        try { $buf = New-Object byte[] 0x600; $n = $fs.Read($buf, 0, $buf.Length); $size = $fs.Length }
        finally { $fs.Dispose() }
    } catch { return $null }
    if ($n -lt 0x500) { return $null }
    $magic = [Text.Encoding]::ASCII.GetString($buf, 0, 4)
    if ($magic -ne "LIVE" -and $magic -ne "PIRS" -and $magic -ne "CON ") { return $null }
    $title = "{0:X2}{1:X2}{2:X2}{3:X2}" -f $buf[0x360], $buf[0x361], $buf[0x362], $buf[0x363]
    $type = "{0:X2}{1:X2}{2:X2}{3:X2}" -f $buf[0x344], $buf[0x345], $buf[0x346], $buf[0x347]
    $name = [Text.Encoding]::BigEndianUnicode.GetString($buf, 0x411, 0x80).Split([char]0)[0].Trim()
    [pscustomobject]@{ Path = $path; Title = $title; Type = $type; Name = $name; Size = $size }
}

# Looks for 5841095A folders next to the project (and one level into sibling folders).
function Find-Packages([string[]]$bases) {
    $dirs = New-Object Collections.Generic.List[string]
    foreach ($b in $bases) {
        if (-not $b -or -not (Test-Path -LiteralPath $b)) { continue }
        $d = Join-Path $b "5841095A"
        if (Test-Path -LiteralPath $d) { $dirs.Add($d) }
        foreach ($sub in (Get-ChildItem -LiteralPath $b -Directory -ErrorAction SilentlyContinue)) {
            $d = Join-Path $sub.FullName "5841095A"
            if (Test-Path -LiteralPath $d) { $dirs.Add($d) }
        }
    }
    $found = @()
    foreach ($d in ($dirs | Select-Object -Unique)) {
        foreach ($kind in "000D0000", "00000002") {
            $k = Join-Path $d $kind
            if (-not (Test-Path -LiteralPath $k)) { continue }
            foreach ($f in (Get-ChildItem -LiteralPath $k -File -ErrorAction SilentlyContinue)) {
                $p = Read-Package $f.FullName
                if ($p -and $p.Title -eq "5841095A") { $found += $p }
            }
        }
    }
    $found
}

function Format-Size([double]$bytes) {
    if ($bytes -ge 1TB) { return "{0:N1} TB" -f ($bytes / 1TB) }
    if ($bytes -ge 1GB) { return "{0:N1} GB" -f ($bytes / 1GB) }
    if ($bytes -ge 1MB) { return "{0:N0} MB" -f ($bytes / 1MB) }
    return "{0:N0} KB" -f ($bytes / 1KB)
}

function Get-FreeSpace([string]$path) {
    try {
        $full = [IO.Path]::GetFullPath($path)
        return (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($full))).AvailableFreeSpace
    } catch { return -1 }
}

$script:tools = @{}
$script:fixes = @()     # tools the installer can install itself: Name, Exe, Args, Elevate
$pretend = @("$PretendMissing".ToLower().Split(",", [StringSplitOptions]::RemoveEmptyEntries) | ForEach-Object { $_.Trim() })

# Adds PATH entries that installers wrote to the registry since this window opened.
function Update-PathFromRegistry {
    $have = @($env:PATH.Split(";") | Where-Object { $_ } | ForEach-Object { $_.TrimEnd("\") })
    foreach ($scope in "Machine", "User") {
        $v = [Environment]::GetEnvironmentVariable("Path", $scope)
        if (-not $v) { continue }
        foreach ($e in $v.Split(";")) {
            $x = [Environment]::ExpandEnvironmentVariables($e).TrimEnd("\")
            if ($x -and ($have -notcontains $x)) { $env:PATH = "$env:PATH;$x"; $have += $x }
        }
    }
}

function New-WingetFix([string]$name, [string]$id, [string]$override) {
    $a = "install --id $id -e --source winget --accept-package-agreements --accept-source-agreements --silent"
    if ($override) { $a += " --override `"$override`"" }
    [pscustomobject]@{ Name = $name; Exe = "winget.exe"; Args = $a; Elevate = $false }
}

# Each requirement: Name, State (ok / warn / bad), Detail, Url (where to get it).
function Get-Requirements {
    $list = @()
    $t = @{}
    $fixes = @()
    $winget = [bool](Get-Command winget.exe -ErrorAction SilentlyContinue)

    $list += [pscustomobject]@{ Name = "64-bit Windows 10 or 11"
        State = $(if ([Environment]::Is64BitOperatingSystem) { "ok" } else { "bad" })
        Detail = [Environment]::OSVersion.VersionString; Url = "" }

    $avx2 = $false
    try {
        if (-not ("TrialsInstaller.K32" -as [type])) {
            Add-Type -Namespace TrialsInstaller -Name K32 -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint f);'
        }
        $avx2 = [TrialsInstaller.K32]::IsProcessorFeaturePresent(40)
    } catch { }
    $cpu = (Get-CimInstance Win32_Processor -ErrorAction SilentlyContinue | Select-Object -First 1).Name
    $list += [pscustomobject]@{ Name = "CPU with AVX2"
        State = $(if ($avx2) { "ok" } else { "warn" })
        Detail = $(if ($avx2) { "$cpu".Trim() } else { "Could not confirm AVX2 on $("$cpu".Trim()). Intel Haswell / AMD Zen or newer is needed." })
        Url = "" }

    $vs = $null
    $vsInstaller = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer"
    $vswhere = Join-Path $vsInstaller "vswhere.exe"
    if ((Test-Path $vswhere) -and ($pretend -notcontains "vs")) {
        $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null | Select-Object -First 1
    }
    if ($vs -and (Test-Path (Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"))) {
        $t.VcVars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"
        $list += [pscustomobject]@{ Name = "Visual Studio with C++"; State = "ok"; Detail = $vs; Url = "" }
    } else {
        $vs = $null
        $list += [pscustomobject]@{ Name = "Visual Studio with C++"; State = "bad"
            Detail = "Visual Studio 2022 Build Tools (free) with the C++ tools, clang-cl and CMake."
            Url = "https://visualstudio.microsoft.com/downloads/#build-tools-for-visual-studio-2022" }
        if ($winget) {
            $fixes += New-WingetFix "Visual Studio 2022 Build Tools (C++, clang-cl, CMake)" "Microsoft.VisualStudio.2022.BuildTools" `
                "--wait --passive --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --add Microsoft.VisualStudio.Component.VC.Llvm.Clang --add Microsoft.VisualStudio.Component.VC.CMake.Project"
        }
    }
    $vsAdd = @()

    $clang = $null
    if ($pretend -notcontains "clang") {
        foreach ($c in @("$env:ProgramFiles\LLVM\bin\clang-cl.exe", $(if ($vs) { Join-Path $vs "VC\Tools\Llvm\x64\bin\clang-cl.exe" }))) {
            if ($c -and (Test-Path $c)) { $clang = $c; break }
        }
    }
    if ($clang) {
        $t.ClangDir = Split-Path $clang
        $list += [pscustomobject]@{ Name = "Clang (clang-cl)"; State = "ok"; Detail = $clang; Url = "" }
    } else {
        $list += [pscustomobject]@{ Name = "Clang (clang-cl)"; State = "bad"
            Detail = "Add 'C++ Clang tools for Windows' in the Visual Studio Installer, or install LLVM."
            Url = "https://learn.microsoft.com/cpp/build/clang-support-msbuild" }
        if ($vs) { $vsAdd += "Microsoft.VisualStudio.Component.VC.Llvm.Clang" }
    }

    $cmake = $null
    if ($pretend -notcontains "cmake") {
        if ($vs) {
            $c = Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
            if (Test-Path $c) { $cmake = $c }
        }
        if (-not $cmake) { $g = Get-Command cmake.exe -ErrorAction SilentlyContinue; if ($g) { $cmake = $g.Source } }
    }
    $list += [pscustomobject]@{ Name = "CMake and Ninja"
        State = $(if ($cmake) { "ok" } else { "bad" })
        Detail = $(if ($cmake -and $vs -and $cmake.StartsWith($vs)) { "Included with Visual Studio" } elseif ($cmake) { $cmake } else { "Add 'C++ CMake tools for Windows' in the Visual Studio Installer." })
        Url = $(if ($cmake) { "" } else { "https://learn.microsoft.com/cpp/build/cmake-projects-in-visual-studio" }) }
    if (-not $cmake -and $vs) { $vsAdd += "Microsoft.VisualStudio.Component.VC.CMake.Project" }

    if ($vsAdd.Count -and (Test-Path (Join-Path $vsInstaller "setup.exe"))) {
        $a = "modify --installPath `"$vs`" --passive --norestart"
        foreach ($c in $vsAdd) { $a += " --add $c" }
        $fixes += [pscustomobject]@{ Name = "Missing Visual Studio components (clang-cl / CMake)"
            Exe = (Join-Path $vsInstaller "setup.exe"); Args = $a; Elevate = $true }
    }

    $gitExe = $null; $bash = $null
    if ($pretend -notcontains "git") {
        $g = Get-Command git.exe -ErrorAction SilentlyContinue
        if ($g) { $gitExe = $g.Source } elseif (Test-Path "$env:ProgramFiles\Git\cmd\git.exe") { $gitExe = "$env:ProgramFiles\Git\cmd\git.exe" }
    }
    if ($gitExe) {
        $gd = Split-Path $gitExe
        foreach ($c in @((Join-Path $gd "..\bin\bash.exe"), (Join-Path $gd "..\..\bin\bash.exe"), "$env:ProgramFiles\Git\bin\bash.exe")) {
            if (Test-Path $c) { $bash = (Resolve-Path $c).Path; break }
        }
    }
    if ($gitExe -and $bash) {
        $t.Git = $gitExe; $t.Bash = $bash
        $list += [pscustomobject]@{ Name = "Git for Windows (Git Bash)"; State = "ok"; Detail = $gitExe; Url = "" }
    } else {
        $list += [pscustomobject]@{ Name = "Git for Windows (Git Bash)"; State = "bad"
            Detail = "Install Git for Windows; it includes Git Bash."; Url = "https://git-scm.com/download/win" }
        if ($winget) { $fixes += New-WingetFix "Git for Windows" "Git.Git" "" }
    }

    $py = $null; $pyVer = ""
    if ($pretend -notcontains "python") {
        $cands = @(Get-Command python.exe -All -ErrorAction SilentlyContinue | ForEach-Object { $_.Source })
        $cands += @(Get-ChildItem "$env:LOCALAPPDATA\Programs\Python\Python3*\python.exe", "$env:ProgramFiles\Python3*\python.exe" -ErrorAction SilentlyContinue |
            Sort-Object FullName -Descending | ForEach-Object { $_.FullName })
        foreach ($cand in $cands) {
            if ($cand -like "*\WindowsApps\*") { continue }
            try {
                $v = & $cand -c "import sys; print('%d.%d.%d' % sys.version_info[:3])" 2>$null
                if ($LASTEXITCODE -eq 0 -and "$v" -match '^3\.') { $py = $cand; $pyVer = "$v".Trim(); break }
            } catch { }
        }
    }
    if ($py) {
        $t.Python = $py
        $list += [pscustomobject]@{ Name = "Python 3"; State = "ok"; Detail = "$pyVer  $py"; Url = "" }
    } else {
        $list += [pscustomobject]@{ Name = "Python 3"; State = "bad"
            Detail = "Install Python 3 and tick 'Add python.exe to PATH'."; Url = "https://www.python.org/downloads/windows/" }
        if ($winget) { $fixes += New-WingetFix "Python 3.12" "Python.Python.3.12" "/quiet InstallAllUsers=0 PrependPath=1 Include_test=0" }
    }

    $need = 3GB
    if (Test-Path (Join-Path $root "build\Trials.exe")) { $need = 0.5GB }
    $free = Get-FreeSpace $root
    $list += [pscustomobject]@{ Name = "Disk space for the build"
        State = $(if ($free -lt 0) { "warn" } elseif ($free -ge $need) { "ok" } else { "bad" })
        Detail = "$(Format-Size $free) free on $([IO.Path]::GetPathRoot($root)) (about $(Format-Size $need) needed)"; Url = "" }

    if ($root -match ' ') {
        $list += [pscustomobject]@{ Name = "Project folder path"; State = "warn"
            Detail = "The path has spaces ($root). If the build fails, move the folder to a path without spaces."; Url = "" }
    }
    $script:tools = $t
    $script:fixes = $fixes
    $list
}

# ---------------------------------------------------------------------------------------
# Window
# ---------------------------------------------------------------------------------------

[xml]$xaml = @'
<Window xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
        Title="Trials HD Installer" Width="1000" Height="720" WindowStyle="None" AllowsTransparency="True"
        Background="Transparent" ResizeMode="CanMinimize" WindowStartupLocation="CenterScreen"
        FontFamily="Segoe UI" FontSize="14" Foreground="#E8EAED" UseLayoutRounding="True"
        TextOptions.TextFormattingMode="Display" SnapsToDevicePixels="True">
  <Window.Resources>
    <SolidColorBrush x:Key="Bg" Color="#111318"/>
    <SolidColorBrush x:Key="Card" Color="#1A1D24"/>
    <SolidColorBrush x:Key="Line" Color="#2A2F39"/>
    <SolidColorBrush x:Key="Sub" Color="#98A1AE"/>
    <SolidColorBrush x:Key="Good" Color="#3DDC84"/>
    <LinearGradientBrush x:Key="Accent" StartPoint="0,0" EndPoint="1,1">
      <GradientStop Color="#FFB020" Offset="0"/>
      <GradientStop Color="#FF4F1F" Offset="1"/>
    </LinearGradientBrush>
    <SolidColorBrush x:Key="AccentSolid" Color="#FF7A1F"/>

    <Style x:Key="Btn" TargetType="Button">
      <Setter Property="Foreground" Value="#E8EAED"/>
      <Setter Property="Background" Value="#242832"/>
      <Setter Property="BorderBrush" Value="#333946"/>
      <Setter Property="Padding" Value="18,8"/>
      <Setter Property="Cursor" Value="Hand"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="Button">
            <Border x:Name="b" Background="{TemplateBinding Background}" BorderBrush="{TemplateBinding BorderBrush}"
                    BorderThickness="1" CornerRadius="8" Padding="{TemplateBinding Padding}">
              <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/>
            </Border>
            <ControlTemplate.Triggers>
              <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="b" Property="Background" Value="#2E3340"/></Trigger>
              <Trigger Property="IsPressed" Value="True"><Setter TargetName="b" Property="Background" Value="#383E4C"/></Trigger>
              <Trigger Property="IsEnabled" Value="False"><Setter TargetName="b" Property="Opacity" Value="0.35"/></Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>

    <Style x:Key="Primary" TargetType="Button">
      <Setter Property="Foreground" Value="White"/>
      <Setter Property="FontWeight" Value="SemiBold"/>
      <Setter Property="Padding" Value="26,9"/>
      <Setter Property="Cursor" Value="Hand"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="Button">
            <Border x:Name="b" Background="{StaticResource Accent}" CornerRadius="8" Padding="{TemplateBinding Padding}">
              <Border.Effect><DropShadowEffect Color="#FF5A1F" BlurRadius="18" ShadowDepth="0" Opacity="0.35"/></Border.Effect>
              <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/>
            </Border>
            <ControlTemplate.Triggers>
              <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="b" Property="Opacity" Value="0.88"/></Trigger>
              <Trigger Property="IsPressed" Value="True"><Setter TargetName="b" Property="Opacity" Value="0.75"/></Trigger>
              <Trigger Property="IsEnabled" Value="False">
                <Setter TargetName="b" Property="Opacity" Value="0.3"/>
                <Setter TargetName="b" Property="Effect" Value="{x:Null}"/>
              </Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>

    <Style x:Key="Link" TargetType="Button">
      <Setter Property="Foreground" Value="{StaticResource AccentSolid}"/>
      <Setter Property="Cursor" Value="Hand"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="Button">
            <TextBlock x:Name="t" Text="{TemplateBinding Content}" Foreground="{TemplateBinding Foreground}"/>
            <ControlTemplate.Triggers>
              <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="t" Property="TextDecorations" Value="Underline"/></Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>

    <Style x:Key="Chrome" TargetType="Button">
      <Setter Property="Width" Value="46"/>
      <Setter Property="Height" Value="34"/>
      <Setter Property="Foreground" Value="#B8C0CC"/>
      <Setter Property="FontFamily" Value="Segoe MDL2 Assets"/>
      <Setter Property="FontSize" Value="10"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="Button">
            <Border x:Name="b" Background="Transparent" CornerRadius="6">
              <ContentPresenter HorizontalAlignment="Center" VerticalAlignment="Center"/>
            </Border>
            <ControlTemplate.Triggers>
              <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="b" Property="Background" Value="#262B35"/></Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>

    <Style TargetType="CheckBox">
      <Setter Property="Foreground" Value="#E8EAED"/>
      <Setter Property="Cursor" Value="Hand"/>
      <Setter Property="Margin" Value="0,5"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="CheckBox">
            <StackPanel Orientation="Horizontal" Background="Transparent">
              <Border x:Name="box" Width="20" Height="20" CornerRadius="5" BorderThickness="1.5"
                      BorderBrush="#4A5161" Background="#14171D" VerticalAlignment="Center">
                <TextBlock x:Name="mark" Text="&#xE73E;" FontFamily="Segoe MDL2 Assets" FontSize="12"
                           Foreground="White" HorizontalAlignment="Center" VerticalAlignment="Center" Visibility="Collapsed"/>
              </Border>
              <ContentPresenter Margin="10,0,0,0" VerticalAlignment="Center"/>
            </StackPanel>
            <ControlTemplate.Triggers>
              <Trigger Property="IsChecked" Value="True">
                <Setter TargetName="box" Property="Background" Value="{StaticResource Accent}"/>
                <Setter TargetName="box" Property="BorderBrush" Value="Transparent"/>
                <Setter TargetName="mark" Property="Visibility" Value="Visible"/>
              </Trigger>
              <Trigger Property="IsMouseOver" Value="True"><Setter TargetName="box" Property="BorderBrush" Value="#FF8A2A"/></Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>

    <Style x:Key="Field" TargetType="TextBox">
      <Setter Property="Foreground" Value="#E8EAED"/>
      <Setter Property="CaretBrush" Value="#E8EAED"/>
      <Setter Property="SelectionBrush" Value="#FF7A1F"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="TextBox">
            <Border x:Name="b" Background="#12151A" BorderBrush="#2E3440" BorderThickness="1" CornerRadius="8" Padding="10,8">
              <ScrollViewer x:Name="PART_ContentHost" VerticalAlignment="Center"/>
            </Border>
            <ControlTemplate.Triggers>
              <Trigger Property="IsKeyboardFocused" Value="True"><Setter TargetName="b" Property="BorderBrush" Value="#FF7A1F"/></Trigger>
            </ControlTemplate.Triggers>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>

    <Style TargetType="ScrollBar">
      <Setter Property="Width" Value="10"/>
      <Setter Property="MinWidth" Value="10"/>
      <Setter Property="Template">
        <Setter.Value>
          <ControlTemplate TargetType="ScrollBar">
            <Track x:Name="PART_Track" IsDirectionReversed="True">
              <Track.Thumb>
                <Thumb>
                  <Thumb.Template>
                    <ControlTemplate TargetType="Thumb"><Border Background="#3A404D" CornerRadius="4" Margin="2"/></ControlTemplate>
                  </Thumb.Template>
                </Thumb>
              </Track.Thumb>
            </Track>
          </ControlTemplate>
        </Setter.Value>
      </Setter>
    </Style>

    <Style x:Key="CardBorder" TargetType="Border">
      <Setter Property="Background" Value="{StaticResource Card}"/>
      <Setter Property="BorderBrush" Value="{StaticResource Line}"/>
      <Setter Property="BorderThickness" Value="1"/>
      <Setter Property="CornerRadius" Value="12"/>
      <Setter Property="Padding" Value="20,16"/>
    </Style>
    <Style x:Key="H1" TargetType="TextBlock">
      <Setter Property="FontSize" Value="28"/>
      <Setter Property="FontWeight" Value="SemiBold"/>
    </Style>
    <Style x:Key="Lead" TargetType="TextBlock">
      <Setter Property="Foreground" Value="{StaticResource Sub}"/>
      <Setter Property="TextWrapping" Value="Wrap"/>
      <Setter Property="LineHeight" Value="21"/>
      <Setter Property="Margin" Value="0,8,0,0"/>
    </Style>
    <Style x:Key="CardTitle" TargetType="TextBlock">
      <Setter Property="FontSize" Value="15"/>
      <Setter Property="FontWeight" Value="SemiBold"/>
    </Style>
  </Window.Resources>

  <Border x:Name="RootBorder" Background="{StaticResource Bg}" CornerRadius="14" BorderBrush="#262A33" BorderThickness="1" Margin="12">
    <Border.Effect><DropShadowEffect BlurRadius="24" ShadowDepth="0" Opacity="0.6"/></Border.Effect>
    <Grid>
      <Grid.ColumnDefinitions>
        <ColumnDefinition Width="250"/>
        <ColumnDefinition Width="*"/>
      </Grid.ColumnDefinitions>

      <!-- Sidebar -->
      <Border Grid.Column="0" CornerRadius="14,0,0,14" x:Name="Sidebar">
        <Border.Background>
          <LinearGradientBrush StartPoint="0,0" EndPoint="0.4,1">
            <GradientStop Color="#2A1508" Offset="0"/>
            <GradientStop Color="#16110F" Offset="0.45"/>
            <GradientStop Color="#121418" Offset="1"/>
          </LinearGradientBrush>
        </Border.Background>
        <Grid Margin="28,30,24,24">
          <Grid.RowDefinitions>
            <RowDefinition Height="Auto"/>
            <RowDefinition Height="*"/>
            <RowDefinition Height="Auto"/>
          </Grid.RowDefinitions>
          <StackPanel>
            <TextBlock Text="TRIALS" FontSize="40" FontWeight="Black" FontStyle="Italic" Foreground="{StaticResource Accent}" Margin="-2,0,0,-8">
              <TextBlock.Effect><DropShadowEffect Color="#FF5A1F" BlurRadius="22" ShadowDepth="0" Opacity="0.45"/></TextBlock.Effect>
            </TextBlock>
            <StackPanel Orientation="Horizontal">
              <TextBlock Text="HD" FontSize="40" FontWeight="Black" FontStyle="Italic" Foreground="White"/>
              <TextBlock Text="for Windows" FontSize="13" Foreground="{StaticResource Sub}" VerticalAlignment="Bottom" Margin="10,0,0,10"/>
            </StackPanel>
            <Rectangle Height="3" Width="56" HorizontalAlignment="Left" Fill="{StaticResource Accent}" RadiusX="1.5" RadiusY="1.5" Margin="0,10,0,0"/>
          </StackPanel>
          <StackPanel Grid.Row="1" Margin="0,44,0,0" x:Name="Nav"/>
          <TextBlock Grid.Row="2" TextWrapping="Wrap" FontSize="11.5" Foreground="#6E7684" LineHeight="17"
                     Text="Unofficial fan project. Not affiliated with RedLynx, Ubisoft or Microsoft. Uses your own copy of the game."/>
        </Grid>
      </Border>

      <!-- Main -->
      <Grid Grid.Column="1">
        <Grid.RowDefinitions>
          <RowDefinition Height="46"/>
          <RowDefinition Height="*"/>
          <RowDefinition Height="Auto"/>
        </Grid.RowDefinitions>

        <Grid x:Name="TitleBar" Background="Transparent">
          <StackPanel Orientation="Horizontal" HorizontalAlignment="Right" Margin="0,6,8,0" VerticalAlignment="Top">
            <Button x:Name="MinBtn" Style="{StaticResource Chrome}" Content="&#xE921;"/>
            <Button x:Name="CloseBtn" Style="{StaticResource Chrome}" Content="&#xE8BB;"/>
          </StackPanel>
        </Grid>

        <Grid Grid.Row="1" Margin="40,0,40,0">

          <!-- Page 1: welcome and requirements -->
          <Grid x:Name="PageWelcome">
            <Grid.RowDefinitions>
              <RowDefinition Height="Auto"/>
              <RowDefinition Height="*"/>
            </Grid.RowDefinitions>
            <StackPanel>
              <TextBlock Style="{StaticResource H1}" Text="Let's get Trials HD running"/>
              <TextBlock Style="{StaticResource Lead}" Text="This installer builds a native Windows version of Trials HD from your own copy of the Xbox 360 game. Nothing from the game is downloaded: your package is translated and compiled on this PC. Expect 15 to 30 minutes, most of it compiling."/>
            </StackPanel>
            <Border Grid.Row="1" Style="{StaticResource CardBorder}" Margin="0,22,0,8">
              <Grid>
                <Grid.RowDefinitions>
                  <RowDefinition Height="Auto"/>
                  <RowDefinition Height="*"/>
                </Grid.RowDefinitions>
                <DockPanel>
                  <Button x:Name="RecheckBtn" DockPanel.Dock="Right" Style="{StaticResource Btn}" Padding="14,5" FontSize="13" Content="Check again"/>
                  <Button x:Name="FixBtn" DockPanel.Dock="Right" Style="{StaticResource Primary}" Padding="16,5" FontSize="13" Margin="0,0,10,0" Content="Install missing tools" Visibility="Collapsed"/>
                  <TextBlock Style="{StaticResource CardTitle}" Text="What you need" VerticalAlignment="Center"/>
                </DockPanel>
                <ScrollViewer Grid.Row="1" VerticalScrollBarVisibility="Auto" Margin="0,10,0,0">
                  <StackPanel x:Name="ReqList"/>
                </ScrollViewer>
              </Grid>
            </Border>
          </Grid>

          <!-- Page 2: game, DLC, folder, options -->
          <Grid x:Name="PageGame" Visibility="Collapsed">
            <StackPanel>
              <TextBlock Style="{StaticResource H1}" Text="Your game"/>
              <TextBlock Style="{StaticResource Lead}" Text="Pick your Trials HD package: the file in 5841095A\000D0000 copied from your Xbox 360's hard drive or USB stick."/>

              <Border Style="{StaticResource CardBorder}" Margin="0,18,0,0">
                <StackPanel>
                  <TextBlock Style="{StaticResource CardTitle}" Text="Trials HD package"/>
                  <DockPanel Margin="0,10,0,0">
                    <Button x:Name="BrowsePkgBtn" DockPanel.Dock="Right" Style="{StaticResource Btn}" Content="Browse..." Margin="10,0,0,0"/>
                    <TextBox x:Name="PkgBox" Style="{StaticResource Field}"/>
                  </DockPanel>
                  <StackPanel Orientation="Horizontal" Margin="2,10,0,0">
                    <TextBlock x:Name="PkgIcon" FontFamily="Segoe MDL2 Assets" FontSize="13" VerticalAlignment="Center"/>
                    <TextBlock x:Name="PkgStatus" Margin="8,0,0,0" Foreground="{StaticResource Sub}" VerticalAlignment="Center"/>
                  </StackPanel>
                </StackPanel>
              </Border>

              <Border Style="{StaticResource CardBorder}" Margin="0,12,0,0">
                <StackPanel>
                  <DockPanel>
                    <Button x:Name="AddDlcBtn" DockPanel.Dock="Right" Style="{StaticResource Btn}" Padding="14,5" FontSize="13" Content="Add DLC..."/>
                    <TextBlock Style="{StaticResource CardTitle}" Text="Downloadable content (optional)" VerticalAlignment="Center"/>
                  </DockPanel>
                  <StackPanel x:Name="DlcList" Margin="0,8,0,0"/>
                  <TextBlock x:Name="DlcNone" Foreground="{StaticResource Sub}" Margin="0,6,0,0" TextWrapping="Wrap"
                             Text="No DLC found next to the game. Big Pack and Big Thrills packages live in 5841095A\00000002."/>
                </StackPanel>
              </Border>

              <Border Style="{StaticResource CardBorder}" Margin="0,12,0,0">
                <StackPanel>
                  <TextBlock Style="{StaticResource CardTitle}" Text="Install to"/>
                  <DockPanel Margin="0,10,0,0">
                    <Button x:Name="BrowseDestBtn" DockPanel.Dock="Right" Style="{StaticResource Btn}" Content="Browse..." Margin="10,0,0,0"/>
                    <TextBox x:Name="DestBox" Style="{StaticResource Field}"/>
                  </DockPanel>
                  <WrapPanel Margin="0,12,0,0">
                    <CheckBox x:Name="DesktopChk" Content="Desktop shortcut" IsChecked="True" Margin="0,0,26,0"/>
                    <CheckBox x:Name="StartChk" Content="Start menu shortcut" IsChecked="True" Margin="0,0,26,0"/>
                    <CheckBox x:Name="FullChk" Content="Start in fullscreen"/>
                  </WrapPanel>
                </StackPanel>
              </Border>
            </StackPanel>
          </Grid>

          <!-- Page 3: install progress -->
          <Grid x:Name="PageInstall" Visibility="Collapsed">
            <Grid.RowDefinitions>
              <RowDefinition Height="Auto"/>
              <RowDefinition Height="Auto"/>
              <RowDefinition Height="*"/>
            </Grid.RowDefinitions>
            <StackPanel>
              <TextBlock x:Name="InstallTitle" Style="{StaticResource H1}" Text="Installing"/>
              <TextBlock x:Name="InstallLead" Style="{StaticResource Lead}" Text="You can keep using your PC. Compiling keeps every CPU core busy for a while."/>
            </StackPanel>
            <Border Grid.Row="1" Style="{StaticResource CardBorder}" Margin="0,18,0,0">
              <StackPanel>
                <DockPanel>
                  <TextBlock x:Name="PctText" DockPanel.Dock="Right" FontSize="22" FontWeight="SemiBold" Text="0%"/>
                  <StackPanel>
                    <TextBlock x:Name="ActivityText" FontSize="15" FontWeight="SemiBold" Text="Starting..."/>
                    <TextBlock x:Name="TimeText" Foreground="{StaticResource Sub}" FontSize="12.5" Margin="0,3,0,0"/>
                  </StackPanel>
                </DockPanel>
                <Border Height="10" CornerRadius="5" Background="#262A33" Margin="0,14,0,0" x:Name="BarTrack" ClipToBounds="True">
                  <Border x:Name="BarFill" HorizontalAlignment="Left" Width="0" CornerRadius="5" Background="{StaticResource Accent}"/>
                </Border>
              </StackPanel>
            </Border>
            <Grid Grid.Row="2" Margin="0,12,0,8">
              <Border Style="{StaticResource CardBorder}" Padding="20,12" x:Name="StepsCard">
                <ScrollViewer VerticalScrollBarVisibility="Auto"><StackPanel x:Name="StepList"/></ScrollViewer>
              </Border>
              <Border Style="{StaticResource CardBorder}" Padding="4" x:Name="LogCard" Visibility="Collapsed" Background="#0D0F13">
                <TextBox x:Name="LogBox" IsReadOnly="True" Background="Transparent" BorderThickness="0" Foreground="#AEB6C2"
                         FontFamily="Cascadia Mono, Consolas" FontSize="12" TextWrapping="Wrap" Padding="10"
                         VerticalScrollBarVisibility="Auto" HorizontalScrollBarVisibility="Disabled"/>
              </Border>
            </Grid>
          </Grid>

          <!-- Page 4: done -->
          <Grid x:Name="PageDone" Visibility="Collapsed">
            <StackPanel VerticalAlignment="Center" HorizontalAlignment="Center" Margin="0,0,0,40">
              <Grid Width="96" Height="96" HorizontalAlignment="Center">
                <Ellipse Fill="{StaticResource Accent}">
                  <Ellipse.Effect><DropShadowEffect Color="#FF5A1F" BlurRadius="40" ShadowDepth="0" Opacity="0.55"/></Ellipse.Effect>
                </Ellipse>
                <TextBlock Text="&#xE73E;" FontFamily="Segoe MDL2 Assets" FontSize="44" Foreground="White"
                           HorizontalAlignment="Center" VerticalAlignment="Center"/>
              </Grid>
              <TextBlock Text="Trials HD is ready" FontSize="32" FontWeight="SemiBold" HorizontalAlignment="Center" Margin="0,26,0,0"/>
              <TextBlock x:Name="DoneWhere" Foreground="{StaticResource Sub}" HorizontalAlignment="Center" Margin="0,8,0,0"/>
              <StackPanel Orientation="Horizontal" HorizontalAlignment="Center" Margin="0,30,0,0">
                <Button x:Name="PlayBtn" Style="{StaticResource Primary}" Padding="34,12" FontSize="16">
                  <StackPanel Orientation="Horizontal">
                    <TextBlock Text="&#xE768;" FontFamily="Segoe MDL2 Assets" VerticalAlignment="Center" Margin="0,0,10,0"/>
                    <TextBlock Text="Play"/>
                  </StackPanel>
                </Button>
                <Button x:Name="OpenFolderBtn" Style="{StaticResource Btn}" Padding="22,12" Margin="12,0,0,0" Content="Open folder"/>
              </StackPanel>
              <Border Style="{StaticResource CardBorder}" Margin="0,34,0,0" MaxWidth="560">
                <TextBlock TextWrapping="Wrap" Foreground="{StaticResource Sub}" LineHeight="21">
                  <Run Foreground="#E8EAED" FontWeight="SemiBold">Controls.</Run>
                  <Run Text=" A controller works as player 1. On the keyboard: Up/Down throttle and brake, Left/Right lean, Enter is Start, Backspace goes back. Alt+Enter toggles fullscreen."/>
                  <LineBreak/><LineBreak/>
                  <Run Foreground="#E8EAED" FontWeight="SemiBold">Settings and saves</Run>
                  <Run Text=" are in the userdata folder next to Trials.exe (settings.ini, keys.ini). The build is for your own use: please don't share it."/>
                </TextBlock>
              </Border>
            </StackPanel>
          </Grid>
        </Grid>

        <!-- Bottom bar -->
        <Border Grid.Row="2" BorderBrush="#1F232B" BorderThickness="0,1,0,0" Padding="40,16,40,20">
          <DockPanel>
            <StackPanel Orientation="Horizontal" DockPanel.Dock="Right">
              <Button x:Name="BackBtn" Style="{StaticResource Btn}" Content="Back" Margin="0,0,10,0"/>
              <Button x:Name="NextBtn" Style="{StaticResource Primary}" Content="Next"/>
            </StackPanel>
            <StackPanel Orientation="Horizontal" VerticalAlignment="Center">
              <Button x:Name="DetailsBtn" Style="{StaticResource Link}" Content="Show details" Visibility="Collapsed"/>
              <Button x:Name="OpenLogBtn" Style="{StaticResource Link}" Content="Open log file" Margin="20,0,0,0" Visibility="Collapsed"/>
              <TextBlock x:Name="FooterText" Foreground="{StaticResource Sub}" FontSize="12.5"/>
            </StackPanel>
          </DockPanel>
        </Border>
      </Grid>
    </Grid>
  </Border>
</Window>
'@

$win = [Windows.Markup.XamlReader]::Load((New-Object System.Xml.XmlNodeReader $xaml))
$ui = @{}
foreach ($n in $xaml.SelectNodes("//*[@*[local-name()='Name']]")) {
    $name = $n.GetAttribute("Name", "http://schemas.microsoft.com/winfx/2006/xaml")
    if ($name) { $ui[$name] = $win.FindName($name) }
}

$bc = New-Object Windows.Media.BrushConverter
function Brush([string]$c) { $bc.ConvertFromString($c) }
$colors = @{ ok = "#3DDC84"; warn = "#FFC24B"; bad = "#FF5C5C"; sub = "#98A1AE"; text = "#E8EAED"; accent = "#FF7A1F" }
$glyph = @{ ok = [string][char]0xE73E; warn = [string][char]0xE7BA; bad = [string][char]0xE711 }

# ---- Sidebar navigation ----------------------------------------------------------------

$navNames = "Welcome", "Your game", "Install", "Play"
$nav = @()
foreach ($i in 0..3) {
    $row = New-Object Windows.Controls.StackPanel
    $row.Orientation = "Horizontal"; $row.Margin = "0,0,0,18"
    $dot = New-Object Windows.Controls.Border
    $dot.Width = 30; $dot.Height = 30; $dot.CornerRadius = 15; $dot.BorderThickness = 1.5
    $num = New-Object Windows.Controls.TextBlock
    $num.Text = [string]($i + 1); $num.HorizontalAlignment = "Center"; $num.VerticalAlignment = "Center"; $num.FontWeight = "SemiBold"; $num.FontSize = 13
    $dot.Child = $num
    $label = New-Object Windows.Controls.TextBlock
    $label.Text = $navNames[$i]; $label.Margin = "14,0,0,0"; $label.VerticalAlignment = "Center"; $label.FontSize = 15
    [void]$row.Children.Add($dot); [void]$row.Children.Add($label)
    [void]$ui.Nav.Children.Add($row)
    $nav += [pscustomobject]@{ Dot = $dot; Num = $num; Label = $label }
}

function Set-Nav([int]$page) {
    for ($i = 0; $i -lt 4; $i++) {
        $n = $nav[$i]
        if ($i -lt $page) {
            $n.Dot.Background = Brush "#2A1C12"; $n.Dot.BorderBrush = Brush $colors.accent
            $n.Num.Text = $glyph.ok; $n.Num.FontFamily = "Segoe MDL2 Assets"; $n.Num.FontSize = 12; $n.Num.Foreground = Brush $colors.accent
            $n.Label.Foreground = Brush "#C9CFD8"; $n.Label.FontWeight = "Normal"
        } elseif ($i -eq $page) {
            $n.Dot.Background = $win.FindResource("Accent"); $n.Dot.BorderBrush = Brush "#00000000"
            $n.Num.Text = [string]($i + 1); $n.Num.FontFamily = "Segoe UI"; $n.Num.FontSize = 13; $n.Num.Foreground = Brush "#FFFFFF"
            $n.Label.Foreground = Brush "#FFFFFF"; $n.Label.FontWeight = "SemiBold"
        } else {
            $n.Dot.Background = Brush "#00000000"; $n.Dot.BorderBrush = Brush "#3A404D"
            $n.Num.Text = [string]($i + 1); $n.Num.FontFamily = "Segoe UI"; $n.Num.FontSize = 13; $n.Num.Foreground = Brush "#6E7684"
            $n.Label.Foreground = Brush "#6E7684"; $n.Label.FontWeight = "Normal"
        }
    }
}

function Save-Snap([string]$name) {
    if (-not $SnapDir) { return }
    # Runs later on the dispatcher, so it captures what it needs.
    $snapName = $name; $snapDir = $SnapDir; $snapWin = $win
    $action = [Action]{
        try {
            New-Item -ItemType Directory -Force $snapDir | Out-Null
            $el = $snapWin.Content
            $rtb = New-Object Windows.Media.Imaging.RenderTargetBitmap ([int]$el.ActualWidth + 24), ([int]$el.ActualHeight + 24), 96, 96, ([Windows.Media.PixelFormats]::Pbgra32)
            $rtb.Render($el)
            $enc = New-Object Windows.Media.Imaging.PngBitmapEncoder
            $enc.Frames.Add([Windows.Media.Imaging.BitmapFrame]::Create($rtb))
            $fs = [IO.File]::Create((Join-Path $snapDir "$snapName.png"))
            try { $enc.Save($fs) } finally { $fs.Dispose() }
        } catch { }
    }.GetNewClosure()
    [void]$win.Dispatcher.BeginInvoke($action, [Windows.Threading.DispatcherPriority]::ContextIdle)
}

$script:page = 0
function Show-Page([int]$p) {
    $script:page = $p
    $pages = $ui.PageWelcome, $ui.PageGame, $ui.PageInstall, $ui.PageDone
    for ($i = 0; $i -lt 4; $i++) { $pages[$i].Visibility = $(if ($i -eq $p) { "Visible" } else { "Collapsed" }) }
    Set-Nav $p
    $ui.BackBtn.Visibility = $(if ($p -eq 1) { "Visible" } else { "Collapsed" })
    $ui.NextBtn.Visibility = "Visible"
    $ui.DetailsBtn.Visibility = $(if ($p -eq 2) { "Visible" } else { "Collapsed" })
    $ui.OpenLogBtn.Visibility = "Collapsed"
    $ui.FooterText.Text = ""
    $ui.NextBtn.Style = $win.FindResource($(if ($p -eq 2) { "Btn" } else { "Primary" }))
    switch ($p) {
        0 { $ui.NextBtn.Content = "Next"; Update-Requirements }
        1 { $ui.NextBtn.Content = "Install"; Update-GamePage }
        2 { $ui.NextBtn.Content = "Cancel" }
        3 { $ui.NextBtn.Content = "Close"; $ui.NextBtn.IsEnabled = $true }
    }
    Save-Snap ("page{0}" -f ($p + 1))
}

# ---- Page 1: requirements ----------------------------------------------------------------

function New-StatusRow([string]$state, [string]$title, [string]$detail, [string]$url) {
    $g = New-Object Windows.Controls.Grid
    $g.Margin = "0,4,0,4"
    foreach ($w in 34, -1, -2) {
        $cd = New-Object Windows.Controls.ColumnDefinition
        if ($w -eq -1) { $cd.Width = New-Object Windows.GridLength 1, "Star" } elseif ($w -eq -2) { $cd.Width = [Windows.GridLength]::Auto } else { $cd.Width = $w }
        $g.ColumnDefinitions.Add($cd)
    }
    $ic = New-Object Windows.Controls.Border
    $ic.Width = 24; $ic.Height = 24; $ic.CornerRadius = 12; $ic.VerticalAlignment = "Top"; $ic.Margin = "0,1,0,0"
    $ic.Background = Brush ($colors[$state] -replace '#', '#26')
    $t = New-Object Windows.Controls.TextBlock
    $t.Text = $glyph[$state]; $t.FontFamily = "Segoe MDL2 Assets"; $t.FontSize = 11; $t.Foreground = Brush $colors[$state]
    $t.HorizontalAlignment = "Center"; $t.VerticalAlignment = "Center"
    $ic.Child = $t
    [void]$g.Children.Add($ic)
    $sp = New-Object Windows.Controls.StackPanel
    [Windows.Controls.Grid]::SetColumn($sp, 1)
    $a = New-Object Windows.Controls.TextBlock; $a.Text = $title; $a.FontWeight = "SemiBold"
    $b = New-Object Windows.Controls.TextBlock; $b.Text = $detail; $b.Foreground = Brush $colors.sub; $b.FontSize = 12.5; $b.TextWrapping = "Wrap"; $b.Margin = "0,2,0,0"
    [void]$sp.Children.Add($a); [void]$sp.Children.Add($b)
    [void]$g.Children.Add($sp)
    if ($url) {
        $l = New-Object Windows.Controls.Button
        $l.Style = $win.FindResource("Link"); $l.Content = "Get it"; $l.Tag = $url; $l.VerticalAlignment = "Top"; $l.Margin = "12,1,0,0"
        $l.Add_Click({ param($s) Start-Process $s.Tag })
        [Windows.Controls.Grid]::SetColumn($l, 2)
        [void]$g.Children.Add($l)
    }
    $g
}

$script:reqOk = $false
function Update-Requirements {
    $win.Cursor = [Windows.Input.Cursors]::Wait
    $ui.ReqList.Children.Clear()
    $reqs = Get-Requirements
    foreach ($r in $reqs) { [void]$ui.ReqList.Children.Add((New-StatusRow $r.State $r.Name $r.Detail $r.Url)) }
    $bad = @($reqs | Where-Object State -eq "bad").Count
    $script:reqOk = ($bad -eq 0)
    $ui.NextBtn.IsEnabled = $script:reqOk
    $canFix = $bad -and @($script:fixes).Count -gt 0
    $ui.FixBtn.Visibility = $(if ($canFix) { "Visible" } else { "Collapsed" })
    $ui.FooterText.Text = $(if ($canFix) { "Press Install missing tools, or install them yourself and press Check again." }
        elseif ($bad) { "Install what is missing, then press Check again." } else { "Everything needed is here." })
    $win.Cursor = $null
}

# Installs the missing tools one after another in the background (winget, Visual Studio Installer).
$script:toolSync = $null
function Start-ToolInstall {
    $fixes = @($script:fixes)
    if (-not $fixes.Count) { return }
    $names = ($fixes | ForEach-Object { "    " + $_.Name }) -join "`n"
    if (-not $ToolsDryRun) {
        $msg = "The installer will download and install:`n`n$names`n`nfrom their official sources (winget and the Visual Studio Installer). By continuing you accept their license terms. Windows will ask for permission; Visual Studio can take 10 to 30 minutes.`n`nContinue?"
        $r = [Windows.MessageBox]::Show($win, $msg, "Install missing tools", "YesNo", "Question")
        if ($r -ne "Yes") { return }
    }
    New-Item -ItemType Directory -Force (Join-Path $root "work") | Out-Null
    $log = Join-Path $root "work\tools_install.log"
    $script:toolSync = [hashtable]::Synchronized(@{ Index = 0; Count = $fixes.Count; Name = ""; Done = $false; Failed = @() })
    foreach ($b in $ui.FixBtn, $ui.RecheckBtn, $ui.NextBtn) { $b.IsEnabled = $false }
    $win.Cursor = [Windows.Input.Cursors]::AppStarting
    $ps = [PowerShell]::Create()
    [void]$ps.AddScript({
        param($fixes, $sync, $dry, $log)
        foreach ($f in $fixes) {
            $sync.Index++; $sync.Name = $f.Name
            Add-Content -LiteralPath $log "$(Get-Date -Format s)  $($f.Exe) $($f.Args)"
            if ($dry) { Start-Sleep -Milliseconds 1500; continue }
            try {
                $sp = @{ FilePath = $f.Exe; ArgumentList = $f.Args; Wait = $true; PassThru = $true; WindowStyle = "Hidden" }
                if ($f.Elevate) { $sp.Verb = "RunAs" }
                $p = Start-Process @sp
                $code = $p.ExitCode
                Add-Content -LiteralPath $log "  exit code $code"
                # 3010: done, restart needed. 0x8A15002B / 0x8A150061: winget says it is already there.
                if ($code -ne 0 -and $code -ne 3010 -and $code -ne -1978335189 -and $code -ne -1978335135) { $sync.Failed += "$($f.Name) (exit code $code)" }
            } catch {
                Add-Content -LiteralPath $log "  failed: $($_.Exception.Message)"
                $sync.Failed += "$($f.Name): $($_.Exception.Message)"
            }
        }
        $sync.Done = $true
    }).AddArgument($fixes).AddArgument($script:toolSync).AddArgument([bool]$ToolsDryRun).AddArgument($log)
    $script:toolPs = $ps
    $script:toolHandle = $ps.BeginInvoke()
    $script:toolTimer.Start()
}

$script:toolTimer = New-Object Windows.Threading.DispatcherTimer
$script:toolTimer.Interval = [TimeSpan]::FromMilliseconds(300)
$script:toolTimer.Add_Tick({
    $s = $script:toolSync
    if (-not $s) { return }
    if (-not $s.Done) {
        if ($s.Index -gt 0) { $ui.FooterText.Text = "Installing $($s.Name) ($($s.Index) of $($s.Count))... Windows may ask for permission." }
        return
    }
    $script:toolTimer.Stop()
    try { $script:toolPs.EndInvoke($script:toolHandle); $script:toolPs.Dispose() } catch { }
    $win.Cursor = $null
    $ui.FixBtn.IsEnabled = $true; $ui.RecheckBtn.IsEnabled = $true
    Update-PathFromRegistry
    Update-Requirements
    Save-Snap "tools_done"
    if (@($s.Failed).Count) {
        $msg = "These could not be installed:`n`n" + (($s.Failed | ForEach-Object { "    " + $_ }) -join "`n") + "`n`nUse the Get it links to install them yourself, then press Check again. Details are in work\tools_install.log."
        [void][Windows.MessageBox]::Show($win, $msg, "Install missing tools", "OK", "Warning")
    } elseif (-not $script:reqOk) {
        $ui.FooterText.Text = "Some tools need a restart of Windows or of this installer to be found. Press Check again."
    }
    $script:toolSync = $null
})

# ---- Page 2: package, DLC, folder ----------------------------------------------------------

$script:pkg = $null
$script:dlc = @()        # list of @{ Pkg; Check }

function Add-DlcRow($p, [bool]$checked) {
    foreach ($d in $script:dlc) { if ($d.Pkg.Path -eq $p.Path) { return } }
    $cb = New-Object Windows.Controls.CheckBox
    $name = $(if ($p.Name) { $p.Name } else { Split-Path $p.Path -Leaf })
    $cb.Content = "$name   ($(Format-Size $p.Size))"
    $cb.IsChecked = $checked
    $cb.ToolTip = $p.Path
    [void]$ui.DlcList.Children.Add($cb)
    $script:dlc += [pscustomobject]@{ Pkg = $p; Check = $cb }
    $ui.DlcNone.Visibility = "Collapsed"
}

function Set-Package([string]$path) {
    $p = Read-Package $path
    $script:pkg = $null
    if (-not $path) {
        $ui.PkgIcon.Text = ""; $ui.PkgStatus.Text = "Choose the package file."
    } elseif (-not $p) {
        $ui.PkgIcon.Text = $glyph.bad; $ui.PkgIcon.Foreground = Brush $colors.bad
        $ui.PkgStatus.Text = "Not an Xbox 360 package (LIVE, PIRS or CON)."
    } elseif ($p.Title -ne "5841095A" -or $p.Type -ne "000D0000") {
        $ui.PkgIcon.Text = $glyph.bad; $ui.PkgIcon.Foreground = Brush $colors.bad
        $what = $(if ($p.Title -eq "5841095A") { "a Trials HD DLC package - add it under DLC instead" } else { "'$($p.Name)' (title $($p.Title)), not Trials HD" })
        $ui.PkgStatus.Text = "This is $what."
    } else {
        $script:pkg = $p
        $ui.PkgIcon.Text = $glyph.ok; $ui.PkgIcon.Foreground = Brush $colors.ok
        $ui.PkgStatus.Text = "$($p.Name)  -  Xbox Live Arcade package, $(Format-Size $p.Size)"
        # DLC next to this package (its 5841095A folder's parent, and that folder's subfolders).
        $base = Split-Path (Split-Path (Split-Path $path))
        foreach ($d in (Find-Packages @($base, (Split-Path $base)) | Where-Object Type -eq "00000002")) { Add-DlcRow $d $true }
    }
    Update-NextForGame
}

function Update-NextForGame {
    if ($script:page -ne 1) { return }
    $ok = ($null -ne $script:pkg) -and $ui.DestBox.Text.Trim()
    $ui.NextBtn.IsEnabled = [bool]$ok
    if ($ok) {
        $free = Get-FreeSpace $ui.DestBox.Text.Trim()
        $ui.FooterText.Text = $(if ($free -ge 0) { "$(Format-Size $free) free at the install folder (about 250 MB needed)" } else { "" })
    } else { $ui.FooterText.Text = "" }
}

$script:gameInit = $false
function Update-GamePage {
    if (-not $script:gameInit) {
        $script:gameInit = $true
        if (-not $ui.DestBox.Text) { $ui.DestBox.Text = $(if ($Dest) { $Dest } else { Join-Path $env:USERPROFILE "Games\Trials HD" }) }
        $start = $Package
        if (-not $start) {
            $found = Find-Packages @((Split-Path $root), (Split-Path (Split-Path $root)))
            $g = $found | Where-Object Type -eq "000D0000" | Select-Object -First 1
            if ($g) { $start = $g.Path }
            foreach ($d in ($found | Where-Object Type -eq "00000002")) { Add-DlcRow $d $true }
        }
        $ui.PkgBox.Text = $start
        Set-Package $start
    }
    Update-NextForGame
}

$ui.PkgBox.Add_LostFocus({ if ($ui.PkgBox.Text -ne "$($script:pkg.Path)") { Set-Package $ui.PkgBox.Text.Trim('"', ' ') } })
$ui.DestBox.Add_TextChanged({ Update-NextForGame })
$ui.BrowsePkgBtn.Add_Click({
    $dlg = New-Object Microsoft.Win32.OpenFileDialog
    $dlg.Title = "Choose your Trials HD package (5841095A\000D0000\...)"
    $dlg.Filter = "Xbox 360 packages|*.*"
    if ($ui.PkgBox.Text -and (Test-Path -LiteralPath (Split-Path $ui.PkgBox.Text) -ErrorAction SilentlyContinue)) { $dlg.InitialDirectory = Split-Path $ui.PkgBox.Text }
    if ($dlg.ShowDialog($win)) { $ui.PkgBox.Text = $dlg.FileName; Set-Package $dlg.FileName }
})
$ui.AddDlcBtn.Add_Click({
    $dlg = New-Object Microsoft.Win32.OpenFileDialog
    $dlg.Title = "Choose a Trials HD DLC package (5841095A\00000002\...)"
    $dlg.Filter = "Xbox 360 packages|*.*"
    $dlg.Multiselect = $true
    if ($dlg.ShowDialog($win)) {
        foreach ($f in $dlg.FileNames) {
            $p = Read-Package $f
            if ($p -and $p.Title -eq "5841095A" -and $p.Type -eq "00000002") { Add-DlcRow $p $true }
            else { [void][Windows.MessageBox]::Show($win, "$f is not a Trials HD DLC package.", "Trials HD Installer") }
        }
    }
})
$ui.BrowseDestBtn.Add_Click({
    $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
    $dlg.Description = "Where should Trials HD be installed?"
    $dlg.ShowNewFolderButton = $true
    if ($dlg.ShowDialog() -eq "OK") { $ui.DestBox.Text = Join-Path $dlg.SelectedPath "Trials HD" }
})

# ---- Page 3: install -----------------------------------------------------------------------

$steps = @(
    [pscustomobject]@{ Title = "Recompiler"; Detail = "Get XenonRecomp and apply the Trials patch"; Weight = 6; Expect = 60 },
    [pscustomobject]@{ Title = "Audio decoder"; Detail = "Get FFmpeg for the game's XMA audio"; Weight = 5; Expect = 40 },
    [pscustomobject]@{ Title = "Game files"; Detail = "Unpack your Trials HD package"; Weight = 2; Expect = 10 },
    [pscustomobject]@{ Title = "Build tools"; Detail = "Configure and build the recompiler"; Weight = 8; Expect = 90 },
    [pscustomobject]@{ Title = "Translate"; Detail = "Turn the game's PowerPC code into C++"; Weight = 16; Expect = 150 },
    [pscustomobject]@{ Title = "Compile"; Detail = "Compile the translated game (the long one)"; Weight = 58; Expect = 900 },
    [pscustomobject]@{ Title = "Install"; Detail = "Copy the game, DLC and shortcuts"; Weight = 5; Expect = 15 }
)

$stepRows = @()
foreach ($s in $steps) {
    $g = New-Object Windows.Controls.Grid
    $g.Margin = "0,5,0,5"
    foreach ($w in 40, -1, -2) {
        $cd = New-Object Windows.Controls.ColumnDefinition
        if ($w -eq -1) { $cd.Width = New-Object Windows.GridLength 1, "Star" } elseif ($w -eq -2) { $cd.Width = [Windows.GridLength]::Auto } else { $cd.Width = $w }
        $g.ColumnDefinitions.Add($cd)
    }
    $icon = New-Object Windows.Controls.Grid
    $icon.Width = 26; $icon.Height = 26; $icon.HorizontalAlignment = "Left"; $icon.VerticalAlignment = "Center"
    [void]$g.Children.Add($icon)
    $sp = New-Object Windows.Controls.StackPanel
    [Windows.Controls.Grid]::SetColumn($sp, 1)
    $a = New-Object Windows.Controls.TextBlock; $a.Text = $s.Title; $a.FontWeight = "SemiBold"
    $b = New-Object Windows.Controls.TextBlock; $b.Text = $s.Detail; $b.Foreground = Brush $colors.sub; $b.FontSize = 12.5; $b.Margin = "0,1,0,0"
    [void]$sp.Children.Add($a); [void]$sp.Children.Add($b)
    [void]$g.Children.Add($sp)
    $r = New-Object Windows.Controls.TextBlock
    $r.Foreground = Brush $colors.sub; $r.FontSize = 12.5; $r.VerticalAlignment = "Center"
    [Windows.Controls.Grid]::SetColumn($r, 2)
    [void]$g.Children.Add($r)
    [void]$ui.StepList.Children.Add($g)
    $stepRows += [pscustomobject]@{ Icon = $icon; Title = $a; Right = $r; State = ""; Start = $null }
}

function Set-StepVisual($row, [string]$state) {
    if ($row.State -eq $state) { return }
    $row.State = $state
    $row.Icon.Children.Clear()
    switch ($state) {
        "running" {
            $e = New-Object Windows.Shapes.Ellipse
            $e.Stroke = $win.FindResource("Accent"); $e.StrokeThickness = 3
            $e.StrokeDashArray = New-Object Windows.Media.DoubleCollection (,[double[]](4.5, 2.6))
            $e.StrokeDashCap = "Round"
            $e.RenderTransformOrigin = "0.5,0.5"
            $rot = New-Object Windows.Media.RotateTransform
            $e.RenderTransform = $rot
            $anim = New-Object Windows.Media.Animation.DoubleAnimation 0, 360, ([TimeSpan]::FromSeconds(1.1))
            $anim.RepeatBehavior = [Windows.Media.Animation.RepeatBehavior]::Forever
            $rot.BeginAnimation([Windows.Media.RotateTransform]::AngleProperty, $anim)
            [void]$row.Icon.Children.Add($e)
            $row.Title.Foreground = Brush "#FFFFFF"
        }
        { $_ -eq "done" -or $_ -eq "skipped" } {
            $e = New-Object Windows.Shapes.Ellipse; $e.Fill = Brush "#1E3A2B"
            $t = New-Object Windows.Controls.TextBlock
            $t.Text = $glyph.ok; $t.FontFamily = "Segoe MDL2 Assets"; $t.FontSize = 12; $t.Foreground = Brush $colors.ok
            $t.HorizontalAlignment = "Center"; $t.VerticalAlignment = "Center"
            [void]$row.Icon.Children.Add($e); [void]$row.Icon.Children.Add($t)
            $row.Title.Foreground = Brush $colors.text
        }
        "failed" {
            $e = New-Object Windows.Shapes.Ellipse; $e.Fill = Brush "#3D1F22"
            $t = New-Object Windows.Controls.TextBlock
            $t.Text = $glyph.bad; $t.FontFamily = "Segoe MDL2 Assets"; $t.FontSize = 11; $t.Foreground = Brush $colors.bad
            $t.HorizontalAlignment = "Center"; $t.VerticalAlignment = "Center"
            [void]$row.Icon.Children.Add($e); [void]$row.Icon.Children.Add($t)
            $row.Title.Foreground = Brush $colors.bad
        }
        default {
            $e = New-Object Windows.Shapes.Ellipse
            $e.Stroke = Brush "#3A404D"; $e.StrokeThickness = 2; $e.Width = 22; $e.Height = 22
            [void]$row.Icon.Children.Add($e)
            $row.Title.Foreground = Brush "#AEB6C2"
        }
    }
}

# The pipeline, run in a background runspace. It reports through $sync:
# State[i] (pending/running/done/skipped/failed), Current, Sub (0..1, or -1 = estimate from
# time), Activity, Log (queue of lines), Pid (child process), Finished, Error, Cancel.
$worker = {
    param($sync, $cfg)
    $ErrorActionPreference = "Stop"
    $root = $cfg.Root
    New-Item -ItemType Directory -Force (Join-Path $root "work") | Out-Null
    $logWriter = New-Object IO.StreamWriter((Join-Path $root "work\install.log"), $false, (New-Object Text.UTF8Encoding $false))
    $logWriter.AutoFlush = $true

    function Write-Log([string]$s) { $logWriter.WriteLine($s); $sync.Log.Enqueue($s) }
    function Begin-Step([int]$i, [string]$activity) {
        $sync.Current = $i; $sync.Sub = 0; $sync.Activity = $activity; $sync.State[$i] = "running"
        Write-Log ""; Write-Log "=== $activity ==="
    }
    function End-Step([int]$i, [bool]$skipped) {
        $sync.State[$i] = $(if ($skipped) { "skipped" } else { "done" }); $sync.Sub = 1
        if ($skipped) { Write-Log "(already done)" }
    }

    # Runs a command line through cmd.exe with stdout and stderr merged; streams it to the log.
    function Invoke-Cmd([string]$cmdline, [string]$cwd, [string]$what) {
        if ($sync.Cancel) { throw "Cancelled." }
        Write-Log "> $cmdline"
        $psi = New-Object Diagnostics.ProcessStartInfo
        $psi.FileName = $env:ComSpec
        $psi.Arguments = '/d /s /c "' + $cmdline + ' 2>&1"'
        $psi.WorkingDirectory = $cwd
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.CreateNoWindow = $true
        $psi.EnvironmentVariables["GIT_TERMINAL_PROMPT"] = "0"
        $p = [Diagnostics.Process]::Start($psi)
        $sync.Pid = $p.Id
        $out = New-Object Collections.Generic.List[string]
        while ($null -ne ($line = $p.StandardOutput.ReadLine())) {
            Write-Log $line
            $out.Add($line)
            if ($line -match '^\[(\d+)/(\d+)\]') {
                $sync.Sub = [double]$Matches[1] / [double]$Matches[2]
                if ($what) { $sync.Activity = "$what  ($($Matches[1]) of $($Matches[2]))" }
            }
        }
        $p.WaitForExit()
        $sync.Pid = 0
        if ($sync.Cancel) { throw "Cancelled." }
        if ($p.ExitCode -ne 0) { throw "'$cmdline' failed with exit code $($p.ExitCode). The log has the details." }
        $out
    }

    # Runs a command with the Visual Studio x64 environment and clang-cl on PATH.
    $envBat = Join-Path $root "work\installer_env.bat"
    @(
        "@echo off",
        "call `"$($cfg.VcVars)`" >nul",
        "if errorlevel 1 exit /b 1",
        "set `"PATH=$($cfg.ClangDir);%PATH%`"",
        "cd /d `"$root`"",
        "%*"
    ) | Set-Content -Encoding ASCII $envBat
    function Invoke-Vs([string]$cmd, [string]$what) { Invoke-Cmd "`"$envBat`" $cmd" $root $what }

    function Get-File([string]$url, [string]$to) {
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        Write-Log "Downloading $url"
        try {
            $req = [Net.WebRequest]::Create($url)
            $resp = $req.GetResponse()
        } catch {
            $why = $_.Exception
            while ($why.InnerException) { $why = $why.InnerException }
            throw "Could not download FFmpeg ($($why.Message)). Check your internet connection and press Try again."
        }
        $total = $resp.ContentLength
        $in = $resp.GetResponseStream()
        $out = [IO.File]::Create($to)
        try {
            $buf = New-Object byte[] 262144
            $done = 0L; $lastPct = -10
            while (($n = $in.Read($buf, 0, $buf.Length)) -gt 0) {
                if ($sync.Cancel) { throw "Cancelled." }
                $out.Write($buf, 0, $n); $done += $n
                if ($total -gt 0) {
                    $sync.Sub = [double]$done / $total
                    $sync.Activity = "Downloading FFmpeg  ({0:N0} of {1:N0} MB)" -f ($done / 1MB), ($total / 1MB)
                    $pct = [int](100 * $done / $total)
                    if ($pct -ge $lastPct + 10) { $lastPct = $pct; Write-Log ("  {0}%  ({1:N0} MB)" -f $pct, ($done / 1MB)) }
                }
            }
        } finally { $out.Dispose(); $in.Dispose(); $resp.Dispose() }
    }

    try {
        Write-Log "Trials HD installer, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
        Write-Log "Project: $root"
        Write-Log "Package: $($cfg.Package)"
        Write-Log "Install to: $($cfg.Dest)"
        $git = "`"$($cfg.Git)`""

        # 1. XenonRecomp at the tested commit, with submodules and the Trials patch.
        Begin-Step 0 "Getting the recompiler"
        $sync.Sub = -1
        $xr = Join-Path $root "XenonRecomp"
        $patch = Join-Path $root "tools\recomp_patches\xenonrecomp.patch"
        $did = $false
        if (-not (Test-Path (Join-Path $xr ".git")) -and (Test-Path (Join-Path $xr "TRIALS_BUNDLED.txt"))) {
            Write-Log "Using the recompiler included in this release (already patched)."
            End-Step 0 $true
        } else {
        if (-not (Test-Path (Join-Path $xr ".git"))) {
            if (Test-Path $xr) { throw "The XenonRecomp folder exists but is not a git checkout. Delete or rename it and try again." }
            Invoke-Cmd "$git clone `"$($cfg.XenonRecompUrl)`" XenonRecomp" $root | Out-Null
            $did = $true
        }
        $head = (Invoke-Cmd "$git rev-parse HEAD" $xr) | Select-Object -Last 1
        if ("$head" -notlike "ddd128b*") {
            Invoke-Cmd "$git -c advice.detachedHead=false checkout ddd128b" $xr | Out-Null
            $did = $true
        }
        Invoke-Cmd "$git submodule update --init --recursive" $xr | Out-Null
        $applied = $true
        try { Invoke-Cmd "$git apply -R --check `"$patch`"" $xr | Out-Null } catch { $applied = $false }
        if (-not $applied) {
            Invoke-Cmd "$git apply `"$patch`"" $xr | Out-Null
            $did = $true
        } else { Write-Log "Patch already applied." }
        End-Step 0 (-not $did)
        }

        # 2. FFmpeg (LGPL shared build) where CMakeLists.txt expects it.
        Begin-Step 1 "Getting FFmpeg"
        $ffRoot = Join-Path $root "thirdparty\ffmpeg"
        $ffDir = Join-Path $ffRoot "ffmpeg-n8.1-latest-win64-lgpl-shared-8.1"
        if (Test-Path (Join-Path $ffDir "lib\avcodec.lib")) { End-Step 1 $true }
        else {
            New-Item -ItemType Directory -Force $ffRoot | Out-Null
            $zip = Join-Path $ffRoot "ffmpeg-download.zip"
            Get-File $cfg.FfmpegUrl $zip
            $sync.Activity = "Unpacking FFmpeg"
            if (Test-Path $ffDir) { Remove-Item -LiteralPath $ffDir -Recurse -Force }
            Add-Type -AssemblyName System.IO.Compression.FileSystem
            [IO.Compression.ZipFile]::ExtractToDirectory($zip, $ffRoot)
            Remove-Item -LiteralPath $zip -Force
            if (-not (Test-Path (Join-Path $ffDir "lib\avcodec.lib"))) { throw "The FFmpeg download did not contain $ffDir. The release may have been renamed: see SETUP.md." }
            End-Step 1 $false
        }

        # 3. The game package, unpacked to game\.
        Begin-Step 2 "Unpacking the game"
        $sync.Sub = -1
        if (Test-Path (Join-Path $root "game\default.xex")) { End-Step 2 $true }
        else {
            Invoke-Cmd "`"$($cfg.Python)`" -I tools\stfs_extract.py `"$($cfg.Package)`" game" $root | Out-Null
            if (-not (Test-Path (Join-Path $root "game\default.xex"))) { throw "Unpacking finished but game\default.xex is missing." }
            End-Step 2 $false
        }

        # 4. Configure and build the recompiler and helper tools.
        Begin-Step 3 "Building the recompiler"
        Invoke-Vs "cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl" "" | Out-Null
        $out = Invoke-Vs "cmake --build build --target XenonRecomp XexInfo SwitchScan" "Building the recompiler"
        End-Step 3 ((@($out) -join "`n") -match 'ninja: no work to do')

        # 5. Translate (regen.sh), unless ppc\ is newer than everything it is made from.
        Begin-Step 4 "Translating the game"
        $sync.Sub = -1
        $map = Join-Path $root "ppc\ppc_func_mapping.cpp"
        $fresh = Test-Path $map
        if ($fresh) {
            $t = (Get-Item $map).LastWriteTimeUtc
            foreach ($f in "config\Trials.toml.in", "config\switch_hints.txt", "config\leaf_functions.txt", "build\XenonRecomp\XenonRecomp\XenonRecomp.exe", "game\default.xex", "tools\switchscan") {
                $fp = Join-Path $root $f
                if ((Test-Path $fp) -and ((Get-Item $fp).LastWriteTimeUtc -gt $t)) { $fresh = $false }
            }
        }
        if ($fresh) { End-Step 4 $true }
        else {
            $env:PATH = "$(Split-Path $cfg.Python);$env:PATH"
            for ($pass = 1; $pass -le 3; $pass++) {
                $sync.Activity = $(if ($pass -eq 1) { "Translating the game" } else { "Translating the game (pass $pass)" })
                $out = Invoke-Cmd "`"$($cfg.Bash)`" regen.sh" $root ""
                $text = @($out) -join "`n"
                if ($text -notmatch 're-run regen\.sh') { break }
            }
            if ($text -match 'unrecognized instructions:\s+([1-9]\d*)') { throw "The recompiler found $($Matches[1]) unrecognized instructions. Is this the right game version?" }
            End-Step 4 $false
        }

        # 6. Compile the game.
        Begin-Step 5 "Compiling the game"
        Invoke-Vs "cmake -S . -B build" "" | Out-Null
        $out = Invoke-Vs "cmake --build build --target Trials" "Compiling the game"
        End-Step 5 ((@($out) -join "`n") -match 'ninja: no work to do')

        # 7. Install: exe and DLLs, game files, DLC, settings, shortcuts.
        Begin-Step 6 "Installing"
        $dest = $cfg.Dest
        New-Item -ItemType Directory -Force $dest | Out-Null
        foreach ($f in "Trials.exe", "Trials.pdb", "avcodec-62.dll", "avutil-60.dll", "swresample-6.dll") {
            Copy-Item -LiteralPath (Join-Path $root "build\$f") -Destination $dest -Force
        }
        Write-Log "Copied Trials.exe and its DLLs to $dest"
        $sync.Sub = 0.2
        $gameDest = Join-Path $dest "game"
        if (-not (Test-Path (Join-Path $gameDest "default.xex"))) {
            $sync.Activity = "Copying the game files"
            Copy-Item -LiteralPath (Join-Path $root "game") -Destination $gameDest -Recurse -Force
            Write-Log "Copied the game files to $gameDest"
        }
        $sync.Sub = 0.7
        foreach ($d in $cfg.Dlc) {
            $safe = ($d.Name -replace '[\\/:*?"<>|]', '').Trim()
            if (-not $safe) { $safe = Split-Path $d.Path -Leaf }
            $to = Join-Path $dest "dlc\$safe\5841095A\00000002"
            New-Item -ItemType Directory -Force $to | Out-Null
            $target = Join-Path $to (Split-Path $d.Path -Leaf)
            if (-not (Test-Path $target)) { Copy-Item -LiteralPath $d.Path -Destination $target }
            Write-Log "DLC: $($d.Name) -> $to"
        }
        $settings = Join-Path $dest "userdata\settings.ini"
        if ($cfg.Fullscreen) {
            New-Item -ItemType Directory -Force (Split-Path $settings) | Out-Null
            if (Test-Path $settings) {
                $txt = Get-Content -LiteralPath $settings -Raw
                if ($txt -match '(?m)^\s*fullscreen\s*=') { $txt = $txt -replace '(?m)^(\s*fullscreen\s*=).*$', '$1 1' } else { $txt = $txt.TrimEnd() + "`r`nfullscreen = 1`r`n" }
                Set-Content -LiteralPath $settings -Value $txt -NoNewline
            } else { "fullscreen = 1" | Set-Content -LiteralPath $settings }
            Write-Log "Set fullscreen = 1 in $settings"
        }
        $links = @()
        if ($cfg.ShortcutDir) {
            if ($cfg.Desktop -or $cfg.StartMenu) { $links += Join-Path $cfg.ShortcutDir "Trials HD.lnk" }
        } else {
            if ($cfg.Desktop) { $links += Join-Path ([Environment]::GetFolderPath("Desktop")) "Trials HD.lnk" }
            if ($cfg.StartMenu) { $links += Join-Path ([Environment]::GetFolderPath("Programs")) "Trials HD.lnk" }
        }
        if ($links) {
            $shell = New-Object -ComObject WScript.Shell
            foreach ($l in $links) {
                New-Item -ItemType Directory -Force (Split-Path $l) | Out-Null
                $s = $shell.CreateShortcut($l)
                $s.TargetPath = Join-Path $dest "Trials.exe"
                $s.WorkingDirectory = $dest
                $s.Description = "Trials HD (native Windows port)"
                $s.Save()
                Write-Log "Shortcut: $l"
            }
        }
        End-Step 6 $false
        Write-Log ""; Write-Log "Done."
    } catch {
        $msg = $_.Exception.Message
        if ($sync.Current -ge 0) { $sync.State[$sync.Current] = "failed" }
        $sync.Error = $msg
        Write-Log ""; Write-Log "ERROR: $msg"
    } finally {
        $logWriter.Dispose()
        $sync.Finished = $true
    }
}

$script:sync = $null
$script:running = $false
$script:startTime = $null
$script:lastSnap = [DateTime]::MinValue
$script:snapCount = 0

function Start-Install {
    $script:sync = [hashtable]::Synchronized(@{
        State = [object[]]::new($steps.Count); Current = -1; Sub = 0.0; Activity = "Starting..."
        Log = New-Object Collections.Concurrent.ConcurrentQueue[string]
        Pid = 0; Finished = $false; Error = $null; Cancel = $false; StepStart = @{}
    })
    for ($i = 0; $i -lt $steps.Count; $i++) { $script:sync.State[$i] = "pending"; $stepRows[$i].State = "x"; Set-StepVisual $stepRows[$i] "pending"; $stepRows[$i].Right.Text = "" }
    $dlcSel = @($script:dlc | Where-Object { $_.Check.IsChecked } | ForEach-Object { $_.Pkg })
    $cfg = @{
        Root = $root; Package = $script:pkg.Path; Dest = [IO.Path]::GetFullPath($ui.DestBox.Text.Trim())
        Dlc = $dlcSel; Desktop = [bool]$ui.DesktopChk.IsChecked; StartMenu = [bool]$ui.StartChk.IsChecked
        Fullscreen = [bool]$ui.FullChk.IsChecked; ShortcutDir = $ShortcutDir
        VcVars = $script:tools.VcVars; ClangDir = $script:tools.ClangDir; Git = $script:tools.Git
        Bash = $script:tools.Bash; Python = $script:tools.Python
        XenonRecompUrl = $XenonRecompUrl; FfmpegUrl = $FfmpegUrl
    }
    $script:dest = $cfg.Dest
    $ui.LogBox.Clear()
    $ui.InstallTitle.Text = "Installing"
    $ui.InstallLead.Text = "You can keep using your PC. Compiling keeps every CPU core busy for a while."
    $ui.InstallLead.Foreground = $win.FindResource("Sub")
    Show-Page 2
    $ui.NextBtn.IsEnabled = $true
    $rs = [runspacefactory]::CreateRunspace()
    $rs.ApartmentState = "STA"
    $rs.Open()
    $ps = [powershell]::Create()
    $ps.Runspace = $rs
    [void]$ps.AddScript($worker).AddArgument($script:sync).AddArgument($cfg)
    $script:psHandle = $ps.BeginInvoke()
    $script:ps = $ps
    $script:running = $true
    $script:startTime = Get-Date
    $timer.Start()
}

function Stop-Child {
    $procId = $script:sync.Pid
    if ($procId) { & taskkill.exe /T /F /PID $procId 2>&1 | Out-Null }
}

function Format-Duration([TimeSpan]$t) {
    if ($t.TotalHours -ge 1) { return "{0}h {1:D2}m" -f [int][Math]::Floor($t.TotalHours), $t.Minutes }
    return "{0}:{1:D2}" -f [int][Math]::Floor($t.TotalMinutes), $t.Seconds
}

$timer = New-Object Windows.Threading.DispatcherTimer
$timer.Interval = [TimeSpan]::FromMilliseconds(120)
$timer.Add_Tick({
    $s = $script:sync
    if (-not $s) { return }
    # Log lines
    $sb = New-Object Text.StringBuilder
    $line = $null
    while ($s.Log.TryDequeue([ref]$line)) { [void]$sb.AppendLine($line) }
    if ($sb.Length) {
        $ui.LogBox.AppendText($sb.ToString())
        if ($ui.LogBox.Text.Length -gt 300000) { $ui.LogBox.Text = $ui.LogBox.Text.Substring($ui.LogBox.Text.Length - 200000) }
        if ($ui.LogCard.Visibility -eq "Visible") { $ui.LogBox.ScrollToEnd() }
    }
    # Steps and progress
    $total = 0.0; $done = 0.0
    for ($i = 0; $i -lt $steps.Count; $i++) {
        $st = $s.State[$i]
        $row = $stepRows[$i]
        if ($st -eq "running" -and $row.State -ne "running") { $row.Start = Get-Date }
        Set-StepVisual $row $st
        $total += $steps[$i].Weight
        if ($st -eq "done" -or $st -eq "skipped") {
            $done += $steps[$i].Weight
            if ($st -eq "skipped") { $row.Right.Text = "already done" }
            elseif ($row.Start -and -not $row.Right.Text) { $row.Right.Text = Format-Duration ((Get-Date) - $row.Start) }
        } elseif ($st -eq "running") {
            $sub = [double]$s.Sub
            if ($sub -lt 0) { $sub = [Math]::Min(0.95, ((Get-Date) - $row.Start).TotalSeconds / $steps[$i].Expect) }
            $done += $steps[$i].Weight * [Math]::Max(0, [Math]::Min(1, $sub))
            $row.Right.Text = Format-Duration ((Get-Date) - $row.Start)
        } elseif ($st -eq "failed") { $row.Right.Text = "failed" }
    }
    $frac = $(if ($total) { $done / $total } else { 0 })
    $ui.BarFill.Width = [Math]::Max(0, $ui.BarTrack.ActualWidth * $frac)
    $ui.PctText.Text = "{0}%" -f [int][Math]::Floor(100 * $frac)
    $ui.ActivityText.Text = $s.Activity
    $elapsed = (Get-Date) - $script:startTime
    $ui.TimeText.Text = "Elapsed " + (Format-Duration $elapsed)
    if (((Get-Date) - $script:lastSnap).TotalSeconds -ge 20) {
        $script:lastSnap = Get-Date; $script:snapCount++
        Save-Snap ("install_{0:D3}" -f $script:snapCount)
    }

    if ($s.Finished) {
        $timer.Stop()
        $script:running = $false
        try { $script:ps.EndInvoke($script:psHandle); $script:ps.Runspace.Close(); $script:ps.Dispose() } catch { }
        if ($s.Error) {
            $script:exitCode = 1
            $cancelled = $s.Error -eq "Cancelled."
            $ui.InstallTitle.Text = $(if ($cancelled) { "Installation cancelled" } else { "Something went wrong" })
            $ui.InstallLead.Text = $(if ($cancelled) { "Nothing is lost: steps that finished are kept. Press Try again to continue." } else { $s.Error })
            $ui.InstallLead.Foreground = Brush $(if ($cancelled) { $colors.sub } else { "#FF8A80" })
            $ui.ActivityText.Text = $(if ($cancelled) { "Stopped" } else { "Stopped at: " + $steps[[Math]::Max(0, $s.Current)].Title })
            $ui.NextBtn.Content = "Try again"
            $ui.NextBtn.Style = $win.FindResource("Primary")
            $ui.BackBtn.Visibility = "Visible"
            $ui.OpenLogBtn.Visibility = "Visible"
            Save-Snap "failed"
            if ($ExitWhenDone) { $script:forceClose = $true; $win.Close() }
        } else {
            $ui.ActivityText.Text = "Finished in " + (Format-Duration $elapsed)
            $ui.BarFill.Width = $ui.BarTrack.ActualWidth; $ui.PctText.Text = "100%"
            $ui.DoneWhere.Text = "Installed to $script:dest"
            Save-Snap "install_final"
            Show-Page 3
            if ($ExitWhenDone) { $script:forceClose = $true; $win.Close() }
        }
    }
})

# ---- Buttons and window ----------------------------------------------------------------------

$ui.NextBtn.Add_Click({
    switch ($script:page) {
        0 { Show-Page 1 }
        1 { if ($ui.PkgBox.Text.Trim('"', ' ') -ne "$($script:pkg.Path)") { Set-Package $ui.PkgBox.Text.Trim('"', ' ') }
            if ($script:pkg) { Start-Install } }
        2 {
            if ($script:running) {
                $r = [Windows.MessageBox]::Show($win, "Stop the installation? Finished steps are kept.", "Trials HD Installer", "YesNo", "Question")
                if ($r -eq "Yes") { $script:sync.Cancel = $true; Stop-Child; $ui.NextBtn.IsEnabled = $false; $ui.ActivityText.Text = "Stopping..." }
            } else { Start-Install }
        }
        3 { $win.Close() }
    }
})
$ui.BackBtn.Add_Click({ if (-not $script:running) { Show-Page ([Math]::Max(0, [Math]::Min($script:page, 2) - 1)) } })
$ui.RecheckBtn.Add_Click({ Update-PathFromRegistry; Update-Requirements })
$ui.FixBtn.Add_Click({ Start-ToolInstall })
$ui.DetailsBtn.Add_Click({
    if ($ui.LogCard.Visibility -eq "Visible") {
        $ui.LogCard.Visibility = "Collapsed"; $ui.StepsCard.Visibility = "Visible"; $ui.DetailsBtn.Content = "Show details"
    } else {
        $ui.LogCard.Visibility = "Visible"; $ui.StepsCard.Visibility = "Collapsed"; $ui.DetailsBtn.Content = "Hide details"; $ui.LogBox.ScrollToEnd()
    }
})
$ui.OpenLogBtn.Add_Click({ Start-Process notepad.exe (Join-Path $root "work\install.log") })
$ui.PlayBtn.Add_Click({ Start-Process (Join-Path $script:dest "Trials.exe") -WorkingDirectory $script:dest })
$ui.OpenFolderBtn.Add_Click({ Start-Process explorer.exe $script:dest })
$ui.MinBtn.Add_Click({ $win.WindowState = "Minimized" })
$ui.CloseBtn.Add_Click({ $win.Close() })
$ui.TitleBar.Add_MouseLeftButtonDown({ $win.DragMove() })
$ui.Sidebar.Add_MouseLeftButtonDown({ $win.DragMove() })

$script:forceClose = $false
$win.Add_Closing({
    param($sender, $e)
    if ($script:running -and -not $script:forceClose) {
        $r = [Windows.MessageBox]::Show($win, "The installation is still running. Stop it and close?", "Trials HD Installer", "YesNo", "Warning")
        if ($r -ne "Yes") { $e.Cancel = $true; return }
        $script:sync.Cancel = $true; Stop-Child
    }
})

$win.Add_ContentRendered({
    Show-Page 0
    if ($Auto) {
        if (-not $script:reqOk) { $script:exitCode = 2; Save-Snap "auto_requirements_failed"; if ($ExitWhenDone) { $win.Close() }; return }
        if ($NoShortcuts) { $ui.DesktopChk.IsChecked = $false; $ui.StartChk.IsChecked = $false }
        Show-Page 1
        if (-not $script:pkg) { $script:exitCode = 2; Save-Snap "auto_no_package"; if ($ExitWhenDone) { $win.Close() }; return }
        # A moment on the game page so it can be seen, then start.
        $script:autoTimer = New-Object Windows.Threading.DispatcherTimer
        $script:autoTimer.Interval = [TimeSpan]::FromSeconds(2)
        $script:autoTimer.Add_Tick({ $script:autoTimer.Stop(); Start-Install })
        $script:autoTimer.Start()
    }
})

[void]$win.ShowDialog()
exit $script:exitCode

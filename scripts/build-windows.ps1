$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if ($PSScriptRoot -match 'scripts$') {
    $RootDir = Split-Path -Parent $PSScriptRoot
}

# target: x64 (default) or arm64 (`build-windows.ps1 release arm64`, or DEARSQL_ARCH=arm64)
$Arch = if ($env:DEARSQL_ARCH) { $env:DEARSQL_ARCH.ToLower() } else { "x64" }
if ($args -contains "arm64") { $Arch = "arm64" }
$HostArm = $env:PROCESSOR_ARCHITECTURE -eq "ARM64"
if ($Arch -eq "arm64") {
    $VcTools = "Microsoft.VisualStudio.Component.VC.Tools.ARM64"
    $VcvarsArch = if ($HostArm) { "arm64" } else { "x64_arm64" }
    $CMakePlatform = "ARM64"
} else {
    $VcTools = "Microsoft.VisualStudio.Component.VC.Tools.x86.x64"
    $VcvarsArch = if ($HostArm) { "arm64_x64" } else { "x64" }
    $CMakePlatform = "x64"
}
$Triplet = "$Arch-windows-static"

# Always set up MSVC environment via vcvarsall (ensures INCLUDE/LIB are correct,
# even if cl.exe is on PATH from another source like Strawberry Perl's toolchain)
$vsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
# the cmake generator follows the installed visual studio (the arm runner has 2026 only)
$Generator = "Visual Studio 17 2022"
# visual studio 2026's vcvarsall points VCPKG_ROOT at its bundled vcpkg: keep ours
$KeepVcpkgRoot = $env:VCPKG_ROOT
if (Test-Path $vsWhere) {
    $vsPath = & $vsWhere -latest -products * -requires $VcTools -property installationPath
    $vsMajor = (& $vsWhere -latest -products * -requires $VcTools -property installationVersion) -replace '\..*$', ''
    if ($vsMajor -eq "18") { $Generator = "Visual Studio 18 2026" }
    if ($vsPath) {
        $vcvarsall = "$vsPath\VC\Auxiliary\Build\vcvarsall.bat"
        if (Test-Path $vcvarsall) {
            Write-Host "Loading MSVC environment..."
            cmd /c "`"$vcvarsall`" $VcvarsArch && set" | ForEach-Object {
                if ($_ -match '^([^=]+)=(.*)$') {
                    [System.Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], "Process")
                }
            }
        }
    }
}
$env:VCPKG_ROOT = $KeepVcpkgRoot # unset again if it was unset: the lookup below then applies
if (-not (Get-Command cl -ErrorAction SilentlyContinue)) {
    Write-Error "MSVC compiler (cl.exe) not found. Install Visual Studio with C++ workload, or run from a Developer Command Prompt."
    exit 1
}

# Load app metadata
$metadata = @{}
Get-Content "$RootDir\APP_METADATA" | ForEach-Object {
    if ($_ -match '^(\w+)=(.*)$') {
        $metadata[$Matches[1]] = $Matches[2]
    }
}
$AppName = $metadata["APP_NAME"]

# Check for vcpkg
if (-not $env:VCPKG_ROOT) {
    if (Test-Path "$HOME\vcpkg") {
        $env:VCPKG_ROOT = "$HOME\vcpkg"
    } elseif (Test-Path "C:\vcpkg") {
        $env:VCPKG_ROOT = "C:\vcpkg"
    } else {
        Write-Error @"
vcpkg not found. Install it with:
  git clone https://github.com/microsoft/vcpkg.git C:\vcpkg
  C:\vcpkg\bootstrap-vcpkg.bat
"@
        exit 1
    }
}
Write-Host "Using vcpkg at: $env:VCPKG_ROOT"

# Parse arguments
$BuildType = "Debug"
$BuildDir = "$RootDir\build"
$Reconfigure = $false
foreach ($arg in $args) {
    switch ($arg) {
        "release" { $BuildType = "Release"; $BuildDir = "$RootDir\build_release" }
        "--reconfigure" { $Reconfigure = $true }
    }
}
# arm64 builds keep their own tree: vcpkg_installed and the cache are per triplet
if ($Arch -eq "arm64") { $BuildDir = "${BuildDir}_arm64" }
if ($env:BUILD_DIR_OVERRIDE) {
    $BuildDir = $env:BUILD_DIR_OVERRIDE
}

# Generate .ico from .png if needed
$icoPath = "$RootDir\assets\appicon.ico"
$pngPath = "$RootDir\assets\appicon.png"
if (-not (Test-Path $icoPath) -and (Test-Path $pngPath)) {
    Write-Host "Converting appicon.png to appicon.ico..."
    Add-Type -AssemblyName System.Drawing
    $png = [System.Drawing.Image]::FromFile($pngPath)
    $icon = [System.Drawing.Icon]::FromHandle($png.GetHicon())
    $stream = [System.IO.File]::Create($icoPath)
    $icon.Save($stream)
    $stream.Close()
    $icon.Dispose()
    $png.Dispose()
}

# Only run cmake configure if build dir doesn't exist or CMakeCache is missing
if (-not (Test-Path "$BuildDir\CMakeCache.txt") -or $Reconfigure) {
    Write-Host "Configuring CMake ($BuildType, $Arch)..."
    cmake -S "$RootDir" -B "$BuildDir" `
        -G "$Generator" `
        -A "$CMakePlatform" `
        "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake" `
        "-DVCPKG_TARGET_TRIPLET=$Triplet" # quoted: powershell leaves $vars in a bare -D... literal
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
    Write-Host "Skipping CMake configure (already configured). Use --reconfigure to force."
}

Write-Host "Building $AppName..."
cmake --build "$BuildDir" --config "$BuildType" --target dearsql
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Build complete: $BuildDir\$AppName.exe"

$ErrorActionPreference = 'Stop'

# the inno setup installer (packaging/windows/DearSQL.iss): per user, so it lands in the
# local app data of whoever runs choco. arm64 machines get the native build
$arm64 = $env:PROCESSOR_ARCHITECTURE -eq 'ARM64' -or $env:PROCESSOR_ARCHITEW6432 -eq 'ARM64'
$arch = if ($arm64) { 'arm64' } else { 'x64' }
$checksums = @{ x64 = '__SHA256_X64__'; arm64 = '__SHA256_ARM64__' }

$packageArgs = @{
  packageName    = $env:ChocolateyPackageName
  fileType       = 'exe'
  url64bit       = "https://github.com/dunkbing/dearsql/releases/download/v$($env:ChocolateyPackageVersion)/DearSQL-$arch-setup.exe"
  checksum64     = $checksums[$arch]
  checksumType64 = 'sha256'
  # /launch=no: a package install doesn't open the app
  silentArgs     = '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- /launch=no'
  validExitCodes = @(0)
}
Install-ChocolateyPackage @packageArgs

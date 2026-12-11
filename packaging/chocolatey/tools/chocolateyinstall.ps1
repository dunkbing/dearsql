$ErrorActionPreference = 'Stop'

# the inno setup installer (packaging/windows/DearSQL.iss): per user, so it lands in the
# local app data of whoever runs choco. arm64 machines get the native build. url and checksum
# stay literal pairs: the community validator only sees a checksum written next to its url
$release = "https://github.com/dunkbing/dearsql/releases/download/v$($env:ChocolateyPackageVersion)"
$packageArgs = @{
  packageName    = $env:ChocolateyPackageName
  fileType       = 'exe'
  url64bit       = "$release/DearSQL-x64-setup.exe"
  checksum64     = '__SHA256_X64__'
  checksumType64 = 'sha256'
  # /launch=no: a package install doesn't open the app
  silentArgs     = '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- /launch=no'
  validExitCodes = @(0)
}
if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64' -or $env:PROCESSOR_ARCHITEW6432 -eq 'ARM64') {
  $packageArgs.url64bit = "$release/DearSQL-arm64-setup.exe"
  $packageArgs.checksum64 = '__SHA256_ARM64__'
}
Install-ChocolateyPackage @packageArgs

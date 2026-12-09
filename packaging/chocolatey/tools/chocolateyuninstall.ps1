$ErrorActionPreference = 'Stop'

# inno registers "DearSQL <version>" under the user's uninstall key. only its own uninstaller:
# a machine still listing the msi older versions shipped ("DearSQL", MsiExec) keeps that one
[array]$keys = Get-UninstallRegistryKey -SoftwareName 'DearSQL*' |
  Where-Object { $_.UninstallString -like '*unins*.exe*' }
foreach ($key in $keys) {
  Uninstall-ChocolateyPackage -PackageName $env:ChocolateyPackageName -FileType 'exe' `
    -SilentArgs '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART' `
    -File ($key.UninstallString -replace '"', '')
}

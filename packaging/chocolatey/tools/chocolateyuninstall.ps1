$ErrorActionPreference = 'Stop'

# inno registers "DearSQL <version>" under the user's uninstall key. only its own uninstaller:
# a machine still listing the windows installer package older versions shipped keeps that one
[array]$keys = Get-UninstallRegistryKey -SoftwareName 'DearSQL*' |
  Where-Object { $_.UninstallString -like '*unins*.exe*' }
foreach ($key in $keys) {
  Uninstall-ChocolateyPackage -PackageName $env:ChocolateyPackageName -FileType 'exe' `
    -SilentArgs '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART' `
    -File ($key.UninstallString -replace '"', '')
}

$ErrorActionPreference='Stop'
$PSNativeCommandUseErrorActionPreference=$true
Push-Location $PSScriptRoot
try {
    xmake f -y -p windows -a x64 -m releasedbg --runtimes=MT
    xmake -y -j 8 VATSWeaponRange
    # Keep commonlib source diagnostics relative, without shifting offsets.
    $dll = Join-Path $PSScriptRoot 'dist/F4SE/Plugins/VATSWeaponRange.dll'
    $image = [IO.File]::ReadAllBytes($dll)
    $prefix = [Text.Encoding]::UTF8.GetBytes("$PSScriptRoot\")
    $latin = [Text.Encoding]::Latin1
    $path = $latin.GetString($prefix) + 'vendor\commonlibf4\include\F4SE/Interfaces.h' + [char]0
    $pos = $latin.GetString($image).IndexOf($path,[StringComparison]::Ordinal)
    if ($pos -ge 0) {
        [Text.Encoding]::ASCII.GetBytes('VATSWeaponRange/'.PadRight($prefix.Length,'/')).CopyTo($image,$pos)
        [IO.File]::WriteAllBytes($dll,$image)
    }
    $config = 'MCM/Config/VATSWeaponRange'
    Get-Content "$config/config.json" -Raw | ConvertFrom-Json | Out-Null
    New-Item -ItemType Directory -Force "dist/$config" | Out-Null
    Copy-Item "$config/config.json","$config/settings.ini" "dist/$config" -Force
    Get-FileHash $dll,"dist/$config/config.json","dist/$config/settings.ini"
} finally { Pop-Location }

# Builds dist\Kliq-VERSION-windows.zip. Run it on Windows; see docs/BUILDING.md for what it needs.
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    $version = (Get-Content VERSION -Raw).Trim()
    if (-not (Select-String -Path core\release.blood -SimpleMatch "VERSION: str = `"$version`"" -Quiet)) { throw "core\release.blood has another version than VERSION ($version)" }
    $out = 'build\windows\Kliq'
    New-Item -ItemType Directory -Force $out, 'dist' | Out-Null
    & blood build kliq.main -o "$out\Kliq.exe"
    if ($LASTEXITCODE -ne 0) { throw "blood build failed ($LASTEXITCODE)" }
    Copy-Item LICENSE, THIRD-PARTY.md $out -Force
    Copy-Item licenses $out -Recurse -Force
    $zip = "dist\Kliq-$version-windows.zip"
    Compress-Archive -Path "$out\Kliq.exe", "$out\LICENSE", "$out\THIRD-PARTY.md", "$out\licenses" -DestinationPath $zip -Force
    Write-Output "Built $zip"
} finally {
    Pop-Location
}

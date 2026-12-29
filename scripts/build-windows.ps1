# Builds dist\Kliq-VERSION-windows.zip. Run it on Windows; see README.md for what it needs.
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    $version = (Get-Content VERSION -Raw).Trim()
    $out = 'build\windows\Kliq'
    New-Item -ItemType Directory -Force $out, 'dist' | Out-Null
    & blood build kliq.main -o "$out\Kliq.exe"
    if ($LASTEXITCODE -ne 0) { throw "blood build failed ($LASTEXITCODE)" }
    # The tray icon is read from this file.
    Copy-Item assets\Kliq.ico, THIRD-PARTY.md $out -Force
    Copy-Item licenses $out -Recurse -Force
    $zip = "dist\Kliq-$version-windows.zip"
    Compress-Archive -Path "$out\Kliq.exe", "$out\Kliq.ico", "$out\THIRD-PARTY.md", "$out\licenses" -DestinationPath $zip -Force
    Write-Output "Built $zip"
} finally {
    Pop-Location
}

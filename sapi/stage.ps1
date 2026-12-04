<#
Puts the DECtalk USB SAPI voices together in one folder, laid out as they
are installed, from the 32-bit and 64-bit MSVC builds:

    build\sapi-stage\
        dtusb_sapi_settings.exe     opens the settings window (64-bit)
        x86\dtusb_sapi_settings.exe the same, for 32-bit Windows
        settings.ps1                the settings window
        x86\dtusb_sapi.dll          for 32-bit programs
        x64\dtusb_sapi.dll          for 64-bit programs
        README.md, LICENSE, LICENSE-Panthera.txt

    powershell -NoProfile -ExecutionPolicy Bypass -File sapi\stage.ps1 [-Build32 FOLDER] [-Build64 FOLDER] [-Out FOLDER]

The settings window registers the DLLs from where they are, so voices
registered from this folder stop working if it is moved or deleted; the
installer puts the same layout in Program Files.
#>
param(
    [string]$Build32,
    [string]$Build64,
    [string]$Out
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (!$Build32) { $Build32 = Join-Path $root 'build\msvc32' }
if (!$Build64) { $Build64 = Join-Path $root 'build\msvc64' }
if (!$Out) { $Out = Join-Path $root 'build\sapi-stage' }

$files = [ordered]@{
    'x86\dtusb_sapi.dll'        = Join-Path $Build32 'sapi\dtusb_sapi.dll'
    'x64\dtusb_sapi.dll'        = Join-Path $Build64 'sapi\dtusb_sapi.dll'
    'dtusb_sapi_settings.exe'   = Join-Path $Build64 'sapi\dtusb_sapi_settings.exe'
    'x86\dtusb_sapi_settings.exe' = Join-Path $Build32 'sapi\dtusb_sapi_settings.exe'
    'settings.ps1'              = Join-Path $PSScriptRoot 'settings.ps1'
    'README.md'                 = Join-Path $PSScriptRoot 'README.md'
    'LICENSE-Panthera.txt'      = Join-Path $PSScriptRoot 'LICENSE-Panthera.txt'
    'LICENSE'                   = Join-Path $root 'LICENSE'
}
foreach ($source in $files.Values) {
    if (!(Test-Path -LiteralPath $source)) { throw "$source is missing: build the MSVC folders first (see the README)." }
}
# a Debug build is about three times slower, too slow to keep the sound going
foreach ($build in $Build32, $Build64) {
    $type = Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') -Pattern '^CMAKE_BUILD_TYPE:STRING=(.*)$' |
        ForEach-Object { $_.Matches[0].Groups[1].Value }
    if ($type -ne 'Release') { throw "$build is a '$type' build. Configure it with -DCMAKE_BUILD_TYPE=Release and build it again." }
}
foreach ($name in $files.Keys) {
    $target = Join-Path $Out $name
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
    Copy-Item -LiteralPath $files[$name] -Destination $target -Force
}
# installer.iss writes the installer beside this folder: the ones from
# earlier versions go, so only the one about to be built is left
$installers = Split-Path -Parent $Out
foreach ($old in @(Get-ChildItem -LiteralPath $installers -Filter 'dtusb-sapi-*-setup.exe' -File -ErrorAction SilentlyContinue)) {
    Remove-Item -LiteralPath $old.FullName -Force
    Write-Output "Removed the old installer $($old.Name)"
}
Write-Output "Staged in $Out"

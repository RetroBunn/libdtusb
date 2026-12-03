<#
Builds the test kit for trying the drop-in DLLs with a screen reader:
build\jaws-test\ and build\jaws-test.zip. It holds this folder's scripts,
the MSVC builds of dtusbd64.dll and dtusbd.dll (no Visual C++ runtime
needed), and the speech modules.

    powershell -ExecutionPolicy Bypass -File drivers\kit\make-kit.ps1 -Firmware FOLDER

-Firmware defaults to $env:DTUSB_FIRMWARE. The kit holds the firmware, so
it is for your own use, like the firmware itself.
#>
param(
    [string]$Firmware = $env:DTUSB_FIRMWARE,
    [string]$Out
)
$ErrorActionPreference = "Stop"
$Root = Split-Path (Split-Path $PSScriptRoot)
if (-not $Out) { $Out = Join-Path $Root "build\jaws-test" }
if (-not $Firmware) { throw "Give -Firmware FOLDER (the DTU*.BIN speech modules), or set DTUSB_FIRMWARE." }
$modules = @(Get-ChildItem -LiteralPath $Firmware -Filter "DTU*.BIN")
if (-not $modules) { throw "No DTU*.BIN speech modules in $Firmware." }
$dlls = @{
    "dtusbd64.dll" = (Join-Path $Root "build\msvc64\dtusbd64.dll")
    "dtusbd.dll"   = (Join-Path $Root "build\msvc32\dtusbd.dll")
}
foreach ($d in $dlls.Values) {
    if (-not (Test-Path -LiteralPath $d)) { throw "$d is missing: build the MSVC folders first (see the README)." }
    # a Debug build is about three times slower, too slow to keep the sound going
    $cache = Join-Path (Split-Path $d) "CMakeCache.txt"
    $type = Select-String -LiteralPath $cache -Pattern "^CMAKE_BUILD_TYPE:STRING=(.*)$" | ForEach-Object { $_.Matches[0].Groups[1].Value }
    if ($type -ne "Release") {
        throw "$(Split-Path $d) is a '$type' build. Configure it with -DCMAKE_BUILD_TYPE=Release and build it again: other builds are too slow, and the speech breaks up."
    }
}

if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out -Recurse -Force }
New-Item -ItemType Directory -Path $Out | Out-Null
# text files with Windows line endings, for Notepad and cmd
foreach ($f in Get-ChildItem -LiteralPath $PSScriptRoot -File) {
    if ($f.Name -eq "make-kit.ps1") { continue }
    $text = [IO.File]::ReadAllText($f.FullName) -replace "`r?`n", "`r`n"
    [IO.File]::WriteAllText((Join-Path $Out $f.Name), $text)
}
foreach ($name in $dlls.Keys) { Copy-Item -LiteralPath $dlls[$name] -Destination (Join-Path $Out $name) }
$modules | Copy-Item -Destination $Out

$zip = "$Out.zip"
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip }
Compress-Archive -Path $Out -DestinationPath $zip
Write-Host "Kit: $Out"
Write-Host "Zip: $zip ($([Math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"

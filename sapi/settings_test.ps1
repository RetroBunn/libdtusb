<#
Tests of the DECtalk USB SAPI settings program (settings.ps1), without
showing its window and without touching this machine's settings or the
registry: the settings files and the module folder are scratch ones, through
the same environment variables the engine DLL honours.

    powershell -NoProfile -ExecutionPolicy Bypass -STA -File sapi\settings_test.ps1
#>
$ErrorActionPreference = 'Stop'
$failures = 0
function Check([bool]$ok, [string]$what) {
    if ($ok) { Write-Output "ok   $what" } else { Write-Output "FAIL $what"; $script:failures++ }
}

$scratch = Join-Path ([IO.Path]::GetTempPath()) ('dtusb_settings_test_' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $scratch | Out-Null
$env:DTUSB_SAPI_FIRMWARE = Join-Path $scratch 'firmware'
$env:DTUSB_SAPI_SETTINGS_USER = Join-Path $scratch 'user\sapi.toml'
$env:DTUSB_SAPI_SETTINGS_MACHINE = Join-Path $scratch 'machine\settings\sapi.toml'
New-Item -ItemType Directory -Path $env:DTUSB_SAPI_FIRMWARE | Out-Null
'not a real module' | Set-Content -LiteralPath (Join-Path $env:DTUSB_SAPI_FIRMWARE 'DTUUSENG.BIN')
'not a real module' | Set-Content -LiteralPath (Join-Path $env:DTUSB_SAPI_FIRMWARE 'dtugermn.bin')

try {
    . (Join-Path $PSScriptRoot 'settings.ps1') -NoWindow

    # --- the window ---------------------------------------------------------
    $all = New-Object Collections.ArrayList
    function Add-Controls($parent) { foreach ($c in $parent.Controls) { [void]$all.Add($c); Add-Controls $c } }
    Add-Controls $form
    $interactive = @($all | Where-Object { $_ -is [Windows.Forms.ButtonBase] -or $_ -is [Windows.Forms.ListControl] -or $_ -is [Windows.Forms.UpDownBase] })
    $unnamed = @($interactive | Where-Object { !$_.AccessibleName -and !($_.Text -replace '&', '') })
    Check ($interactive.Count -ge 12 -and !$unnamed.Count) 'every control has a name a screen reader can say'
    $keys = @($all | Where-Object { $_.Text -match '&(\w)' } | ForEach-Object { if ($_.Text -match '&(\w)') { $matches[1].ToUpper() } })
    $dupes = @($keys | Group-Object | Where-Object Count -gt 1 | ForEach-Object Name)
    Check (!$dupes.Count -and $keys.Count -ge 13) ('every access key is used once ({0})' -f ($keys -join ''))
    Check ($label.TabIndex -eq $list.TabIndex - 1) 'the Languages label comes just before its list, so its access key lands there'
    Check ($inflLabel.TabIndex -eq $inflection.TabIndex - 1) 'and Inflection before its box'

    # --- the list -----------------------------------------------------------
    $registered = @(Get-RegisteredModules)
    $usState = if ('useng' -in $registered) { 'US English - 9 voices registered' } else { 'US English - installed, voices not registered' }
    Check ($list.Items.Count -eq 6 -and $list.Items[0] -eq $usState) "the list says US English is installed ($($list.Items[0]))"
    Check ($list.Items[5] -like 'German - *' -and $list.Items[5] -notlike '*not installed') 'and German, whose file name is in lower case'
    Check ($list.Items[1] -eq 'UK English - not installed' -or 'ukeng' -in $registered) 'and UK English is not'
    Check ($status.Text -eq ('Speech modules in {0}: US English, German.' -f $env:DTUSB_SAPI_FIRMWARE)) 'the status names the folder and what is in it'
    $list.SetItemChecked(5, $true)
    Refresh-List
    Check ((Get-CheckedIds) -join ',' -eq 'germn') 'checks survive the list being refreshed'

    # --- settings -----------------------------------------------------------
    Check (!$acceptCommands.Checked -and !$filter.Checked -and $classicVoices.Checked -and $inflection.Value -eq 50 -and !$diagnostics.Checked) 'the settings start at their defaults, the classic voices on'
    $acceptCommands.Checked = $true
    $inflection.Value = 30
    Check ((Get-SettingsFileValue $env:DTUSB_SAPI_SETTINGS_USER 'AcceptCommands') -eq 1 -and
           (Get-SettingsFileValue $env:DTUSB_SAPI_SETTINGS_MACHINE 'AcceptCommands') -eq 1) 'a setting goes to this user''s file and the machine''s'
    Check ((Get-SettingsFileValue $env:DTUSB_SAPI_SETTINGS_USER 'Inflection') -eq 30) 'Inflection too'
    Check ((Get-SettingsArgument) -eq 'AcceptCommands=1;Inflection=30') 'only the settings that were set travel to an elevated trip'
    $text = Get-Content -LiteralPath $env:DTUSB_SAPI_SETTINGS_USER -Raw
    Check ($text -match '(?m)^AcceptCommands = 1\r?$' -and $text -match '(?m)^Inflection = 30\r?$') 'in the flat TOML the engine reads'
    $classicVoices.Checked = $false
    Check ((Get-SettingsFileValue $env:DTUSB_SAPI_SETTINGS_USER 'ClassicVoices') -eq 0 -and
           (Get-SettingsFileValue $env:DTUSB_SAPI_SETTINGS_MACHINE 'ClassicVoices') -eq 0) 'the classic voices turned off are saved as 0'
    $classicVoices.Checked = $true

    'Inflection = "loud"', 'OutputFilter = true', '# comment', 'Diagnostics = 2 # trailing', 'broken line' |
        Set-Content -LiteralPath (Join-Path $scratch 'hand.toml')
    $hand = Join-Path $scratch 'hand.toml'
    Check ($null -eq (Get-SettingsFileValue $hand 'Inflection') -and (Get-SettingsFileValue $hand 'OutputFilter') -eq 1 -and
           (Get-SettingsFileValue $hand 'Diagnostics') -eq 2) 'a hand-edited file is read as the engine reads it'

    Remove-Item -LiteralPath $env:DTUSB_SAPI_SETTINGS_MACHINE
    Set-MachineSettings 'AcceptCommands=1;Bogus=3;Inflection=x;OutputFilter=1'
    $machine = Read-SettingsFile $env:DTUSB_SAPI_SETTINGS_MACHINE
    Check ($machine.Count -eq 2 -and (Get-SettingsFileValue $env:DTUSB_SAPI_SETTINGS_MACHINE 'OutputFilter') -eq 1) 'the machine''s file takes only known settings with numbers'

    # --- the elevated trips' helpers ------------------------------------------
    Check ((ConvertTo-Argument 'E:\') -eq '"E:\\"' -and (ConvertTo-Argument 'a"b') -eq '"a\"b"' -and
           (ConvertTo-Argument 'C:\Program Files\x') -eq '"C:\Program Files\x"') 'arguments are quoted as Windows reads them'
    $s = @(Get-ComServers -Os64 $true -Process64 $true -Root 'C:\W' -Stage 'C:\S' -Arm64 $false)
    Check ($s.Count -eq 2 -and $s[0].Exe -eq 'C:\W\SysWOW64\regsvr32.exe' -and $s[0].Dll -eq 'C:\S\x86\dtusb_sapi.dll' -and
           $s[1].Exe -eq 'C:\W\System32\regsvr32.exe' -and $s[1].Dll -eq 'C:\S\x64\dtusb_sapi.dll') '64-bit Windows registers both DLLs, each with its own regsvr32'
    $s = @(Get-ComServers -Os64 $true -Process64 $false -Root 'C:\W' -Stage 'C:\S' -Arm64 $false)
    Check ($s[1].Exe -eq 'C:\W\Sysnative\regsvr32.exe') 'from a 32-bit PowerShell, through Sysnative'
    $s = @(Get-ComServers -Os64 $false -Process64 $false -Root 'C:\W' -Stage 'C:\S' -Arm64 $false)
    Check ($s.Count -eq 1 -and $s[0].Exe -eq 'C:\W\System32\regsvr32.exe' -and $s[0].Dll -eq 'C:\S\x86\dtusb_sapi.dll') '32-bit Windows registers the 32-bit DLL only'
    Check ((Get-ModuleForFile 'D:\fw\dtugermn.bin').Id -eq 'germn' -and $null -eq (Get-ModuleForFile 'D:\fw\README.TXT')) 'module files are recognised by name'
    Check (((Resolve-Ids 'germn,bogus,useng') -join ',') -eq 'germn,useng' -and ((Resolve-Ids 'present') -join ',') -eq 'useng,germn' -and
           (Resolve-Ids 'all').Count -eq 6 -and !(Resolve-Ids '').Count) '-Modules takes a list, present, registered or all'
    $line = Format-ElevatedArguments 'C:\Program Files\x\settings.ps1' @('-Register', '-Modules', 'useng')
    Check ($line -like '*-File "C:\Program Files\x\settings.ps1" -Register -Modules useng') 'the elevated command line runs this script'
} finally {
    Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue
}
if ($failures) { Write-Output "$failures failed"; exit 1 } else { Write-Output 'all passed'; exit 0 }

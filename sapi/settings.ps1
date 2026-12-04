<#
DECtalk USB SAPI settings: the speech modules, which languages' voices are
registered with SAPI, and the engine's settings.

Adapted from Panthera Speech's SAPI settings program (sapi/settings.ps1),
Copyright (c) 2026 Tamas Geczy, MIT License: see LICENSE-Panthera.txt.

Run without arguments for the window. The switches are the trips the window
makes with administrator rights, one task each:

  -Register -Modules useng,germn      register the engine and these languages' voices
  -Unregister -Modules germn          unregister these languages' voices
  -AddModules "a.BIN|b.BIN"           copy speech modules into the module folder
  -RemoveModules germn                unregister these languages' voices and delete their modules
  -Repair                             set the folders' permissions only

-Modules may also be `present` (the modules in the folder), `registered` (the
languages registered now) or `all`, which the installer uses.

Every one of them also sets the folders' permissions and copies this user's
settings (-MirrorSettings) into the machine's settings file. -NoWindow builds
the window without showing it, for the test.
#>
param([switch]$Register, [switch]$Unregister, [string]$Modules, [string]$AddModules, [string]$RemoveModules,
      [switch]$Repair, [string]$MirrorSettings, [switch]$NoWindow)

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing

$stage = $PSScriptRoot
$settingsScript = $PSCommandPath
$Title = 'DECtalk USB SAPI'

#: The six language modules, in the unit's slot order.
$ModuleTable = @(
    [pscustomobject]@{ Id = 'useng'; Name = 'US English'; File = 'DTUUSENG.BIN' }
    [pscustomobject]@{ Id = 'ukeng'; Name = 'UK English'; File = 'DTUUKENG.BIN' }
    [pscustomobject]@{ Id = 'cspan'; Name = 'Castilian Spanish'; File = 'DTUCSPAN.BIN' }
    [pscustomobject]@{ Id = 'lspan'; Name = 'Latin American Spanish'; File = 'DTULSPAN.BIN' }
    [pscustomobject]@{ Id = 'frnch'; Name = 'French'; File = 'DTUFRNCH.BIN' }
    [pscustomobject]@{ Id = 'germn'; Name = 'German'; File = 'DTUGERMN.BIN' }
)
#: Paul, Betty, Harry, Frank, Dennis, Kit, Ursula, Rita and Wendy.
$SpeakerCount = 9
$TokenPrefix = 'libdtusb_'

#: %ProgramData%, named rather than hard-coded because Windows need not be on C:.
$common = if ($env:ProgramData) { $env:ProgramData } else { $env:ALLUSERSPROFILE }

# **The module folder is read by programs running as SYSTEM -- a screen
# reader at the Windows sign-in screen -- so only administrators may write to
# it.** It holds the speech modules, which the emulator runs, and the drop-in
# DLLs' dtusb.ini, whose log= setting has a SYSTEM program write a file
# wherever it says. A folder any account could write to would be a way for
# that account to make SYSTEM do things. The machine's settings file is in a
# folder of its own below it, which every account may write, so that the
# settings its owner chose last are what the sign-in screen speaks with.
# The environment overrides are the DLL's own, for the test.
$firmware = if ($env:DTUSB_SAPI_FIRMWARE) { $env:DTUSB_SAPI_FIRMWARE } else { Join-Path $common 'libdtusb' }
$userSettingsFile = if ($env:DTUSB_SAPI_SETTINGS_USER) { $env:DTUSB_SAPI_SETTINGS_USER }
                    elseif ($env:APPDATA) { Join-Path $env:APPDATA 'libdtusb\sapi.toml' } else { $null }
$machineSettingsFile = if ($env:DTUSB_SAPI_SETTINGS_MACHINE) { $env:DTUSB_SAPI_SETTINGS_MACHINE }
                       else { Join-Path $common 'libdtusb\settings\sapi.toml' }
#: This tool's own state (the languages someone said no to), this person's alone.
$toolKey = 'HKCU:\Software\libdtusb\SAPI'

#: The settings the engine DLL reads, all of them numbers.
$SettingKinds = [ordered]@{ AcceptCommands = 'DWord'; OutputFilter = 'DWord'; ClassicVoices = 'DWord'; Inflection = 'DWord'; Diagnostics = 'DWord' }
$SettingNames = @($SettingKinds.Keys)

# --- the settings files ----------------------------------------------------
# Flat TOML, as the DLL reads it: `Name = 1`, `Name = "word"`, `# comments`.
# A line that does not parse is left out, which is the DLL's rule too.

function Read-SettingsFile([string]$path) {
    $table = New-Object Collections.ArrayList
    if (!$path -or !(Test-Path -LiteralPath $path)) { return ,$table }
    try { $lines = [IO.File]::ReadAllLines($path, [Text.Encoding]::UTF8) } catch { return ,$table }
    foreach ($raw in $lines) {
        $line = $raw.Trim()
        if (!$line -or $line[0] -eq '#') { continue }
        $eq = $line.IndexOf('=')
        if ($eq -lt 0) { continue }
        $name = $line.Substring(0, $eq).Trim()
        $rest = $line.Substring($eq + 1).Trim()
        if ($name -notmatch '^[A-Za-z0-9_-]+$' -or !$rest) { continue }
        if ($rest[0] -eq '"') {
            $text = New-Object Text.StringBuilder; $closed = $false; $i = 1
            while ($i -lt $rest.Length) {
                $c = $rest[$i]
                if ($c -eq '\' -and $i + 1 -lt $rest.Length) { [void]$text.Append($rest[$i + 1]); $i += 2; continue }
                if ($c -eq '"') { $closed = $true; break }
                [void]$text.Append($c); $i++
            }
            if (!$closed) { continue }
            $value = $text.ToString()
            if ($value.Length -gt 63) { $value = $value.Substring(0, 63) }
            [void]$table.Add(@{ Name = $name; Value = [string]$value })
        } else {
            $hash = $rest.IndexOf('#')
            if ($hash -ge 0) { $rest = $rest.Substring(0, $hash).Trim() }
            if ($rest -eq 'true') { [void]$table.Add(@{ Name = $name; Value = [int]1 }) }
            elseif ($rest -eq 'false') { [void]$table.Add(@{ Name = $name; Value = [int]0 }) }
            elseif ($rest -match '^[+-]?\d{1,10}$') {
                $n = [long]$rest
                if ($n -ge -2147483648 -and $n -le 2147483647) { [void]$table.Add(@{ Name = $name; Value = [int]$n }) }
            }
        }
    }
    return ,$table
}

# Whole, then swapped in over the old one, because the engine may be reading
# it in another process at that very moment. -> $true when it is on disk.
function Write-SettingsFile([string]$path, $table) {
    if (!$path) { return $false }
    $text = New-Object Text.StringBuilder
    [void]$text.Append("# DECtalk USB SAPI settings.  Written by the settings program; safe to edit by hand.`r`n")
    [void]$text.Append("# Numbers stay numbers and words stay in quotes; a line that does not parse is ignored.`r`n")
    foreach ($entry in $table) {
        $shown = if ($entry.Value -is [string]) { '"' + ($entry.Value -replace '(["\\])', '\$1') + '"' }
                 else { [string][int]$entry.Value }
        [void]$text.Append(('{0} = {1}' -f $entry.Name, $shown)).Append("`r`n")
    }
    try {
        $folder = Split-Path -Parent $path
        if ($folder -and !(Test-Path -LiteralPath $folder)) { New-Item -ItemType Directory -Path $folder -Force -ErrorAction Stop | Out-Null }
        $tmp = $path + '.tmp'
        [IO.File]::WriteAllText($tmp, $text.ToString(), (New-Object Text.UTF8Encoding($false)))
        # [NullString] and not $null: PowerShell hands a [string] parameter
        # "" for $null, and an empty backup name is "not of a legal form".
        if (Test-Path -LiteralPath $path) { [IO.File]::Replace($tmp, $path, [NullString]::Value) }
        else { [IO.File]::Move($tmp, $path) }
        return $true
    } catch {
        Remove-Item -LiteralPath ($path + '.tmp') -Force -ErrorAction SilentlyContinue
        return $false
    }
}

# $table with $name set to $value: in place where the name already stands,
# any repeat of it dropped, at the end when it is new.
function Set-TableValue($table, [string]$name, $value) {
    $kept = New-Object Collections.ArrayList; $placed = $false
    foreach ($entry in $table) {
        if ($entry.Name -eq $name) {
            if (!$placed) { [void]$kept.Add(@{ Name = $name; Value = $value }); $placed = $true }
        } else { [void]$kept.Add($entry) }
    }
    if (!$placed) { [void]$kept.Add(@{ Name = $name; Value = $value }) }
    return ,$kept
}

function Set-SettingsFileValue([string]$path, [string]$name, $value) {
    if (!$path) { return $false }
    return (Write-SettingsFile $path (Set-TableValue (Read-SettingsFile $path) $name $value))
}

# The last line naming $name in $path when it is a number, else $null: the
# DLL's typed lookup.
function Get-SettingsFileValue([string]$path, [string]$name) {
    $found = $null
    foreach ($entry in (Read-SettingsFile $path)) {
        if ($entry.Name -eq $name -and $entry.Value -isnot [string]) { $found = $entry.Value }
    }
    return $found
}

# This person's settings, arrived as an argument, into the machine's file.
# They travel as an argument rather than being read again on the other side:
# the elevated process's own files belong to whichever account answered the
# prompt, which need not be this one.
function Set-MachineSettings([string]$pairs) {
    if (!$machineSettingsFile -or !$pairs) { return }
    $table = Read-SettingsFile $machineSettingsFile
    foreach ($pair in @($pairs -split ';' | Where-Object { $_ })) {
        $name, $value = $pair -split '=', 2
        if ($name -notin $SettingNames -or $value -notmatch '^\d{1,9}$') { continue }
        $table = Set-TableValue $table $name ([int]$value)
    }
    Write-SettingsFile $machineSettingsFile $table | Out-Null
}

# --- the folders' permissions ----------------------------------------------
# **Readable by everybody, writable by administrators, and nothing inherited
# from %ProgramData%.** What ProgramData grants by inheritance includes
# `BUILTIN\Users:(CI)(WD,AD,WEA,WA)`: every standard account may create files
# anywhere beneath it -- a speech module nobody installed, or a dtusb.ini
# where there was none. So inheritance is cut on the module folder and three
# rights granted outright, by SID rather than by name, because the names are
# translated on a Windows that does not speak English. On the folder alone;
# everything below it is reset to inherit those three (a grant carrying
# (OI)(CI) gives nothing to a file, and cutting a file's inheritance would
# leave it readable by nobody). Then the settings folder alone gets modify
# for every account.
function Set-FolderPermissions {
    $icacls = Join-Path $env:SystemRoot 'System32\icacls.exe'
    New-Item -ItemType Directory -Force -Path $firmware -ErrorAction Stop | Out-Null
    & $icacls $firmware /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' /grant:r '*S-1-5-32-544:(OI)(CI)F' `
        /grant:r '*S-1-5-32-545:(OI)(CI)RX' /C /Q | Out-Null
    if ($LASTEXITCODE) { throw "icacls could not set the permissions of $firmware" }
    foreach ($child in @(Get-ChildItem -LiteralPath $firmware -Force)) {
        & $icacls $child.FullName /reset /T /C /Q | Out-Null
    }
    $settingsFolder = Split-Path -Parent $machineSettingsFile
    New-Item -ItemType Directory -Force -Path $settingsFolder -ErrorAction Stop | Out-Null
    & $icacls $settingsFolder /grant '*S-1-5-32-545:(OI)(CI)M' /C /Q | Out-Null
}

# --- the elevated trip -----------------------------------------------------
# One argument for a Windows command line, quoted by the rules the program at
# the other end parses it with. A backslash is literal except in front of a
# quote, so "E:\" -- the drive root a file picker can return -- would escape
# its own closing quote: backslashes in front of a quote, and at the very
# end, are doubled; a quote inside is escaped.
function ConvertTo-Argument([string]$Value) {
    $Value = [regex]::Replace($Value, '(\\*)"', '$1$1\"')
    $Value = [regex]::Replace($Value, '(\\+)$', '$1$1')
    '"' + $Value + '"'
}

function Format-ElevatedArguments([string]$Script, [string[]]$Rest) {
    '-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -STA -File ' +
        (ConvertTo-Argument $Script) + ' ' + ($Rest -join ' ')
}

# -> the elevated run's exit code, or $null when it never ran. **Saying No
# at the permission prompt is not a success**: -Verb RunAs reports it as a
# non-terminating error and no process, and $null.ExitCode is falsy. Every
# caller decides what "it did not run" means for it; none may read it as 0.
function Invoke-Elevated([string]$Arguments) {
    try {
        $process = Start-Process powershell.exe -Verb RunAs -Wait -PassThru -ArgumentList $Arguments -ErrorAction Stop
    } catch {
        return $null
    }
    if (!$process) { return $null }
    $process.ExitCode
}

# -> $true on ARM64 Windows, whatever this PowerShell is emulating.
function Test-Arm64 {
    try {
        (Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment' `
                          -Name PROCESSOR_ARCHITECTURE -ErrorAction Stop).PROCESSOR_ARCHITECTURE -eq 'ARM64'
    } catch { $false }
}

# -> one @{ Exe; Dll; Required } per engine DLL this machine registers. On
# 64-bit Windows: the 32-bit DLL through SysWOW64's regsvr32, and the 64-bit
# one through the native one (Sysnative from a 32-bit PowerShell, where
# System32 is redirected to SysWOW64). On 32-bit Windows, the 32-bit DLL
# through System32. On ARM64 whether the native regsvr32 can register an x64
# DLL is not known, so there it is tried and a failure said, not fatal.
function Get-ComServers([bool]$Os64 = [Environment]::Is64BitOperatingSystem,
                        [bool]$Process64 = [Environment]::Is64BitProcess,
                        [string]$Root = $env:SystemRoot, [string]$Stage = $stage,
                        [bool]$Arm64 = (Test-Arm64)) {
    $x86 = Join-Path $Stage 'x86\dtusb_sapi.dll'
    if (!$Os64) {
        $all = @(@{ Exe = Join-Path $Root 'System32\regsvr32.exe'; Dll = $x86; Required = $true })
    } else {
        $native = if ($Process64) { 'System32' } else { 'Sysnative' }
        $all = @(@{ Exe = Join-Path $Root 'SysWOW64\regsvr32.exe'; Dll = $x86; Required = $true },
                 @{ Exe = Join-Path $Root ($native + '\regsvr32.exe'); Dll = Join-Path $Stage 'x64\dtusb_sapi.dll'; Required = !$Arm64 })
    }
    @($all | Where-Object { $_.Required -or (Test-Path -LiteralPath $_.Dll -PathType Leaf) })
}

# -> regsvr32's exit code, once it has finished. regsvr32 is a GUI program,
# so it is started and waited for; one that will not start is a failure too.
# $Install is DllInstall's command line: which languages.
function Invoke-Regsvr32([string]$Exe, [string]$Dll, [string]$Install, [switch]$Unregister) {
    $arguments = '/s ' + $(if ($Unregister) { '/u ' } else { '' })
    if ($Install) { $arguments += '/n /i:' + $Install + ' ' }
    $arguments += (ConvertTo-Argument $Dll)
    try {
        $process = Start-Process -FilePath $Exe -ArgumentList $arguments -Wait -PassThru -WindowStyle Hidden -ErrorAction Stop
    } catch {
        return 2
    }
    if (!$process) { return 2 }
    $process.ExitCode
}

# --- what is there ---------------------------------------------------------

function Find-Module([string]$id) { $ModuleTable | Where-Object { $_.Id -eq $id } | Select-Object -First 1 }

# The module a file is, by its name, or $null.
function Get-ModuleForFile([string]$path) {
    $leaf = Split-Path -Leaf $path
    $ModuleTable | Where-Object { $_.File -ieq $leaf } | Select-Object -First 1
}

function Get-PresentModules {
    @($ModuleTable | Where-Object { Test-Path -LiteralPath (Join-Path $firmware $_.File) -PathType Leaf } | ForEach-Object Id)
}

# The languages with voices registered, in either registry view.
function Get-RegisteredModules {
    $found = @()
    foreach ($view in 'Registry32', 'Registry64') {
        try {
            $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine', $view)
            $root = $base.OpenSubKey('Software\Microsoft\Speech\Voices\Tokens')
            if ($root) {
                foreach ($name in @($root.GetSubKeyNames())) {
                    if ($name -like ($TokenPrefix + '*')) { $found += ($name.Substring($TokenPrefix.Length) -split '_')[0] }
                }
                $root.Dispose()
            }
            $base.Dispose()
        } catch {}
    }
    @($found | Sort-Object -Unique)
}

# The ids a -Modules value names: a list ("useng,germn"), or `present`,
# `registered` or `all`. Unknown names are left out.
function Resolve-Ids([string]$spec) {
    switch ($spec) {
        'all' { return @($ModuleTable | ForEach-Object Id) }
        'present' { return @(Get-PresentModules) }
        'registered' { return @(Get-RegisteredModules | Where-Object { Find-Module $_ }) }
    }
    @($spec -split ',' | Where-Object { $_ -and (Find-Module $_) })
}

# "German" or "US English, French": names, in the table's order.
function Get-Names([string[]]$ids) {
    (@($ModuleTable | Where-Object { $_.Id -in $ids } | ForEach-Object Name) -join ', ')
}

# --- the elevated trips themselves -------------------------------------------

if ($Register -or $Unregister -or $AddModules -or $RemoveModules -or $Repair) {
    try { Set-FolderPermissions } catch {
        [Console]::Error.WriteLine($_.Exception.Message)
        exit 5
    }
    Set-MachineSettings $MirrorSettings
    $servers = @(Get-ComServers)
    if (($Register -or $Unregister -or $RemoveModules) -and !$servers.Count) {
        [Console]::Error.WriteLine('No engine DLL beside this script.')
        exit 4
    }
    if ($AddModules) {
        foreach ($path in @($AddModules -split '\|' | Where-Object { $_ })) {
            $module = Get-ModuleForFile $path
            if (!$module) { continue }
            try { Copy-Item -LiteralPath $path -Destination (Join-Path $firmware $module.File) -Force -ErrorAction Stop }
            catch { [Console]::Error.WriteLine($_.Exception.Message); exit 6 }
        }
    }
    if ($RemoveModules) {
        $ids = @(Resolve-Ids $RemoveModules)
        foreach ($server in $servers) { Invoke-Regsvr32 $server.Exe $server.Dll ($ids -join ',') -Unregister | Out-Null }
        foreach ($id in $ids) {
            Remove-Item -LiteralPath (Join-Path $firmware (Find-Module $id).File) -Force -ErrorAction SilentlyContinue
        }
    }
    if ($Register) {
        $ids = @(Resolve-Ids $Modules)
        if ($ids.Count) {
            foreach ($server in $servers) {
                $code = Invoke-Regsvr32 $server.Exe $server.Dll ($ids -join ',')
                if ($code -and $server.Required) { exit $code }
                if ($code) { [Console]::Error.WriteLine(('{0} could not be registered (regsvr32 {1}).' -f $server.Dll, $code)) }
            }
        }
    }
    if ($Unregister) {
        $ids = @(Resolve-Ids $Modules)
        if ($ids.Count) {
            foreach ($server in $servers) { Invoke-Regsvr32 $server.Exe $server.Dll ($ids -join ',') -Unregister | Out-Null }
        }
    }
    exit 0
}

# --- the window ------------------------------------------------------------

# A message box, behind a name the test can replace.
function Show-Message([string]$Text, [string]$Icon = 'None') {
    [Windows.Forms.MessageBox]::Show($form, $Text, $Title, 'OK', $Icon) | Out-Null
}
$AskYesNo = { param([string]$text)
    [Windows.Forms.MessageBox]::Show($form, $text, $Title, 'YesNo', 'Question') -eq 'Yes' }

# An engine setting goes to both files, this person's and the machine's. The
# machine write fails quietly where no elevated trip has prepared the folder
# yet, and the next one carries the value across.
function Save-Setting([string]$name, $value) {
    Set-SettingsFileValue $userSettingsFile $name $value | Out-Null
    Set-SettingsFileValue $machineSettingsFile $name $value | Out-Null
}
# What the engine would read: this person's file, then the machine's.
function Load-EngineSetting([string]$name, $default) {
    foreach ($file in $userSettingsFile, $machineSettingsFile) {
        $value = Get-SettingsFileValue $file $name
        if ($null -ne $value) { return $value }
    }
    return $default
}
# This person's settings, packed for the elevated process to write into the
# machine's file. Only the ones actually set travel: a value nobody chose has
# no business becoming every other account's default.
function Get-SettingsArgument {
    $pairs = @()
    foreach ($name in $SettingNames) {
        $value = Get-SettingsFileValue $userSettingsFile $name
        if ($null -ne $value) { $pairs += ('{0}={1}' -f $name, $value) }
    }
    $pairs -join ';'
}
function Get-ToolValue([string]$name) {
    try { [string](Get-ItemProperty -Path $toolKey -Name $name -ErrorAction Stop).$name } catch { '' }
}
function Set-ToolValue([string]$name, [string]$value) {
    if (!(Test-Path -LiteralPath $toolKey)) { New-Item -Path $toolKey -Force | Out-Null }
    New-ItemProperty -Path $toolKey -Name $name -Value $value -PropertyType String -Force | Out-Null
}
function Get-Declined { @((Get-ToolValue 'DeclinedModules') -split ',' | Where-Object { $_ }) }
function Set-Declined([string[]]$ids) { Set-ToolValue 'DeclinedModules' (@($ids | Sort-Object -Unique) -join ',') }

# One elevated trip of this script: -> $null when permission was not given,
# else its exit code.
function Invoke-Trip([string[]]$Rest) {
    $rest = @($Rest) + @('-MirrorSettings', (ConvertTo-Argument (Get-SettingsArgument)))
    Invoke-Elevated (Format-ElevatedArguments $settingsScript $rest)
}

$form = New-Object Windows.Forms.Form
$form.Text = 'DECtalk USB SAPI settings'
$form.Size = New-Object Drawing.Size(720, 568)
$form.StartPosition = 'CenterScreen'; $form.AutoScaleMode = 'Dpi'
$form.MinimizeBox = $false; $form.MaximizeBox = $false; $form.FormBorderStyle = 'FixedDialog'

$label = New-Object Windows.Forms.Label
$label.Text = '&Languages:'; $label.AutoSize = $true; $label.Location = New-Object Drawing.Point(12, 14)
$list = New-Object Windows.Forms.CheckedListBox
$list.Name = 'languageList'; $list.AccessibleName = 'Languages'
$list.AccessibleDescription = 'Each DECtalk USB language: whether its speech module is installed and its voices are registered. Check languages to register, unregister or remove them.'
$list.CheckOnClick = $true
$list.Location = New-Object Drawing.Point(12, 36); $list.Size = New-Object Drawing.Size(680, 112)
$status = New-Object Windows.Forms.Label
$status.Name = 'moduleStatus'; $status.AccessibleName = 'Speech modules'
$status.Location = New-Object Drawing.Point(12, 154); $status.Size = New-Object Drawing.Size(680, 36)

function New-Button([string]$text, [string]$name) {
    $b = New-Object Windows.Forms.Button
    $b.Text = $text; $b.Name = $name; $b.AutoSize = $true; $b.Margin = New-Object Windows.Forms.Padding(0, 0, 8, 0)
    $b
}
$selectAll = New-Button '&Select all' 'selectAll'
$deselectAll = New-Button '&Deselect all' 'deselectAll'
$add = New-Button '&Add speech modules...' 'addModules'
$add.AccessibleDescription = 'Choose DECtalk USB speech module files (DTU*.BIN) to install. Their voices are registered too.'
$remove = New-Button 'Remo&ve speech modules' 'removeModules'
$remove.AccessibleDescription = 'Unregister the checked languages and delete their speech modules.'
$open = New-Button '&Open module folder' 'openFolder'
$row1 = New-Object Windows.Forms.FlowLayoutPanel
$row1.Location = New-Object Drawing.Point(12, 196); $row1.Size = New-Object Drawing.Size(680, 34); $row1.WrapContents = $false
$row1.Controls.AddRange(@($selectAll, $deselectAll, $add, $remove, $open))

# The engine's settings: read by the DLL before every utterance, so a change
# is heard on the next one, in every SAPI program at once.
$group = New-Object Windows.Forms.GroupBox
$group.Text = 'Speech'; $group.Location = New-Object Drawing.Point(12, 238); $group.Size = New-Object Drawing.Size(680, 188)
# Off by default: "[" and "]" in a document are not meant for the unit, and a
# stray [:rate 600] in a web page should not change how everything sounds.
$acceptCommands = New-Object Windows.Forms.CheckBox
$acceptCommands.Name = 'acceptCommands'
$acceptCommands.Text = 'Accept e&mbedded DECtalk commands in text, such as [:rate 300] and [phonemes]'
$acceptCommands.AccessibleName = 'Accept embedded DECtalk commands in text'
$acceptCommands.Location = New-Object Drawing.Point(12, 24); $acceptCommands.AutoSize = $true
$filter = New-Object Windows.Forms.CheckBox
$filter.Name = 'outputFilter'
$filter.Text = 'Emulate t&he unit''s DAC'
$filter.AccessibleName = 'Emulate the unit''s DAC'
$filter.AccessibleDescription = 'Shapes the sound as a real DECtalk USB''s digital-to-analog converter and analog output shape it, as measured: less bass, a little more presence. Off gives the exact samples the unit sends to its DAC.'
$filter.Location = New-Object Drawing.Point(12, 52); $filter.AutoSize = $true
# On by default, as the unit starts: DECtalk's classic intonation and
# phrasing, the unit's [:mode reading on]. Off uses the engine's newer rules.
$classicVoices = New-Object Windows.Forms.CheckBox
$classicVoices.Name = 'classicVoices'
$classicVoices.Text = '&Enable classic voices'
$classicVoices.AccessibleName = 'Enable classic voices'
$classicVoices.AccessibleDescription = 'On by default, as a real unit starts: DECtalk''s classic intonation and phrasing. Off uses the engine''s newer rules, with stronger pitch accents. The voices are the same either way.'
$classicVoices.Location = New-Object Drawing.Point(12, 80); $classicVoices.AutoSize = $true
$inflLabel = New-Object Windows.Forms.Label
$inflLabel.Text = '&Inflection:'; $inflLabel.AutoSize = $true; $inflLabel.Location = New-Object Drawing.Point(12, 114)
$inflection = New-Object Windows.Forms.NumericUpDown
$inflection.Name = 'inflection'; $inflection.Minimum = 0; $inflection.Maximum = 100
$inflection.AccessibleName = 'Inflection'
$inflection.AccessibleDescription = 'The pitch range, 0 to 100: 50 is each speaker''s own, 0 is a monotone.'
$inflection.Location = New-Object Drawing.Point(100, 112); $inflection.Size = New-Object Drawing.Size(64, 24)
# Off, and off means no file at all. It offers level 1 only -- the
# measurements, which are what settle bugs. Level 2 adds the spoken text and
# stays a deliberate edit of the file.
$diagnostics = New-Object Windows.Forms.CheckBox
$diagnostics.Name = 'diagnostics'
$diagnostics.Text = 'Write a dia&gnostic log'
$diagnostics.AccessibleName = 'Write a diagnostic log'
$diagnostics.AccessibleDescription = 'Off by default. Records what the engine did, not what was spoken, to a file in the temp folder of whoever is speaking, on every account of this machine and at the sign-in screen. Turn it on only if a bug report asks for it, and off again afterwards.'
$diagnostics.Location = New-Object Drawing.Point(12, 148); $diagnostics.AutoSize = $true
$group.Controls.AddRange(@($acceptCommands, $filter, $classicVoices, $inflLabel, $inflection, $diagnostics))

$registerButton = New-Button '&Register' 'register'
$registerButton.AccessibleDescription = 'Register the checked languages'' voices with SAPI, for 32-bit and 64-bit programs.'
$unregisterButton = New-Button '&Unregister' 'unregister'
$unregisterButton.AccessibleDescription = 'Remove the checked languages'' voices from SAPI. Their speech modules stay.'
$close = New-Button '&Close' 'close'
$row2 = New-Object Windows.Forms.FlowLayoutPanel
$row2.Location = New-Object Drawing.Point(12, 438); $row2.Size = New-Object Drawing.Size(680, 34); $row2.WrapContents = $false
$row2.Controls.AddRange(@($registerButton, $unregisterButton, $close))

$acceptCommands.Checked = [bool](Load-EngineSetting 'AcceptCommands' 0)
$filter.Checked = [bool](Load-EngineSetting 'OutputFilter' 0)
$classicVoices.Checked = [bool](Load-EngineSetting 'ClassicVoices' 1)
$inflection.Value = [Math]::Max(0, [Math]::Min(100, [int](Load-EngineSetting 'Inflection' 50)))
$diagnostics.Checked = [bool](Load-EngineSetting 'Diagnostics' 0)
$acceptCommands.Add_CheckedChanged({ Save-Setting 'AcceptCommands' ([int]$acceptCommands.Checked) })
$filter.Add_CheckedChanged({ Save-Setting 'OutputFilter' ([int]$filter.Checked) })
$classicVoices.Add_CheckedChanged({ Save-Setting 'ClassicVoices' ([int]$classicVoices.Checked) })
$inflection.Add_ValueChanged({ Save-Setting 'Inflection' ([int]$inflection.Value) })
$diagnostics.Add_CheckedChanged({ Save-Setting 'Diagnostics' ([int]$diagnostics.Checked) })

# **"Not installed" and "module missing" are different things to be, and
# the list item is where a screen reader meets them**: it is what focus lands
# on, so it is the status most people will ever hear. Rebuilt between
# BeginUpdate and EndUpdate so the control is not read halfway through being
# emptied and refilled. Checks survive the rebuild.
function Get-CheckedIds {
    $n = [Math]::Min($ModuleTable.Count, $list.Items.Count)
    @(for ($i = 0; $i -lt $n; $i++) { if ($list.GetItemChecked($i)) { $ModuleTable[$i].Id } })
}
function Refresh-List {
    $checked = @(Get-CheckedIds)
    $index = [Math]::Max(0, $list.SelectedIndex)
    $present = @(Get-PresentModules); $registered = @(Get-RegisteredModules)
    $list.BeginUpdate()
    $list.Items.Clear()
    foreach ($m in $ModuleTable) {
        $state = if ($m.Id -in $present -and $m.Id -in $registered) { '{0} voices registered' -f $SpeakerCount }
                 elseif ($m.Id -in $present) { 'installed, voices not registered' }
                 elseif ($m.Id -in $registered) { 'voices registered, but the speech module is missing' }
                 else { 'not installed' }
        [void]$list.Items.Add(('{0} - {1}' -f $m.Name, $state), ($m.Id -in $checked))
    }
    $list.EndUpdate()
    $list.SelectedIndex = [Math]::Min($index, $list.Items.Count - 1)
    $status.Text = if ($present.Count) { 'Speech modules in {0}: {1}.' -f $firmware, (Get-Names $present) }
                   elseif (Test-Path -LiteralPath $firmware) { 'There are no speech modules in {0}. Use Add speech modules to install them.' -f $firmware }
                   else { 'The speech module folder, {0}, is not there yet. Use Add speech modules to install them.' -f $firmware }
}

$selectAll.Add_Click({ for ($i = 0; $i -lt $list.Items.Count; $i++) { $list.SetItemChecked($i, $true) } })
$deselectAll.Add_Click({ for ($i = 0; $i -lt $list.Items.Count; $i++) { $list.SetItemChecked($i, $false) } })

# Choosing the module files themselves, as the NVDA add-on does, so someone
# can install US English alone. They are copied and their voices registered
# in one trip, so one permission prompt.
function Add-Modules([string[]]$paths) {
    $known = @(); $unknown = @()
    foreach ($p in $paths) { if (Get-ModuleForFile $p) { $known += $p } else { $unknown += (Split-Path -Leaf $p) } }
    if ($unknown.Count) {
        Show-Message ("These are not DECtalk USB speech modules, and were left out:`n`n{0}`n`nThe modules are DTUUSENG.BIN, DTUUKENG.BIN, DTUCSPAN.BIN, DTULSPAN.BIN, DTUFRNCH.BIN and DTUGERMN.BIN, from the firmware update package." -f ($unknown -join "`n")) 'Warning'
    }
    if (!$known.Count) { return }
    $ids = @($known | ForEach-Object { (Get-ModuleForFile $_).Id } | Sort-Object -Unique)
    $replacing = @($ids | Where-Object { $_ -in @(Get-PresentModules) })
    if ($replacing.Count -and !(& $AskYesNo ("{0} is already installed. Replace it with the file you chose?" -f (Get-Names $replacing)))) { return }
    $code = Invoke-Trip @('-AddModules', (ConvertTo-Argument ($known -join '|')), '-Register', '-Modules', ($ids -join ','))
    Refresh-List
    if ($null -eq $code) { Show-Message 'Nothing was installed: administrator permission was not given.' 'Warning'; return }
    if ($code) { Show-Message ('The speech modules could not be installed (error {0}).' -f $code) 'Error'; return }
    Set-Declined @(Get-Declined | Where-Object { $_ -notin $ids })
    Show-Message ('Installed {0}, and registered its voices for 32-bit and 64-bit programs.' -f (Get-Names $ids))
}
$add.Add_Click({
    $picker = New-Object Windows.Forms.OpenFileDialog
    $picker.Title = 'Choose DECtalk USB speech modules'
    $picker.Filter = 'DECtalk USB speech modules (DTU*.BIN)|DTU*.BIN|All files|*.*'
    $picker.Multiselect = $true
    if ($picker.ShowDialog($form) -eq 'OK') { Add-Modules $picker.FileNames }
})

$remove.Add_Click({
    $ids = @(Get-CheckedIds | Where-Object { $_ -in @(Get-PresentModules) -or $_ -in @(Get-RegisteredModules) })
    if (!$ids.Count) { Show-Message 'Check the languages to remove: only installed ones can be.'; return }
    if (!(& $AskYesNo ("Remove {0}?`n`nIts voices are unregistered and its speech module deleted from {1}. The drop-in DLLs use that folder too." -f (Get-Names $ids), $firmware))) { return }
    $code = Invoke-Trip @('-RemoveModules', ($ids -join ','))
    Refresh-List
    if ($null -eq $code) { Show-Message 'Nothing was removed: administrator permission was not given.' 'Warning' }
    elseif ($code) { Show-Message ('Removing failed (error {0}).' -f $code) 'Error' }
    else { Show-Message ('Removed {0}.' -f (Get-Names $ids)) }
})

$open.Add_Click({
    if (Test-Path -LiteralPath $firmware) { Invoke-Item -LiteralPath $firmware }
    else { Show-Message ('The speech module folder is not there yet: {0}' -f $firmware) }
})

$registerButton.Add_Click({
    $selected = @(Get-CheckedIds)
    if (!$selected.Count) { Show-Message 'Check at least one language.'; return }
    # **Register what, exactly?** A language with no module has no voices to
    # register; checked here so that a pointless registration costs no
    # permission prompt at all.
    $present = @(Get-PresentModules)
    $with = @($selected | Where-Object { $_ -in $present }); $without = @($selected | Where-Object { $_ -notin $present })
    if (!$with.Count) {
        Show-Message ("There is no speech module for {0}, so nothing was registered. Use Add speech modules to install it." -f (Get-Names $selected)) 'Information'
        return
    }
    $code = Invoke-Trip @('-Register', '-Modules', ($with -join ','))
    Refresh-List
    if ($null -eq $code) { Show-Message 'Nothing was registered: administrator permission was not given.' 'Warning'; return }
    if ($code) { Show-Message ('Registration failed (error {0}).' -f $code) 'Error'; return }
    Set-Declined @(Get-Declined | Where-Object { $_ -notin $with })
    $said = 'Registered {0} voices for 32-bit and 64-bit programs: {1}.' -f ($with.Count * $SpeakerCount), (Get-Names $with)
    if ($without.Count) { $said += "`n`nNothing was registered for {0}: its speech module is not installed." -f (Get-Names $without) }
    Show-Message $said
})

$unregisterButton.Add_Click({
    $selected = @(Get-CheckedIds)
    if (!$selected.Count) { Show-Message 'Check at least one language.'; return }
    $code = Invoke-Trip @('-Unregister', '-Modules', ($selected -join ','))
    Refresh-List
    if ($null -eq $code) { Show-Message 'Nothing was unregistered: administrator permission was not given.' 'Warning'; return }
    if ($code) { Show-Message ('Unregistering failed (error {0}).' -f $code) 'Error'; return }
    # Unregistering is the person saying no: the start-up offer does not ask
    # to register these again.
    Set-Declined (@(Get-Declined) + $selected)
    Show-Message ('Unregistered the voices for {0}.' -f (Get-Names $selected))
})
$close.Add_Click({ $form.Close() })

# --- at start-up ---------------------------------------------------------------

# **Logging that reaches every account is said out loud.** The machine's file
# is what every other account and the sign-in screen read, so Diagnostics in
# it means their sessions are logged too. Said every time the window opens
# while it is on, with the way out in the same breath.
function Confirm-SharedLogging {
    $level = Get-SettingsFileValue $machineSettingsFile 'Diagnostics'
    if (!$level -or $level -le 0) { return 'quiet' }
    $text = "The DECtalk USB voices' diagnostic log is on for everyone who uses this machine, not only for you, including the Windows sign-in screen.`r`n`r`nTurn the log off?"
    if (& $AskYesNo $text) { $diagnostics.Checked = $false; Save-Setting 'Diagnostics' 0; return 'off' }
    return 'kept'
}

# A module that is there with no voices registered gets one offer. A "no" is
# remembered, so declining once, or unregistering on purpose, is never nagged
# about; registering it any way clears the mark.
function Offer-NewModules {
    $pending = @(Get-PresentModules | Where-Object { $_ -notin @(Get-RegisteredModules) -and $_ -notin @(Get-Declined) })
    if (!$pending.Count) { return }
    if (& $AskYesNo ("The speech module for {0} is installed, but its voices are not registered with SAPI.`n`nRegister them now? (Choosing No will not ask again; the Register button always works.)" -f (Get-Names $pending))) {
        $code = Invoke-Trip @('-Register', '-Modules', ($pending -join ','))
        if ($null -eq $code) { return }   # they backed out of the prompt: that is not "no"
        if ($code) { Show-Message 'Registration failed. Use Register to try again.' 'Error' }
        Refresh-List
    } else {
        Set-Declined (@(Get-Declined) + $pending)
    }
}

# **A voice that cannot speak should not stay in everybody's list.** Its
# module is gone, so the engine refuses it, and every program lists it and
# gets nothing. Asked rather than done: it needs a permission prompt, and the
# module may be about to come back.
function Offer-UnregisterMissing {
    $missing = @(Get-RegisteredModules | Where-Object { $_ -notin @(Get-PresentModules) -and (Find-Module $_) })
    if (!$missing.Count) { return }
    if (& $AskYesNo ("The voices for {0} are registered, but the speech module is missing from {1}, so they cannot speak.`n`nRemove them from SAPI for now? You can register them again once the module is back." -f (Get-Names $missing), $firmware)) {
        $code = Invoke-Trip @('-Unregister', '-Modules', ($missing -join ','))
        if ($code) { Show-Message 'Unregistering failed.' 'Error' }
        Refresh-List
    }
}

$form.AcceptButton = $registerButton; $form.CancelButton = $close
$form.Controls.AddRange(@($label, $list, $status, $row1, $group, $row2))
# The order Tab takes, set outright: the label first, so its access key lands
# on the list after it.
$tab = 0
foreach ($c in @($label, $list, $status, $row1, $group, $row2)) { $c.TabIndex = $tab++ }
foreach ($container in @($row1, $group, $row2)) {
    $tab = 0
    foreach ($c in $container.Controls) { $c.TabIndex = $tab++ }
}
Refresh-List
if ($NoWindow) { return }
$form.Add_Shown({ $list.Focus(); Confirm-SharedLogging | Out-Null; Offer-UnregisterMissing; Offer-NewModules })
[void]$form.ShowDialog()

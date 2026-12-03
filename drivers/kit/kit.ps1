<#
libdtusb test kit: libdtusb's drop-in DECtalk USB DLLs, for trying with a
screen reader such as JAWS. Run it through the .cmd files next to it.

  -Action check      look at JAWS and any DECtalk USB files; changes nothing
  -Action say        speak a sentence through the DLL, as a program would
  -Action install    copy the DLLs and speech modules into place (administrator)
  -Action uninstall  remove them and put back anything they replaced (administrator)

  -Dll PATH          say: the DLL to use (default: the installed one, else
                     this folder's)
  -TestRoot DIR      treat DIR as drive C:, to test this script without
                     administrator rights or changes to Windows

Each action writes <action>-report.txt in this folder. Nothing here installs
a kernel driver: install only copies files, and uninstall undoes it.
#>
param(
    [ValidateSet("check", "say", "install", "uninstall")]
    [string]$Action = "check",
    [string]$Dll,
    [string]$TestRoot,
    [switch]$Elevated
)

$ErrorActionPreference = "Stop"
$Kit = $PSScriptRoot
$Report = Join-Path $Kit "$Action-report.txt"
if (-not $Elevated) { [IO.File]::WriteAllText($Report, "") }

$Is64 = [Environment]::Is64BitOperatingSystem
if ($TestRoot) {
    $TestRoot = [IO.Path]::GetFullPath($TestRoot)
    $WinDir = Join-Path $TestRoot "Windows"
    $NativeSys = Join-Path $WinDir "System32"
    $ProgramData = Join-Path $TestRoot "ProgramData"
    $ProgramFiles = @((Join-Path $TestRoot "Program Files"), (Join-Path $TestRoot "Program Files (x86)"))
    $AppData = $null
} else {
    $WinDir = $env:SystemRoot
    $NativeSys = Join-Path $WinDir "System32"
    # a 32-bit PowerShell sees SysWOW64 as System32; Sysnative is the real one
    if ($Is64 -and -not [Environment]::Is64BitProcess) { $NativeSys = Join-Path $WinDir "Sysnative" }
    $ProgramData = $env:ProgramData
    $ProgramFiles = @($env:ProgramW6432, ${env:ProgramFiles(x86)}, $env:ProgramFiles) |
        Where-Object { $_ } | Select-Object -Unique
    $AppData = $env:APPDATA
}
$Wow64Sys = Join-Path $WinDir "SysWOW64"
$Shared = Join-Path $ProgramData "libdtusb"
$Backup = Join-Path $Shared "backup"
$Manifest = Join-Path $Shared "installed.txt"

# where Access Solutions' driver put its DLLs, which is where programs look
if ($Is64) {
    $Targets = @(
        @{ Path = (Join-Path $NativeSys "dtusbd64.dll"); Bits = "64-bit" },
        @{ Path = (Join-Path $Wow64Sys "dtusbd.dll"); Bits = "32-bit" })
} else {
    $Targets = @(@{ Path = (Join-Path $NativeSys "dtusbd.dll"); Bits = "32-bit" })
}

$OurExports = "USBDT_CheckWdmStatus", "USBDT_CloseSynth", "USBDT_DisableReadByte",
    "USBDT_ForceIndexRead", "USBDT_GetFirmwareVersion", "USBDT_HaltIndexes", "USBDT_OpenSynth",
    "USBDT_PauseSpeech", "USBDT_RawWriteByte", "USBDT_RawWriteByteImmediate", "USBDT_ReadByte",
    "USBDT_ReadyCheck", "USBDT_RegisterWindowIndexes", "USBDT_ResumeIndexes", "USBDT_ResumeSpeech",
    "USBDT_SelectLanguage", "USBDT_ShutUp", "USBDT_WriteByte", "USBDT_WriteString"

$Latin1 = [Text.Encoding]::GetEncoding(28591)
$IgnoreCase = [StringComparison]::OrdinalIgnoreCase

# ---------------------------------------------------------------------
# Helpers

function Write-Report([string]$Text = "") {
    Write-Host $Text
    Add-Content -LiteralPath $Report -Value $Text
}

function Get-Bits([string]$Path) {
    try {
        $fs = [IO.File]::OpenRead($Path)
        try {
            $br = New-Object IO.BinaryReader($fs)
            if ($br.ReadUInt16() -ne 0x5A4D) { return "not a program file" }
            $fs.Position = 0x3C
            $fs.Position = $br.ReadInt32() + 4
            $machine = $br.ReadUInt16()
        } finally { $fs.Close() }
    } catch { return "unreadable" }
    if ($machine -eq 0x14C) { return "32-bit" }
    if ($machine -eq 0x8664) { return "64-bit" }
    if ($machine -eq 0xAA64) { return "ARM64" }
    return "unknown type"
}

function Test-Ours([string]$Path) {
    try { return $Latin1.GetString([IO.File]::ReadAllBytes($Path)).Contains("libdtusb dtusbd") }
    catch { return $false }
}

function Get-Description([string]$Path) {
    $item = Get-Item -LiteralPath $Path
    $who = if (Test-Ours $Path) { "libdtusb's" } else { "not libdtusb's" }
    $text = "${Path}: $(Get-Bits $Path), $($item.Length) bytes, $who"
    $ver = $item.VersionInfo.FileVersion
    if ($ver) { $text += ", version $ver" }
    if ($item.VersionInfo.CompanyName) { $text += ", from $($item.VersionInfo.CompanyName)" }
    return $text
}

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    return (New-Object Security.Principal.WindowsPrincipal($id)).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-KitDll([string]$Bits) {
    if ($Bits -eq "64-bit") { return Join-Path $Kit "dtusbd64.dll" }
    if ($Bits -eq "32-bit") { return Join-Path $Kit "dtusbd.dll" }
    return $null
}

function Assert-KitComplete {
    $need = @("dtusbd.dll", "dtusb.ini")
    if ($Is64) { $need += "dtusbd64.dll" }
    $missing = $need | Where-Object { -not (Test-Path -LiteralPath (Join-Path $Kit $_)) }
    if (-not (Get-ChildItem -LiteralPath $Kit -Filter "DTU*.BIN")) { $missing += "the speech modules (DTU*.BIN)" }
    if ($missing) {
        throw ("This folder is missing " + ($missing -join ", ") +
            ". If you opened it inside a zip file, extract the whole zip first.")
    }
}

# folders that belong to JAWS (and any other Freedom Scientific product)
function Get-FsFolders {
    $dirs = @()
    foreach ($pf in $ProgramFiles) { $dirs += Join-Path $pf "Freedom Scientific" }
    $dirs += Join-Path $ProgramData "Freedom Scientific"
    if ($AppData) { $dirs += Join-Path $AppData "Freedom Scientific" }
    return $dirs | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -Unique
}

# printable text around each place `$Pattern` occurs in `$Text`
function Get-Context([string]$Text, [string]$Pattern) {
    $out = @()
    $i = 0
    while (($i = $Text.IndexOf($Pattern, $i, $IgnoreCase)) -ge 0) {
        $l = $i
        while ($l -gt 0 -and $i - $l -lt 60 -and [int]$Text[$l - 1] -ge 0x20 -and [int]$Text[$l - 1] -lt 0x7F) { $l-- }
        $r = $i + $Pattern.Length
        while ($r -lt $Text.Length -and $r - $i -lt 80 -and [int]$Text[$r] -ge 0x20 -and [int]$Text[$r] -lt 0x7F) { $r++ }
        $out += $Text.Substring($l, $r - $l).Trim()
        $i = $r
        if ($out.Count -ge 60) { break }
    }
    return $out
}

function Read-Manifest {
    if (-not (Test-Path -LiteralPath $Manifest)) { return @() }
    return @(Get-Content -LiteralPath $Manifest | Where-Object { $_ })
}

# ---------------------------------------------------------------------
# check

function Invoke-Check {
    Write-Report "libdtusb test kit: check, $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
    Write-Report ""
    $os = Get-CimInstance Win32_OperatingSystem
    $bits = if ($Is64) { "64-bit" } else { "32-bit" }
    Write-Report "Windows: $($os.Caption), version $($os.Version), $bits"
    $wtg = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Control" -ErrorAction SilentlyContinue).PortableOperatingSystem
    if ($wtg) { Write-Report "This is Windows To Go (running from a USB drive)." }

    $fs = Get-FsFolders
    Write-Report ""
    $jaws = @()
    foreach ($pf in $ProgramFiles) {
        $jaws += Get-ChildItem -LiteralPath (Join-Path $pf "Freedom Scientific\JAWS") -Directory -ErrorAction SilentlyContinue
    }
    if (-not $jaws) { Write-Report "JAWS: not found." }
    foreach ($j in $jaws) {
        $exe = Join-Path $j.FullName "jfw.exe"
        if (Test-Path -LiteralPath $exe) {
            $v = (Get-Item -LiteralPath $exe).VersionInfo.ProductVersion
            Write-Report "JAWS $($j.Name): $exe, $(Get-Bits $exe), version $v"
        } else {
            Write-Report "JAWS $($j.Name): $($j.FullName), with no jfw.exe"
        }
    }
    if (Get-Process -Name jfw -ErrorAction SilentlyContinue) { Write-Report "JAWS is running now." }

    Write-Report ""
    Write-Report "DECtalk USB DLLs on this computer:"
    $dlls = @()
    foreach ($d in @($NativeSys, $Wow64Sys)) {
        foreach ($n in "dtusbd.dll", "dtusbd64.dll", "dtusbdss.dll") {
            $p = Join-Path $d $n
            if (Test-Path -LiteralPath $p) { $dlls += $p }
        }
    }
    $roots = @($fs)
    foreach ($pf in $ProgramFiles) {
        $roots += Get-ChildItem -LiteralPath $pf -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match "Access Solutions|DECtalk" } | ForEach-Object { $_.FullName }
    }
    foreach ($r in $roots) {
        $dlls += Get-ChildItem -LiteralPath $r -Recurse -File -Filter "dtusb*.dll" -ErrorAction SilentlyContinue |
            ForEach-Object { $_.FullName }
    }
    if (-not $dlls) { Write-Report "  none" }
    foreach ($p in $dlls) { Write-Report "  $(Get-Description $p)" }

    if (-not $TestRoot) {
        Write-Report ""
        $drivers = @(pnputil /enum-drivers 2>$null)
        $hits = @()
        for ($i = 0; $i -lt $drivers.Count; $i++) {
            if ($drivers[$i] -match "dtusb|ttusb") {
                $hits += ($drivers[[Math]::Max(0, $i - 1)].Trim() + " / " + $drivers[$i].Trim())
            }
        }
        if ($hits) { Write-Report "Access Solutions drivers installed:"; $hits | ForEach-Object { Write-Report "  $_" } }
        else { Write-Report "Access Solutions drivers installed: none found" }
        $dev = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like "USB\VID_0DD0*" }
        foreach ($d in $dev) {
            # Access Solutions' vendor ID is shared by the TripleTalk USB
            $productId = if ($d.InstanceId -match "PID_([0-9A-F]{4})") { $Matches[1] } else { "?" }
            $what = if ($productId -eq "2001") { "a DECtalk USB" } else { "not a DECtalk USB" }
            Write-Report "  USB device 0DD0:$productId ($what) has been plugged in here: $($d.FriendlyName), status $($d.Status)"
        }
    }

    if (Test-Path -LiteralPath $Shared) {
        Write-Report ""
        Write-Report "libdtusb's folder, ${Shared}:"
        Get-ChildItem -LiteralPath $Shared -Recurse -File | ForEach-Object { Write-Report "  $($_.FullName)" }
        foreach ($line in Read-Manifest) { Write-Report "  installed: $line" }
    }

    # how does JAWS reach the unit? look for the names it would use
    Write-Report ""
    if (-not $fs) {
        Write-Report "No Freedom Scientific folders to look through."
        return
    }
    $files = @()
    foreach ($d in $fs) {
        $files += Get-ChildItem -LiteralPath $d -Recurse -File -ErrorAction SilentlyContinue |
            Where-Object { $_.Length -gt 0 -and $_.Length -lt 64MB -and
                $_.Extension -notmatch '^\.(wav|mp3|ogg|chm|pdf|png|jpg|gif|bmp|ico|ttf)$' }
    }
    Write-Host "Looking through $($files.Count) files in JAWS's folders. This can take a few minutes."
    Write-Report "Files in JAWS's folders that mention the DECtalk USB:"
    $patterns = "dtusb", "USBDT_", "Tnk_", "DECtalk USB", "vid_0dd0", "Access Solutions"
    $used = @{}
    $kernel = $false
    $count = 0
    foreach ($f in $files) {
        try { $bytes = [IO.File]::ReadAllBytes($f.FullName) } catch { continue }
        $texts = @($Latin1.GetString($bytes), [Text.Encoding]::Unicode.GetString($bytes))
        $found = @($patterns | Where-Object {
            $p = $_
            ($texts | Where-Object { $_.IndexOf($p, $IgnoreCase) -ge 0 }).Count -gt 0
        })
        if (-not $found) { continue }
        $count++
        Write-Report "* $($f.FullName) ($(Get-Bits $f.FullName)); mentions $($found -join ', ')"
        $context = @()
        foreach ($t in $texts) {
            foreach ($p in $found) { $context += Get-Context $t $p }
        }
        $context = @($context | Select-Object -Unique)
        foreach ($c in ($context | Select-Object -First 40)) { Write-Report "    $c" }
        if ($context.Count -gt 40) { Write-Report "    ... and $($context.Count - 40) more" }
        foreach ($c in $context) {
            foreach ($m in [regex]::Matches($c, "USBDT_[A-Za-z]+")) { $used[$m.Value] = $f.Name }
            if ($c -match "dtusb-0") { $kernel = $true }
        }
    }
    if (-not $count) { Write-Report "  none" }

    Write-Report ""
    Write-Report "What this means:"
    if ($used.Count) {
        $names = @($used.Keys | Sort-Object)
        Write-Report "  JAWS calls the DECtalk USB DLL's functions: $($names -join ', ')."
        $missing = @($names | Where-Object { $OurExports -notcontains $_ })
        if ($missing) { Write-Report "  libdtusb's DLL does not have: $($missing -join ', '). JAWS may refuse it." }
        else { Write-Report "  libdtusb's DLL has all of them, so JAWS should be able to use it." }
    } elseif ($kernel) {
        Write-Report "  JAWS seems to open the kernel driver (\\.\dtusb-0) itself, not through the DLL."
        Write-Report "  The drop-in DLL may not be used. Try it anyway: the log will show."
    } else {
        Write-Report "  JAWS's files don't name the DLL's functions. It may build the names when it"
        Write-Report "  runs, or use another way. The log from the JAWS test will show which."
    }
}

# ---------------------------------------------------------------------
# say

function Invoke-Say {
    $bits = if ([Environment]::Is64BitProcess) { "64-bit" } else { "32-bit" }
    $name = if ([Environment]::Is64BitProcess) { "dtusbd64.dll" } else { "dtusbd.dll" }
    if (-not $Dll) {
        if ([Environment]::Is64BitProcess -or -not $Is64) { $Dll = Join-Path $NativeSys $name }
        else { $Dll = Join-Path $Wow64Sys $name }
        if (-not (Test-Path -LiteralPath $Dll)) {
            Write-Report "$Dll is not installed, so this uses the copy in this folder."
            $Dll = Join-Path $Kit $name
        }
    }
    $Dll = [IO.Path]::GetFullPath($Dll)
    if (-not (Test-Path -LiteralPath $Dll)) { throw "$Dll is not there." }
    Write-Report "Using $(Get-Description $Dll)"
    if ((Get-Bits $Dll) -ne $bits) { throw "This is a $bits PowerShell, so it needs a $bits DLL." }
    $ini = Join-Path (Split-Path $Dll) "dtusb.ini"
    if (-not (Test-Path -LiteralPath $ini)) { $ini = Join-Path $Shared "dtusb.ini" }
    Write-Report "Its settings: $ini"

    Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class DtusbKit {
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr LoadLibraryW(string path);
    [DllImport("$name", CallingConvention = CallingConvention.Cdecl)] public static extern int USBDT_GetFirmwareVersion();
    [DllImport("$name", CallingConvention = CallingConvention.Cdecl)] public static extern int USBDT_ReadyCheck();
    [DllImport("$name", CallingConvention = CallingConvention.Cdecl)] public static extern int USBDT_OpenSynth();
    [DllImport("$name", CallingConvention = CallingConvention.Cdecl)] public static extern int USBDT_CloseSynth();
    [DllImport("$name", CallingConvention = CallingConvention.Cdecl)] public static extern int USBDT_WriteString(byte[] s, int len);
    [DllImport("$name", CallingConvention = CallingConvention.Cdecl)] public static extern int USBDT_ReadByte();
}
"@
    # load it by its full path; the calls below then use this copy
    if ([DtusbKit]::LoadLibraryW($Dll) -eq [IntPtr]::Zero) {
        throw "Windows could not load $Dll (error $([Runtime.InteropServices.Marshal]::GetLastWin32Error()))."
    }
    $start = Get-Date
    $version = [DtusbKit]::USBDT_GetFirmwareVersion()
    Write-Report ("USBDT_GetFirmwareVersion() = 0x{0:x}; USBDT_ReadyCheck() = {1}" -f $version, [DtusbKit]::USBDT_ReadyCheck())
    if ($version -lt 0) {
        Write-Report "The emulated unit did not start. If dtusb.ini has a log= line, that log says why."
        return
    }
    [void][DtusbKit]::USBDT_OpenSynth()
    $text = "[:index mark 1]Hello. This is the emulated DECtalk USB. If you can hear this, the driver works.[:index mark 2]" + [char]11
    $bytes = [Text.Encoding]::ASCII.GetBytes($text)
    [void][DtusbKit]::USBDT_WriteString($bytes, $bytes.Length)
    $got = New-Object Text.StringBuilder
    $deadline = (Get-Date).AddSeconds(25)
    while ((Get-Date) -lt $deadline -and -not $got.ToString().Contains("[:index 2]")) {
        $b = [DtusbKit]::USBDT_ReadByte()
        if ($b -ge 0) { [void]$got.Append([char]$b) } else { Start-Sleep -Milliseconds 20 }
    }
    $seconds = ((Get-Date) - $start).TotalSeconds
    $shown = -join ($got.ToString().ToCharArray() | ForEach-Object {
        if ([int]$_ -ge 0x20 -and [int]$_ -lt 0x7F) { $_ } else { "<{0:x2}>" -f [int]$_ } })
    if ($got.ToString().Contains("[:index 2]")) {
        Write-Report ("The unit confirmed the end of the sentence after {0:N1} seconds." -f $seconds)
        Write-Report "If you heard it, the DLL and the sound work on this computer."
    } else {
        Write-Report "The unit did not confirm the sentence within 25 seconds."
    }
    Write-Report "It sent back: $shown"
    [void][DtusbKit]::USBDT_CloseSynth()
}

# ---------------------------------------------------------------------
# install and uninstall

# administrator rights: runs this script again, elevated and hidden, and
# shows what it reported. Returns $true if that was needed.
function Invoke-Elevated {
    if ($TestRoot -or $Elevated -or (Test-Admin)) { return $false }
    Write-Report "This needs administrator rights, so Windows will ask for them."
    $before = @(Get-Content -LiteralPath $Report).Count
    $ps = Join-Path $WinDir "System32\WindowsPowerShell\v1.0\powershell.exe"
    if ($Is64 -and -not [Environment]::Is64BitProcess) { $ps = Join-Path $WinDir "Sysnative\WindowsPowerShell\v1.0\powershell.exe" }
    $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Action $Action -Elevated"
    try {
        $p = Start-Process -FilePath $ps -Verb RunAs -ArgumentList $argList -WindowStyle Hidden -Wait -PassThru
    } catch {
        Write-Report "Administrator rights were not given, so nothing was changed."
        return $true
    }
    $after = @(Get-Content -LiteralPath $Report)
    if ($after.Count -le $before) { Write-Report "The administrator part reported nothing (exit code $($p.ExitCode))." }
    else { $after | Select-Object -Skip $before | ForEach-Object { Write-Host $_ } }
    return $true
}

function Get-BackupName([string]$Path) {
    return ($Path -replace '[:\\/]+', '_').Trim('_')
}

function Install-One([string]$Path, [string]$Bits) {
    $src = Get-KitDll $Bits
    if (-not $src) { Write-Report "Left ${Path}: it is $Bits."; return }
    $entries = Read-Manifest
    $entry = $entries | Where-Object { $_.Split('|')[0] -eq $Path } | Select-Object -First 1
    if (Test-Path -LiteralPath $Path) {
        if (Test-Ours $Path) {
            if (-not $entry) { Add-Content -LiteralPath $Manifest -Value "$Path|" }
            Copy-Item -LiteralPath $src -Destination $Path -Force
            Write-Report "Updated $Path"
            return
        }
        $saved = Join-Path $Backup (Get-BackupName $Path)
        if (-not (Test-Path -LiteralPath $saved)) { Copy-Item -LiteralPath $Path -Destination $saved }
        if (-not $entry) { Add-Content -LiteralPath $Manifest -Value "$Path|$saved" }
        Copy-Item -LiteralPath $src -Destination $Path -Force
        Write-Report "Replaced $Path. The original is saved as $saved"
    } else {
        if (-not $entry) { Add-Content -LiteralPath $Manifest -Value "$Path|" }
        Copy-Item -LiteralPath $src -Destination $Path
        Write-Report "Installed $Path"
    }
}

function Invoke-Install {
    Assert-KitComplete
    if (-not $TestRoot -and (Get-Process -Name jfw -ErrorAction SilentlyContinue)) {
        Write-Report "Note: JAWS is running. It uses the new DLL only after it restarts."
    }
    New-Item -ItemType Directory -Force -Path $Shared, $Backup | Out-Null
    if (-not $TestRoot) {
        # every user and the sign-in screen can write the log and settings here
        icacls $Shared /grant "*S-1-5-32-545:(OI)(CI)M" | Out-Null
    }
    Get-ChildItem -LiteralPath $Kit -Filter "DTU*.BIN" | Copy-Item -Destination $Shared -Force
    Copy-Item -LiteralPath (Join-Path $Kit "dtusb.ini") -Destination $Shared -Force
    Write-Report "Copied the speech modules and dtusb.ini to $Shared"

    try {
        foreach ($t in $Targets) { Install-One $t.Path $t.Bits }
        # a copy in JAWS's own folders is loaded before the system one
        foreach ($pf in $ProgramFiles) {
            $dir = Join-Path $pf "Freedom Scientific"
            if (-not (Test-Path -LiteralPath $dir)) { continue }
            Get-ChildItem -LiteralPath $dir -Recurse -File -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -match '^dtusbd(64)?\.dll$' } |
                ForEach-Object { Install-One $_.FullName (Get-Bits $_.FullName) }
            Get-ChildItem -LiteralPath $dir -Recurse -File -Filter "dtusbdss.dll" -ErrorAction SilentlyContinue |
                ForEach-Object { Write-Report "JAWS has $($_.FullName), an older interface libdtusb does not replace." }
        }
    } catch {
        Write-Report "Could not copy a DLL: $($_.Exception.Message)"
        Write-Report "If JAWS is running, close it and run install again. uninstall.cmd undoes what was done."
        return
    }
    Write-Report ""
    Write-Report "Installed. The log of every call will be $Shared\dtusbd.log"
}

function Invoke-Uninstall {
    $entries = Read-Manifest
    if (-not $entries) { Write-Report "Nothing to remove: libdtusb's DLLs are not installed by this kit." }
    $failed = $false
    foreach ($line in $entries) {
        $parts = $line.Split('|')
        $path = $parts[0]
        $saved = $parts[1]
        try {
            if ($saved -and (Test-Path -LiteralPath $saved)) {
                Copy-Item -LiteralPath $saved -Destination $path -Force
                Remove-Item -LiteralPath $saved
                Write-Report "Put back the original $path"
            } elseif (Test-Path -LiteralPath $path) {
                if (Test-Ours $path) { Remove-Item -LiteralPath $path; Write-Report "Removed $path" }
                else { Write-Report "Left ${path}: it is not libdtusb's." }
            }
        } catch {
            Write-Report "Could not restore ${path}: $($_.Exception.Message)"
            $failed = $true
        }
    }
    if ($failed) {
        Write-Report "Close JAWS, then run uninstall again to finish."
        return
    }
    if (Test-Path -LiteralPath $Manifest) { Remove-Item -LiteralPath $Manifest }
    if ((Test-Path -LiteralPath $Backup) -and -not (Get-ChildItem -LiteralPath $Backup)) { Remove-Item -LiteralPath $Backup }
    if (Test-Path -LiteralPath $Shared) {
        Get-ChildItem -LiteralPath $Shared -Filter "DTU*.BIN" | Remove-Item
        Remove-Item -LiteralPath (Join-Path $Shared "dtusb.ini") -ErrorAction SilentlyContinue
        $log = Join-Path $Shared "dtusbd.log"
        if (Test-Path -LiteralPath $log) {
            Write-Report ""
            Write-Report "The log is still there: $log"
            Write-Report "Keep a copy, then delete the folder $Shared if you like."
        } elseif (-not (Get-ChildItem -LiteralPath $Shared)) {
            Remove-Item -LiteralPath $Shared
        }
    }
    Write-Report "Uninstalled."
}

# ---------------------------------------------------------------------

try {
    Get-ChildItem -LiteralPath $Kit -File | Unblock-File -ErrorAction SilentlyContinue
    switch ($Action) {
        "check" { Invoke-Check }
        "say" { Invoke-Say }
        "install" { if (-not (Invoke-Elevated)) { Invoke-Install } }
        "uninstall" { if (-not (Invoke-Elevated)) { Invoke-Uninstall } }
    }
} catch {
    Write-Report "Error: $($_.Exception.Message)"
    exit 1
}

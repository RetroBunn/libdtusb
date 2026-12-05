<#
Builds libdtusb on Windows, first installing what the chosen part needs and
does not find. The build*.bat files in the project folder run it:

    build.bat            everything below
    build-libdtusb.bat   the library and its programs (dtsay, dtusbapp, tests), 64-bit
    build-dropin.bat     the drop-in driver DLLs, dtusbd.dll (32-bit) and dtusbd64.dll
    build-nvda.bat       the NVDA add-on
    build-sapi.bat       the SAPI 5 voices' installer

Before installing anything it lists what it will install and asks. Add -Yes
to install without asking; with no one to ask (input redirected), it
installs only with -Yes.

What each part needs:
  * MSYS2 (in C:\msys64, or $env:MSYS2_ROOT), for every part but the SAPI
    voices, with its 64-bit GCC, CMake and Ninja; its 32-bit GCC for the
    drop-in DLLs and the NVDA add-on; and its Python for the NVDA add-on.
    MSYS2 comes from winget (MSYS2.MSYS2). Before adding packages, it is
    brought up to date with "pacman --noconfirm -Syuu", twice, as MSYS2's
    documentation says: it supports only full upgrades.
  * Visual Studio's C++ Build Tools with the v143 toolset (Visual Studio
    2022's compiler, MSVC 14.30 to 14.44), for the SAPI voices. It is the
    last toolset that supports Windows 7: Visual Studio 2026's own (14.50
    and later) do not. A Visual Studio 2026 without it gets it added with
    the Visual Studio Installer, as the component
    Microsoft.VisualStudio.ComponentGroup.VC.Tools.143.x86.x64; with no
    Visual Studio, Visual Studio 2022's Build Tools are installed with winget
    (Microsoft.VisualStudio.2022.BuildTools), with the "Desktop development
    with C++" workload and its recommended components, which include CMake.
  * Inno Setup 6 or 7, for the SAPI voices' installer: winget
    (JRSoftware.InnoSetup).

The builds go into build\, which Git ignores:
  build\                     MinGW, 64-bit
  build\mingw32\             MinGW, 32-bit
  build\msvc64\, msvc32\     Visual Studio, for the SAPI voices

If the speech modules are found (in $env:DTUSB_FIRMWARE, or dtufirm_v213 in
the project folder), the builds are set up with them, so that ctest in a
build folder runs the tests.
#>
param(
    [ValidateSet('all', 'libdtusb', 'dropin', 'nvda', 'sapi')]
    [string]$Part = 'all',
    [switch]$Yes
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build'
$basePath = $env:PATH

$parts = if ($Part -eq 'all') { @('libdtusb', 'dropin', 'nvda', 'sapi') } else { @($Part) }
$needMinGW64 = [bool]($parts | Where-Object { $_ -ne 'sapi' })
$needMinGW32 = [bool]($parts | Where-Object { $_ -in 'dropin', 'nvda' })
$needPython = $parts -contains 'nvda'
$needMsvc = $parts -contains 'sapi'

$msys = if ($env:MSYS2_ROOT) { $env:MSYS2_ROOT.TrimEnd('\') } else { 'C:\msys64' }
$bash = Join-Path $msys 'usr\bin\bash.exe'

function Step([string]$text) {
    Write-Host ''
    Write-Host "== $text" -ForegroundColor Cyan
}

function Fail([string]$text) {
    Write-Host ''
    Write-Host $text -ForegroundColor Red
    exit 1
}

# --- What is there

function Get-MissingPackages {
    $wanted = @()
    if ($needMinGW64) { $wanted += 'mingw-w64-x86_64-gcc', 'mingw-w64-x86_64-cmake', 'mingw-w64-x86_64-ninja' }
    if ($needMinGW32) { $wanted += 'mingw-w64-i686-gcc' }
    if ($needPython) { $wanted += 'mingw-w64-x86_64-python' }
    if (-not $wanted -or -not (Test-Path $bash)) { return $wanted }
    # pacman -T names the packages that are not installed. (Windows
    # PowerShell would take its redirected messages for errors and stop.)
    $ErrorActionPreference = 'Continue'
    $out = & $bash -lc "pacman -T $($wanted -join ' ')" 2>$null
    return @($out | Where-Object { $_ })
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$v143 = 'Microsoft.VisualStudio.ComponentGroup.VC.Tools.143.x86.x64'

function Find-VisualStudio {
    # The newest v143 toolset (MSVC 14.30 to 14.44) in any Visual Studio
    # with CMake, as @{ Vcvars; Toolset }, or $null. A toolset's folder
    # counts only with its compilers in it: it can hold no more than
    # libraries, and vcvarsall.bat then sets up a toolset with no compiler.
    if (-not (Test-Path $vswhere)) { return $null }
    $best = $null
    foreach ($path in @(& $vswhere -products * -requires Microsoft.VisualStudio.Component.VC.CMake.Project -property installationPath)) {
        $vcvars = Join-Path $path 'VC\Auxiliary\Build\vcvarsall.bat'
        $tools = Join-Path $path 'VC\Tools\MSVC'
        if (-not (Test-Path $vcvars) -or -not (Test-Path $tools)) { continue }
        foreach ($dir in Get-ChildItem $tools -Directory) {
            if ($dir.Name -notmatch '^14\.[34]\d\.\d+$') { continue }
            $compilers = 'bin\Hostx64\x64\cl.exe', 'bin\Hostx64\x86\cl.exe' | ForEach-Object { Join-Path $dir.FullName $_ }
            if (@($compilers | Where-Object { -not (Test-Path $_) }).Count) { continue }
            if (-not $best -or [version]$dir.Name -gt [version]$best.Toolset) {
                $best = @{ Vcvars = $vcvars; Toolset = $dir.Name }
            }
        }
    }
    return $best
}

function Find-VisualStudio2026 {
    # A Visual Studio 2026 or later, which v143 can be added to; or $null.
    if (-not (Test-Path $vswhere)) { return $null }
    return (@(& $vswhere -latest -products * -version '[18.0,' -property installationPath) | Select-Object -First 1)
}

function Find-InnoSetup {
    foreach ($version in 7, 6) {
        foreach ($key in "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Inno Setup ${version}_is1",
                         "HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\Inno Setup ${version}_is1",
                         "HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Inno Setup ${version}_is1") {
            $location = (Get-ItemProperty -Path $key -Name InstallLocation -ErrorAction SilentlyContinue).InstallLocation
            if ($location) {
                $iscc = Join-Path $location 'ISCC.exe'
                if (Test-Path $iscc) { return $iscc }
            }
        }
    }
    $command = Get-Command ISCC.exe -ErrorAction SilentlyContinue
    if ($command) { return $command.Source }
    return $null
}

Step "Checking what building $(($parts) -join ', ') needs"
$installMsys = $needMinGW64 -and -not (Test-Path $bash)
if ($installMsys -and $env:MSYS2_ROOT) {
    # winget installs MSYS2 in C:\msys64 only.
    Fail "MSYS2_ROOT is $msys, which has no MSYS2 in it. Install MSYS2 there, or clear MSYS2_ROOT to use or install C:\msys64."
}
$packages = @(Get-MissingPackages)
$vs = if ($needMsvc) { Find-VisualStudio } else { $null }
$iscc = if ($needMsvc) { Find-InnoSetup } else { $null }
$vsToModify = if ($needMsvc -and -not $vs) { Find-VisualStudio2026 } else { $null }
$installVs = $needMsvc -and -not $vs -and -not $vsToModify
$installInno = $needMsvc -and -not $iscc

# --- Installing what is missing

$plan = @()
if ($installMsys) { $plan += "MSYS2, in $msys (winget: MSYS2.MSYS2)" }
if ($packages) {
    $plan += "MSYS2 packages: $($packages -join ', ')"
    if (-not $installMsys) { $plan += '  (MSYS2 is updated first, as it supports only full upgrades: pacman -Syuu)' }
}
if ($vsToModify) {
    $plan += ("The v143 toolset (Visual Studio 2022's C++ compiler, the last that supports Windows 7), added to the Visual Studio " +
              "in $vsToModify with the Visual Studio Installer, with Desktop development with C++ if it is missing")
}
if ($installVs) { $plan += "Visual Studio 2022 Build Tools, with Desktop development with C++ (winget: Microsoft.VisualStudio.2022.BuildTools). This is a download of several GB." }
if ($installInno) { $plan += 'Inno Setup (winget: JRSoftware.InnoSetup)' }

if ($plan) {
    Write-Host 'These are missing and will be installed:'
    $plan | ForEach-Object { Write-Host "  $_" }
    $wantWinget = $installMsys -or $installVs -or $installInno
    if ($wantWinget -and -not (Get-Command winget -ErrorAction SilentlyContinue)) {
        Fail ('winget, the Windows Package Manager, is not available. Install "App Installer" from the Microsoft Store, ' +
              'or install the above yourself: MSYS2 from https://www.msys2.org, Visual Studio Build Tools from ' +
              'https://visualstudio.microsoft.com/downloads/ (Desktop development with C++), Inno Setup from https://jrsoftware.org/isinfo.php')
    }
    if (-not $Yes) {
        if ([Console]::IsInputRedirected) {
            Fail 'Nothing was installed. Run again with -Yes to install them.'
        }
        Write-Host 'Installers may ask for administrator rights.'
        $answer = Read-Host 'Install them now? (y/n)'
        if ($answer -notmatch '^(y|yes)$') { Fail 'Nothing was installed, and nothing was built.' }
    }

    function Install-WithWinget([string]$id, [string[]]$extra = @()) {
        Step "Installing $id"
        & winget install --id $id --exact --source winget --accept-package-agreements --accept-source-agreements @extra
        if ($LASTEXITCODE -ne 0) { Write-Warning "winget ended with code $LASTEXITCODE" }
    }

    if ($installMsys) {
        Install-WithWinget 'MSYS2.MSYS2'
        if (-not (Test-Path $bash)) { Fail "MSYS2 was not installed in $msys." }
        & $bash -lc 'true' | Out-Null  # its first login sets it up
    }
    if ($packages) {
        Step 'Updating MSYS2'
        # The first may update MSYS2's core and stop its own processes, as
        # MSYS2's documentation describes; the second updates the rest.
        & $bash -lc 'pacman --noconfirm -Syuu'
        & $bash -lc 'pacman --noconfirm -Syuu'
        if ($LASTEXITCODE -ne 0) { Fail 'Updating MSYS2 failed.' }
        Step "Installing $($packages -join ', ')"
        & $bash -lc "pacman --noconfirm -S --needed $($packages -join ' ')"
        if ($LASTEXITCODE -ne 0) { Fail 'Installing the MSYS2 packages failed.' }
    }
    if ($vsToModify) {
        Step 'Adding the v143 toolset to Visual Studio'
        # --passive needs the installer to start with administrator rights:
        # started without them, it stops at once (exit code 5007).
        $setup = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\setup.exe'
        $arguments = "modify --installPath `"$vsToModify`" --add Microsoft.VisualStudio.Workload.VCTools;includeRecommended --add $v143 --passive --norestart"
        $process = Start-Process -FilePath $setup -ArgumentList $arguments -Verb RunAs -Wait -PassThru
        if ($process.ExitCode -notin 0, 3010) { Write-Warning "The Visual Studio Installer ended with code $($process.ExitCode)" }
    }
    if ($installVs) {
        Install-WithWinget 'Microsoft.VisualStudio.2022.BuildTools' @('--override', '--passive --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools;includeRecommended')
    }
    if ($vsToModify -or $installVs) {
        $vs = Find-VisualStudio
        if (-not $vs) {
            Fail ('No Visual Studio has the v143 toolset with CMake. In the Visual Studio Installer, choose Modify, add ' +
                  '"Desktop development with C++", and under Individual components, "MSVC v143 - VS 2022 C++ x64/x86 build tools".')
        }
    }
    if ($installInno) {
        Install-WithWinget 'JRSoftware.InnoSetup'
        $iscc = Find-InnoSetup
        if (-not $iscc) { Fail 'Inno Setup was not installed.' }
    }
} else {
    Write-Host 'Everything needed is installed.'
}

# --- Building

$firmware = $env:DTUSB_FIRMWARE
if (-not $firmware -and (Test-Path (Join-Path $root 'dtufirm_v213\DTUUSENG.BIN'))) {
    $firmware = Join-Path $root 'dtufirm_v213'
}
$firmwareArgs = @()
if ($firmware) { $firmwareArgs = @("-DDTUSB_FIRMWARE_DIR=$($firmware -replace '\\', '/')") }

function Invoke-Checked([string]$what, [scriptblock]$block) {
    & $block
    if ($LASTEXITCODE -ne 0) { Fail "$what failed." }
}

function Build-MinGW([string]$bits, [string]$dir) {
    Step "Building with MinGW, $bits-bit, in $dir"
    $env:PATH = if ($bits -eq '32') { "$msys\mingw32\bin;$msys\mingw64\bin;$basePath" } else { "$msys\mingw64\bin;$basePath" }
    try {
        $configure = @('-S', $root, '-B', $dir, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release') + $firmwareArgs
        # The compiler is chosen once, when the folder is first set up.
        if ($bits -eq '32' -and -not (Test-Path (Join-Path $dir 'CMakeCache.txt'))) {
            $configure += "-DCMAKE_C_COMPILER=$($msys -replace '\\', '/')/mingw32/bin/gcc.exe"
        }
        Invoke-Checked "Setting up the $bits-bit MinGW build" { & "$msys\mingw64\bin\cmake.exe" @configure }
        Invoke-Checked "The $bits-bit MinGW build" { & "$msys\mingw64\bin\cmake.exe" --build $dir }
    } finally {
        $env:PATH = $basePath
    }
}

function Build-Msvc([string]$arch, [string]$dir) {
    Step "Building with Visual Studio (MSVC $($vs.Toolset)), $arch, in $dir"
    # Through a batch file that sets up Visual Studio's environment. The
    # paths go in environment variables, which reach cmd as they are: cmd
    # reads a batch file in the OEM code page, which may lack their letters.
    $extra = @($firmwareArgs | ForEach-Object { "`"$_`"" })
    # The compiler is chosen once, when the folder is first set up; a
    # folder set up with another toolset is set up afresh.
    $cache = Join-Path $dir 'CMakeCache.txt'
    if (Test-Path $cache) {
        $compiler = Select-String -LiteralPath $cache -Pattern '^CMAKE_C_COMPILER:\w+=(.*)$' | Select-Object -First 1
        if (-not $compiler -or $compiler.Matches[0].Groups[1].Value -notlike "*/MSVC/$($vs.Toolset)/*") {
            Write-Host "It was set up with another compiler: setting it up again for MSVC $($vs.Toolset)."
            Remove-Item $cache, (Join-Path $dir 'CMakeFiles') -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
    if (-not (Test-Path $cache)) { $extra += '-DCMAKE_C_COMPILER=cl', '-DCMAKE_CXX_COMPILER=cl' }
    $env:LIBDTUSB_VCVARS = $vs.Vcvars
    $env:LIBDTUSB_TOOLSET = $vs.Toolset
    $env:LIBDTUSB_SOURCE = $root
    $env:LIBDTUSB_BUILD = $dir
    $env:LIBDTUSB_EXTRA = $extra -join ' '
    $script = Join-Path $env:TEMP "libdtusb-build-$arch.cmd"
    Set-Content -Path $script -Encoding ASCII -Value @(
        '@echo off',
        "call `"%LIBDTUSB_VCVARS%`" $arch -vcvars_ver=%LIBDTUSB_TOOLSET% >nul || exit /b 1",
        'where cl >nul 2>nul || (echo MSVC %LIBDTUSB_TOOLSET% has no compiler for this build. & exit /b 1)',
        'cmake -S "%LIBDTUSB_SOURCE%" -B "%LIBDTUSB_BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release %LIBDTUSB_EXTRA% || exit /b 1',
        'cmake --build "%LIBDTUSB_BUILD%" || exit /b 1'
    )
    # vcvarsall.bat runs vswhere.exe, which is in the Visual Studio Installer's folder.
    $env:PATH = (Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer') + ";$basePath"
    try {
        Invoke-Checked "The $arch Visual Studio build" { & $script }
    } finally {
        Remove-Item $script -ErrorAction SilentlyContinue
        'LIBDTUSB_VCVARS', 'LIBDTUSB_TOOLSET', 'LIBDTUSB_SOURCE', 'LIBDTUSB_BUILD', 'LIBDTUSB_EXTRA' | ForEach-Object { Remove-Item "env:$_" -ErrorAction SilentlyContinue }
    }
}

$mingw32 = Join-Path $build 'mingw32'
if ($needMinGW64) { Build-MinGW '64' $build }
if ($needMinGW32) { Build-MinGW '32' $mingw32 }

$outputs = @()
if ($parts -contains 'libdtusb') {
    $outputs += 'dtusb.dll', 'dtsay.exe', 'dtusbapp.exe' | ForEach-Object { Join-Path $build $_ }
}
if ($parts -contains 'dropin') {
    $outputs += (Join-Path $mingw32 'dtusbd.dll'), (Join-Path $build 'dtusbd64.dll')
}
if ($parts -contains 'nvda') {
    Step 'Packing the NVDA add-on'
    $env:PATH = "$msys\mingw64\bin;$basePath"
    try {
        Invoke-Checked 'Packing the NVDA add-on' {
            & "$msys\mingw64\bin\python.exe" (Join-Path $root 'nvda\build.py') --dll (Join-Path $build 'dtusb.dll') --dll32 (Join-Path $mingw32 'dtusb.dll') --out $build
        }
    } finally {
        $env:PATH = $basePath
    }
    $outputs += Get-ChildItem -Path $build -Filter 'dtusbemu-*.nvda-addon' | Sort-Object LastWriteTime | Select-Object -Last 1 | ForEach-Object { $_.FullName }
}
if ($parts -contains 'sapi') {
    Build-Msvc 'x64' (Join-Path $build 'msvc64')
    Build-Msvc 'x86' (Join-Path $build 'msvc32')
    Step 'Making the SAPI voices installer'
    Invoke-Checked 'Staging the SAPI voices' { & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'sapi\stage.ps1') }
    Invoke-Checked 'Inno Setup' { & $iscc /Q (Join-Path $root 'sapi\installer.iss') }
    $outputs += Get-ChildItem -Path $build -Filter 'dtusb-sapi-*-setup.exe' | Sort-Object LastWriteTime | Select-Object -Last 1 | ForEach-Object { $_.FullName }
}

Step 'Done'
foreach ($file in $outputs) {
    if (Test-Path $file) { Write-Host "  $file" } else { Write-Host "  missing: $file" -ForegroundColor Yellow }
}
if ($firmware) {
    Write-Host "The builds use the speech modules in $firmware for their tests: run ctest in a build folder."
}

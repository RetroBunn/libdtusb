# libdtusb

An emulator for the DECtalk USB external speech synthesizer from Access Solutions. It runs the unit's original speech-module firmware on an emulated Freescale i.MX1 (ARM920T) and outputs the audio the hardware would send to its speaker: 16-bit mono at 11025 Hz.

Because the real firmware does the synthesis, this is the DECtalk USB voice itself, not a re-implementation of DECtalk.

libdtusb contains none of Access Solutions' code. The firmware images (`DTUUSENG.BIN` etc. from the DECtalk USB firmware update package) are loaded at runtime.

## Getting the firmware and drivers

Access Solutions offered the firmware update and the Windows drivers as free downloads, but their website is no longer available. Aksel Christoffersen's mirror of the DECtalk Archive has them:

* Firmware 2.13, with the speech modules libdtusb needs: [dtufirm_v213.zip](https://dectalk.nu/Software%20and%20Manuals/Hardware/DECtalk/USB/Software/dtufirm_v213.zip)
* Drivers for Windows 98 to XP: [DTUWIN.ZIP](https://dectalk.nu/Software%20and%20Manuals/Hardware/DECtalk/USB/Drivers/DTUWIN.ZIP)
* Drivers for 32-bit Windows Vista and later: [dtusb32_windows8.zip](https://dectalk.nu/Software%20and%20Manuals/Hardware/DECtalk/USB/Drivers/dtusb32_windows8.zip)
* Drivers for 64-bit Windows Vista and later: [dtusb64.zip](https://dectalk.nu/Software%20and%20Manuals/Hardware/DECtalk/USB/Drivers/dtusb64.zip)

Only the firmware is needed to use libdtusb. The drivers are needed for `dtusbapp`'s USB mode, which hands the emulated unit to Access Solutions' own driver. The drop-in DLLs take the place of the drivers' DLLs, but the driver packages also hold Access Solutions' utility, which works with them.

## Status

* All six speech modules boot and speak: US English, UK English, Castilian Spanish, Latin American Spanish, French, German.
* Language switching works as on the real unit:
  * Load a directory of modules, and the unit's own `Ctrl-A l n` command switches between them.
  * `Ctrl-A ls n` saves the default language, and an optional settings file keeps it across runs.
* DECtalk text, inline `[:commands]`, index marks, Ctrl-C stop and the DECtalk USB `[:power status]` / `[:version]` commands all work.
* The documented extended commands work:
  * pause and resume (Ctrl-N / Ctrl-O);
  * engine reset;
  * codec volume and mute;
  * version queries;
  * user dictionary upload, which programs the emulated flash.
* Drop-in Windows driver DLLs: programs written for the real unit's `dtusbd.dll` (32-bit) or `dtusbd64.dll` (64-bit) can use the emulated unit instead; see "Using it in place of the real unit". JAWS works with them: its own DECtalk USB support speaks through the emulated unit. Fusion speaks through JAWS, so it works too; ZoomText on its own does not use these synthesizers. NVDA 2019.2.1 also works, with the DECtalk USB add-on of its day, which the DECtalk Archive keeps (see "A program written with the SDK" in [docs/HARDWARE.md](docs/HARDWARE.md)).
* Speed: about 15 to 40× real time on a modern PC, in 64-bit builds and in 32-bit builds made with GCC or Clang. A 32-bit Visual Studio build is about a quarter slower.
* A freshly started unit is deterministic: the same input gives the same samples. A unit that has been running for a while does not repeat itself exactly.
* Verification so far:
  * The CPU core is checked against Unicorn by differential testing on random ARMv4T instructions (`tests/difftest.py`).
  * An API regression test (`tests/apitest.c`, 35 checks) covers the extended commands. Its checks include speech after a language switch matching a freshly started unit of that language sample for sample.
  * A driver test (`tests/drivertest.c`, 21 checks) drives the drop-in DLL the way the Access Solutions utility does.
  * Spot checks with a speech recognizer, and pitch checks per voice.
  * A recording of a real unit: Aksel Christoffersen recorded firmware 2.13 speaking a known text. The emulator speaks it with the same timing and pitch, and with waveform coherence 0.99 to 1.00 below 1.25 kHz (above 0.96 up to 3.5 kHz). The real unit's analog output was measured from the same recording and can be reproduced with the output filter (`dtsay -a`). His recording of firmware 2.10 differs from 2.13 only in the pitch going into and out of sung notes. See [docs/HARDWARE.md](docs/HARDWARE.md).
* Not emulated:
  * the EZ-USB chip, although the drop-in DLL handles its commands;
  * the bootloader / boot monitor (not in the update package).

## Building

On Windows, the `build*.bat` files in the project folder build everything, or one part, after installing what is missing. Each one first lists what it will install and asks.

* `build.bat`: all of the below.
* `build-libdtusb.bat`: the library and its programs (`dtsay`, `dtusbapp`, the tests), 64-bit, in `build`.
* `build-dropin.bat`: the drop-in DLLs, `build\mingw32\dtusbd.dll` (32-bit) and `build\dtusbd64.dll` (64-bit).
* `build-nvda.bat`: the NVDA add-on, `build\dtusbemu-<version>.nvda-addon`.
* `build-sapi.bat`: the SAPI voices' installer, `build\dtusb-sapi-<version>-setup.exe`.

They install with winget and MSYS2's pacman. Every part but the SAPI voices needs MSYS2, in `C:\msys64`, with its 64-bit and 32-bit GCC, CMake, Ninja and Python. Before adding packages to it, they update MSYS2, which supports only full upgrades. The SAPI voices need Inno Setup, and Visual Studio's C++ Build Tools with the v143 toolset: Visual Studio 2022's compiler, the last that supports Windows 7. A Visual Studio 2026 without v143 gets it added; with no Visual Studio, Visual Studio 2022's Build Tools are installed, a download of several GB. Add `-Yes` to install without being asked. If the speech modules are in `dtufirm_v213` in the project folder, or in `$DTUSB_FIRMWARE`, `ctest` in each build folder runs the tests with them. `tools\build.ps1` does the work.

To build by hand, you need a C99 compiler and CMake (MinGW-w64 GCC, MSVC, or GCC/Clang on Linux).

```sh
cmake -S . -B build -G Ninja
cmake --build build
```

For the 32-bit DLLs (the drop-in `dtusbd.dll`, and the NVDA add-on's for 32-bit NVDA) you need a 32-bit build. Build it with MSYS2's 32-bit GCC (`pacman -S mingw-w64-i686-gcc`), from the MINGW64 shell, with the 32-bit compiler's folder first on the path:

```sh
PATH=/mingw32/bin:$PATH cmake -S . -B build32 -G Ninja -DCMAKE_C_COMPILER=/mingw32/bin/gcc.exe
PATH=/mingw32/bin:$PATH cmake --build build32
```

Its DLLs need only DLLs that come with Windows, Windows 7 included. Measured, it runs the emulator a third faster than Visual Studio's own compiler, as fast as the 64-bit MinGW build, with the same sound, sample for sample, which helps on the older PCs that run 32-bit NVDA. clang-cl, from Visual Studio's "C++ Clang Compiler for Windows" component, is as fast: in Visual Studio's x86 Native Tools Command Prompt, `cmake -S . -B build32 -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_C_FLAGS=-m32`. Visual Studio's own compiler works too: `cmake -S . -B build32 -A Win32`, then `cmake --build build32 --config Release`.

MSVC builds link the C runtime statically, so the DLLs and programs need no Visual C++ redistributable.

Build Release, which is the default with a single-configuration generator such as Ninja (`--config Release` with Visual Studio). A Debug build is about three times slower: too slow for live speech through the drop-in DLLs, which then breaks up.

This builds:

| Output | Description |
|---|---|
| `libdtusb.a` / `dtusb.lib` | static library |
| `dtusb.dll` / `dtusb.so` | shared library |
| `dtsay` | command-line speaker |
| `dtusbapp` | the emulated unit as a program with a window: on a serial port in serial mode, or a USB device over USB/IP for Access Solutions' own driver in USB mode (Windows only) |
| `dtusbd.dll` (32-bit build) / `dtusbd64.dll` (64-bit build) | drop-in replacement for the real unit's Windows driver DLL (Windows only) |
| `dtusb_sapi.dll`, `dtusb_sapi_settings.exe` (MSVC builds) | SAPI 5 voices for every Windows program that uses SAPI, and their settings window (Windows only); see [sapi/README.md](sapi/README.md) |
| `apitest`, `drivertest`, `armstep`, `dtrun` | tests and debugging tools |

## dtsay

```sh
dtsay "Hello, world."                        # play through the sound card (Windows)
dtsay -o hello.wav "Hello, world."           # write a WAV file
dtsay -l de -o de.wav "Guten Tag."           # start in German
dtsay -e "Hello. \x01l4Bonjour."             # switch language mid-text, like a host would
dtsay -s unit.nv -e "\x01ls4"                # save French as the default in unit.nv
dtsay -s unit.nv "Bonjour."                  # ... and it starts in French next time
dtsay -a "Hello."                            # emulate the unit's DAC (its measured output)
dtsay -v "[:np] One [:index mark 1] two."    # show index replies
dtsay -i                                     # speak each line typed on stdin
dtsay -g -o boot.wav ""                      # keep the "DECtalk U S B ready" greeting
```

Firmware is looked up in this order:

1. `-f` (a module file, or a directory of them);
2. `$DTUSB_FIRMWARE`;
3. the current directory, if it holds `DTU*.BIN` modules;
4. the program's directory.

## Library

```c
#include <dtusb.h>

dtusb *d = dtusb_open("path/to/modules", DTUSB_SKIP_GREETING); /* or one .BIN */
dtusb_speak(d, "[:np] Hello from the DECtalk USB.");
int16_t buf[1024];
while (dtusb_busy(d)) {
    dtusb_render(d, buf, 1024);   /* 11025 Hz mono */
    /* ... send buf to an audio device or file ... */
}
dtusb_close(d);
```

* `dtusb_write` sends raw bytes, exactly as over the unit's serial port.
* `dtusb_speak` sends text plus Ctrl-K, so it is spoken at once.
* `dtusb_stop` interrupts speech.
* `dtusb_read` returns the unit's replies.
* `dtusb_set_index_callback` reports index marks with their sample position.
* `dtusb_open_ex` takes the starting language and a settings file. The settings file is the unit's flash: saved default language, start-up mode and user dictionary.
* `dtusb_get_language` reports the module currently running.
* `dtusb_set_output_filter` switches between the raw DAC samples and the measured response of a real unit's headphone jack. It can switch at any time, without clicks.

`dtusb_write`, `dtusb_speak` and `dtusb_stop` can be called from another thread while an audio thread calls `dtusb_render`. See `include/dtusb.h`.

## Using it in place of the real unit

Access Solutions' Windows driver came with a DLL that programs call to talk to the unit: `dtusbd.dll` for 32-bit programs and `dtusbd64.dll` for 64-bit ones. libdtusb builds DLLs with the same names and functions that run the emulated unit and play its voice on the default sound device. No hardware, kernel driver or virtual COM port is involved.

There are two ways to install them.

* For one program: put the DLL next to the program's `.exe`, together with the speech modules (`DTU*.BIN`) and, optionally, a `dtusb.ini`.
* For every program, including screen readers (needs administrator rights):
  1. Copy the DLLs into the Windows system folders:

     | DLL | 64-bit Windows | 32-bit Windows |
     |---|---|---|
     | `dtusbd64.dll` (for 64-bit programs) | `C:\Windows\System32` | not used |
     | `dtusbd.dll` (for 32-bit programs) | `C:\Windows\SysWOW64` | `C:\Windows\System32` |

     Access Solutions' driver puts its `dtusbd64.dll` in `System32` too, so the replacement takes its place. Its 64-bit package puts the 32-bit `dtusbd.dll` in `C:\Windows` instead of `SysWOW64`. Windows searches `SysWOW64` first, so the copy there is the one 32-bit programs load, even with the original still installed.

  2. Put the speech modules and, optionally, `dtusb.ini` in `C:\ProgramData\libdtusb`. Programs that run at the Windows sign-in screen find them there too.

  For JAWS, install both DLLs, then select the DECtalk USB in JAWS's Synthesizer and Braille Manager.

The DLL looks for `dtusb.ini` next to itself first, then in `C:\ProgramData\libdtusb`. Every setting is optional:

```ini
[dtusb]
; speech modules. Default: %DTUSB_FIRMWARE%, else the DLL's folder if it
; holds DTU*.BIN modules, else C:\ProgramData\libdtusb
firmware=C:\DECtalk USB\firmware
; emulate the unit's DAC (its measured output response)
filter=1
; say "DECtalk USB ready" when the unit starts
greeting=1
; the unit's flash. Default: %LOCALAPPDATA%\libdtusb\dtusb.nv; "none" keeps nothing
settings=C:\DECtalk USB\unit.nv
; record every call, to see how a program uses the unit
log=C:\DECtalk USB\dtusbd.log
```

Relative paths in `dtusb.ini` are relative to its folder. The settings file keeps what a real unit keeps in its flash: the saved default language and the user dictionary.

The DLL plays the unit's sound itself. As speech starts, the firmware is busy analysing the text, and the emulator then runs only a little faster than real time, so new speech starts playing once its first 70 ms are ready. If the sound still runs dry while the unit speaks, because the PC is too slow, the DLL holds back more from then on, up to 280 ms, and the log says so. It also asks Windows to run its sound at full speed: Windows 11 may run a screen reader's work in "efficiency mode", which on a hybrid processor means its efficiency cores at low speed, and there the emulator fell behind and crackled.

Access Solutions' own utility (`dtuapp.exe` from their 2013 32-bit driver package, or `DTUAPP64.EXE` from the 64-bit one) works with the replacement DLL. Its features include sending text, version info, index display and user dictionary download.

JAWS 2026 was tried with no DECtalk USB attached and the DLLs installed in the system folders as above: its DECtalk USB support talks to the unit through `dtusbd*.dll`, as the Access Solutions utility does. With `log=` set, the log file shows which program loaded the DLL and every call it makes.

## The emulated unit: dtusbapp

`dtusbapp` is the emulated unit as a program, for programs that use a real DECtalk USB: through Access Solutions' own driver in USB mode, or on a serial port in serial mode. Its window has nothing in it but a menu bar, with what a real unit has to be set to by hand. Windows only.

| Menu | Item | What it does |
|---|---|---|
| Firmware | Load Languages... | Choose speech module files (`DTU*.BIN`) to load into the unit, as its firmware updater does; it switches off and on again with them |
| Firmware | Reset | Switch the unit off and on again, as with its volume wheel |
| Firmware | Exit | Switch the unit off and close the program |
| Settings | Emulate the unit's DAC | Shape the sound as a real unit's DAC and analog output shape it, as measured |
| Settings | Serial/USB switch | Serial or USB: the unit's slide switch |
| Settings | Serial port | Off, or the port to answer on in serial mode |

* The unit is switched on while the program runs, and says "DECtalk U S B ready". On the real unit, power is switched with the volume wheel, not by plugging it in, so here too plugging it in and out does not switch it on or off: it keeps running, finishes what it was saying, and keeps its replies.
* The switch can be moved while the unit runs, as on the real unit. Moved to USB, the unit says "U S B mode.", as the real unit's USB chip announces it.
* The modules it loads are kept in `%APPDATA%\libdtusb\modules`. Until there are any, it runs from those in `C:\ProgramData\libdtusb`, which the SAPI voices and the drop-in DLLs use, and Load Languages copies those across first, so none are lost.
* The unit's flash settings (saved default language, user dictionary) are kept in the same file as the drop-in DLL's, `%LOCALAPPDATA%\libdtusb\dtusb.nv`. The menus' settings are kept in `%APPDATA%\libdtusb\dtusbapp.ini`.
* Only one copy runs at a time; starting it again brings the first one forward.

### In USB mode

The unit becomes a USB device that Windows sees plugged in, and Access Solutions' own driver and DLLs drive it as they would the real unit, as does any program that supports the DECtalk USB. It works over USB/IP, a protocol for using USB devices across a network: `dtusbapp` serves the unit on this computer (127.0.0.1, port 3240, bus ID 1-1), and [usbip-win2](https://github.com/vadimgrn/usbip-win2), the client, plugs it into Windows. `dtusbapp` runs usbip-win2's `usbip.exe` itself, to plug the unit in when the switch is at USB and to unplug it when the switch is moved to Serial or the program closes.

Setting up, once (each step needs an administrator):

1. Install usbip-win2. Its x64 drivers are signed by Microsoft, so Windows needs no test mode. It may ask for a restart.

   **Not on Windows To Go** (Windows running from a USB drive). usbip-win2's drivers join the USB stack that Windows boots from, and installing it there can stop Windows from booting. Use a computer or virtual machine with Windows on an internal disk.
2. If libdtusb's drop-in DLLs are installed, delete them from `System32` and `SysWOW64` first. Otherwise programs keep loading them, and never reach the device.
3. Install Access Solutions' driver package (`dtusb64` for 64-bit Windows) as its own instructions (`README64.TXT`) say: with the unit switched on and plugged in. So start `dtusbapp` with the switch at USB. Windows lists the unit in Device Manager under "Other devices" as "DECtalk USB". Open it, choose Update driver, then "Browse my computer for drivers", and give the package's folder. The unit then moves to "Sound, video and game controllers", and the driver's DLLs are copied into place.

usbip-win2 also has a window, USBip (`wusbip.exe`). Its device list could not be read from the keyboard with a screen reader (tried with NVDA). While it is running, even in the background, it plugs the unit back in by itself straight after it is unplugged, so exit it before moving the switch to Serial.

On USB the unit behaves as the real unit's EZ-USB chip does, as read from that chip's firmware: the same descriptors and pipes, text taken no faster than the unit's 19200-baud link, and replies held until their audio has been heard. See docs/HARDWARE.md, "USB mode".

Status: works with usbip-win2 and Access Solutions' 64-bit driver. Their utility (`DTUAPP64.EXE`) and JAWS speak through it. Also checked with its own USB/IP client (`tests/usbiptest.py`).

### In serial mode

A real DECtalk USB in serial mode works like a DECtalk Express on an RS-232 port. `dtusbapp` answers on one end of a virtual null-modem cable, the port chosen in Settings, Serial port, so that programs that speak through a DECtalk on a serial port can use it from the other end. It needs a pair of connected virtual ports, such as a [com0com](https://com0com.sourceforge.net/) pair: with COM8 and COM9, choose COM9 here and set the program to a DECtalk Express or DECtalk USB on COM8, at 9600 baud. (com0com passes data at any speed unless it is set to emulate the baud rate.)

* When it is switched on in serial mode, the unit says "DECtalk U S B ready", then "R S 232 mode.". The second is what the unit's USB chip announces at power-on in serial mode.
* The program can close and reopen its port at any time.
* Replies, such as index marks, go back over the port when the audio they belong to has been heard.
* Bytes from the program are handled as the unit's USB chip handles them in serial mode (docs/HARDWARE.md, "Serial mode"):
  * Ctrl-C stops speech at once and is answered with XON and `01`;
  * XOFF and XON pause and resume the unit's replies;
  * Ctrl-E is answered with `10 HBL`;
  * Ctrl-P and the three bytes after it are ignored;
  * a doubled space or period is dropped;
  * Ctrl-X Ctrl-Y enters a command mode for the chip's own commands.

  Binary data, such as a user dictionary, has to go through that command mode's pass-through (`0x0E`), as on a real unit.
* The unit holds RTS and DTR on, so a program that waits for CTS, DSR or DCD sees them on. Like the real unit, it never sends XOFF.

Status: works with JAWS set to a DECtalk Express on the program's end of a com0com pair. Also checked with `tests/comtest.py`.

### Without a window

`dtusbapp --headless` runs the unit without a window, for scripts and the tests, until its standard input is closed (or Ctrl+C, from a console). It uses none of the menus' settings:

```sh
dtusbapp --headless --mode serial --serial COM9    # serial mode, answering on COM9
dtusbapp --headless --mode usb                     # USB mode, served on 127.0.0.1:3240
dtusbapp --headless --mode usb --attach            # and plugged in with usbip-win2
```

The other options are those of the two console programs it replaces, `dtcom` and `dtusbip`: `-f` for the firmware (looked up as for `dtsay`), `-s FILE` or `-s none` for the flash settings, `-l` for the starting language, `-q` for no announcements, `-a` to emulate the unit's DAC, `-o FILE` to write the audio to a WAV file, `-n` for no sound, `--port` and `--listen` for USB/IP, and `-v` to show the traffic. `dtusbapp --help` lists them.

## NVDA add-on

`nvda/` is an NVDA add-on that adds the synthesizer **DECtalk USB (emulated)**. It runs `dtusb.dll` inside NVDA, so it needs no system DLLs and no administrator rights, and works in portable copies of NVDA. It supports NVDA 2019.3 and later.

NVDA 2026.1 and later are 64-bit, and earlier versions are 32-bit, so the package holds `dtusb.dll` twice, built for each, and loads the one that matches NVDA. Where NVDA has changed what the add-on uses, `synthDrivers/_dtusbemu/compat.py` uses the newer way where NVDA has it and the older one otherwise; before NVDA 2025.1, for example, the add-on's questions are standard Windows message boxes with Yes and No.

Like the other parts of libdtusb that play the unit's sound, it asks Windows to run that at full speed, as NVDA works in the background, and Windows 11 may otherwise run it in "efficiency mode" on a hybrid processor's slow cores.

```sh
cmake --build build                      # the 64-bit dtusb.dll (MinGW)
cmake --build build32                    # the 32-bit dtusb.dll (MinGW; see Building)
python nvda/build.py                     # writes build/dtusbemu-<version>.nvda-addon
```

The firmware is not part of the add-on. While none is installed, NVDA says that no firmware files have been found, when it starts and when the synthesizer is chosen, and asks whether to browse for the module files. Modules can also be added and removed under the **DECtalk USB** category in NVDA's settings. You choose Access Solutions' firmware update itself, `dtufirm_v213.zip`, which installs all six languages, or module files taken from it: each is one language, so `DTUUSENG.BIN` alone gives US English only. A zip is accepted when it holds the six modules of firmware 2.13, checked by their SHA-256, whatever the zip is called. Another version or a damaged download is turned away, with an offer to browse for the right one. The modules are copied into the add-on's own folder, in `synthDrivers\firmware`, so they go wherever the add-on goes: a portable copy keeps them, an update of the add-on carries them over, and removing the add-on removes them.

* **Language:** one entry per installed module. It is NVDA's own Language box, translated as NVDA is.
* **Voice:** the DECtalk speaker, by the name DEC gave it (Perfect Paul, Beautiful Betty, Huge Harry, and so on), then your custom voices.
* **Rate:** 75 to 600 words per minute.
* **Pitch, inflection:** the whole of what the unit allows: an average pitch of 50 to 350 Hz, and a pitch range of 0 to 250%. Choosing a voice sets them to that speaker's own, such as 24 and 40 for Paul's 122 Hz and 100%. While they are there, each language speaks with its own version of the speaker.
* **Volume:** uses the unit's own volume control.
* **Emulate the unit's DAC:** shapes the sound as a real unit's DAC and analog output shape it, as measured; off gives the exact samples the unit sends to its DAC.
* **Enable classic voices:** on at first, as on a real unit: DECtalk's classic intonation and phrasing (`[:mode reading on]`). Off uses the engine's newer rules (`[:mode reading off]`), with stronger pitch accents and phrase breaks from its sentence parser. The voices are the same either way; see "Reading mode" in [docs/HARDWARE.md](docs/HARDWARE.md).
* **Accept embedded DECtalk commands in text:** off at first. On, `[:commands]` and `[phonemes]` in what NVDA reads take effect, as with the SAPI voices; control characters never do, and the settings are sent again before the next speech.

Embedded commands also need a setting in NVDA, because NVDA's symbol processing comes before any synthesizer: at its default punctuation level it removes `[`, `]`, `_` and the stress marks, and turns `<` and `>` into words. So in NVDA's Punctuation/symbol pronunciation dialog, set "Send actual symbol to synthesizer" to "Always" for each symbol your commands and phonemes use. NVDA then sends some of them straight after their names (`<` as "less<"); inside brackets the add-on takes those names out, so `[aa<1000,15>]` reaches the unit as typed.

Custom voices are made in the voice manager: NVDA menu, Tools, **DECtalk USB voice manager**. A custom voice is one of the speakers with some of its voice parameters changed, as `[:dv]` changes them, and works like the speakers in NVDA, Pitch and Inflection included.

* The editor has a name, the speaker the voice is based on, and a spin box for each of the 30 parameters that change the sound on the unit, within the limits its firmware sets. It reads the speakers' own values from the installed speech module, and **Test** speaks a sample in the values entered so far, before they are saved.
* A voice keeps only what you change. What you leave as it is stays the speaker's own in each language: US English has its own versions of the speakers, and the other languages share theirs.
* Custom voices are kept in `dtusbemu-voices.json` in NVDA's configuration folder, so updating or reinstalling the add-on keeps them.
* A voice can be exported to a `.dtv` file and imported from one, in the form the DECtalk for NVDA add-on describes for its voices.
* The editor leaves out `bf` and the HLSyn parameters, which change nothing on the unit, and `lo`, which the unit does not know (its `[:dv]` name is `g5`). See "Voice parameters" in [docs/HARDWARE.md](docs/HARDWARE.md).

On a slow PC, the emulator can fall behind real time as speech starts, when the firmware is busiest, and the sound then breaks up. The add-on does two things about that, as the SAPI voices do:

* Long text goes to the unit a clause at a time, cut after a comma, semicolon, colon, full stop, question mark or exclamation mark, with one clause ahead of the one being spoken. Given the whole text, the firmware analyses all of it as speech starts; given a clause at a time, it analyses each clause while the one before it is spoken. The sound is the same, sample for sample.
* Each utterance starts playing once 120 ms of it is made, most of that the unit's own leading silence. If playback still falls behind, it holds back more from then on, up to half a second, and NVDA's log says so.

Measured with the 32-bit DLL as Visual Studio built it, and replayed as on a PC three times slower, a paragraph of three long sentences broke up 22 times when given whole and played as it was made. Given a clause at a time and held back 120 ms, it did not break up at all, even replayed as on a PC six times slower.

It also supports index marks, spelling, pauses, and NVDA's automatic language switching. Switching language restarts the unit into the other module, as on the real unit. The other modules' start-up beep is kept, but the US module's spoken greeting is left out.

`nvda/tests/test_addon.py` runs the driver outside NVDA, against stand-ins for the NVDA modules it uses (needs numpy). It uses the real emulator and firmware, and writes what was played to a WAV file.

Status: works in NVDA 2026.3, and in NVDA 2023.3 on Windows 7.

## SAPI 5 voices

`sapi/` makes the emulated unit a SAPI 5 speech engine, so every Windows program that speaks through SAPI 5 can use it, including screen readers' SAPI drivers. Each language module gives nine voices, one per DECtalk speaker, named "DECtalk USB Paul (emulated)" and so on, so that they cannot be confused with other DECtalk SAPI voices. It is adapted from the SAPI driver of [Panthera Speech](https://github.com/tgeczy/panthera-speech) by Tamas Geczy.

It installs with its own installer, built from the 32-bit and 64-bit MSVC Release builds with [Inno Setup](https://jrsoftware.org/isinfo.php):

```
powershell -NoProfile -ExecutionPolicy Bypass -File sapi\stage.ps1   # build\sapi-stage
ISCC sapi\installer.iss                                              # build\dtusb-sapi-<version>-setup.exe
```

The installer includes no firmware. Its settings window, **DECtalk USB SAPI settings** in the Start menu, adds speech modules by choosing the `.BIN` files, registers and unregisters each language's voices, and holds the engine's settings. The modules go in `C:\ProgramData\libdtusb`, which the drop-in DLLs use too. See [sapi/README.md](sapi/README.md).

Status: works with NVDA's and JAWS's SAPI 5 support, Say All included.

## How it works

The unit has an ARM (i.MX1) that runs DECtalk, and an EZ-USB that bridges USB, or the RS-232 port, to the ARM's UART. libdtusb emulates the ARM side:

* the ARM920T CPU with MMU;
* the interrupt controller, UARTs, timers and GPIO;
* the NOR flash;
* the SSI audio port and the UDA1341 codec's volume and mute controls.

Host text goes into UART1 at 19200 baud, the rate the EZ-USB uses towards the ARM. (The 9600 baud in the manual is the RS-232 port, which is on the EZ-USB.) Audio is captured from the SSI. Details are in [docs/HARDWARE.md](docs/HARDWARE.md).

## Testing

The firmware is not part of libdtusb. The tests that run it need the folder that holds the six speech modules, given as an argument or in `$DTUSB_FIRMWARE`:

```sh
export DTUSB_FIRMWARE="/path/to/firmware"
build/apitest "$DTUSB_FIRMWARE/DTUUSENG.BIN" "$DTUSB_FIRMWARE"   # second argument: all six modules
build/drivertest build/dtusbd64.dll "$DTUSB_FIRMWARE"            # the drop-in DLL; silent, about 25 s
python tests/difftest.py build/armstep.dll 50000                 # needs: pip install unicorn
python nvda/tests/test_addon.py                                  # the NVDA driver, outside NVDA; needs numpy
python tests/comtest.py --unit COM9 --program COM8               # dtusbapp's serial mode, over a com0com pair; needs pyserial
python tests/usbiptest.py                                        # dtusbapp's USB mode, with its own USB/IP client; installs nothing
```

`comtest.py` starts `dtusbapp` itself, on the `--unit` end of the pair, and talks to it from the `--program` end, so nothing else may have either port open. Its audio goes to a WAV file, not the speakers.

`ctest` in a build directory runs `apitest` and `drivertest`. They use the CMake setting `DTUSB_FIRMWARE_DIR`, which defaults to `$DTUSB_FIRMWARE` when CMake is first run; without either, they are left out. To set it later: `cmake -DDTUSB_FIRMWARE_DIR=/path/to/firmware build/cmake`.

Comparing with a recording of a real unit and the text it spoke (neither is included; needs numpy, scipy; ffmpeg for non-WAV files):

```sh
python tools/compare.py recording.wav --text-file text.txt           # raw DAC vs unit
python tools/compare.py recording.wav --text-file text.txt --filter  # with the output filter
```

`compare.py` reports:

* speech length and pitch for both;
* the unit's sample clock;
* the frequency response relative to the emulator, plus coherence, which shows how closely the two waveforms match.

## Credits

* Aksel Christoffersen, for the test text and recordings of a real DECtalk USB running firmware 2.13 and 2.10, for suggesting the output-filter toggle, and for his mirror of the DECtalk Archive, which keeps the firmware and drivers available.
* Access Solutions' 2004 demo recording (`decdemo.mp3`), which independently confirms the measured output response.
* Tamas Geczy, whose [Panthera Speech](https://github.com/tgeczy/panthera-speech) SAPI driver the SAPI 5 voices are adapted from.

## License

libdtusb, including the NVDA add-on, is under the MIT License; see [LICENSE](LICENSE). That covers libdtusb's own code and documentation only. The SAPI 5 voices are adapted from Panthera Speech, also under the MIT License; its notice is in [sapi/LICENSE-Panthera.txt](sapi/LICENSE-Panthera.txt). The DECtalk USB firmware belongs to Access Solutions and is not included. Neither are the recordings and Access Solutions' driver packages that libdtusb was checked against and worked out from.

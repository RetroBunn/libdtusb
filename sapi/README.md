# DECtalk USB SAPI 5 voices

`dtusb_sapi.dll` is a SAPI 5 speech engine: it makes the emulated DECtalk USB available to every Windows program that speaks through SAPI 5, including screen readers' SAPI drivers. It is built as a 32-bit and a 64-bit DLL, because SAPI programs come in both, and each needs its own.

It is adapted from the SAPI driver of [Panthera Speech](https://github.com/tgeczy/panthera-speech) by Tamas Geczy, which is under the MIT License: see [LICENSE-Panthera.txt](LICENSE-Panthera.txt). The way SAPI's text is grouped and spoken, the bookmarks, the turns between voices, skipping by sentence, the settings files and the diagnostic log come from it. Where Panthera runs Apple's 32-bit engine in a separate host process, this engine runs the emulated unit in the calling process, through libdtusb.

## Voices

Each language module in the firmware folder gives nine voices, one for each of the DECtalk speakers: Paul, Betty, Harry, Frank, Dennis, Kit, Ursula, Rita and Wendy. They are named so that they cannot be confused with other DECtalk SAPI voices: "DECtalk USB Paul (emulated)" in US English, and "DECtalk USB Paul (German, emulated)" in the other languages. Their registry keys start with `libdtusb_`.

The speech modules are read from `C:\ProgramData\libdtusb`, which the drop-in DLLs use too. Each voice records that folder when it is registered. A voice whose module is not there is refused when a program chooses it, so that a screen reader falls back to another voice rather than going silent.

## How it speaks

* Each language has its own emulated unit, started the first time one of its voices speaks and kept running, so speech starts at once. It starts without its greeting or beep.
* SAPI's rate (-10 to +10) maps to the unit's 75 to 600 words a minute, with 0 at its default of 180. A pitch step is a tenth of an octave from the speaker's own average pitch. Volume scales the sound.
* Bookmarks, word boundaries and sentence boundaries are placed with the unit's own index marks, and each event goes out at the point in the sound where the unit reached it. JAWS's bookmark between every word is handled like Panthera's.
* Spelled text uses the unit's spell mode. `<silence>` is silence, and `ISpVoice::Skip` moves by sentences.
* Text is cleaned as the NVDA add-on cleans it: control characters, which the unit would take as commands, become spaces, and so do `[` and `]`, unless embedded commands are accepted (below).
* Two voices never speak at once in one program: the second waits its turn, unless it is cancelled while it waits.
* As speech starts, the firmware is busy analysing the text, and the emulator makes sound only a little faster than real time, or slower on a slow PC or one whose processor has just woken. A program playing the first sound at once would then run out, and the start would stutter. So the first 120 ms of each utterance are made before any of it is handed to SAPI; most of that is the unit's own leading silence. If the engine still falls behind real time, it holds back more from then on, up to half a second.
* While it speaks, the engine asks Windows to run it at full speed. Windows 11 runs work it takes for the background in "efficiency mode", which on a hybrid processor means its efficiency cores at low speed, and a screen reader, having no window in front, can be treated so. Measured there, the emulator made sound at only 2.5 times real time instead of about 40, fell behind and crackled. Afterwards the choice goes back to Windows.
* Long text, such as a paragraph from Say All, goes to the unit a sentence at a time, one sentence ahead of the one being spoken. Given the whole paragraph at once, the firmware analyses all of it as speech starts, and the emulator falls behind for a second or two; fed this way, it analyses each sentence while the one before is spoken. The sound is as long either way, so no pauses are added.

## Settings

Settings are flat TOML files, read before every utterance, so a change is heard on the next one: `%APPDATA%\libdtusb\sapi.toml` for each user, then `%ProgramData%\libdtusb\settings\sapi.toml` for the whole machine, which is what the Windows sign-in screen uses. Every account may write the machine's file, so the sign-in screen speaks with the settings last chosen on that computer, by whichever account. The folder above it, which holds the speech modules, is writable by administrators only, because programs running as SYSTEM read it.

| Setting | Default | Meaning |
|---|---|---|
| `AcceptCommands` | `0` | `1` lets DECtalk commands in the text (`[:np]`, `[:rate 300]`, phonemes) through. |
| `OutputFilter` | `0` | `1` emulates the unit's DAC: the sound is shaped as a real unit's DAC and analog output shape it, as measured. |
| `ClassicVoices` | `1` | `1` uses DECtalk's classic intonation and phrasing, as a real unit does when it is switched on (`[:mode reading on]`). `0` uses the engine's newer rules (`[:mode reading off]`), with stronger pitch accents and phrase breaks from its sentence parser. The voices are the same either way. |
| `Inflection` | `50` | The pitch range, 0 to 100: 50 is the speaker's own, 0 is a monotone. |
| `Diagnostics` | `0` | `1` writes a log of what the engine did to `%TEMP%\dtusb_sapi.log`, without the text; `2` adds the start of the text. |

## The settings window

`dtusb_sapi_settings.exe` opens the settings window (`settings.ps1`, beside it), adapted from Panthera's. It lists the six languages, each with its state: its voices registered, installed but not registered, not installed, or registered with its speech module missing.

* **Add speech modules** asks for the module files themselves (`DTUUSENG.BIN` and so on, from the firmware update package), as the NVDA add-on does, so a language can be installed on its own. They are copied into `%ProgramData%\libdtusb` and their voices registered, with one permission prompt.
* **Remove speech modules** unregisters the checked languages' voices and deletes their modules. The drop-in DLLs use the same folder.
* **Register** and **Unregister** do just that for the checked languages, for 32-bit and 64-bit programs at once.
* Its five settings, those in the table above, are saved as they change, to this user's file and the machine's, and the next utterance uses them.

When it opens, the window offers to register a language whose module is installed but whose voices are not (a "no" is remembered), and to unregister voices whose module has gone missing, since those would be listed in every program and could not speak. It also warns when the diagnostic log is on for every account.

Whatever needs administrator rights is done by running the same script elevated for that one task. Each of those trips also sets the folders' permissions: `%ProgramData%\libdtusb` readable by every account and writable only by administrators and SYSTEM, with nothing inherited from `%ProgramData%`, and its `settings` folder writable by every account.

## Registering by hand

Each DLL registers into the registry view of its own bitness, so the 32-bit DLL is registered with the 32-bit `regsvr32` (in `SysWOW64`) and the 64-bit one with the 64-bit `regsvr32` (in `System32`). Both need administrator rights.

```
regsvr32 dtusb_sapi.dll                      the engine, and the voices of every module present
regsvr32 /i:"useng,germn" /n dtusb_sapi.dll  the engine, and the voices of the modules named
regsvr32 /u /i:"germn" /n dtusb_sapi.dll     remove the voices of the modules named
regsvr32 /u dtusb_sapi.dll                   remove every voice, and the engine
```

The module names are `useng`, `ukeng`, `cspan`, `lspan`, `frnch` and `germn`.

## Tests

`sapitest` drives the engine as SAPI would, through a fake voice and a fake engine site adapted from Panthera's tests, with the sound going to memory. It checks the speech, bookmarks, word and sentence events and where they fall in the sound, skipping, rate, volume, spelling, silences, interruptions, embedded commands, a missing module and a second language.

`sapivoice` goes through Windows' own SAPI, with a voice registered for the current user only, speaking into a WAV file, and removes its registry entries afterwards. SAPI reports no events when it speaks into a file, for any voice, so `sapivoice` does not check them.

`settings_test.ps1` builds the settings window without showing it, with scratch settings files and module folder, and checks its accessible names and access keys, the language list, the settings files and the helpers of the elevated trips. It touches neither this machine's settings nor the registry.

All of them run with `ctest`; `sapitest` and `sapivoice` need the firmware folder (`-DDTUSB_FIRMWARE_DIR`).

## Building

`build-sapi.bat`, in the project folder, does all of this (see the main README).

The voices are built with MSVC's v143 toolset (Visual Studio 2022's compiler, MSVC 14.30 to 14.44), as 32-bit and 64-bit Release builds in `build\msvc32` and `build\msvc64`. It is the last toolset that supports Windows 7: Visual Studio 2026's own (14.50 and later) no longer target it, and their C++ library dropped it in 14.51. Measured on the emulator, v143's code is about 5% slower than 14.52's in the 32-bit build and 17% in the 64-bit one, with the same sound. In a Visual Studio 2026 with v143 added ("MSVC v143 - VS 2022 C++ x64/x86 build tools"), `vcvarsall.bat x64 -vcvars_ver=14.44` sets it up. Then `stage.ps1` puts them together in `build\sapi-stage`, laid out as they are installed:

```
powershell -NoProfile -ExecutionPolicy Bypass -File sapi\stage.ps1
```

Voices registered from that folder are registered from where they are, so they stop working if it is moved or deleted.

`installer.iss`, adapted from Panthera's, builds the installer from that folder with [Inno Setup](https://jrsoftware.org/isinfo.php) 6 or 7: `ISCC sapi\installer.iss` writes `build\dtusb-sapi-<version>-setup.exe`. It installs the DLLs, the settings window and a Start menu shortcut to it, "DECtalk USB SAPI settings", in Program Files. On a fresh install it registers the voices of the speech modules already in `%ProgramData%\libdtusb` and sets that folder's permissions; on an upgrade it registers again only the languages that were registered. It includes no firmware, and uninstalling leaves the speech modules where they are.

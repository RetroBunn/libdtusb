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

## Settings

Settings are flat TOML files, read before every utterance, so a change is heard on the next one: `%APPDATA%\libdtusb\sapi.toml` for each user, then `%ProgramData%\libdtusb\sapi.toml` for the whole machine, which is what the Windows sign-in screen uses.

| Setting | Default | Meaning |
|---|---|---|
| `AcceptCommands` | `0` | `1` lets DECtalk commands in the text (`[:np]`, `[:rate 300]`, phonemes) through. |
| `OutputFilter` | `0` | `1` makes the sound like a real unit's headphone jack. |
| `Inflection` | `50` | The pitch range, 0 to 100: 50 is the speaker's own, 0 is a monotone. |
| `Diagnostics` | `0` | `1` writes a log of what the engine did to `%TEMP%\dtusb_sapi.log`, without the text; `2` adds the start of the text. |

## Registering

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

Both run with `ctest`, given the firmware folder (`-DDTUSB_FIRMWARE_DIR`).

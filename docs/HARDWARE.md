# DECtalk USB hardware notes

What libdtusb models, and how it was worked out from the firmware images and the user documentation. Addresses are physical unless stated otherwise.

## Processor and memory

The speech modules (`DTU*.BIN`) are ARM code for a **Freescale i.MX1 (MC9328MX1/MXL), ARM920T core, ARMv4T**. The manual calls it a "150 MHz Motorola DragonBall" (the i.MX1 started out as the DragonBall MX1), with 32 MB of SDRAM and 16 MB of flash. The peripheral addresses the boot code programs match the i.MX1 map exactly: SDRAMC `0x221000`, EIM `0x220000`, CRM `0x21B000`, GPIO `0x21C000`, AITC `0x223000`, UART1 `0x206000`, SSI `0x218000`.

The second chip is a Cypress EZ-USB AN2131 (8051). `DTUEE26.IIC` is its EEPROM image (`0xB2` load-format header). It bridges USB, or the RS-232 port, to the speech processor's UART. libdtusb does not emulate it, but its behaviour is described in "EZ-USB and the Windows drivers".

| Region | Physical | Notes |
|---|---|---|
| Flash (CS0) | `0x10000000`, 16 MiB | also aliased at `0` before the MMU is on |
| SDRAM (CSD0) | `0x08000000`, 32 MiB | stacks at `0x09C00000`–`0x09E00000`, page table at `0x09F00000` |
| eSRAM | `0x00300000`, 128 KiB | |
| Peripherals | `0x00200000`–`0x00224FFF` | |

## Flash layout

| Address | Contents |
|---|---|
| `0x10000000` | bootloader / boot monitor (not in the update package) |
| `0x10100000` | DTUUSENG.BIN, US English |
| `0x10200000` | DTUUKENG.BIN, UK English |
| `0x10300000` | DTUCSPAN.BIN, Castilian Spanish |
| `0x10400000` | DTULSPAN.BIN, Latin American Spanish |
| `0x10500000` | DTUFRNCH.BIN, French |
| `0x10600000` | DTUGERMN.BIN, German |
| `0x101E0000` | user dictionary (64 KiB sector) |
| `0x10F00000` | saved default language, 16-bit, `0`–`5` |
| `0x10F10000` | start-up mode, 16-bit: `0x0001` normal, erased (`0xFFFF`) boot monitor |

Each speech module is linked for its own 1 MiB slot. The reset code does `ldr r0,=label; sub r0,r0,r4`, where `label` is an absolute flash address, so the slot can be read out of the image itself.

All six modules erase and program the user dictionary at `0x101E0000`. The manual speaks of a dictionary per language. The German image also contains the constant `0x106E0000`, its own slot's equivalent, which hints that per-language dictionaries were intended. Which address each module reads at start-up has not been traced, since that needs a valid `.dic` file (made by Access Solutions' `windic.exe`).

The flash is modelled as an AMD-command-set NOR chip on a 16-bit bus with 64 KiB sectors (unlock `AAA/555`, `A0` program, `80`/`30` sector erase, autoselect and CFI). Program and erase complete instantly.

### Start-up and language switching

The bootloader picks the module to start, using the saved default language. libdtusb does the same thing itself: it starts the slot named by the word at `0x10F00000`, or US English if that is blank. It ignores the boot-monitor flag, because the boot monitor's code is not available.

`Ctrl-A l n` makes the running module jump straight to the reset vector of slot `n + 1`. The new module then boots from scratch:

* Its reset code reprograms the PLL. libdtusb counts writes to `MPCTL0` as module starts.
* It takes about 40 ms after the command to jump, plus about 80 ms to boot.

Input that is in the old module's buffers when it jumps is lost. A host that sends `Hello. ^Al4Bonjour` in one burst loses `Bonjour` on the real unit too, because the bytes arrive well before the old module gets round to the switch. `dtusb_write` therefore behaves like a careful host. After a language select it holds back the following bytes until the new module has started and gone idle, with a 5 s limit.

Selecting a slot that holds no module would crash a real unit, so libdtusb replaces the digit with one the firmware ignores. Digits `6`–`9` would jump past the last slot.

### Boot sequence (per module)

1. Program SDRAM controller, GPIO, EIM, PLLs (`MPCTL0 = 0x043F1437`), `PCDR = 0x002100B0`.
2. Build a page table at `0x09F00000`: identity map, with peripherals uncached; then map VA `0x00000000` and VA `<slot>` onto SDRAM `0x08000000`.
3. Copy 2 MiB of flash from the slot into SDRAM, enable the MMU and caches, and jump into the SDRAM copy.
4. ADS C runtime scatter-load, then `main`.

## Interrupts (AITC)

Handlers live in a 64-entry table at `0x09000000`. The IRQ stub reads `NIVECSR`, takes the vector number from bits 31:16 and calls the table entry.

| Source | Use | Handler (US module) |
|---|---|---|
| 29 | UART1 TX | empty |
| 30 | UART1 RX | `0x10100144` |
| 42 | SSI TX | `0x101001E4` |

The firmware also kicks source 42 and source 30 through `INTFRCH`/`INTFRCL` (software-forced interrupts).

## Host link: UART1

All host traffic reaches the speech processor through UART1, in **both** USB and serial modes, by way of the EZ-USB. The 8051 has two UARTs: UART0 talks to UART1 here, and UART1 is the RS-232 port. The speech firmware never reads a GPIO input that could be the mode switch; the 8051 does the switching.

* **19200 baud, 8N1** on this link. The firmware sets `UBIR = 0xBF`, `UBMR = 0x270F`, `UFCR.RFDIV = /6` with PERCLK1 at 96 MHz (`PCDR = 0x002100B0`, PCLK_DIV1 = 0). The 8051 runs its UART0 at the same rate (Timer 2, `RCAP2 = 0xFFD9`: 24 MHz / (32 × 39) = 19230).
* The **9600 baud, 8N1** in the manual is the RS-232 port: 8051 UART1, Timer 1 with `TH1 = 0xD9`, `CKCON.T1M` and `SMOD1` set (6 MHz / 16 / 39 = 9615). The 8051 buffers between the two rates.
* The boot monitor uses 57600 baud on the link (`RCAP2 = 0xFFF3`); the Access Solutions utility switches the 8051 to it (see below).
* Host bytes reach the RX FIFO at 19200 baud, which is how USB hosts see the unit. The emulated host waits while CTS is deasserted.
* `UCR2.CTSC` is set, so CTS follows the RX FIFO level (threshold 1). The RX interrupt fires at 1 byte.
* RX ISR: reads `URXD` while `USR2.RDR` is set. Byte `0x03` (Ctrl-C) is handled in the ISR as an immediate stop/flush; other bytes go to a 64 KiB input ring.
* TX: polled from the main loop; sends only while `USR1.TRDY` and `USR1.RTSS` (host RTS) are set. The transmitter is modelled as instant.

### Protocol

Plain DECtalk text and `[:commands]`, as on a DECtalk Express. Text is held until a clause boundary (punctuation followed by whitespace), Ctrl-K (`0x0B`) or `[:sync]`.

| Input | Effect / reply |
|---|---|
| `[:index mark n]` | `\n\r[:index n]` when that point is played |
| `[:power status]` | `[:power external]` / `[:power usb]` / `[:power battery]` |
| `[:version]` | spoken version string |
| Ctrl-C | stop speech, flush buffers (see below: one is not always enough) |
| Ctrl-K | speak buffered text now |
| `[:flush]` | discard everything before it, as Ctrl-C does, then go on (see "The speech engine") |
| Ctrl-N | pause; replies with the last index reached |
| Ctrl-O | resume |

**Power status and batteries.** The unit can run on batteries, an external adapter or USB power, and `[:power status]` (or `[:POWER STATUS]`) says which; the reply has no `\n\r` before it. The handler (`0x101011B8` in the US module, at the same place in every module) reads GPIO port B's pin levels (`SSR`, `0x0021C124`): pin 8 high means external, otherwise pin 11 high means USB, otherwise battery. Those two reads are the only places any module reads an input pin. The firmware never enables a GPIO interrupt or uses the i.MX1's ADC, so it cannot measure the battery voltage. It has no low-battery warning, spoken or beeped: its only battery wording is pronunciation-dictionary entries such as "battery" and "charge". The EZ-USB firmware's only phrases are its two mode announcements. In the emulator every input pin reads high, so `[:power status]` answers `[:power external]`.
| Ctrl-A `@` | reset the speech engine |
| Ctrl-A `l` *n* | switch to language *n* (`0` US, `1` UK, `2` Castilian, `3` Latin American, `4` French, `5` German) |
| Ctrl-A `ls` *n* | switch and save *n* as the default (`0x10F00000`) |
| Ctrl-A `m` *n* | `1`/`0` amplifier mute on/off, `3`/`2` codec mute on/off |
| Ctrl-A `v` *n* | codec volume, `0` (−8 dB) … `9` (0 dB, default) |
| Ctrl-A `u` *size data* | user dictionary upload (size is 16-bit, LSB first): erases `0x101E0000`, replies with the 16-bit sum of the data bytes (LSB first); then `p` programs or `e` aborts, and either way `f` comes back when done |
| Ctrl-A Ctrl-B `v` | replies `[:dtu200]` |
| Ctrl-A Ctrl-B `?` | replies 6 bytes: engine version `0x0000463C`, firmware version `0x0213` (LSB first) |
| Ctrl-A Ctrl-B `B` / `N` | set boot-monitor / normal start-up mode (`0x10F10000`) for the next power-up |
| Ctrl-A Ctrl-B `Q` | (boot monitor only) replies its 16-bit version |

All of these were checked against the emulated unit, except `Q`, which comes from the Access Solutions utility; `tests/apitest.c` covers most of them. The utility calls the dictionary reply a "16 bit CRC"; it is a plain sum. Bytes `0x04`–`0x07` have no effect on the speech firmware.

**A single Ctrl-C can miss speech.** A Ctrl-C that arrives just as the firmware hands text on to its synthesizer flushes the text still waiting but not what is being handed on. The rest of it then plays after whatever is sent next. In spelled text, index marks after the stop point are flushed even so. On the emulated unit, stopping a spelled alphabet and an ordinary sentence at every 64th sample from 256 to 8192, a single Ctrl-C missed at 1 to 4 of the 124 moments for each. A second Ctrl-C 23 ms (256 samples) later caught every case, so `dtusb_stop()` sends two. Text written after the stop is held until the second one has gone out. The race is in the firmware, so a real unit should have it too, though how often depends on its exact timing.

Each time a module starts, at power-on or after a language switch (Ctrl-A `l` *n* restarts the unit into the new module), it announces itself:

* The US module speaks `[:vol offset -45][:vol att 140] DECtalk U S B ready.`, starting 235 ms after it starts and lasting about 1.4 s.
* The other five modules beep instead: a pure 1 kHz tone of 34 ms, starting 140 ms after the module starts.

The beep is real-unit behaviour, not an emulation artefact: an owner of a unit with several languages flashed reports that it beeps when a new language is loaded. Whether a real unit also speaks the greeting when switching back to US English has not been confirmed. The emulator does, because it runs the same start-up code as at power-on.

A switch resets the speech settings (voice, rate, volume and so on) to the new module's defaults. The voices' default average pitch (`ap`) and pitch range (`pr`) differ between the US module and the other five, which share one table. These values were found by checking which `[:dv ap n]` / `[:dv pr n]` gives output identical to the voice's own:

| Voice | US `ap` / `pr` | Other modules `ap` / `pr` |
|---|---|---|
| Paul `[:np]` | 122 / 100 | 122 / 100 |
| Betty `[:nb]` | 208 / 120 | 208 / 110 |
| Harry `[:nh]` | 89 / 80 | 95 / 90 |
| Frank `[:nf]` | 155 / 90 | 155 / 100 |
| Dennis `[:nd]` | 110 / 135 | 110 / 125 |
| Kit `[:nk]` | 296 / 180 | 285 / 120 |
| Ursula `[:nu]` | 240 / 100 | 240 / 100 |
| Rita `[:nr]` | 106 / 80 | 106 / 80 |
| Wendy `[:nw]` | 200 / 175 | 200 / 175 |
| Val `[:nv]` | 208 / 120 | 208 / 110 |
| Chris `[:nc]` | none | not measured |

Val has Betty's pitch values but is a different voice: it is the slot for saving and loading a custom voice. Chris is a noisy, barely voiced sound, mostly consonants, that no `ap` setting from 0 to 399 reproduces; it appears to be unfinished. The NVDA add-on leaves both out.

Other commands, as measured on the emulated unit:

* `[:rate n]` accepts 75 to 600 words per minute and clamps values outside that range. A rate change inside a clause takes effect at the next clause.
* `[:vol att n]` sets the level: 140 is full level (and where the greeting leaves it), each step lower is 0.3 dB quieter, and the output is silent at about 40 and below. It takes effect immediately, even mid-sentence. `[:volume set n]`, `up` and `down` have no effect on the output. `[:vol offset 0]` is 13 dB louder than the factory −45 and clips.
* `[:dv ap n]` takes 50 to 350 Hz and, like `pr`, applies from the next word, so it can raise the pitch of one spelled letter.
* `[:mode spell on]` / `off` spells words letter by letter.
* `[_<n>]` is n ms of silence, but only after `[:phoneme arpabet speak on]`; without it, the brackets are read as text.
* `[:index mark n]` works up to 32767. Larger values wrap (65535 is reported as −1).
* Latin-1 text is understood: in German, `über` and `Straße` produce output identical to `ueber` and `Strasse`.

## The speech engine

The speech modules run DECtalk, the text-to-speech engine Digital Equipment Corporation developed and Fonix later owned. `VERS.H` in the firmware update gives the engine version as `0x463C`, DECtalk 4.63. Three sets of DECtalk source code show how the modules were made: "Ad 2", an advanced-development beta of DECtalk 5.0 from 2003–04, which one of DECtalk's original developers shared on the DECtalk mailing list in 2015; the source of DECtalk 4.63, which a former Fonix employee shared in 2022; and, from the same 2022 release, a beta of DECtalk 5.1, which became FonixTalk, with a copy of the 4.64 Klatt engine beside its own. They are the sources the DECtalk community's revival project, [dectalk/dectalk](https://github.com/dectalk/dectalk), is built from. Nothing from any of them is included with libdtusb; what follows compares them with the firmware, and with what the emulated unit does.

### A build for Access Solutions

The 4.63 source has an `ACCESS_SOLUTIONS` build switch. With it, the engine starts with citation mode and reading mode on (`MODE_CITATION | MODE_READING`), and US English takes its speakers from a file of its own, `P_us_vdf1mikeC.h`, rather than the standard one. The 5.1 source's shared settings (`dectalkf.h`) add that the switch turns off HLSyn and turns on embedded index marks and the complete dictionary.

The switch also changes two things a host can see, both confirmed on the emulated unit:

* **`[:flush]`.** Only this build, and the old MS-DOS one, have the command. On the unit it discards everything queued before it, as Ctrl-C does, and the text after it is spoken as usual. Two sentences with index marks around each, with `[:flush]` between them: the first sentence and its marks never come, and the second is spoken, with its marks at the right times.
* **A shorter pause when `[:sync]` forces out text that ends at a comma.** The comma's pause is shortened while that text is spoken: on the emulated unit, by about 50 ms, from 0.16–0.20 s to 0.11–0.15 s. The source does the same for Ctrl-K, but on the unit Ctrl-K leaves the pause as it is.

The US module's speaker tables (below) are that file: of the 667 values it gives the nine speakers in both tables, all but 20 are the same in the firmware. Of those 20, 16 are output gains, which that source compiles in only with `FP_VTM` and the firmware does not have, and 4 are Paul's smoothness and `NF`, in both tables. The 5.1 source's copy of the file, beside its 4.64 engine, is the same as 4.63's. The firmware's speaker records are also shorter than either source's (38 values, against 50 and 80). So the firmware was built from a slightly different revision than the ones that survive.

### Klatt, not HLSyn

DECtalk 5.0 brought a pseudo-articulatory voice model, HLSyn, based on work by Ken Stevens and colleagues at Sensimetrics; earlier versions use the Klatt formant model. The firmware's speaker records carry HLSyn's fields, from Ad 2's record layout, and `[:dv]` accepts their names (`ago`, `agvo`, `aguo`, `chink`, `oq`), but they do nothing. On the emulated unit, Paul's speech is identical whatever those five are set to, even at extremes such as `[:dv ago 2000]` or `[:dv chink 60]`, apart from starting a few samples later because a longer command takes longer to arrive; every Klatt parameter tried (`br`, `lx`, `ri`, `gv`, `pr`) changes it. The DECtalk USB synthesizes with the Klatt model, and the 5.1 source says why: for the Access Solutions build, its shared settings undo HLSyn (`#undef HLSYN`).

### Reading mode

`[:mode reading on]` is the unit's default, as the Access Solutions build sets it. Some call it "classic voices", but in the 4.63 source it changes the prosody, not the voices:

* English intonation comes from the classic rules (`phinton_classic`) instead of the newer ones (`phinton`).
* The sentence parser (`ls_task_parse_sentence`) is skipped, so it adds no phrase breaks of its own.
* Pitch accents are half the size: with the mode off, the impulse of each pitch command is doubled.
* The /t/ at the start of "to" after a syllable is flapped.

On the emulated unit, speech with `[:mode reading on]` is identical, sample for sample, to an untouched unit's. With `[:mode reading off]`, every speaker's median pitch is 1–2% higher and moves more, the timing is unchanged, and the sound is slightly brighter. Ad 2 has no reading mode.

### Voice parameters

`[:dv]` sets the current speaker's parameters, by the names below. The unit does not report them: no form of query (`[:dv ?]`, `[:dv ap ?]`, `[:dv]`) gets a reply. `[:dv save]` copies the current speaker into Val (`[:nv]`), the voice slot for a custom voice.

Each speaker is a record of 38 little-endian 16-bit values, in this order. The meanings are from the comments in the DECtalk source and DECtalk's own documentation of `[:dv]` (published at [dectalk.github.io](https://dectalk.github.io/dectalk/idh_sdk_3_design_voice_dv.htm)), which is followed where they differ, and for the HLSyn fields from the DECtalk 5.0 readme.

| `[:dv]` | Field | Meaning | Limits |
|---|---|---|---|
| `sx` | SEX | 1 male, 0 female | 0–1 |
| `sm` | SM | smoothness: spectral tilt offset, in % | 0–100 |
| `as` | AS | assertiveness: the final pitch fall, in % | 0–200 |
| `ap` | AP | average pitch, in Hz | 50–350 |
| `pr` | PR | pitch range, in % of Paul's | 0–250 |
| `br` | BR | breathiness, in dB | 0–72 |
| `ri` | RI | richness: the glottal open phase is 100 − RI % of each period | 0–100 |
| `nf` | NF | samples added to the open phase | 0–100 |
| `la` | LA | laryngealization, in %: pitch jitter | 0–100 |
| `hs` | HS | head size, in % of normal for the sex | 65–145 |
| `f4`, `b4` | F4, B4 | frequency and bandwidth of the 4th cascade formant, in Hz | 2000–6000, 100–6000 |
| `f5`, `b5` | F5, B5 | the same for the 5th | 2500–6000, 100–6000 |
| `f7`, `f8` | F7, F8 | frequencies of the 4th and 5th parallel formants, in Hz | 2500–6000 |
| `gf` | GF | gain of the frication source, in dB | 0–87 |
| `gh` | GH | gain of the aspiration source, in dB | 0–87 |
| `gv` | GV | gain of the voicing source, in dB | 0–87 |
| `gn` | GN | gain of nasalization, in dB | 0–87 |
| `g1`–`g4` | G1–G4 | gains of cascade formant resonators 1 to 4, in dB | 0–87 |
| `g5` | LO | loudness of the voice, in dB | 0–87 |
| `ft` | FT | pitch-dependent spectral tilt, in % | 0–100 |
| `bf` | BF | baseline pitch fall, in Hz | 0–90 |
| `lx` | LX | lax vocal folds next to voiceless sounds, which makes them breathy | 0–100 |
| `qu` | QU | quickness of larynx gestures, in % | 0–100 |
| `hr` | HR | hat-pattern pitch rise, in Hz | 2–100 |
| `sr` | SR | stress-rise pitch impulse, in Hz | 1–100 |
| `ago` | AGO | HLSyn: glottal opening for sonorants, in mm² × 100 | 0–1500 |
| `agvo` | AGVO | HLSyn: glottal opening for voiced obstruents, between AGO and AGUO | 0–1800 |
| `aguo` | AGUO | HLSyn: glottal opening for unvoiced obstruents, typically above 1100 | 0–3000 |
| none | UNVOW | HLSyn: glottal opening for unstressed vowels | 0–3000 |
| `chink` | CHINK | HLSyn: area of the chink, a leak at the end of the vocal folds, 0–60 (0.6 mm²) |  |
| `oq` | OQ | HLSyn: open quotient, the base share of each cycle the folds are open |  |
| none |  | output gain, 0 throughout |  |

The limits are the firmware's own: a table of them, a minimum and a maximum for each field in record order, is at `0x7EB80` in `DTUUSENG.BIN`, `0x2718` bytes after the start of the speaker tables (below), and at the same distance from them in the other five modules. The HLSyn fields' limits there are left out above: the unit does not use those fields, and the last of them were not checked.

Measured on fresh emulated units, with each parameter set away from Paul's own and compared with a control after alignment:

* **What changes the sound:** every Klatt parameter in the table, `la` too, although the firmware's list of names beside the others has no `la`. `bf` changes nothing, with classic intonation on or off, and neither do the HLSyn parameters (see "Klatt, not HLSyn").
* **Out of range:** a value outside the limits is clamped to them. Some speakers' own values lie outside them, which only the speaker tables can give: Ursula's HR is 1, and the other modules' Betty has an F8 of 0.
* **Unknown names:** a name `[:dv]` does not know, such as `lo` (the source's name for the field `g5` sets), makes it ignore the rest of the command, and the unit speaks for about 1.7 s before the text, the same whatever else the command held.
* **Length:** one `[:dv]` with all 30 settable parameters, 196 characters long, takes every one of them.
* **The gains:** `gv`, `gn` and `g1` to `g5`, each lowered by 20 dB, all lower the voiced sound by about 20 dB below 2 kHz and leave the frication above 4 kHz as it was. Each sets the level of the voiced sound, at its own point in the synthesizer.

### Speaker tables

`DTUUSENG.BIN` holds two tables of nine records, one after the other, with the speakers in the order Paul, Betty, Harry, Frank, Kit, Ursula, Rita, Wendy, Dennis:

* `0x7C468`–`0x7C713`: the voices for 8 kHz output (`paul_8` and so on in the source). The unit runs at 11,025 Hz.
* `0x7C714`–`0x7C9BF`: the standard voices, which the unit uses.

Paul's standard record: SEX 1, SM 50, AS 100, AP 122, PR 100, BR 0, RI 25, NF 10, LA 0, HS 100, F4 3300, B4 260, F5 3650, B5 330, F7 3350, F8 3850, GF 55, GH 55, GV 60, GN 71, G1 71, G2 65, G3 65, G4 66, LO 70, FT 73, BF 18, LX 0, QU 40, HR 18, SR 25, AGO 400, AGVO 800, AGUO 2100, UNVOW 0, CHINK 50, OQ 0, gain 0.

In the Access Solutions source, some speakers' lists leave out entries near the end, so the values after them are stored one or more fields early: every 8 kHz speaker and the standard Paul and Betty have no UNVOW entry, and the standard Harry and Frank have none of UNVOW, CHINK and OQ. Paul's "CHINK 50" above is his open quotient. Only HLSyn fields are affected, and the unit does not use them, so it makes no difference to the sound.

The other five modules share one pair of tables, the same in each, at other addresses (`0x90644` in `DTUUKENG.BIN`, `0x37628` in `DTUFRNCH.BIN`), always `0x2718` bytes before the table of limits. Their voices differ from US English's in most fields: Paul's SM is 3 there, against 50, and Kit's AP is 285 Hz, against 296.

The pitch values in the standard tables (AP and PR) are the ones the NVDA add-on and the SAPI voices start from. The NVDA add-on's voice editor reads every speaker's own values from the standard table of the module in use.

## Audio

### SSI

* Synthesis writes 16-bit samples into a 2M-entry ring at `0x09010284` (US module). The value `-32768` is a marker: the next ring entry is an index number to report to the host.
* The SSI TX ISR pops samples and writes each one **twice** to `STX` (left and right of one I2S frame), while `SCSR` bit 0 (TFE) is set. When the ring is empty, it disables its own interrupt; idle output is silence.
* SSI setup: `SCSR = 0xBB00` (enable, TX, I2S, sys-clock out), `STCCR = 0x6101` (16-bit words, 2 words/frame, PM = 1), `SFCSR = 2` (TX watermark), `STCR |= 0x180` (TX FIFO + interrupt).
* **Sample rate 11025 Hz.** The engine works in 71-sample frames (the 11 kHz DECtalk frame), and the clock tree agrees: PERCLK3 = 96 MHz / 34 = 2.8235 MHz = 256 × 11029 Hz.

### Codec: Philips UDA1341TS

Its L3 control port is bit-banged on GPIO port B:

| Port B bit | L3 signal |
|---|---|
| 23 | L3DATA |
| 21 | L3MODE |
| 15 | L3CLOCK |

Bytes go LSB first, and the device address is `000101`. At boot the firmware sends:

* **STATUS:** reset, then 256 fs system clock, I2S input, DC filter on; then ADC and DAC powered.
* **DATA0:**
  * Mode = max.
  * Bass boost = `1111`, treble = `00`.
  * Volume = 0 dB.

Ctrl-A `v` *n* writes volume code `9 − n`, 1 dB per step. libdtusb applies the volume. `DTUSB_RAW_DAC` gives the samples exactly as sent to the codec.

Mute lines on port B (active high) drive the amplifier and codec mutes: bit 26 is the amplifier mute (Ctrl-A `m1`/`m0`), and bit 25 is the codec mute (`m3`/`m2`).

## Measured output response

Aksel Christoffersen recorded a real unit (firmware 2.13) speaking a known text (`dtusb.txt` → `DECtalk USB 2.13.wav`). `tools/compare.py` compares it with libdtusb's output for the same text. (None of the recordings named here are included with libdtusb.)

* **The speech itself matches the real unit.** Pitch, timing and length are the same. Coherence is 0.99–1.00 from 63 Hz to 1.25 kHz and above 0.96 up to 3.5 kHz, raw. In other words, the real unit produces the same samples and only the analog path differs.
* **Sample clock:** the recording runs 404 ppm fast against 11025 Hz. The clock tree predicts 11029.4 Hz (+399 ppm).
* **Output response relative to the DAC samples:**

  | Frequency | Response (relative to 1 kHz) |
  |---|---|
  | 63 Hz | −7.1 dB |
  | 100 Hz | −5.6 dB |
  | 160 Hz | −3.4 dB |
  | 250 Hz | −1.7 dB |
  | 400 Hz | −0.7 dB |
  | 1 kHz | 0 dB |
  | 2 kHz | +0.3 dB |
  | 3.15 kHz | +0.7 dB |
  | 4 kHz | +0.7 dB |
  | 5 kHz | about −1 dB |

  This is a gentle low shelf, not the 6 dB/oct high-pass in the manual. There is no bass boost, despite the codec's tone-control setting.

  The manual's 100 Hz high-pass was tested against the recording, over 63 Hz to 4 kHz:

  | Variant | rms error | Worst band |
  |---|---|---|
  | 100 Hz high-pass alone | 1.3 dB | 2.7 dB |
  | 100 Hz high-pass on top of the measured filter | 1.7 dB | 5.5 dB |
  | Best single first-order high-pass (152 Hz) | 0.54 dB | — |
  | Measured filter | 0.17 dB | 0.4 dB |

  The measured filter is the only one that fits.

libdtusb's output filter models this response. It is a first-order low shelf of −9.9 dB at 110 Hz plus a +0.9 dB peak at 3.5 kHz (Q 0.79), and it matches the measurement within 0.2 dB rms. With the filter on, the recording and the emulator agree within ±0.4 dB from 63 Hz to 4 kHz, with coherence 1.00 up to 3 kHz.

* **Turning it on:** the filter is off by default. Use the `DTUSB_ANALOG_FILTER` flag, `dtusb_set_output_filter()`, or `dtsay -a`. In `dtsay -i`, the line `/filter` toggles it.
* **What it includes:** the recording was taken from the unit's 3.5 mm headphone jack. Recorder inputs usually roll off only below about 20 Hz, so the shelf at about 110 Hz is the unit's own headphone output.
* **Second recording:** Access Solutions' own 2004 demo (`decdemo.mp3`) independently confirms the response. It has the nine voices introducing themselves; the text was transcribed by ear.
  * It shows the same shape against the raw emulator output, within about 0.3 dB from 100 Hz to 5 kHz, including the lift around 3.5 kHz. It has 1–2 dB more cut at 63–80 Hz.
  * Its quiet parts have no digital silence and a constant DC offset.
  * Together these mark it as a line-out recording of a real unit, not a software render.
  * Its speech is very close to firmware 2.13 but not sample-identical: 0.93 median block correlation, against 0.99 for Aksel's recording. Pause lengths and the last sentence's timing also differ slightly. Either the unit ran an earlier engine build, or the original text differed in ways that change intonation, such as punctuation.
  * Because it is not sample-identical, its clock rate can't be measured.
* **Firmware 2.10** (`DECtalk USB 2.10.wav`, also by Aksel Christoffersen, the same `dtusb.txt` text):
  * It appears to be the same unit and recording setup as the 2.13 recording: same clock (+401 ppm), same polarity, same gain. Its relative clock against the 2.13 recording is +1 ppm.
  * It matches the emulator, which runs 2.13, at 0.990 median block correlation with the output filter on.
  * The speech is identical up to the sung chord. The notes themselves have the same pitches.
  * It differs only at the edges of `[:phone on]` singing. On 2.10 the first sung "l" starts near 120 Hz and rises to the note, where 2.13 starts near 195 Hz and falls. After the chord, "Bye" comes out about three semitones higher on 2.10 (157 Hz against 132 Hz). 2.13 appears to have changed how pitch carries across the switch into and out of singing mode.
* **Polarity:** Aksel's recording is inverted relative to the DAC samples; the 2004 demo is not. This is most likely the recording equipment.
* **Other loads:** the measurement is into a recorder's high-impedance input. With real headphones (about 75 Ω per the manual), an output coupling capacitor would cut somewhat more bass. Neither that nor the built-in speaker path has been measured. The manual's 100 Hz high-pass figure may describe the speaker amplifier.

## EZ-USB and the Windows drivers

Worked out from the EZ-USB firmware (`DTUEE26.IIC`) and the three Access Solutions driver packages (none of which is included with libdtusb):

* `DTUWIN`: driver kit v1.13, 2004, Windows 98–XP;
* `dtusb64`: 2012, 64-bit Vista, 7 and 8;
* `dtusb32_windows8`: 2013, 32-bit Vista, 7 and 8.

### USB device

* **IDs:** VID `0x0DD0`, PID `0x2001`, bcdDevice `0x0206`. These come from the device descriptor in `DTUEE26.IIC`; the EEPROM header itself carries Cypress's `0547:2131` for the first load.
* **Power:** there is no separate power switch. The volume thumb wheel is also the on/off switch: turned down far enough, it clicks off, and turning it back up clicks it on. Plugging the USB cable in or out does not switch the unit on or off. ("Bus powered" below is what the descriptor reports to the host.)
* **Descriptors:** USB 1.0, full speed, strings "Access Solutions" and "DECtalk USB", no serial number. One configuration (bus powered, remote wakeup, 400 mA) with one vendor-class interface and five **interrupt** endpoints of 64 bytes, polled every 1 ms: EP2, EP4 and EP6 OUT, then EP6 and EP4 IN. EP4 IN is never enabled (`IN07VAL` is `0x40`), so it never answers.
* **Kernel driver:** `dtusb.sys`, a version of Cypress's EZ-USB sample driver, opened as `\\.\dtusb-0`. It numbers the pipes in endpoint order.
* **Driver controls (IOCTLs):**
  * `0x222004` reads the device descriptor;
  * `0x222051` is a bulk write and `0x22204E` a bulk read, each with the pipe number in an 8-byte header;
  * `0x222070` reports 1 while the device is attached and running.

| Pipe | Endpoint | Use |
|---|---|---|
| 0 | EP2 OUT | text and commands for the speech processor (in chunks of up to 64 bytes) |
| 1 | EP4 OUT | commands for the EZ-USB itself, below |
| 2 | EP6 OUT | a request: `0x03` asks for the bytes the speech processor has sent; `0x02` for port B bit 3 (UART1's TxD pin, which reads `0x08`); anything else gets an empty packet |
| 3 | EP6 IN | the answer: up to 16 of those bytes, followed by one `0xFF` if there were fewer than 16, so `FF` alone means none |

### EZ-USB commands (pipe 1)

These come from the 8051's dispatch table (a Keil switch, `?C?CCASE` at `0x0BA9`, with its table at `0x0104`). The handlers are in the "8051 code" column. "Flush" empties the 8051's buffer of replies from the speech processor; it has no buffer of text to empty.

| Byte | 8051 code | Effect |
|---|---|---|
| `4` | `0x018D` | link to the speech processor at 57600 baud (boot monitor) |
| `5` | `0x01AC` | link at 19200 baud (normal) |
| `6` | `0x011D` | send Ctrl-C to the speech processor at once, without waiting for it to be ready; flush |
| `7` | `0x012A` | flush, then pulse port C bit 4 (`OUTC`, `0x7F98`) low for 10 ms: resets the speech processor |
| `8` | `0x0155` | flush, send Ctrl-A Ctrl-B `B`, then 57600 baud |
| `9` | `0x01CA` | flush, send Ctrl-A Ctrl-B `N`, then 19200 baud |
| `0x16` | `0x01F2` | put `v` and its version, `0x0206` (LSB first), in the reply buffer, to be read like the speech processor's bytes |

Any other byte ends the packet: the bytes after it are not looked at.

### USB mode

The 8051 firmware is Cypress's EZ-USB "frameworks" code, built with Keil C51. Its endpoint interrupts are empty, so everything happens in `TD_Poll` (`0x1175`), called from the main loop. `TD_Poll` reads port B bit 4, the USB/serial mode switch: low runs the USB-mode routine at `0x0080`, high the serial-mode one at `0x085D` (or command mode, below, at `0x065C`).

* **Reply buffer:** what the speech processor sends lands in a 512-byte ring at `0x141C`, which holds 511. While it is full, the 8051 sets port C bit 2 to hold the speech processor back. Reading it empty gives `0xFF`, which is why `0xFF` ends a pipe 3 answer.
* **Sending to the speech processor** (`0x0FEE`): one byte at a time at 19200 baud, each once the speech processor's ready line (port C bit 3) is low, or after a timeout. Text on EP2 goes out this way, and the 8051 takes the next EP2 packet only when it has sent all of the last one, so the host can write no faster than the link.
* **Each pass of `TD_Poll`** handles, in order: one EP4 packet (commands), one EP2 packet (text), and one EP6 request, which it takes only while an EP6 IN buffer is free. EP6 IN and OUT are double-buffered (`USBPAIR` is `0x24`). Each request arms exactly one IN packet. The 8051 does not look at a request's length, so a zero-length one is answered by whatever byte the buffer still holds (`dtusbapp` takes the last request's).
* **Control requests** are the frameworks' standard ones. The frameworks switch on `bRequest` alone. Vendor requests stall, except the EZ-USB core's own `0xA0`. String descriptors are copied by the firmware, which limits them by the low byte of `wLength` only.
* **Announcements:** when the switch moves from serial to USB while the unit runs, the 8051 sends "U S B mode." and Ctrl-K to the speech processor. At power-on in USB mode it sends nothing.

### Serial mode

In serial mode the 8051 reads the RS-232 port (UART1, 9600 baud) and passes bytes to the speech processor, but handles some itself:

| Byte | Effect |
|---|---|
| Ctrl-C (`03`) | send Ctrl-C on, flush the reply buffer, then reply XON (`11`) and `01` |
| Ctrl-E (`05`) | reply `10` `H` `B` `L` |
| XOFF (`13`), XON (`11`) | stop or resume sending replies to the host |
| Ctrl-P (`10`) | ignored, with the next three bytes (each must come within about 40 ms) |
| Ctrl-X (`18`) Ctrl-Y (`19`) | enter command mode |
| a space or period that repeats the previous byte | dropped |

Replies go to the host one byte at a time while it has not sent XOFF. The 8051 never sends XOFF itself.

**Command mode** (`0x065C`): each byte is a command, as on pipe 1: `4`–`9` and `0x16` as above, and two more:

* `0x0E`: pass bytes straight through to the speech processor, until it sends `f`. This is how a dictionary download can be made over the serial port, as its data may hold any byte.
* `0x0F`: back to normal serial mode.

**At power-on in serial mode**, the 8051 waits 0.5 s, sends "R S 232 mode." and Ctrl-K, then waits another 0.3 s. On the emulated unit, the speech firmware takes input about 0.1 s after it starts. So a real unit should say it, after "DECtalk U S B ready". No owner has confirmed this.

### dtusbd.dll / dtusbd64.dll

This is the interface that screen readers and the Access Solutions utility use. There are three versions: 32-bit from 2004 and 2011, and 64-bit from 2010. All of them export the same 19 functions with the same ordinals, 1 to 19 in alphabetical order. They use the cdecl calling convention in the 32-bit DLLs.

| Function | What it does |
|---|---|
| `USBDT_OpenSynth()` | starts the reader thread; 1 on success |
| `USBDT_CloseSynth()` | stops speech and the reader, closes the device |
| `USBDT_CheckWdmStatus()` | 1 if the device is open |
| `USBDT_ReadyCheck()` | `0x222070`: 1 while the unit is attached and running |
| `USBDT_GetFirmwareVersion()` | bcdDevice, `0x206`; −1 if the device is not open |
| `USBDT_WriteByte(c)` | one text byte, filtered (below) |
| `USBDT_WriteString(s, len)` | bytes as they are, in 64-byte chunks |
| `USBDT_RawWriteByte(c)` | one byte as it is |
| `USBDT_RawWriteByteImmediate(c)` | one EZ-USB command on pipe 1 |
| `USBDT_ShutUp()` | EZ-USB command 6; clears received bytes |
| `USBDT_SelectLanguage(n)` | Ctrl-C, then Ctrl-A `l` *n*, for *n* 0–5 |
| `USBDT_PauseSpeech()` / `USBDT_ResumeSpeech()` | Ctrl-N / Ctrl-O |
| `USBDT_ReadByte()` | next byte the unit sent, or −1 |
| `USBDT_RegisterWindowIndexes(hwnd, msg)` | posts each received byte to the window as `msg`, with `wParam` = byte |
| `USBDT_HaltIndexes(clear)` / `USBDT_ResumeIndexes(clear)` | stop / restart polling, optionally clearing received bytes |
| `USBDT_ForceIndexRead()` | poll now |
| `USBDT_DisableReadByte()` | clears a flag nothing reads |

* **Opening:** the DLL opens the device when it is loaded, so writes work without `USBDT_OpenSynth`. Received bytes, however, need the reader thread that `OpenSynth` starts.
* **Reader:** it polls every 20 ms, 16 bytes at a time, into a 64 K ring. `USBDT_ReadByte` and the window both take from that ring. The bytes are the unit's raw replies (`\n\r[:index 5]`, the 6-byte version reply, the dictionary sum, and so on), so the program does its own parsing.
* **Filtering in `USBDT_WriteByte`** (2011 and 64-bit versions):
  * bytes above `0x7E` are dropped, so accented letters reach the unit only through `WriteString` or `RawWriteByte`;
  * a space, period or line feed that repeats the previous byte is dropped;
  * Ctrl-C also clears the received bytes and halts polling until the next write.

  The 2004 version passes only printable ASCII and `0x01`–`0x03`, `0x0B`, `0x0D`, `0x0E`, `0x0F`, `0x18` and `0x19`. The 2011 32-bit version hands bytes to a writer thread; the others send them at once.
* **`DTUSBDSS.DLL`** (2004 package only): an unfiltered `Tnk_WriteByte`/`WriteString`/`ReadByte`/`ShutUp`/`CheckDriverStatus` interface to the same device. Later packages dropped it.

#### A program written with the SDK

Access Solutions gave out a DECtalk USB SDK, free on request. No copy of it is known to survive. One program written with it does: Alex H.'s DECtalk USB driver for NVDA, version 0.5.0 from 2012, for NVDA 2019.2 and earlier. The DECtalk Archive keeps it as [`DECtalkUSB.nvda-addon`](https://dectalk.nu/Software%20and%20Manuals/Software/NVDA%20Add-ons/NVDA%202019.2%20and%20Earlier/DECtalkUSB.nvda-addon). It agrees with the table above, which was worked out from the DLLs themselves, and shows how the SDK meant the functions to be used:

* It loads `dtusbd.dll` as cdecl (`ctypes.cdll`).
* To find the unit, it calls `USBDT_CloseSynth`, `USBDT_OpenSynth`, then `USBDT_ReadyCheck`.
* At start, it calls `USBDT_RegisterWindowIndexes(hwnd, 0x401)`, then `USBDT_ResumeIndexes(1)`. Its window collects the bytes, one message each, until a `]`, and then looks for `[:index n]`.
* It asks for index marks with `[:i r n]`, which the unit answers with `[:index n]` when speech reaches it.
* Each utterance is one `USBDT_WriteString`: `[:ra]`, `[:name]` and `[:dv]` commands, the text, then Ctrl-K (`0x0B`).
* To stop speech, it calls `USBDT_ShutUp`, then `USBDT_ResumeSpeech`, so that speech is never left paused. To pause and resume, it calls `USBDT_PauseSpeech` and `USBDT_ResumeSpeech`.
* At the end, it calls `USBDT_RegisterWindowIndexes(NULL, 0x401)`, then `USBDT_CloseSynth`.

The drop-in DLL supports all of this, and the emulated unit answers `[:i r n]` as described: the driver speaks through the drop-in DLL in NVDA 2019.2.1.

### JAWS

From a test of JAWS 2026 (64-bit) with the drop-in DLL and no DECtalk USB attached, and from the files of its DECtalk USB drivers. JAWS spoke through the emulated unit.

* JAWS has two DECtalk USB drivers: "DECtalk USB" (`jsdtusb`, 32-bit, for `dtusbd.dll`) and "DECTalk USB 64" (`jsdtu64`, 64-bit, for `dtusbd64.dll`). A 64-bit JAWS loads `dtusbd64.dll` into `jfw.exe` itself. ZoomText 2026's folder holds copies of the same two drivers, but ZoomText does not use these synthesizers for its own speech. Fusion, which runs JAWS underneath ZoomText, speaks through JAWS, so it gets JAWS's DECtalk USB support.
* Both import 11 of the 19 functions: `OpenSynth`, `CloseSynth`, `CheckWdmStatus`, `ShutUp`, `WriteByte`, `WriteString`, `RawWriteByte`, `ReadByte`, `ReadyCheck`, `PauseSpeech` and `ResumeSpeech`. The test used all but the last three.
* **Start-up:** `OpenSynth`, `CheckWdmStatus` and `ShutUp`; then Ctrl-A `@` (engine reset) and `[:MODE MATH OFF] [:SAY CLAUSE]`; then, through `RawWriteByte`, Ctrl-A `C` `05` and Ctrl-A `P` `10`. The firmware ignores those last two: the speech after them is identical, sample for sample, and nothing is sent back. The engine reset is silent, but the same text afterwards comes out about 1.6 dB louder.
* **Speech:** everything else goes through `WriteByte`, one byte at a time. Each piece of speech starts with the rate and pitch, and the voice when it changes, and ends with Ctrl-K: `[:np][:ra 250][:dv ap 100]Exit [:I R 1] Alt plus F 4`, Ctrl-K. `[:I R 1]` (index reply) goes between words, so the unit sends `\n\r[:index 1]` as each word is spoken, and JAWS polls `ReadByte` for those replies.
* **Stopping:** `ShutUp`, then the new text. In 80 seconds of use JAWS stopped speech 51 times.
* JAWS sent no byte above `0x7E`, so the `WriteByte` filter dropped nothing.
* Its Voice Person list has ten entries: Paul, Betty, Harry, Frank, Dennis, Kit, Ursula, Rita, Wendy, and a tenth with no name, which sends `[:dv ap 50]` and no voice command. That is how JAWS's driver works, not something the unit does.

### The Access Solutions utility

The utility is `dtuapp.exe` (2005, 32-bit) or `DTUAPP64.EXE` (2010).

* **Version Info:**
  * `ShutUp`, then Ctrl-A Ctrl-B `?`; it waits 1 s and reads 6 bytes;
  * "Eprom Firmware" is `GetFirmwareVersion`;
  * in boot-monitor mode it sends Ctrl-A Ctrl-B `Q` instead and reads 2 bytes.
* **Download User Dictionary.** The file is a `.DIC` of at most 64 KB. It starts with two 32-bit counts *n*, *m*, and its size must be 8 + 4*n* + *m*. The steps are:
  1. Select the language (Ctrl-A `l` *n*), then wait 3 s.
  2. `ShutUp`, then Ctrl-A `u`, the size, and the data.
  3. Compare the 2-byte sum the unit returns.
  4. Send `p` and wait up to 50 s for `f`.
  5. Send EZ-USB command 7, so the unit restarts with the new dictionary.

  On a sum mismatch it sends command 7 without `p`, which abandons the download.
* **Hidden "Send Text" keywords:**
  * `{baud=57600}` and `{baud=19200}`: commands 4 and 5;
  * `{reset}`: command 7;
  * `{bootmonitor}`: Ctrl-A Ctrl-B `B`, then commands 7 and 4;
  * `{normal}`: command 9;
  * `{regindexes}` / `{unregindexes}`;
  * `{read}`: Ctrl-A Ctrl-B `R` with an address, boot monitor only;
  * `{bootstrap}`: commands 4 and 7, then `a` to the i.MX1's built-in bootstrap loader, waiting for `:`. The message for this one mentions boot-mode jumpers.
* **Boot monitor download:** the utility can also download a boot monitor (`bootinit.b`, `bootmon.b`, which are not in any package). This needs EZ-USB firmware `0x104` or later.

### Drop-in replacement

`drivers/dtusbd.c` builds as `dtusbd.dll` (32-bit) or `dtusbd64.dll` (64-bit). It exports the same functions with the same ordinals, and runs an emulated unit instead of the hardware.

* It behaves as the 2011 and 64-bit DLLs do, including the `WriteByte` filtering and the reader thread.
* It handles EZ-USB commands 6, 7, 8, 9 and `0x16`; the baud-rate commands have nothing to change.
* Received bytes are released when the audio they belong to has played.
* Its settings are in `dtusb.ini`, next to the DLL or in `%ProgramData%\libdtusb`; see the README.
* `tests/drivertest.c` drives it the way the utility does.

### Bridges

`dtusbapp` puts the emulated unit where Access Solutions' own software, or any other, can reach it, in the mode its slide switch is set to. It follows the 8051 firmware as described above (without running it), and holds each reply until its audio has played.

* `tools/usbip.c`, USB mode: the unit as a USB device, over USB/IP. With a USB/IP client such as usbip-win2, Windows sees a DECtalk USB plugged in, and `dtusb.sys` and `dtusbd.dll` drive it. `tests/usbiptest.py` is a client that checks it without installing anything.
* `tools/serial.c`, serial mode: the unit on one end of a virtual null-modem pair such as com0com. `tests/comtest.py` checks it.

As on the real unit, the switch can be moved while the unit runs. Moved to USB, the 8051 sends "U S B mode." on, and `dtusbapp` does the same. Whether the 8051 announces a move to serial is not known, so `dtusbapp` does not.

## What is approximate

* **Timing:** 1 instruction = 1 cycle at 100 MHz. The real core runs at 150 MHz but needs more than one cycle per instruction, so this is about the same speed. The firmware's audio ring is far larger than any utterance, so timing affects latency only, not the samples. Busy-wait loops with unchanged state are skipped (idle detection), and this leaves the output bit-identical.
* **SSI TFE semantics:** modelled as "at least TFWM free slots". This only changes how often the ISR runs, not the sample stream.
* **GPT timers, WDT, CRM, SDRAMC, EIM:** stored-value stubs. GPT counting is modelled (PERCLK1 96 MHz), but the firmware does not depend on it.
* **EZ-USB:** not emulated. Host bytes go straight into UART1 at 19200 baud. The drop-in DLL and the bridges do what the 8051's firmware does, as read from its code, with these differences:
  * the link-speed commands are ignored;
  * a stop sends two Ctrl-Cs (`dtusb_stop()`) where the 8051 sends one;
  * the 8051's timeouts are not modelled;
  * `dtusbapp` takes the next EP2 packet while fewer than 44 bytes are waiting for the link (what it sends in 23 ms), not only once all of them have gone. The emulated link's progress is only known after each 23 ms buffer of sound, so waiting for every byte would hold a program that sends one byte per packet, as the 64-bit DLL does, to one byte per 23 ms: over a second for a screen reader's phrase. Text still goes no faster than 19200 baud.
* **Sample rate:** libdtusb outputs 11025 Hz, while the hardware plays at 11029.4 Hz. The difference is 0.04%, far below what anyone can hear.
* **Analog output:** reproduced by the measured filter above, from one recording.

# DECtalk USB (emulated): NVDA synthesizer driver.
#
# Runs the DECtalk USB's own speech-module firmware on libdtusb's emulated
# hardware and plays what the unit would have played. NVDA talks to the
# emulated unit the way a screen reader talked to the real one: DECtalk text
# and [:commands] over its serial link, with [:index mark n] replies coming
# back as the speech reaches them.
#
# One thread (the audio thread, _Worker) makes every call into the emulator
# except the output filter switch: it writes queued text to the unit, renders
# audio while the unit is busy and feeds it to NVDA's WavePlayer, which plays
# at real time and so paces the emulation (it runs about 20 times faster than
# real time). speak(), cancel() and the settings run on NVDA's main thread and
# only queue work for it.
#
# What the unit does and the values used here were measured on the emulated
# unit; see docs/HARDWARE.md in libdtusb ("Each time a module starts").

from __future__ import annotations

import array
import collections
import math
import os
import threading
import unicodedata
from collections import OrderedDict

import addonHandler
import config
import languageHandler
import nvwave
from autoSettingsUtils.driverSetting import BooleanDriverSetting
from logHandler import log
from speech.commands import (
	BreakCommand,
	CharacterModeCommand,
	IndexCommand,
	LangChangeCommand,
	PhonemeCommand,
	PitchCommand,
	RateCommand,
	VolumeCommand,
)
from synthDriverHandler import SynthDriver, VoiceInfo, synthDoneSpeaking, synthIndexReached

from ._dtusbemu import DEFAULT_SPEAKER, MODULES, SPEAKERS, SYNTH_NAME, US_ENGLISH, compat, firmware, firmwareUi
from ._dtusbemu.unit import DLL_PATH, SAMPLE_RATE, Unit, fullSpeed

addonHandler.initTranslation()

#: Samples rendered per step of the audio thread (46 ms).
CHUNK = 512
#: Samples per step while discarding what the unit had begun to say when stopped.
TAIL_BLOCK = 64
TAIL_BLOCKS = 20
#: Samples whose magnitude is at most this count as silence.
SILENCE = 32
#: Silence is held back rather than fed at once, so that the unit's trailing
#: silence after speech does not delay NVDA's "done speaking". Held silence is
#: fed once speech follows, or once there is this much of it.
MAX_HELD = SAMPLE_RATE // 2
#: Private index marks, above NVDA's (1 to 9999) and below the unit's limit
#: of 32767, mark the point where a newly started module is ready.
SYNC_BASE = 32000
SYNC_COUNT = 700
SYNC_TIMEOUT = 10 * SAMPLE_RATE

#: [:rate n] accepts 75 to 600 words per minute; 180 is the unit's default.
MIN_WPM = 75
MAX_WPM = 600
DEFAULT_WPM = 180

_SLOT_BY_ID = {module.id: slot for slot, module in MODULES.items()}

# Text sent to the unit: control characters would be commands (Ctrl-C stops
# speech, Ctrl-A starts an extended command) and "[" starts a [:command] or
# phonemes, so none of them may come from the text NVDA speaks. The unit reads
# Latin-1, so other characters are replaced by their nearest Latin-1 form.
_TEXT_MAP = {c: " " for c in range(0x20)}
_TEXT_MAP.update({c: None for c in range(0x7F, 0xA0)})
_TEXT_MAP.update({ord("["): " ", ord("]"): " ", 0xA0: " "})
_SUBSTITUTES = {
	"‘": "'",
	"’": "'",
	"‚": "'",
	"‛": "'",
	"′": "'",
	"“": '"',
	"”": '"',
	"„": '"',
	"″": '"',
	"‐": "-",
	"‑": "-",
	"‒": "-",
	"–": "-",
	"—": "-",
	"―": "-",
	"−": "-",
	"…": "...",
}


def _encodeText(text: str) -> bytes:
	text = text.translate(_TEXT_MAP)
	try:
		return text.encode("latin-1")
	except UnicodeEncodeError:
		pass
	out = []
	for ch in text:
		if ord(ch) < 0x100:
			out.append(ch)
			continue
		substitute = _SUBSTITUTES.get(ch)
		if substitute is None:
			decomposed = unicodedata.normalize("NFKD", ch)
			substitute = "".join(
				c for c in decomposed if ord(c) < 0x100 and not unicodedata.combining(c)
			).translate(_TEXT_MAP)
		out.append(substitute or " ")
	return "".join(out).encode("latin-1")


def _clamp(value: int, low: int, high: int) -> int:
	return max(low, min(high, value))


def _wordsPerMinute(rate: int) -> int:
	return _clamp(round(MIN_WPM + rate * (MAX_WPM - MIN_WPM) / 100), MIN_WPM, MAX_WPM)


def _attenuation(volume: int) -> int:
	"""[:vol att n] for an NVDA volume. 140 is full level and each step is
	0.3 dB, so the volume can work as an amplitude, as it does for other
	synthesizers: 50 is 6 dB down."""
	if volume <= 0:
		return 0
	return _clamp(round(140 + 20 * math.log10(volume / 100) / 0.3), 0, 140)


def _isSilent(pcm: bytes) -> bool:
	samples = array.array("h", pcm)
	return not samples or (max(samples) <= SILENCE and min(samples) >= -SILENCE)


class _Worker:
	"""The audio thread."""

	def __init__(self, synth: "SynthDriver", unit: Unit, player, slot: int, events: list):
		self._synth = synth
		self._unit = unit
		self._player = player
		#: Index marks the unit reported during the last render: (index, sample).
		self._events = events
		self.cond = threading.Condition()
		# Shared with the main thread, under cond.
		#: ("speech", bytes), ("config", bytes) or ("switch", slot)
		self.queue = collections.deque()
		#: Incremented by every cancel: work from an older generation is dropped.
		self.gen = 0
		self.stopRequested = False
		self.quit = False
		#: The module the unit runs, or is switching to.
		self.unitSlot = slot
		# The audio thread's own.
		self._held: list[tuple[bytes, list[int]]] = []
		self._heldFrames = 0
		#: NVDA indexes reached where no audio was kept, waiting for the next audio.
		self._carry: list[int] = []
		self._fed = False
		self._spoke = False
		self._syncId: int | None = None
		self._syncQuiet = False
		self._syncDeadline = 0
		self._stopAfterSync = False
		self._syncCounter = 0

	def enqueue(self, items):
		with self.cond:
			self.queue.extend(items)
			self.cond.notify()

	def run(self):
		# the add-on's own thread, so for good: see unit.fullSpeed
		fullSpeed()
		try:
			self._loop()
		except Exception:
			log.exception("dtusbemu: the audio thread failed")

	def _loop(self):
		while True:
			with self.cond:
				if self.quit:
					return
				stop = self.stopRequested
				self.stopRequested = False
				gen = self.gen
			if stop:
				self._stopSpeech()
			self._writeQueued(gen)
			if self._syncId is not None or self._unit.busy():
				self._renderChunk(gen)
				continue
			if self._fed or self._spoke or self._held or self._carry:
				self._finish(gen)
				continue
			with self.cond:
				if not (self.queue or self.stopRequested or self.quit):
					self.cond.wait()

	# Writing

	def _writeQueued(self, gen: int):
		while True:
			with self.cond:
				if gen != self.gen or self.stopRequested or not self.queue or self._stopAfterSync:
					return
				kind, value = self.queue[0]
				if kind == "switch":
					# Ctrl-A l restarts the unit at once, cutting off whatever it is
					# saying, so a switch waits until the text before it is spoken.
					if self._syncId is not None or self._unit.busy():
						return
					self.unitSlot = value
				self.queue.popleft()
			if kind == "switch":
				self._startSwitch(value)
			else:
				self._unit.write(value)
				if kind == "speech":
					self._spoke = True

	def _startSwitch(self, slot: int):
		"""Restart the unit into another module. The restart resets the speech
		settings, so they are sent again; a private index mark after them shows
		where the new module is ready. libdtusb holds the bytes after the switch
		until the new module runs."""
		self._syncCounter = (self._syncCounter + 1) % SYNC_COUNT
		syncId = SYNC_BASE + self._syncCounter
		self._unit.write(
			b"\x01l%d" % (slot - 1)
			+ self._synth._settingsCommand(slot)
			+ b"[:index mark %d]\x0b" % syncId,
		)
		self._syncId = syncId
		# A module announces itself when it starts, as on the real unit. The
		# other modules' beep is short and says the language changed, so it is
		# kept; the US module's spoken greeting is not.
		self._syncQuiet = slot == US_ENGLISH
		self._syncDeadline = self._unit.position() + SYNC_TIMEOUT

	# Stopping

	def _stopSpeech(self):
		self._held = []
		self._heldFrames = 0
		self._carry = []
		self._spoke = False
		self._fed = False
		if self._syncId is not None:
			# Stopping now would also discard the settings and mark queued
			# behind the switch, leaving the new module with its defaults.
			# Stop once the switch is done, keeping it quiet until then.
			self._stopAfterSync = True
			self._syncQuiet = True
			return
		self._stopUnit()

	def _stopUnit(self):
		self._unit.stop()
		# The unit stops within a few samples of receiving Ctrl-C; drop those.
		for _ in range(TAIL_BLOCKS):
			if _isSilent(self._unit.render(TAIL_BLOCK)):
				break
		del self._events[:]

	# Rendering and playing

	def _renderChunk(self, gen: int):
		start = self._unit.position()
		del self._events[:]
		pcm = self._unit.render(CHUNK)
		events = list(self._events)
		# The end of a module switch is noted even if the audio is then
		# dropped by a cancel, or the switch would seem never to finish.
		cut = 0
		if self._syncId is not None:
			syncPosition = next((p for i, p in events if i == self._syncId), None)
			if syncPosition is None and start + CHUNK >= self._syncDeadline:
				log.error("dtusbemu: the unit did not finish switching languages")
				syncPosition = start + CHUNK
			if syncPosition is None:
				if self._syncQuiet:
					cut = CHUNK
			else:
				if self._syncQuiet:
					cut = _clamp(syncPosition - start, 0, CHUNK)
				self._syncId = None
				self._syncQuiet = False
				if self._stopAfterSync:
					self._stopAfterSync = False
					self._stopUnit()
					return
		with self.cond:
			if gen != self.gen or self.stopRequested:
				return
		indexes = [(i, p) for i, p in events if 0 < i < SYNC_BASE]
		pcm = pcm[cut * 2 :]
		pieces = self._split(pcm, start + cut, indexes)
		if not pieces:
			return
		if _isSilent(pcm):
			self._held.extend(pieces)
			self._heldFrames += len(pcm) // 2
			if self._heldFrames >= MAX_HELD:
				self._feedHeld(gen)
			return
		if not self._feedHeld(gen):
			return
		for piece, pieceIndexes in pieces:
			if not self._feed(gen, piece, pieceIndexes):
				return

	def _split(self, pcm: bytes, startPosition: int, indexes) -> list[tuple[bytes, list[int]]]:
		"""Cut pcm where index marks were reached: each piece carries the
		indexes to report once it has been played."""
		frames = len(pcm) // 2
		if not frames:
			self._carry.extend(i for i, _ in indexes)
			return []
		marks: dict[int, list[int]] = {}
		if self._carry:
			marks[1] = self._carry
			self._carry = []
		for index, position in indexes:
			# At least one sample before each mark: an empty piece cannot carry one.
			marks.setdefault(_clamp(position - startPosition, 1, frames), []).append(index)
		pieces = []
		previous = 0
		for offset in sorted(marks):
			pieces.append((pcm[previous * 2 : offset * 2], marks[offset]))
			previous = offset
		if previous < frames:
			pieces.append((pcm[previous * 2 :], []))
		return pieces

	def _feedHeld(self, gen: int) -> bool:
		held = self._held
		self._held = []
		self._heldFrames = 0
		for piece, pieceIndexes in held:
			if not self._feed(gen, piece, pieceIndexes):
				return False
		return True

	def _feed(self, gen: int, pcm: bytes, indexes: list[int]) -> bool:
		with self.cond:
			if gen != self.gen:
				return False
		onDone = None
		if indexes:
			synth = self._synth

			def onDone(indexes=tuple(indexes), gen=gen):
				if gen == self.gen:
					for index in indexes:
						synthIndexReached.notify(synth=synth, index=index)

		self._player.feed(pcm, onDone=onDone)
		self._fed = True
		with self.cond:
			cancelled = gen != self.gen
		if cancelled:
			# cancel() stopped the player while this was being fed.
			self._player.stop()
			return False
		return True

	def _finish(self, gen: int):
		"""The unit has gone quiet: drop its trailing silence, wait for the
		player, then report the indexes in that silence and the end of speech."""
		indexes = self._carry + [i for _, pieceIndexes in self._held for i in pieceIndexes]
		self._carry = []
		self._held = []
		self._heldFrames = 0
		if self._fed:
			self._player.idle()
			self._fed = False
		spoke = self._spoke
		self._spoke = False
		with self.cond:
			current = gen == self.gen and not self.stopRequested
			more = bool(self.queue)
		if not current:
			return
		for index in indexes:
			synthIndexReached.notify(synth=self._synth, index=index)
		if spoke and not more:
			synthDoneSpeaking.notify(synth=self._synth)


class SynthDriver(SynthDriver):
	name = SYNTH_NAME
	description = firmwareUi.TITLE

	supportedSettings = (
		SynthDriver.VoiceSetting(),
		SynthDriver.VariantSetting(),
		SynthDriver.RateSetting(),
		SynthDriver.PitchSetting(),
		SynthDriver.InflectionSetting(),
		SynthDriver.VolumeSetting(),
		BooleanDriverSetting(
			"outputFilter",
			# Translators: A DECtalk USB (emulated) voice setting: filter the audio
			# so it sounds like the real unit's headphone output.
			_("Sound like the unit's &headphone jack"),
			availableInSettingsRing=False,
			defaultVal=False,
		),
		BooleanDriverSetting(
			"classicVoices",
			# Translators: A DECtalk USB (emulated) voice setting: DECtalk's classic
			# intonation and phrasing, as the unit starts; off uses the engine's newer
			# rules. The voices are the same. No access key: every letter of it is
			# taken on that page.
			_("Enable classic voices"),
			availableInSettingsRing=False,
			defaultVal=True,
		),
	)
	supportedCommands = {
		IndexCommand,
		CharacterModeCommand,
		LangChangeCommand,
		BreakCommand,
		PitchCommand,
		RateCommand,
		VolumeCommand,
	}
	supportedNotifications = {synthIndexReached, synthDoneSpeaking}

	@classmethod
	def check(cls):
		# Listed whether or not the speech modules are installed: choosing it
		# without them asks for them (see firmwareUi).
		return os.path.isfile(DLL_PATH)

	def __init__(self):
		# Checked before SynthDriver.__init__, which registers a handler for
		# saving settings that a failed driver would leave behind.
		installed = firmware.installed()
		if not installed:
			firmwareUi.askLater(chosen=True)
			raise RuntimeError(f"No DECtalk USB speech modules are installed in {firmware.folderPath()}")
		super().__init__()
		try:
			self._start(installed)
		except Exception:
			self._unregisterConfigSaveAction()
			raise

	def _start(self, installed: dict[int, str]):
		self._installed = installed
		self._speaker = DEFAULT_SPEAKER
		self._rate = round((DEFAULT_WPM - MIN_WPM) * 100 / (MAX_WPM - MIN_WPM))
		self._pitch = 50
		self._inflection = 50
		self._volume = 100
		self._outputFilter = False
		self._classicVoices = True
		self._slot = self._initialSlot()
		#: The module the unit will be running after everything queued so far.
		self._streamSlot = self._slot
		#: Settings changed since they were last sent.
		self._needSettings = True
		#: Spelling or prosody changed inside an utterance since the last cancel.
		self._inlineChanges = False
		events = []
		# Starting the unit runs it, on NVDA's own thread: at full speed for
		# that, and the choice back to Windows afterwards.
		fullSpeed()
		try:
			self._unit = Unit(
				firmware.folderPath(),
				self._slot,
				self._outputFilter,
				lambda index, position: events.append((index, position)),
			)
		finally:
			fullSpeed(False)
		try:
			self._player = nvwave.WavePlayer(
				channels=1,
				samplesPerSec=SAMPLE_RATE,
				bitsPerSample=16,
				outputDevice=compat.outputDevice(),
			)
		except Exception:
			self._unit.close()
			raise
		self._worker = _Worker(self, self._unit, self._player, self._slot, events)
		self._thread = threading.Thread(target=self._worker.run, name="dtusbemu audio", daemon=True)
		self._thread.start()
		log.info(f"dtusbemu: started with {', '.join(MODULES[s].fileName for s in sorted(installed))}")

	def _initialSlot(self) -> int:
		"""Start on the configured module, so that loading the settings does
		not switch modules straight away; else on one for NVDA's language."""
		try:
			slot = _SLOT_BY_ID.get(config.conf["speech"][self.name]["voice"])
		except Exception:
			slot = None
		if slot in self._installed:
			return slot
		fallback = US_ENGLISH if US_ENGLISH in self._installed else min(self._installed)
		return self._slotForLanguage(languageHandler.getLanguage(), fallback)

	def terminate(self):
		# NVDA 2026 saves the settings here, through the getters below.
		super().terminate()
		worker = self._worker
		with worker.cond:
			worker.gen += 1
			worker.queue.clear()
			worker.quit = True
			worker.cond.notify()
		self._player.stop()
		self._thread.join(5)
		if self._thread.is_alive():
			log.error("dtusbemu: the audio thread did not stop")
		else:
			self._unit.close()
		self._player.close()
		worker._synth = None

	# Speech

	def speak(self, speechSequence):
		items = []
		buffer = bytearray()
		slot = self._streamSlot
		want = self._slot
		inline = False
		if self._needSettings:
			buffer += self._settingsCommand(slot)
			self._needSettings = False

		def useModule():
			nonlocal slot, buffer
			if want == slot:
				return
			if buffer:
				items.append(("speech", bytes(buffer) + b"\x0b"))
				buffer = bytearray()
			items.append(("switch", want))
			slot = want

		for item in speechSequence:
			if isinstance(item, str):
				text = _encodeText(item)
				if text.strip():
					useModule()
				buffer += text
			elif isinstance(item, IndexCommand):
				buffer += b"[:index mark %d]" % item.index
			elif isinstance(item, LangChangeCommand):
				want = self._slotForLanguage(item.lang, self._slot)
			elif isinstance(item, CharacterModeCommand):
				useModule()
				buffer += b"[:mode spell on]" if item.state else b"[:mode spell off]"
				inline = True
			elif isinstance(item, BreakCommand):
				if item.time > 0:
					useModule()
					buffer += b"[_<%d>]" % min(item.time, 30000)
			elif isinstance(item, PitchCommand):
				useModule()
				buffer += self._pitchCommand(slot, item.newValue, self._inflection)
				inline = True
			elif isinstance(item, RateCommand):
				useModule()
				buffer += b"[:rate %d]" % _wordsPerMinute(item.newValue)
				inline = True
			elif isinstance(item, VolumeCommand):
				useModule()
				buffer += b"[:vol att %d]" % _attenuation(item.newValue)
				inline = True
			elif isinstance(item, PhonemeCommand):
				if item.text:
					useModule()
					buffer += _encodeText(item.text)
			else:
				log.debugWarning(f"dtusbemu: unsupported speech item {item!r}")
		# Ctrl-K: speak now rather than wait for the end of a clause.
		buffer += b"\x0b"
		items.append(("speech", bytes(buffer)))
		self._streamSlot = slot
		if inline:
			self._inlineChanges = True
		self._worker.enqueue(items)

	def cancel(self):
		worker = self._worker
		with worker.cond:
			worker.gen += 1
			worker.queue.clear()
			worker.stopRequested = True
			self._streamSlot = worker.unitSlot
			worker.cond.notify()
		if self._inlineChanges:
			# Stopping may have cut an utterance between, say, spelling on and
			# off; the settings sent before the next one put that right.
			self._inlineChanges = False
			self._needSettings = True
		self._player.stop()

	def pause(self, switch: bool):
		self._player.pause(switch)

	# Commands

	def _settingsCommand(self, slot: int) -> bytes:
		"""Every speech setting, for the stream running module slot."""
		return (
			b"[:phoneme arpabet speak on][:mode spell off]"
			+ (b"[:mode reading on]" if self._classicVoices else b"[:mode reading off]")
			+ b"[:%s]" % SPEAKERS[self._speaker].code
			+ self._pitchCommand(slot, self._pitch, self._inflection)
			+ b"[:rate %d][:vol att %d]" % (_wordsPerMinute(self._rate), _attenuation(self._volume))
		)

	def _pitchCommand(self, slot: int, pitch: int, inflection: int) -> bytes:
		"""[:dv ap pr] for the speaker: 50 is the speaker's own average pitch
		and pitch range in that module; pitch 0 and 100 are an octave below
		and above, inflection 0 is monotone and 100 twice the normal range."""
		averagePitch, pitchRange = SPEAKERS[self._speaker].defaults(slot)
		return b"[:dv ap %d pr %d]" % (
			_clamp(round(averagePitch * 2 ** ((pitch - 50) / 50)), 50, 350),
			_clamp(round(pitchRange * inflection / 50), 0, 250),
		)

	def _slotForLanguage(self, language: str | None, default: int) -> int:
		"""The installed module to speak language with, else default."""
		if not language:
			return default
		normalized = languageHandler.normalizeLanguage(language) or language
		base, _, region = normalized.partition("_")
		base = base.lower()
		region = region.upper()
		matching = [s for s in sorted(self._installed) if MODULES[s].language.split("_")[0] == base]
		if not matching:
			return default
		for slot in matching:
			if MODULES[slot].language.upper() == f"{base}_{region}".upper():
				return slot
		current = getattr(self, "_slot", None)
		if current in matching:
			return current
		if base == "en":
			preferred = 2 if region in ("GB", "UK", "IE", "AU", "NZ", "ZA", "IN") else 1
		elif base == "es":
			preferred = 3 if region in ("", "ES") else 4
		else:
			preferred = None
		return preferred if preferred in matching else matching[0]

	# Settings

	def _get_voice(self) -> str:
		return MODULES[self._slot].id

	def _set_voice(self, voice: str):
		slot = _SLOT_BY_ID.get(voice)
		if slot not in self._installed:
			raise ValueError(f"No installed DECtalk USB speech module {voice!r}")
		# The switch itself happens before the next speech (see speak).
		self._slot = slot

	def _getAvailableVoices(self):
		return OrderedDict(
			(MODULES[slot].id, VoiceInfo(MODULES[slot].id, MODULES[slot].name, MODULES[slot].language))
			for slot in sorted(self._installed)
		)

	def _get_variant(self) -> str:
		return self._speaker

	def _set_variant(self, variant: str):
		if variant in SPEAKERS:
			self._speaker = variant
			self._needSettings = True

	def _getAvailableVariants(self):
		return OrderedDict((s.id, VoiceInfo(s.id, s.name)) for s in SPEAKERS.values())

	def _get_rate(self) -> int:
		return self._rate

	def _set_rate(self, rate: int):
		self._rate = rate
		self._needSettings = True

	def _get_pitch(self) -> int:
		return self._pitch

	def _set_pitch(self, pitch: int):
		self._pitch = pitch
		self._needSettings = True

	def _get_inflection(self) -> int:
		return self._inflection

	def _set_inflection(self, inflection: int):
		self._inflection = inflection
		self._needSettings = True

	def _get_volume(self) -> int:
		return self._volume

	def _set_volume(self, volume: int):
		self._volume = volume
		self._needSettings = True

	def _get_outputFilter(self) -> bool:
		return self._outputFilter

	def _set_outputFilter(self, on: bool):
		self._outputFilter = bool(on)
		self._unit.setFilter(self._outputFilter)

	def _get_classicVoices(self) -> bool:
		return self._classicVoices

	def _set_classicVoices(self, on: bool):
		"""DECtalk's classic intonation and phrasing: [:mode reading on], which
		is how the unit starts. Off uses the engine's newer rules, with stronger
		pitch accents; the voices are the same."""
		self._classicVoices = bool(on)
		self._needSettings = True

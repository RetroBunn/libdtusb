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
import re
import threading
import time
import unicodedata
from collections import OrderedDict

import addonHandler
import config
import languageHandler
import nvwave
from autoSettingsUtils.driverSetting import BooleanDriverSetting, DriverSetting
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

from ._dtusbemu import (
	DEFAULT_SPEAKER,
	MODULES,
	SPEAKERS,
	SYNTH_NAME,
	US_ENGLISH,
	compat,
	customVoices,
	firmware,
	firmwareUi,
)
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
#: Long text goes to the unit a piece at a time, one piece ahead of the one
#: being spoken (see _clauses). Given a whole paragraph, the firmware
#: analyses all of it as speech starts, and meanwhile the emulator makes
#: sound barely faster than real time on a fast PC, and slower on an older
#: one, where the speech breaks up. Fed this way, it analyses each piece
#: while the one before is spoken, and the sound is the same, sample for
#: sample (measured). Each piece ends with a private index mark, which tells
#: the audio thread that the unit has reached it.
PACE_BASE = 31000
PACE_COUNT = 1000
#: Shorter clauses are joined, so that a list of single words does not become
#: a piece and a mark per word. Not more: the longer the pieces, the more the
#: firmware analyses at a time, and joining clauses up to 40 characters
#: brought back breaks on a slow PC (measured). One piece ahead keeps the unit
#: from running out of text even with a piece per word, at 600 words a
#: minute; and as the next piece is written before any more sound is made,
#: when it reaches the unit, in the unit's own time, does not depend on the
#: PC's speed.
MIN_PIECE = 20
#: A run of speech starts playing once this much of it is made, most of it
#: the unit's own leading silence: as speech starts, the firmware is at its
#: busiest, and a player started with the first sound runs dry. 120 ms, and
#: more, up to half a second, once playback is seen to fall behind real time
#: (see _Worker._finish), as with the SAPI voices.
PREROLL_START = SAMPLE_RATE * 12 // 100
PREROLL_MAX = SAMPLE_RATE // 2

#: [:rate n] accepts 75 to 600 words per minute; 180 is the unit's default.
MIN_WPM = 75
MAX_WPM = 600
DEFAULT_WPM = 180

#: [:dv ap n], the average pitch in Hz, and [:dv pr n], the pitch range in
#: percent, accept these. NVDA's Pitch and Inflection sliders cover them in
#: full, 0 to 100 on the slider being the lowest to the highest.
MIN_PITCH = 50
MAX_PITCH = 350
MAX_RANGE = 250

#: The id of the Language box. Not "language": NVDA uses that for the code of
#: the language being spoken, and availableLanguages for the set of codes.
#: NVDA finds a box's choices at "available" + id.capitalize() + "s", so the
#: id is one word in lower case (availableDtulanguages).
LANGUAGE_SETTING = "dtulanguage"

_SLOT_BY_ID = {module.id: slot for slot, module in MODULES.items()}

# Text sent to the unit: control characters would be commands (Ctrl-C stops
# speech, Ctrl-A starts an extended command) and "[" starts a [:command] or
# phonemes, so none of them may come from the text NVDA speaks, unless the
# user accepts embedded commands, which lets "[" and "]" through. Control
# characters never are. The unit reads Latin-1, so other characters are
# replaced by their nearest Latin-1 form.
_COMMANDS_MAP = {c: " " for c in range(0x20)}
_COMMANDS_MAP.update({c: None for c in range(0x7F, 0xA0)})
_COMMANDS_MAP[0xA0] = " "
_TEXT_MAP = dict(_COMMANDS_MAP)
_TEXT_MAP.update({ord("["): " ", ord("]"): " "})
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


def _encodeText(text: str, commands: bool = False) -> bytes:
	"""text as the unit reads it. With commands, "[" and "]" are kept, so
	[:commands] and [phonemes] in it take effect."""
	table = _COMMANDS_MAP if commands else _TEXT_MAP
	text = text.translate(table)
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
			).translate(table)
		out.append(substitute or " ")
	return "".join(out).encode("latin-1")


def _clamp(value: int, low: int, high: int) -> int:
	return max(low, min(high, value))


def _wordsPerMinute(rate: int) -> int:
	return _clamp(round(MIN_WPM + rate * (MAX_WPM - MIN_WPM) / 100), MIN_WPM, MAX_WPM)


def _pitchPercent(averagePitch: int) -> int:
	"""Where an average pitch, in Hz, is on NVDA's Pitch slider."""
	return _clamp(round((averagePitch - MIN_PITCH) * 100 / (MAX_PITCH - MIN_PITCH)), 0, 100)


def _pitchFromPercent(percent: int) -> int:
	return _clamp(round(MIN_PITCH + percent * (MAX_PITCH - MIN_PITCH) / 100), MIN_PITCH, MAX_PITCH)


def _rangePercent(pitchRange: int) -> int:
	"""Where a pitch range, in percent, is on NVDA's Inflection slider."""
	return _clamp(round(pitchRange * 100 / MAX_RANGE), 0, 100)


def _rangeFromPercent(percent: int) -> int:
	return _clamp(round(percent * MAX_RANGE / 100), 0, MAX_RANGE)


def _migrateSettings(section) -> bool:
	"""Move settings saved by earlier builds of the add-on to this one's. In
	those, the Voice box was the language and the Variant box the speaker, and
	pitch and inflection were relative to the speaker's own, 50 being the
	speaker's own and 0 and 100 an octave lower and higher. Now the language
	is in its own box, the speaker in Voice, and pitch and inflection are
	absolute (see _pitchPercent). section is the add-on's section of NVDA's
	configuration, or anything indexed the same way. Returns whether anything
	was moved: a section whose Voice is already a speaker is left alone."""

	def saved(key):
		try:
			return section[key]
		except KeyError:
			return None

	slot = _SLOT_BY_ID.get(saved("voice"))
	if slot is None:
		return False
	speaker = saved("variant")
	if speaker not in SPEAKERS:
		speaker = DEFAULT_SPEAKER
	ownPitch, ownRange = SPEAKERS[speaker].defaults(slot)
	section[LANGUAGE_SETTING] = MODULES[slot].id
	section["voice"] = speaker
	pitch = saved("pitch")
	if pitch is not None:
		averagePitch = _clamp(round(ownPitch * 2 ** ((int(pitch) - 50) / 50)), MIN_PITCH, MAX_PITCH)
		section["pitch"] = _pitchPercent(averagePitch)
	inflection = saved("inflection")
	if inflection is not None:
		section["inflection"] = _rangePercent(_clamp(round(ownRange * int(inflection) / 50), 0, MAX_RANGE))
	return True


def _languageSetting():
	"""The Language box, labelled with NVDA's own translated strings."""
	nvdaSetting = SynthDriver.LanguageSetting()
	return DriverSetting(
		LANGUAGE_SETTING,
		nvdaSetting.displayNameWithAccelerator,
		availableInSettingsRing=True,
		displayName=nvdaSetting.displayName,
	)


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


#: A [:command] or [phonemes]: brackets with no brackets inside.
_BRACKETED = re.compile(r"\[[^\[\]]*\]")


def _symbolNamesPattern(processors):
	"""A pattern for the names NVDA speaks for symbols when it also sends the
	symbol itself: " less" before "<", and so on, from processors, NVDA's
	symbol tables (characterProcessing.SpeechSymbolProcessor), user
	symbols included. None if they have no names."""
	names = set()
	for processor in processors:
		for identifier, symbol in processor.computedSymbols.items():
			replacement = getattr(symbol, "replacement", None)
			if len(identifier) == 1 and replacement and replacement.strip():
				names.add(re.escape(" " + replacement) + "(?=" + re.escape(identifier) + ")")
	if not names:
		return None
	# The longest first, so that a name is never cut short by another.
	return re.compile("|".join(sorted(names, key=len, reverse=True)))


_CLAUSE_ENDS = frozenset(b",;:.?!")


def _clauses(data: bytes, minimum: int = MIN_PIECE) -> list[bytes]:
	"""data cut into pieces after clause punctuation (, ; : . ? !) followed
	by a space, never inside a [:command] or [phonemes]. A piece has at least
	minimum characters of text, shorter clauses being joined to what follows;
	the last piece has the rest."""
	pieces = []
	start = 0
	depth = 0
	text = 0
	i = 0
	end = len(data)
	while i < end:
		c = data[i]
		if c == 0x5B:  # [
			depth += 1
		elif c == 0x5D:  # ]
			depth = max(0, depth - 1)
		elif depth == 0:
			text += 1
			if c in _CLAUSE_ENDS and text >= minimum and i + 1 < end and data[i + 1] == 0x20:
				i += 2  # the space goes with the piece
				pieces.append(data[start:i])
				start = i
				text = 0
				continue
		i += 1
	if start < end or not pieces:
		pieces.append(data[start:])
	return pieces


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
		#: ("speech", bytes, pace mark), ("switch", slot), or ("test", bytes): speech
		#: NVDA does not know of (the voice manager's Test), whose end is not
		#: reported.
		self.queue = collections.deque()
		#: Incremented by every cancel: work from an older generation is dropped.
		self.gen = 0
		#: NVDA's index marks queued and not yet reached. Only these are
		#: reported: an [:index mark] in text with embedded commands is not one.
		self.expected: set[int] = set()
		self.stopRequested = False
		self.quit = False
		#: The module the unit runs, or is switching to.
		self.unitSlot = slot
		# The audio thread's own.
		self._held: list[tuple[bytes, list[int]]] = []
		self._heldFrames = 0
		#: Whether what is held has sound in it: the start of a run, held for the
		#: preroll.
		self._heldSound = False
		#: Samples made before a run of speech starts playing (PREROLL_START).
		self.preroll = PREROLL_START
		#: When the run's first sound was fed, how much has been fed since
		#: (seconds), and how long the player has been left without sound.
		self._flowStart: float | None = None
		self._queued = 0.0
		self._behind = 0.0
		#: The private marks ending the pieces written and not yet reached, in
		#: order (see PACE_BASE).
		self._pace: list[int] = []
		#: NVDA indexes reached where no audio was kept, waiting for the next audio.
		self._carry: list[int] = []
		self._fed = False
		self._spoke = False
		self._syncId: int | None = None
		self._syncQuiet = False
		self._syncDeadline = 0
		self._stopAfterSync = False
		self._syncCounter = 0

	def enqueue(self, items, indexes=()):
		with self.cond:
			self.queue.extend(items)
			self.expected.update(indexes)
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
				item = self.queue[0]
				kind, value = item[0], item[1]
				if kind == "switch":
					# Ctrl-A l restarts the unit at once, cutting off whatever it is
					# saying, so a switch waits until the text before it is spoken.
					if self._syncId is not None or self._unit.busy():
						return
					self.unitSlot = value
				elif kind == "speech" and len(self._pace) > 1:
					# One piece ahead of the one being spoken is enough (see
					# PACE_BASE). If the unit has gone quiet even so, a mark was
					# missed: send on rather than stop.
					if self._syncId is not None or self._unit.busy():
						return
					self._pace.clear()
				self.queue.popleft()
			if kind == "switch":
				self._startSwitch(value)
			else:
				self._unit.write(value)
				if kind == "speech":
					self._spoke = True
					self._pace.append(item[2])

	def _startSwitch(self, slot: int):
		"""Restart the unit into another module. The restart resets the speech
		settings, so they are sent again; a private index mark after them shows
		where the new module is ready. libdtusb holds the bytes after the switch
		until the new module runs."""
		self._syncCounter = (self._syncCounter + 1) % SYNC_COUNT
		syncId = SYNC_BASE + self._syncCounter
		self._pace.clear()
		self._unit.write(
			b"\x01l%d" % (slot - 1)
			+ self._synth._settingsCommand()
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
		self._heldSound = False
		self._flowStart = None
		self._behind = 0.0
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
		# Everything written and not yet spoken is gone, with its marks.
		self._pace.clear()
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
		if self._pace:
			for index, _ in events:
				if index in self._pace:
					# The marks come in order: any before it were passed too.
					del self._pace[: self._pace.index(index) + 1]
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
			indexes = [(i, p) for i, p in events if i in self.expected]
			self.expected.difference_update(i for i, _ in indexes)
		pcm = pcm[cut * 2 :]
		pieces = self._split(pcm, start + cut, indexes)
		if not pieces:
			return
		silent = _isSilent(pcm)
		if silent or not self._fed:
			# Silence waits for the sound after it; the start of a run, for the
			# preroll.
			self._held.extend(pieces)
			self._heldFrames += len(pcm) // 2
			self._heldSound = self._heldSound or not silent
			if self._heldFrames >= MAX_HELD or (self._heldSound and self._heldFrames >= self.preroll):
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
		self._heldSound = False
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

		now = time.perf_counter()
		if self._flowStart is None:
			self._flowStart = now
			self._queued = 0.0
		elif now - self._flowStart > self._queued:
			# A player playing since the first sound has run out here.
			self._behind += now - self._flowStart - self._queued
			self._queued = now - self._flowStart
		self._queued += len(pcm) / 2 / SAMPLE_RATE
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
		"""The unit has gone quiet: play what is held of a run too short for
		the preroll, drop the unit's trailing silence, wait for the player,
		then report the indexes in that silence and the end of speech."""
		if self._heldSound:
			self._feedHeld(gen)
		indexes = self._carry + [i for _, pieceIndexes in self._held for i in pieceIndexes]
		self._carry = []
		self._held = []
		self._heldFrames = 0
		if self._fed:
			self._player.idle()
			self._fed = False
		behind = self._behind
		self._flowStart = None
		self._behind = 0.0
		spoke = self._spoke
		self._spoke = False
		with self.cond:
			current = gen == self.gen and not self.stopRequested
			more = bool(self.queue)
		if not current:
			return
		if behind > 0.002 and self.preroll < PREROLL_MAX:
			# Fell behind real time even so: hold back more from now on.
			self.preroll = min(PREROLL_MAX, self.preroll + round((behind + 0.05) * SAMPLE_RATE))
			log.info(
				f"dtusbemu: fell {behind * 1000:.0f} ms behind real time; from now on "
				f"{self.preroll * 1000 // SAMPLE_RATE} ms of each utterance are made before it plays",
			)
		for index in indexes:
			synthIndexReached.notify(synth=self._synth, index=index)
		if spoke and not more:
			synthDoneSpeaking.notify(synth=self._synth)


class SynthDriver(SynthDriver):
	name = SYNTH_NAME
	description = firmwareUi.TITLE

	supportedSettings = (
		# Language before Voice, as NVDA orders them. The voices are the
		# DECtalk speakers and the custom voices made from them, the same in
		# every language.
		_languageSetting(),
		SynthDriver.VoiceSetting(),
		SynthDriver.RateSetting(),
		SynthDriver.PitchSetting(),
		SynthDriver.InflectionSetting(),
		SynthDriver.VolumeSetting(),
		BooleanDriverSetting(
			"outputFilter",
			# Translators: A DECtalk USB (emulated) voice setting: shape the sound as the
			# real unit's digital-to-analog converter (DAC) and analog output shape it,
			# as measured from a real unit. Off gives the exact samples sent to the DAC.
			_("Emulate t&he unit's DAC"),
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
		BooleanDriverSetting(
			"embeddedCommands",
			# Translators: A DECtalk USB (emulated) voice setting: let DECtalk commands in
			# the text, such as [:rate 300] or [:np], and phonemes in brackets, take effect
			# instead of being read as text. The access key is the only letter of the
			# label that is free on that page.
			_("Accept embedded DECtal&k commands in text"),
			availableInSettingsRing=False,
			defaultVal=False,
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
		#: The custom voices, by ID (see customVoices).
		self._custom = self._loadCustomVoices()
		#: The voice in NVDA's Voice box: a speaker, or one of the custom voices.
		#: Replaced whole, never changed, as the audio thread reads it too.
		self._current = customVoices.speakerVoice(DEFAULT_SPEAKER)
		self._rate = round((DEFAULT_WPM - MIN_WPM) * 100 / (MAX_WPM - MIN_WPM))
		#: The average pitch (Hz) and pitch range (%) chosen with the sliders,
		#: or None while a slider is at the speaker's own: then each language
		#: module speaks with its own version of the speaker, as the unit does.
		self._averagePitch: int | None = None
		self._pitchRange: int | None = None
		self._volume = 100
		self._outputFilter = False
		self._classicVoices = True
		self._embeddedCommands = False
		self._migrateConfig()
		self._slot = self._initialSlot()
		#: The module the unit will be running after everything queued so far.
		self._streamSlot = self._slot
		#: Settings changed since they were last sent.
		self._needSettings = True
		#: Spelling or prosody changed inside an utterance since the last cancel.
		self._inlineChanges = False
		self._paceCounter = 0
		#: NVDA's symbol tables and the pattern made from them (see _unspeakSymbols).
		self._symbolTables: list = []
		self._symbolNames = None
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
			slot = _SLOT_BY_ID.get(config.conf["speech"][self.name][LANGUAGE_SETTING])
		except Exception:
			slot = None
		if slot in self._installed:
			return slot
		fallback = US_ENGLISH if US_ENGLISH in self._installed else min(self._installed)
		return self._slotForLanguage(languageHandler.getLanguage(), fallback)

	def _migrateConfig(self):
		"""Move settings saved by an earlier build to this one's (see
		_migrateSettings), before anything reads them."""
		try:
			section = config.conf["speech"][self.name]
		except Exception:
			return  # nothing saved yet
		try:
			if _migrateSettings(section):
				log.info("dtusbemu: moved the settings of an earlier build to the Language and Voice boxes")
		except Exception:
			log.debugWarning("dtusbemu: could not move the settings of an earlier build", exc_info=True)

	def loadSettings(self, onlyChanged=False):
		# Also when a configuration profile is switched to, whose settings may
		# have been saved by an earlier build.
		self._migrateConfig()
		super().loadSettings(onlyChanged)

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
		indexes = []
		buffer = bytearray()
		slot = self._streamSlot
		want = self._slot
		inline = False
		commands = self._embeddedCommands
		embedded = False
		if self._needSettings:
			buffer += self._settingsCommand()
			self._needSettings = False

		def useModule():
			nonlocal slot, buffer
			if want == slot:
				return
			if buffer:
				items.extend(self._speechItems(bytes(buffer) + b"\x0b"))
				buffer = bytearray()
			items.append(("switch", want))
			slot = want

		for item in speechSequence:
			if isinstance(item, str):
				if commands:
					item = self._unspeakSymbols(item)
				text = _encodeText(item, commands)
				if text.strip():
					useModule()
				if commands and b"[" in text:
					embedded = True
				buffer += text
			elif isinstance(item, IndexCommand):
				buffer += b"[:index mark %d]" % item.index
				indexes.append(item.index)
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
				buffer += self._inlinePitchCommand(slot, item)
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
		items.extend(self._speechItems(bytes(buffer)))
		self._streamSlot = slot
		if inline:
			self._inlineChanges = True
		if embedded:
			# Commands in the text may have changed the speaker, rate or modes
			# for good: the settings go out again before the next speech.
			self._needSettings = True
		self._worker.enqueue(items, indexes)

	def _unspeakSymbols(self, text: str) -> str:
		"""text with NVDA's spoken names of symbols taken out of [:commands]
		and [phonemes]. NVDA's symbol processing comes before any synthesizer:
		at the punctuation level the user has, it speaks some symbols by name,
		and if the user sets a symbol to be sent to the synthesizer always, it
		sends the symbol too, straight after its name. At NVDA's default level,
		[aa<1000,15>] arrives as "[aa less<1000,15 greater>]", and the unit
		says "command error in phoneme". Inside brackets, such a name never
		belongs. The names are those of NVDA's language and the languages of
		the installed modules, which NVDA may have used."""
		if "[" not in text:
			return text
		try:
			import characterProcessing

			processors = []
			locales = {languageHandler.getLanguage()} | {MODULES[slot].language for slot in self._installed}
			for locale in sorted(locales):
				try:
					processor = characterProcessing._localeSpeechSymbolProcessors.fetchLocaleData(locale)
				except LookupError:
					continue
				if all(processor is not p for p in processors):
					processors.append(processor)
			# NVDA makes new tables when the user changes the symbols.
			if len(processors) != len(self._symbolTables) or any(
				p is not q for p, q in zip(processors, self._symbolTables)
			):
				self._symbolTables = processors
				self._symbolNames = _symbolNamesPattern(processors)
		except Exception:
			log.debugWarning("dtusbemu: cannot read NVDA's symbol names", exc_info=True)
			return text
		pattern = self._symbolNames
		if pattern is None:
			return text
		return _BRACKETED.sub(lambda m: pattern.sub("", m.group()), text)

	def _speechItems(self, data: bytes) -> list:
		"""data, which ends with Ctrl-K, as items for the audio thread: a
		piece at a time, each ending with its private mark (see PACE_BASE)."""
		pieces = _clauses(data[:-1])
		items = []
		for number, piece in enumerate(pieces):
			self._paceCounter = (self._paceCounter + 1) % PACE_COUNT
			mark = PACE_BASE + self._paceCounter
			piece += b"[:index mark %d]" % mark
			if number == len(pieces) - 1:
				piece += b"\x0b"
			items.append(("speech", piece, mark))
		return items

	def cancel(self):
		worker = self._worker
		with worker.cond:
			worker.gen += 1
			worker.queue.clear()
			worker.expected.clear()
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

	def _settingsCommand(self, voice: customVoices.CustomVoice | None = None) -> bytes:
		"""Every speech setting, for the voice in use, or for voice (one being
		tried in the voice manager, without the sliders' pitch and range). The
		speaker command sets the whole of the speaker's own voice, in
		whichever module is running; a custom voice's [:dv] then changes what
		it changes, and the sliders' [:dv] sets the average pitch and pitch
		range only where they have moved from the voice's own."""
		shape = b""
		if voice is None:
			voice = self._current
			if self._averagePitch is not None:
				shape += b" ap %d" % self._averagePitch
			if self._pitchRange is not None:
				shape += b" pr %d" % self._pitchRange
		return (
			b"[:phoneme arpabet speak on][:mode spell off]"
			+ (b"[:mode reading on]" if self._classicVoices else b"[:mode reading off]")
			+ b"[:%s]" % SPEAKERS[voice.base].code
			+ customVoices.dvCommand(voice.params)
			+ (b"[:dv%s]" % shape if shape else b"")
			+ b"[:rate %d][:vol att %d]" % (_wordsPerMinute(self._rate), _attenuation(self._volume))
		)

	def _inlinePitchCommand(self, slot: int, command: PitchCommand) -> bytes:
		"""[:dv ap] for NVDA's pitch command in the stream running module slot,
		such as the raised pitch of a capital letter. Back at the configured
		pitch, it is the exact one, which may be the voice's own in slot."""
		if getattr(command, "isDefault", False) or command.newValue == self._get_pitch():
			averagePitch = self._averagePitch
			if averagePitch is None:
				averagePitch = self._ownPitch(slot)[0]
		else:
			averagePitch = _pitchFromPercent(command.newValue)
		return b"[:dv ap %d]" % averagePitch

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

	def _get_dtulanguage(self) -> str:
		return MODULES[self._slot].id

	def _set_dtulanguage(self, language: str):
		slot = _SLOT_BY_ID.get(language)
		if slot not in self._installed:
			# Loading the settings passes on whatever was saved, and a module may
			# have been removed since: the language stays as it is.
			log.debugWarning(f"dtusbemu: no installed speech module {language!r}")
			return
		# The switch itself happens before the next speech (see speak). The
		# sliders keep their values; at the voice's own, that is the voice's
		# own in the new language too.
		self._slot = slot

	def _get_availableDtulanguages(self):
		return OrderedDict(
			(MODULES[slot].id, VoiceInfo(MODULES[slot].id, MODULES[slot].name, MODULES[slot].language))
			for slot in sorted(self._installed)
		)

	def _get_language(self) -> str:
		"""The language spoken, for NVDA's own use (character descriptions,
		symbols); the voices have none of their own."""
		return MODULES[self._slot].language

	def _get_availableLanguages(self) -> set:
		return {MODULES[slot].language for slot in self._installed}

	def _get_voice(self) -> str:
		return self._current.id

	def _set_voice(self, voice: str):
		if voice in SPEAKERS:
			chosen = customVoices.speakerVoice(voice)
		elif voice in self._custom:
			chosen = self._custom[voice]
		else:
			# NVDA then keeps the voice it has (synthDriverHandler.loadSettings).
			raise ValueError(f"No DECtalk speaker or custom voice {voice!r}")
		if chosen != self._current:
			self._useVoice(chosen)

	def _useVoice(self, voice: customVoices.CustomVoice):
		self._current = voice
		# Each voice comes with its own pitch and pitch range: the sliders go
		# to them.
		self._averagePitch = None
		self._pitchRange = None
		self._needSettings = True

	def _getAvailableVoices(self):
		# The speakers in DECtalk's order, then the custom voices by name.
		voices = OrderedDict((s.id, VoiceInfo(s.id, s.name)) for s in SPEAKERS.values())
		for voice in sorted(self._custom.values(), key=lambda v: v.name.casefold()):
			voices[voice.id] = VoiceInfo(voice.id, voice.name)
		return voices

	def _loadCustomVoices(self) -> dict[str, customVoices.CustomVoice]:
		try:
			return {v.id: v for v in customVoices.load()}
		except Exception:
			log.error("dtusbemu: cannot load the custom voices", exc_info=True)
			return {}

	def reloadCustomVoices(self):
		"""Read the custom voices again, after the voice manager changed them.
		The voice in use, if changed, is used as it now is (with the sliders
		at its own, as when a voice is chosen, unless only its name changed);
		if deleted, it gives way to the speaker it was based on."""
		self._custom = self._loadCustomVoices()
		try:
			# NVDA keeps the list of voices it was given until this goes.
			del self._availableVoices
		except AttributeError:
			pass
		current = self._current
		if current.id in SPEAKERS:
			return
		updated = self._custom.get(current.id)
		if updated is None:
			self._useVoice(customVoices.speakerVoice(current.base))
		elif (updated.base, updated.params) != (current.base, current.params):
			self._useVoice(updated)
		else:
			self._current = updated

	def testVoice(self, base: str, params, text: str):
		"""Speak text in a voice being made in the voice manager: the speaker
		base with params changed (as customVoices.clean takes them), in the
		language of the Language box, at the rate and volume set. NVDA is not
		told of this speech, so the caller cancels NVDA's first. The voice in
		use is sent again before the next speech."""
		self.cancel()
		trial = customVoices.CustomVoice("", "", base, customVoices.clean(params))
		items = []
		if self._streamSlot != self._slot:
			items.append(("switch", self._slot))
			self._streamSlot = self._slot
		items.append(("test", self._settingsCommand(trial) + _encodeText(text) + b"\x0b"))
		self._needSettings = True
		self._worker.enqueue(items)

	def _ownPitch(self, slot: int | None = None) -> tuple[int, int]:
		"""The voice's own average pitch and pitch range, in the module in
		slot, by default the Language box's: a custom voice's where it sets
		them, else its speaker's."""
		voice = self._current
		averagePitch, pitchRange = SPEAKERS[voice.base].defaults(self._slot if slot is None else slot)
		params = dict(voice.params)
		return params.get("ap", averagePitch), params.get("pr", pitchRange)

	def _get_rate(self) -> int:
		return self._rate

	def _set_rate(self, rate: int):
		self._rate = rate
		self._needSettings = True

	# Pitch and inflection cover all the unit allows, 50 to 350 Hz of average
	# pitch and 0 to 250% of pitch range, so a voice's own values are where
	# they are on that scale: Paul's 122 Hz is 24 on the Pitch slider. Setting
	# a slider to where it already is keeps the exact value, which a
	# percentage may only round to (Betty's 208 Hz is 53, which is 209 Hz).

	def _get_pitch(self) -> int:
		averagePitch = self._averagePitch
		if averagePitch is None:
			averagePitch = self._ownPitch()[0]
		return _pitchPercent(averagePitch)

	def _set_pitch(self, pitch: int):
		pitch = _clamp(int(pitch), 0, 100)
		if pitch == self._get_pitch():
			return
		own = self._ownPitch()[0]
		self._averagePitch = None if pitch == _pitchPercent(own) else _pitchFromPercent(pitch)
		self._needSettings = True

	def _get_inflection(self) -> int:
		pitchRange = self._pitchRange
		if pitchRange is None:
			pitchRange = self._ownPitch()[1]
		return _rangePercent(pitchRange)

	def _set_inflection(self, inflection: int):
		inflection = _clamp(int(inflection), 0, 100)
		if inflection == self._get_inflection():
			return
		own = self._ownPitch()[1]
		self._pitchRange = None if inflection == _rangePercent(own) else _rangeFromPercent(inflection)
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

	def _get_embeddedCommands(self) -> bool:
		return self._embeddedCommands

	def _set_embeddedCommands(self, on: bool):
		"""Let [:commands] and [phonemes] in the text through. Control
		characters never are; and after text with commands in it, the settings
		are sent again (see speak)."""
		self._embeddedCommands = bool(on)

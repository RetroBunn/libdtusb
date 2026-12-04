# DECtalk USB (emulated) for NVDA: custom voices.
#
# A custom voice is one of the DECtalk speakers with some of its voice
# parameters changed, as the unit's [:dv] command changes them: Paul with
# [:dv hs 115 ap 100] has a bigger head and a lower pitch. Only the
# parameters the user changed are kept, so that the others stay the
# speaker's own in each language: the US English module has its own
# versions of the speakers, and the other five modules share another.
#
# The parameters offered are those that change the sound on the unit,
# measured on the emulated unit, which runs the real firmware. Two that
# [:dv] takes do not: bf (the baseline fall) changes nothing, and neither do
# the HLSyn ones (ago, agvo, aguo, chink, oq), the unit's engine being Klatt
# only. The unit clamps a value outside a parameter's limits to them. A name
# it does not know makes it ignore the rest of the command and say more than
# the text: so only these names are ever sent, never "lo", the DECtalk
# source's name for the field g5 sets. See "Voice parameters" in
# docs/HARDWARE.md in libdtusb.
#
# The voices are kept in dtusbemu-voices.json in NVDA's configuration
# folder, so that updating, removing or reinstalling the add-on keeps them,
# and they go wherever NVDA's configuration goes (a portable copy, the copy
# for the sign-in screen). A voice can be exported to a .dtv file and
# imported from one: JSON of the form {"format": "dectalk-voice",
# "version": 1, "name": ..., "base": ..., "params": {...}}, which the
# DECtalk for NVDA add-on uses for its voices too.
#
# Nothing here needs wx or the emulator.

from __future__ import annotations

import json
import os
import struct
import uuid
from typing import NamedTuple

import addonHandler
from logHandler import log

from . import DEFAULT_SPEAKER, SPEAKERS, compat

addonHandler.initTranslation()


class Parameter(NamedTuple):
	"""A voice parameter, as the unit's [:dv] command sets it."""

	#: Its name in [:dv], e.g. "ap".
	name: str
	#: Its place in a speaker record of the firmware.
	field: int
	#: The lowest and highest value [:dv] takes; the unit clamps others to them.
	minimum: int
	maximum: int
	#: The voice editor's label for it.
	label: str
	#: The group it is shown in: an index in GROUPS.
	group: int


PITCH, QUALITY, FORMANTS, GAINS = range(4)

#: The groups the voice editor shows the parameters in.
GROUPS = (
	# Translators: A group of voice parameters in the DECtalk USB voice editor.
	_("Pitch and intonation"),
	# Translators: A group of voice parameters in the DECtalk USB voice editor.
	_("Voice quality"),
	# Translators: A group of voice parameters in the DECtalk USB voice editor: the
	# frequencies and bandwidths of the higher resonances of the vocal tract.
	_("Formants"),
	# Translators: A group of voice parameters in the DECtalk USB voice editor: the
	# levels of the sound sources and of the sound at points of the synthesizer.
	_("Gains"),
)

# The limits are the firmware's own: its table of them (see _LIMITS_START)
# holds them for every field of a speaker record, these included. The
# letters in brackets in each label are the parameter's name in [:dv].
PARAMETERS = (
	# Translators: A voice parameter in the DECtalk USB voice editor. In brackets is its
	# name in DECtalk's [:dv] command, which is not translated; then its unit.
	Parameter("ap", 3, 50, 350, _("Average pitch (ap), Hz:"), PITCH),
	# Translators: A voice parameter in the DECtalk USB voice editor, in percent of Paul's.
	Parameter("pr", 4, 0, 250, _("Pitch range (pr), %:"), PITCH),
	# Translators: A voice parameter in the DECtalk USB voice editor: how far the pitch
	# falls at the end of a statement.
	Parameter("as", 2, 0, 200, _("Assertiveness (as), %:"), PITCH),
	# Translators: A voice parameter in the DECtalk USB voice editor: how quickly the
	# larynx follows the pitch it is given.
	Parameter("qu", 28, 0, 100, _("Quickness (qu), %:"), PITCH),
	# Translators: A voice parameter in the DECtalk USB voice editor: the rise in pitch
	# over a phrase (the "hat" of its pitch pattern).
	Parameter("hr", 29, 2, 100, _("Hat rise (hr), Hz:"), PITCH),
	# Translators: A voice parameter in the DECtalk USB voice editor: the rise in pitch
	# on a stressed syllable.
	Parameter("sr", 30, 1, 100, _("Stress rise (sr), Hz:"), PITCH),
	# Translators: A voice parameter in the DECtalk USB voice editor: male or female.
	Parameter("sx", 0, 0, 1, _("Sex (sx):"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor, in percent of
	# normal for the voice's sex.
	Parameter("hs", 9, 65, 145, _("Head size (hs), %:"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("sm", 1, 0, 100, _("Smoothness (sm), %:"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("ri", 6, 0, 100, _("Richness (ri), %:"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("br", 5, 0, 72, _("Breathiness (br), dB:"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor: breathiness next to
	# voiceless sounds.
	Parameter("lx", 27, 0, 100, _("Lax breathiness (lx), %:"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor: creakiness, an
	# irregular pitch.
	Parameter("la", 8, 0, 100, _("Laryngealization (la), %:"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor: samples added to the
	# open phase of each glottal pulse.
	Parameter("nf", 7, 0, 100, _("Open phase samples (nf):"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor: how much the voice's
	# spectral tilt follows its pitch.
	Parameter("ft", 25, 0, 100, _("Spectral tilt (ft), %:"), QUALITY),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("f4", 10, 2000, 6000, _("4th formant frequency (f4), Hz:"), FORMANTS),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("b4", 11, 100, 6000, _("4th formant bandwidth (b4), Hz:"), FORMANTS),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("f5", 12, 2500, 6000, _("5th formant frequency (f5), Hz:"), FORMANTS),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("b5", 13, 100, 6000, _("5th formant bandwidth (b5), Hz:"), FORMANTS),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("f7", 14, 2500, 6000, _("Parallel 4th formant frequency (f7), Hz:"), FORMANTS),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("f8", 15, 2500, 6000, _("Parallel 5th formant frequency (f8), Hz:"), FORMANTS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the level of the voice.
	Parameter("gv", 18, 0, 87, _("Voicing gain (gv), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the level of breath noise.
	Parameter("gh", 17, 0, 87, _("Aspiration gain (gh), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the level of hissing
	# sounds such as s and f.
	Parameter("gf", 16, 0, 87, _("Frication gain (gf), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor.
	Parameter("gn", 19, 0, 87, _("Nasal gain (gn), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the gain of the 1st
	# cascade formant resonator, as DECtalk's documentation calls it.
	Parameter("g1", 20, 0, 87, _("1st formant gain (g1), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the gain of the 2nd
	# cascade formant resonator.
	Parameter("g2", 21, 0, 87, _("2nd formant gain (g2), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the gain of the 3rd
	# cascade formant resonator.
	Parameter("g3", 22, 0, 87, _("3rd formant gain (g3), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the gain of the 4th
	# cascade formant resonator.
	Parameter("g4", 23, 0, 87, _("4th formant gain (g4), dB:"), GAINS),
	# Translators: A voice parameter in the DECtalk USB voice editor: the loudness of the voice.
	Parameter("g5", 24, 0, 87, _("Loudness (g5), dB:"), GAINS),
)

_BY_NAME = {p.name: p for p in PARAMETERS}
#: Other names a .dtv file may use: the DECtalk source calls the field g5
#: sets LO, but the unit's [:dv] knows it only as g5.
_ALIASES = {"lo": "g5"}

#: The firmware's table of [:dv] limits starts with those of the record's
#: first ten fields (sx to hs), which is how it is found in a module.
_LIMITS_START = b"".join(
	struct.pack("<hh", p.minimum, p.maximum) for p in sorted(PARAMETERS, key=lambda p: p.field) if p.field < 10
)
#: In every module of firmware 2.13, the standard speaker table (the one the
#: unit speaks with, at 11025 samples a second) starts this many bytes
#: before the table of limits.
_TABLE_BEFORE_LIMITS = 0x246C
#: A speaker record: 38 little-endian 16-bit values.
_RECORD = struct.Struct("<38h")
#: The speakers in the order of the firmware's speaker tables.
_TABLE_ORDER = ("paul", "betty", "harry", "frank", "kit", "ursula", "rita", "wendy", "dennis")

#: speakerDefinitions' results, by the module file read and its size and time.
_definitionsCache: dict = {}


def clampValue(parameter: Parameter, value: int) -> int:
	return max(parameter.minimum, min(parameter.maximum, value))


def speakerDefinitions(path: str, slot: int) -> dict[str, dict[str, int]] | None:
	"""Each speaker's own values of PARAMETERS in the speech module at path,
	whose slot is slot: {speaker id: {name: value}}, read from the module's
	speaker table. None if the table is not where firmware 2.13 has it.

	A speaker's own value can be outside what [:dv] takes (Ursula's hat rise
	is 1 Hz, below the 2 Hz [:dv] allows). It is given at the limit: that is
	the value [:dv] can set, and while a custom voice leaves the parameter as
	it is, nothing is sent, so the speaker's own value holds.
	"""
	try:
		stat = os.stat(path)
	except OSError:
		return None
	key = (os.path.normcase(os.path.abspath(path)), slot, stat.st_size, stat.st_mtime_ns)
	if key not in _definitionsCache:
		try:
			with open(path, "rb") as f:
				data = f.read()
		except OSError:
			log.debugWarning(f"dtusbemu: cannot read {path}", exc_info=True)
			return None
		_definitionsCache[key] = _readSpeakerTable(data, slot)
		if _definitionsCache[key] is None:
			log.debugWarning(f"dtusbemu: the speaker table of {path} was not found")
	return _definitionsCache[key]


def _readSpeakerTable(data: bytes, slot: int) -> dict[str, dict[str, int]] | None:
	limits = data.find(_LIMITS_START)
	start = limits - _TABLE_BEFORE_LIMITS
	if limits < 0 or start < 0 or start + len(_TABLE_ORDER) * _RECORD.size > len(data):
		return None
	definitions = {}
	for number, speaker in enumerate(_TABLE_ORDER):
		record = _RECORD.unpack_from(data, start + number * _RECORD.size)
		# The average pitch and pitch range the add-on found by ear for each
		# speaker in this module, which tells that this is the table.
		if record[0] not in (0, 1) or (record[3], record[4]) != SPEAKERS[speaker].defaults(slot):
			return None
		definitions[speaker] = {p.name: clampValue(p, record[p.field]) for p in PARAMETERS}
	return {speaker: definitions[speaker] for speaker in SPEAKERS}


def firmwareLimits(data: bytes) -> dict[str, tuple[int, int]] | None:
	"""The limits of PARAMETERS in a speech module's own table, or None if
	it has none where firmware 2.13 has it (for the tests)."""
	limits = data.find(_LIMITS_START)
	if limits < 0:
		return None
	return {p.name: struct.unpack_from("<hh", data, limits + 4 * p.field) for p in PARAMETERS}


def clean(params) -> tuple[tuple[str, int], ...]:
	"""params ({name: value}, or pairs) as a custom voice keeps them: the
	parameters it knows, under their [:dv] names, with whole values within
	their limits, in the order of PARAMETERS. Others are left out."""
	values = {}
	for name, value in dict(params).items():
		name = _ALIASES.get(str(name).strip().lower(), str(name).strip().lower())
		parameter = _BY_NAME.get(name)
		if parameter is None or isinstance(value, bool):
			continue
		try:
			value = round(float(value))
		except (TypeError, ValueError, OverflowError):
			continue
		values[name] = clampValue(parameter, value)
	return tuple((p.name, values[p.name]) for p in PARAMETERS if p.name in values)


def changes(values: dict[str, int], own: dict[str, int], kept=None) -> tuple[tuple[str, int], ...]:
	"""What a custom voice keeps of values, a full set of parameters, given
	own, its speaker's own values: those that differ from them, and also
	those it kept before (kept) that still have the same value. These may
	equal the speaker's own in the language shown and still differ in
	another, so that editing a voice in one language does not change what it
	is in the others."""
	kept = dict(kept or ())
	return clean(
		{
			p.name: values[p.name]
			for p in PARAMETERS
			if values[p.name] != own[p.name] or kept.get(p.name) == values[p.name]
		},
	)


def dvCommand(params) -> bytes:
	"""The [:dv] command that sets params, as clean gives them; nothing if
	there are none."""
	if not params:
		return b""
	return b"[:dv " + b" ".join(b"%s %d" % (name.encode("ascii"), value) for name, value in params) + b"]"


class CustomVoice(NamedTuple):
	"""A voice in NVDA's Voice box. A custom voice is a speaker with some of
	its parameters changed; a speaker itself is one that changes none."""

	#: Its ID in NVDA's Voice box and configuration.
	id: str
	name: str
	#: The speaker it is based on: an ID in SPEAKERS.
	base: str
	#: The parameters it changes, as clean gives them.
	params: tuple[tuple[str, int], ...]

	def values(self, own: dict[str, int]) -> dict[str, int]:
		"""Every parameter's value, given own, its speaker's own values."""
		values = dict(own)
		values.update(self.params)
		return values


def speakerVoice(speaker: str) -> CustomVoice:
	"""A speaker, as the voice of that name in NVDA's Voice box."""
	return CustomVoice(speaker, SPEAKERS[speaker].name, speaker, ())


def newId(taken=()) -> str:
	while True:
		voiceId = "custom-" + uuid.uuid4().hex[:8]
		if voiceId not in taken:
			return voiceId


def speakerId(value) -> str | None:
	"""The speaker a .dtv file's base names: by ID ("paul"), by name ("Paul"
	or "Perfect Paul") or by voice command ("np" or "[:np]"). None if it
	names none."""
	if not isinstance(value, str):
		return None
	text = value.strip().strip("[]:").strip().casefold()
	for speaker in SPEAKERS.values():
		if text in (
			speaker.id,
			speaker.name.casefold(),
			speaker.name.split()[-1].casefold(),
			speaker.code.decode("ascii"),
		):
			return speaker.id
	return None


#: The most a voice's name may be. NVDA shows it in the Voice box, and names
#: a voice dictionary after it.
MAX_NAME = 100


def cleanName(name) -> str:
	"""A voice's name with its spaces tidied; empty if there is none."""
	if not isinstance(name, str):
		return ""
	return " ".join(name.split())[:MAX_NAME].strip()


# The voices file

FILE_NAME = "dtusbemu-voices.json"
FILE_FORMAT = "dtusbemu-voices"


def filePath() -> str:
	return os.path.join(compat.configDir(), FILE_NAME)


def load() -> list[CustomVoice]:
	"""The custom voices, as saved. A voice the file does not describe fully
	is left out. A file that cannot be read at all is renamed, with
	".damaged" before its extension, so that saving does not overwrite it."""
	path = filePath()
	try:
		with open(path, encoding="utf-8") as f:
			data = json.load(f)
		entries = data["voices"]
		if not isinstance(entries, list):
			raise TypeError("voices is not a list")
	except FileNotFoundError:
		return []
	except (OSError, ValueError, KeyError, TypeError):
		log.error(f"dtusbemu: the custom voices in {path} cannot be read", exc_info=True)
		_setAside(path)
		return []
	voices = []
	for entry in entries:
		try:
			voice = CustomVoice(
				str(entry["id"]),
				cleanName(entry["name"]),
				speakerId(entry["base"]),
				clean(entry.get("params", {})),
			)
		except (KeyError, TypeError, ValueError, AttributeError):
			log.debugWarning(f"dtusbemu: left out a custom voice that is not complete: {entry!r}")
			continue
		if voice.base is None or not voice.name or not voice.id.startswith("custom-"):
			log.debugWarning(f"dtusbemu: left out a custom voice that is not valid: {entry!r}")
			continue
		if any(v.id == voice.id for v in voices):
			continue
		voices.append(voice)
	return voices


def _setAside(path: str):
	root, extension = os.path.splitext(path)
	try:
		os.replace(path, root + ".damaged" + extension)
	except OSError:
		log.error(f"dtusbemu: cannot rename {path}", exc_info=True)


def save(voices):
	"""Save the custom voices, replacing the file whole.
	@raise OSError: if it cannot be written."""
	path = filePath()
	data = {
		"format": FILE_FORMAT,
		"version": 1,
		"voices": [
			{"id": v.id, "name": v.name, "base": v.base, "params": dict(v.params)}
			for v in voices
		],
	}
	temporary = path + ".tmp"
	with open(temporary, "w", encoding="utf-8") as f:
		json.dump(data, f, ensure_ascii=False, indent="\t")
		f.write("\n")
	os.replace(temporary, path)


# .dtv files

DTV_FORMAT = "dectalk-voice"
#: A .dtv file bigger than this is not one.
_MAX_DTV_SIZE = 64 * 1024


def readDtv(path: str) -> tuple[str, str, dict[str, int]]:
	"""The name, base speaker and parameters of the voice in a .dtv file.
	The parameters are those it gives that the unit knows: it may give all
	of them or only some. A missing name is the file's; a base that names no
	speaker is Paul.
	@raise OSError: if the file cannot be read.
	@raise ValueError: if it is not a .dtv file."""
	if os.path.getsize(path) > _MAX_DTV_SIZE:
		raise ValueError("too big for a .dtv file")
	with open(path, encoding="utf-8-sig") as f:
		data = json.load(f)
	if not isinstance(data, dict) or not isinstance(data.get("params"), dict):
		raise ValueError("no params")
	if data.get("format", DTV_FORMAT) != DTV_FORMAT:
		raise ValueError(f"format {data.get('format')!r}")
	name = cleanName(data.get("name")) or cleanName(os.path.splitext(os.path.basename(path))[0])
	return name, speakerId(data.get("base")) or DEFAULT_SPEAKER, dict(clean(data["params"]))


def writeDtv(path: str, name: str, base: str, values: dict[str, int]):
	"""Write a voice to a .dtv file: its name, its base speaker and the
	value of every parameter, as they are in the language shown.
	@raise OSError: if the file cannot be written."""
	data = {
		"format": DTV_FORMAT,
		"version": 1,
		"name": name,
		"base": base,
		"params": {p.name: values[p.name] for p in PARAMETERS},
	}
	with open(path, "w", encoding="utf-8") as f:
		json.dump(data, f, ensure_ascii=False, indent="\t")
		f.write("\n")

# DECtalk USB (emulated) for NVDA: definitions shared by the synthesizer
# driver, the firmware handling and the settings panel.
#
# The name starts with "_" so that NVDA does not list this package as a
# synthesizer of its own (synthDriverHandler.getSynthList skips such names).

from __future__ import annotations

from typing import NamedTuple

import addonHandler

addonHandler.initTranslation()

#: The synthesizer's name, which is also the driver module's name.
SYNTH_NAME = "dtusbemu"

#: Folder in the add-on's synthDrivers folder that holds the speech modules.
#: Being part of the add-on, they travel with a portable copy of NVDA and with
#: the add-on when it is copied for use at the sign-in screen, and go when the
#: add-on is removed. An update replaces the add-on's folder, so the new
#: version's installTasks.py copies them over from the old one.
FIRMWARE_FOLDER = "firmware"


class Module(NamedTuple):
	"""One speech module (language) of the DECtalk USB."""

	#: Flash slot the module is linked for, 1-6. This is also its number in
	#: libdtusb's dtusb_language, and slot - 1 is its digit in Ctrl-A l n.
	slot: int
	#: ID in NVDA's Language box and configuration.
	id: str
	#: Name shown in NVDA's Language box.
	name: str
	#: Language, in NVDA's form.
	language: str
	#: File name the unit's firmware update package uses, which is also the
	#: name libdtusb looks for in a folder of modules.
	fileName: str


MODULES: dict[int, Module] = {
	m.slot: m
	for m in (
		# Translators: A DECtalk USB speech module (a language) in NVDA's Language box.
		Module(1, "useng", _("US English"), "en_US", "DTUUSENG.BIN"),
		# Translators: A DECtalk USB speech module (a language) in NVDA's Language box.
		Module(2, "ukeng", _("UK English"), "en_GB", "DTUUKENG.BIN"),
		# Translators: A DECtalk USB speech module (a language) in NVDA's Language box.
		Module(3, "cspan", _("Castilian Spanish"), "es_ES", "DTUCSPAN.BIN"),
		# Translators: A DECtalk USB speech module (a language) in NVDA's Language box.
		Module(4, "lspan", _("Latin American Spanish"), "es_419", "DTULSPAN.BIN"),
		# Translators: A DECtalk USB speech module (a language) in NVDA's Language box.
		Module(5, "frnch", _("French"), "fr_FR", "DTUFRNCH.BIN"),
		# Translators: A DECtalk USB speech module (a language) in NVDA's Language box.
		Module(6, "germn", _("German"), "de_DE", "DTUGERMN.BIN"),
	)
}

#: The US English module, which speaks a greeting instead of beeping when it starts.
US_ENGLISH = 1


class Speaker(NamedTuple):
	"""One of the DECtalk speakers (NVDA's Voice box)."""

	id: str
	name: str
	#: The voice command, e.g. b"np" for [:np].
	code: bytes
	#: Average pitch (Hz) and pitch range (%) of the speaker in the US English module.
	usDefaults: tuple[int, int]
	#: The same in the other five modules, which share one table.
	otherDefaults: tuple[int, int]

	def defaults(self, slot: int) -> tuple[int, int]:
		return self.usDefaults if slot == US_ENGLISH else self.otherDefaults


# In DECtalk's traditional order, which is also the order NVDA lists them in,
# and with the names DEC gave them.
# The defaults were found on the emulated unit: for each speaker, the
# [:dv ap n] and [:dv pr n] values that give output identical to the speaker's
# own. The firmware has two more speakers that are left out: Val ([:nv]) is
# the slot for saving and loading a custom voice, and Chris ([:nc]) seems
# unfinished, being mostly consonant sounds.
SPEAKERS: dict[str, Speaker] = {
	s.id: s
	for s in (
		Speaker("paul", "Perfect Paul", b"np", (122, 100), (122, 100)),
		Speaker("betty", "Beautiful Betty", b"nb", (208, 120), (208, 110)),
		Speaker("harry", "Huge Harry", b"nh", (89, 80), (95, 90)),
		Speaker("frank", "Frail Frank", b"nf", (155, 90), (155, 100)),
		Speaker("dennis", "Doctor Dennis", b"nd", (110, 135), (110, 125)),
		Speaker("kit", "Kit the Kid", b"nk", (296, 180), (285, 120)),
		Speaker("ursula", "Uppity Ursula", b"nu", (240, 100), (240, 100)),
		Speaker("rita", "Rough Rita", b"nr", (106, 80), (106, 80)),
		Speaker("wendy", "Whispering Wendy", b"nw", (200, 175), (200, 175)),
	)
}

DEFAULT_SPEAKER = "paul"


def moduleNames(slots) -> str:
	"""A readable list of module names, e.g. "US English, French"."""
	return ", ".join(MODULES[s].name for s in sorted(slots))

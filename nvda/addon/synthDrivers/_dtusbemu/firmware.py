# DECtalk USB (emulated) for NVDA: the speech modules.
#
# The DECtalk USB's speech modules (DTUUSENG.BIN, DTUUKENG.BIN, ...) are
# Access Solutions' firmware and are not included with the add-on. The user
# chooses the module files to use (only DTUUSENG.BIN, say, for US English
# alone), and they are copied into the DTUSB folder in NVDA's user
# configuration folder, under the names libdtusb looks for.
#
# A module is recognised by its contents, not its name: each one is linked to
# run from its own 1 MiB flash slot, and the slot (which is the language) can
# be read from its reset code. This is the same test libdtusb makes
# (find_slot in src/dtusb.c), so a file accepted here is one the emulator
# will load.
#
# Nothing here needs the emulator or wx, so the settings panel can use it
# while another synthesizer is running.

import os
import shutil
import struct

import globalVars
from logHandler import log

from . import FIRMWARE_FOLDER, MODULES

SLOT_SIZE = 0x100000
MIN_SIZE = 0x1000


def folderPath() -> str:
	"""The folder the installed modules are kept in: DTUSB in NVDA's user
	configuration folder (inside the portable folder for a portable copy)."""
	return os.path.join(globalVars.appArgs.configPath, FIRMWARE_FOLDER)


def slotOfImage(data: bytes) -> int | None:
	"""The flash slot (1-6) a speech module image is linked for, or None if
	the data is not a DECtalk USB speech module.

	The reset vector is a branch to the reset code, which computes its SDRAM
	entry point as "ldr r0, =label; sub r0, r0, r4", where label is an
	absolute address in the module's flash slot.
	"""
	size = len(data)
	if not MIN_SIZE <= size <= SLOT_SIZE:
		return None

	def word(offset: int) -> int:
		return struct.unpack_from("<I", data, offset)[0]

	first = word(0)
	if first & 0xFF000000 != 0xEA000000:  # the reset vector must be B
		return None
	branch = (first << 8) & 0xFFFFFFFF
	if branch >= 0x80000000:
		branch -= 0x100000000
	reset = 8 + (branch >> 6)
	if reset < 4:
		return None
	for i in range(reset, min(size - 3, reset + 0x400), 4):
		if word(i) != 0xE0400004:  # sub r0, r0, r4
			continue
		ldr = word(i - 4)
		if ldr & 0xFFFFF000 != 0xE59F0000:  # ldr r0, [pc, #imm]
			return None
		literal = i - 4 + 8 + (ldr & 0xFFF)
		if literal + 4 > size:
			return None
		base = (word(literal) - i) & 0xFFFFFFFF
		if base & 0xF00FFFFF != 0x10000000:
			return None
		slot = (base >> 20) & 15
		return slot if 1 <= slot <= 6 else None
	return None


def identify(path: str) -> int | None:
	"""The slot of the speech module in the file at path, or None."""
	try:
		size = os.path.getsize(path)
		if not MIN_SIZE <= size <= SLOT_SIZE:
			return None
		with open(path, "rb") as f:
			return slotOfImage(f.read())
	except OSError:
		log.debugWarning(f"dtusbemu: cannot read {path}", exc_info=True)
		return None


def installed() -> dict[int, str]:
	"""The installed modules: slot -> path, for each valid module in the
	DTUSB folder under its expected name."""
	found = {}
	folder = folderPath()
	for slot, module in MODULES.items():
		path = os.path.join(folder, module.fileName)
		if os.path.isfile(path) and identify(path) == slot:
			found[slot] = path
	return found


def _sameFile(a: str, b: str) -> bool:
	try:
		return os.path.samefile(a, b)
	except OSError:
		return False


def copyFiles(paths) -> tuple[list[int], list[str]]:
	"""Copy the speech modules among the files at paths into the DTUSB folder,
	where each replaces any module already installed for its language.

	Returns the slots copied and the paths that are not speech modules.
	@raise OSError: if a module could not be copied.
	"""
	found: dict[int, str] = {}
	rejected = []
	for path in paths:
		slot = identify(path)
		if slot is None:
			rejected.append(path)
		else:
			found.setdefault(slot, path)
	if found:
		folder = folderPath()
		os.makedirs(folder, exist_ok=True)
	for slot, path in sorted(found.items()):
		target = os.path.join(folder, MODULES[slot].fileName)
		if _sameFile(path, target):
			continue
		temporary = target + ".tmp"
		shutil.copyfile(path, temporary)
		os.replace(temporary, target)
		log.info(f"dtusbemu: installed {MODULES[slot].fileName} from {path}")
	return sorted(found), rejected


def remove(slot: int):
	"""Delete the installed module for slot from the DTUSB folder. A running
	unit keeps it until restarted: libdtusb reads the modules when it starts.

	@raise OSError: if the file could not be deleted.
	"""
	path = os.path.join(folderPath(), MODULES[slot].fileName)
	os.remove(path)
	log.info(f"dtusbemu: removed {MODULES[slot].fileName}")

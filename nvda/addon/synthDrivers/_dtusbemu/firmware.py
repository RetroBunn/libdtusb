# DECtalk USB (emulated) for NVDA: the speech modules.
#
# The DECtalk USB's speech modules (DTUUSENG.BIN, DTUUKENG.BIN, ...) are
# Access Solutions' firmware and are not included with the add-on. The user
# chooses the module files to use (only DTUUSENG.BIN, say, for US English
# alone), and they are copied into the firmware folder in the add-on's
# synthDrivers folder, under the names libdtusb looks for.
#
# A module is recognised by its contents, not its name: each one is linked to
# run from its own 1 MiB flash slot, and the slot (which is the language) can
# be read from its reset code. This is the same test libdtusb makes
# (find_slot in src/dtusb.c), so a file accepted here is one the emulator
# will load.
#
# Nothing here needs the emulator or wx, so the settings panel can use it
# while another synthesizer is running.

from __future__ import annotations

import hashlib
import os
import shutil
import struct
import zipfile

from logHandler import log

from . import FIRMWARE_FOLDER, MODULES

SLOT_SIZE = 0x100000
MIN_SIZE = 0x1000

#: Access Solutions' firmware update package, which holds all six modules.
PACKAGE_NAME = "dtufirm_v213.zip"
#: The SHA-256 of each module in it (firmware 2.13), by slot. A zip file is
#: taken for the package when it holds these six modules byte for byte,
#: whatever the zip itself is called or however it was packed; any other
#: version, or a damaged download, is turned away.
PACKAGE_MODULES: dict[int, str] = {
	1: "4982eb229b4fafb4fb79a9f9572656f1a6f7903ebbcdc88974f215f4319c9176",  # DTUUSENG.BIN
	2: "d2cb977c72cd6099a18f1e42548da54738a340bd9943c295990344e85687a604",  # DTUUKENG.BIN
	3: "3bb44866a6ec5f38a0edfa1a1d567b73534f09a02d89488e569f4da3a6d6bd31",  # DTUCSPAN.BIN
	4: "68cb9fdf20b1dbee1de3894b6dc6238bd028a1f5dcb7aaac8b28c168d497bad9",  # DTULSPAN.BIN
	5: "aba1405fc80d2fb6f24d2eb85619d04f88d77c74a81a34fcbdf4458415b68d23",  # DTUFRNCH.BIN
	6: "ee2ffe7ae24f78dd2361fc0444bb8d0324de70c0e80c195ede9b45f70b796a49",  # DTUGERMN.BIN
}
#: More files than the package's eleven, or a bigger one than any module, is
#: not the package: such a zip is turned away without being unpacked.
_MAX_PACKAGE_FILES = 64


def folderPath() -> str:
	"""The folder the installed modules are kept in: firmware in the add-on's
	synthDrivers folder. It has no __init__.py, so NVDA does not take it for
	a synthesizer when it lists them."""
	synthDrivers = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
	return os.path.join(synthDrivers, FIRMWARE_FOLDER)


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


def packageModules(path: str) -> dict[int, bytes] | None:
	"""The six speech modules in the firmware update package at path, by
	slot, if the file is that package (dtufirm_v213.zip, see PACKAGE_MODULES);
	otherwise None. The modules are read into memory, never unpacked to disk
	under the names in the zip."""
	try:
		with zipfile.ZipFile(path) as package:
			entries = package.infolist()
			if len(entries) > _MAX_PACKAGE_FILES:
				return None
			found: dict[int, bytes] = {}
			for entry in entries:
				if entry.is_dir() or not entry.filename.upper().endswith(".BIN"):
					continue
				if entry.file_size > SLOT_SIZE:
					return None
				data = package.read(entry)
				digest = hashlib.sha256(data).hexdigest()
				slot = next((s for s, known in PACKAGE_MODULES.items() if known == digest), None)
				if slot is None:
					return None  # a module, or something else, that 2.13 does not have
				found[slot] = data
	except Exception:
		# Not a zip, damaged, encrypted, or packed in a way Python cannot read.
		log.debugWarning(f"dtusbemu: {path} is not a firmware package that can be read", exc_info=True)
		return None
	return found if set(found) == set(PACKAGE_MODULES) else None


def installed() -> dict[int, str]:
	"""The installed modules: slot -> path, for each valid module in the
	firmware folder under its expected name."""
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


def _isZip(path: str) -> bool:
	return path.lower().endswith(".zip") or zipfile.is_zipfile(path)


def copyFiles(paths) -> tuple[list[int], list[str], list[str]]:
	"""Copy the speech modules among the files at paths into the firmware
	folder, where each replaces any module already installed for its language.
	A file may be a module, or the firmware update package (PACKAGE_NAME),
	which gives all six.

	Returns the slots copied, the paths that are neither, and the zip files
	that are not the right package.
	@raise OSError: if a module could not be copied.
	"""
	#: slot -> (a module file's path, or a module's contents; where it came from)
	found: dict[int, tuple[str | bytes, str]] = {}
	rejected = []
	wrongPackages = []
	for path in paths:
		slot = identify(path)
		if slot is not None:
			found.setdefault(slot, (path, path))
		elif _isZip(path):
			modules = packageModules(path)
			if modules is None:
				wrongPackages.append(path)
			else:
				for slot, data in modules.items():
					found.setdefault(slot, (data, path))
		else:
			rejected.append(path)
	if found:
		folder = folderPath()
		os.makedirs(folder, exist_ok=True)
	for slot, (source, origin) in sorted(found.items()):
		target = os.path.join(folder, MODULES[slot].fileName)
		if isinstance(source, str) and _sameFile(source, target):
			continue
		temporary = target + ".tmp"
		if isinstance(source, bytes):
			with open(temporary, "wb") as f:
				f.write(source)
		else:
			shutil.copyfile(source, temporary)
		os.replace(temporary, target)
		log.info(f"dtusbemu: installed {MODULES[slot].fileName} from {origin}")
	return sorted(found), rejected, wrongPackages


def remove(slot: int):
	"""Delete the installed module for slot from the firmware folder. A running
	unit keeps it until restarted: libdtusb reads the modules when it starts.

	@raise OSError: if the file could not be deleted.
	"""
	path = os.path.join(folderPath(), MODULES[slot].fileName)
	os.remove(path)
	log.info(f"dtusbemu: removed {MODULES[slot].fileName}")

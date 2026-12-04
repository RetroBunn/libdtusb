# DECtalk USB (emulated) for NVDA: install tasks.
#
# The speech modules are kept in the add-on's own folder, in
# synthDrivers\firmware, and an update replaces that folder. NVDA unpacks the
# new version beside the one installed (as dtusbemu.pendingInstall), runs
# onInstall there, and removes the old folder only when it restarts. So the
# modules are copied across to the new version now.

from __future__ import annotations

import os
import shutil

from logHandler import log

#: The add-on's name in its manifest, which is the name of its folder.
ADDON_NAME = "dtusbemu"
#: Where the modules are kept, as in synthDrivers/_dtusbemu (FIRMWARE_FOLDER).
#: Not imported from there: the version being replaced may be running.
FIRMWARE = os.path.join("synthDrivers", "firmware")


def carryFirmwareOver(newPath: str) -> list[str]:
	"""Copy the speech modules of the version installed, if there is one,
	into the new version unpacked at newPath. Returns the file names copied.

	@raise OSError: if a file could not be copied.
	"""
	oldPath = os.path.join(os.path.dirname(newPath), ADDON_NAME)
	oldFolder = os.path.join(oldPath, FIRMWARE)
	if os.path.normcase(os.path.abspath(oldPath)) == os.path.normcase(os.path.abspath(newPath)):
		return []
	if not os.path.isdir(oldFolder):
		return []
	newFolder = os.path.join(newPath, FIRMWARE)
	os.makedirs(newFolder, exist_ok=True)
	copied = []
	for name in sorted(os.listdir(oldFolder)):
		source = os.path.join(oldFolder, name)
		target = os.path.join(newFolder, name)
		if os.path.isfile(source) and not os.path.exists(target):
			shutil.copyfile(source, target)
			copied.append(name)
	return copied


def onInstall():
	try:
		copied = carryFirmwareOver(os.path.dirname(os.path.abspath(__file__)))
	except OSError:
		# Not worth failing the update for: without the modules, the add-on
		# offers to browse for them when NVDA starts.
		log.error("dtusbemu: copying the speech modules to the new version failed", exc_info=True)
		return
	if copied:
		log.info(f"dtusbemu: speech modules kept for the new version: {', '.join(copied)}")

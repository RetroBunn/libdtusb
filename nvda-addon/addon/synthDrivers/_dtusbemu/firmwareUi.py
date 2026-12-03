# DECtalk USB (emulated) for NVDA: asking the user for the speech modules.
#
# When the synthesizer is chosen but no speech modules are installed, the
# driver cannot start. NVDA then goes back to the previous synthesizer and
# reports that this one could not be loaded. Only after that, with a working
# synthesizer to read it, is the user asked for the folder holding the
# modules: asking from inside the driver would show the dialog while no
# synthesizer is speaking at all.

import os

import addonHandler
import globalVars
from logHandler import log

from . import SYNTH_NAME, firmware, moduleNames

addonHandler.initTranslation()

#: The synthesizer's name as the user sees it.
# Translators: The name of the synthesizer, shown in NVDA's synthesizer list and as a dialog title.
TITLE = _("DECtalk USB (emulated)")

_pending = False


def askLater():
	"""Ask the user for the speech modules once NVDA can show a dialog, with
	another synthesizer speaking. Does nothing if a request is already
	pending, or on secure screens (such as the sign-in screen), where files
	must not be browsed."""
	global _pending
	if _pending or globalVars.appArgs.secure:
		return
	_pending = True
	import wx

	if wx.GetApp() is None:
		# NVDA is starting: the synthesizer is loaded before the GUI exists.
		import core

		core.postNvdaStartup.register(_onNvdaStarted)
	else:
		wx.CallAfter(_waitForMessageBoxes)


def _onNvdaStarted():
	import wx

	wx.CallAfter(_waitForMessageBoxes)


def _waitForMessageBoxes(tries: int = 0):
	"""Wait for NVDA's own message (that the synthesizer could not be loaded)
	to be dismissed, so the two dialogs are not open at once."""
	import wx
	from gui import message

	if message.isModalMessageBoxActive() and tries < 1200:
		wx.CallLater(250, _waitForMessageBoxes, tries + 1)
		return
	_ask()


def _ask():
	global _pending
	try:
		if firmware.installed():
			return  # installed in the meantime, from the settings panel
		from gui.message import MessageDialog, ReturnCode

		answer = MessageDialog.confirm(
			_(
				# Translators: Shown when DECtalk USB (emulated) is chosen but its firmware is missing.
				"DECtalk USB (emulated) needs the speech modules of the DECtalk USB firmware, "
				"from Access Solutions' firmware update. They are not included with the add-on. "
				"Each module is one language: DTUUSENG.BIN is US English, and the other "
				"DTU*.BIN files are the other languages.\n\n"
				"Choose the modules you want, and they will be copied into {folder}. "
				"You can also add them later in NVDA's settings, in the DECtalk USB category.",
			).format(folder=firmware.folderPath()),
			TITLE,
			# Translators: A button that opens a file browser to find the DECtalk USB firmware.
			okLabel=_("&Choose files..."),
			# Translators: A button that closes the request for the DECtalk USB firmware.
			cancelLabel=_("Not &now"),
		)
		if answer != ReturnCode.OK:
			return
		slots = chooseAndCopy()
		if slots:
			useSynth(slots)
	except Exception:
		log.exception("dtusbemu: asking for the speech modules failed")
	finally:
		_pending = False


def chooseAndCopy(parent=None) -> list[int]:
	"""Let the user choose speech module files (one or several) and copy
	them. Asks again if none of the chosen files is a module. Returns the
	slots copied, or an empty list if the user gave up or copying failed."""
	import wx
	from gui.message import MessageDialog, displayDialogAsModal

	folder = ""
	while True:
		dialog = wx.FileDialog(
			parent,
			# Translators: Title of the file browser for the DECtalk USB firmware.
			_("Choose DECtalk USB speech modules"),
			defaultDir=folder,
			wildcard=(
				# Translators: A file type in the file browser for the DECtalk USB firmware.
				_("DECtalk USB speech modules (*.bin)")
				+ "|*.bin|"
				# Translators: A file type in the file browser for the DECtalk USB firmware.
				+ _("All files (*.*)")
				+ "|*.*"
			),
			style=wx.FD_OPEN | wx.FD_FILE_MUST_EXIST | wx.FD_MULTIPLE,
		)
		try:
			if displayDialogAsModal(dialog) != wx.ID_OK:
				return []
			paths = dialog.GetPaths()
		finally:
			dialog.Destroy()
		if not paths:
			return []
		folder = os.path.dirname(paths[0])
		try:
			slots, rejected = firmware.copyFiles(paths)
		except OSError as error:
			log.error(f"dtusbemu: copying speech modules from {folder} failed", exc_info=True)
			MessageDialog.alert(
				# Translators: Shown when the DECtalk USB firmware files could not be copied.
				_("The speech modules could not be copied: {error}").format(
					error=error.strerror or error,
				),
				TITLE,
				parent,
			)
			return []
		if rejected:
			files = ", ".join(os.path.basename(path) for path in rejected)
			if slots:
				# Translators: Shown when some of the files chosen as DECtalk USB firmware are not firmware.
				message = _("Not copied, as they are not DECtalk USB speech modules: {files}").format(files=files)
			else:
				message = _(
					# Translators: Shown when none of the files chosen as DECtalk USB firmware is firmware.
					"Not a DECtalk USB speech module: {files}. "
					"Choose DTUUSENG.BIN, or another of the DTU*.BIN files from the DECtalk USB firmware.",
				).format(files=files)
			MessageDialog.alert(message, TITLE, parent)
		if slots:
			return slots


def useSynth(slots: list[int]):
	"""After copying: start (or restart) DECtalk USB (emulated) with the
	modules now installed, and say what was installed."""
	import synthDriverHandler
	from gui.message import MessageDialog

	names = moduleNames(slots)
	if synthDriverHandler.setSynth(SYNTH_NAME):
		MessageDialog.alert(
			# Translators: Shown after the DECtalk USB firmware was copied and the synthesizer started.
			_("Speech modules copied: {names}. DECtalk USB (emulated) is now speaking.").format(names=names),
			TITLE,
		)
	else:
		MessageDialog.alert(
			_(
				# Translators: Shown when the DECtalk USB firmware was copied but the synthesizer failed.
				"Speech modules copied: {names}. "
				"DECtalk USB (emulated) could not be started, though; NVDA's log has the details.",
			).format(names=names),
			TITLE,
		)

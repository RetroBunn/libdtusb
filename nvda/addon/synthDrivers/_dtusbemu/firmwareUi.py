# DECtalk USB (emulated) for NVDA: asking the user for the speech modules.
#
# While no speech modules are installed, the user is asked whether to browse
# for them: each time the add-on is loaded (when NVDA starts, the first time
# being just after the add-on is installed), and when the synthesizer is
# chosen. In that second case the driver cannot start: NVDA goes back to the
# previous synthesizer and reports that this one could not be loaded. Only
# after that, with a working synthesizer to read it, is the user asked:
# asking from inside the driver would show the dialog while no synthesizer
# is speaking at all.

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
#: Whether to start DECtalk USB (emulated) as soon as modules are copied,
#: without asking: the user chose it as the synthesizer.
_switch = False


def askLater(chosen: bool = False):
	"""Ask the user whether to browse for the speech modules, once NVDA can
	show a dialog with a synthesizer speaking. Only one request is shown at a
	time; nothing is asked on secure screens (such as the sign-in screen),
	where files must not be browsed.

	@param chosen: the user chose DECtalk USB (emulated) as the synthesizer,
		so it starts as soon as modules are copied. Otherwise the user is asked
		whether to use it now.
	"""
	global _pending, _switch
	if globalVars.appArgs.secure:
		return
	_switch = _switch or chosen
	if _pending:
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
	global _pending, _switch
	try:
		if firmware.installed():
			return  # installed in the meantime, from the settings panel
		from gui.message import DefaultButtonSet, MessageDialog, ReturnCode

		dialog = MessageDialog(
			None,
			_(
				# Translators: Shown while no DECtalk USB firmware is installed: when NVDA starts,
				# and when DECtalk USB (emulated) is chosen as the synthesizer.
				"No DECtalk USB firmware files have been found.\n\n"
				"DECtalk USB (emulated) needs Access Solutions' DECtalk USB firmware update, "
				"{package}, which is not included with the add-on. Choose the zip file to install "
				"all six languages, or only the speech module files you want from it: each DTU*.BIN "
				"file is one language, DTUUSENG.BIN being US English. You can also add them later "
				"in NVDA's settings, in the DECtalk USB category.\n\n"
				"Do you want to browse for the firmware files?",
			).format(package=firmware.PACKAGE_NAME),
			TITLE,
			buttons=DefaultButtonSet.YES_NO,
		)
		# Escape, like closing the dialog, means No: not a file browser.
		dialog.setFallbackAction(ReturnCode.NO)
		if dialog.ShowModal() != ReturnCode.YES:
			return
		slots = chooseAndCopy()
		if slots:
			afterCopy(slots, switch=_switch)
	except Exception:
		log.exception("dtusbemu: asking for the speech modules failed")
	finally:
		_pending = False
		_switch = False


def chooseAndCopy(parent=None) -> list[int]:
	"""Let the user choose the firmware update package (dtufirm_v213.zip),
	which gives all six languages, or speech module files (one or several),
	and copy the modules. Asks again if nothing chosen is the firmware: when a
	zip file is not the right package, the user is told so and asked whether
	to browse for the right one. Returns the slots copied, or an empty list if
	the user gave up or copying failed."""
	import wx
	from gui.message import DefaultButtonSet, MessageDialog, ReturnCode, displayDialogAsModal

	folder = ""
	while True:
		dialog = wx.FileDialog(
			parent,
			# Translators: Title of the file browser for the DECtalk USB firmware.
			_("Choose the DECtalk USB firmware"),
			defaultDir=folder,
			wildcard=(
				# Translators: A file type in the file browser for the DECtalk USB firmware:
				# Access Solutions' firmware update package, or the speech module files from it.
				_("DECtalk USB firmware ({package}, *.bin)").format(package=firmware.PACKAGE_NAME)
				+ "|*.zip;*.bin|"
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
			slots, rejected, wrongPackages = firmware.copyFiles(paths)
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
		if wrongPackages and not slots:
			question = MessageDialog(
				parent,
				_(
					# Translators: Shown when the zip file chosen as the DECtalk USB firmware is not the right one.
					"This is not the right DECtalk USB firmware: {files}.\n\n"
					"DECtalk USB (emulated) needs Access Solutions' firmware update for version 2.13, "
					"{package}, which the DECtalk Archive keeps. Another version, or a damaged "
					"download, will not work.\n\n"
					"Do you want to browse for the right one?",
				).format(
					files=", ".join(os.path.basename(path) for path in wrongPackages),
					package=firmware.PACKAGE_NAME,
				),
				TITLE,
				buttons=DefaultButtonSet.YES_NO,
			)
			# Escape, like closing the dialog, means No.
			question.setFallbackAction(ReturnCode.NO)
			if question.ShowModal() != ReturnCode.YES:
				return []
			continue
		notCopied = rejected + wrongPackages
		if notCopied:
			files = ", ".join(os.path.basename(path) for path in notCopied)
			if slots:
				# Translators: Shown when some of the files chosen as DECtalk USB firmware are not firmware.
				message = _("Not copied, as they are not DECtalk USB firmware: {files}").format(files=files)
			else:
				message = _(
					# Translators: Shown when none of the files chosen as DECtalk USB firmware is firmware.
					"Not DECtalk USB firmware: {files}. "
					"Choose {package}, Access Solutions' firmware update, or the DTU*.BIN files from it.",
				).format(files=files, package=firmware.PACKAGE_NAME)
			MessageDialog.alert(message, TITLE, parent)
		if slots:
			return slots


def afterCopy(slots: list[int], switch: bool = False):
	"""After copying the modules in slots: start DECtalk USB (emulated) with
	them if switch is set or it is already the synthesizer (restarting it, so
	that its voices are the modules now installed). Otherwise ask whether to
	use it now."""
	import synthDriverHandler
	from gui.message import MessageDialog, ReturnCode

	synth = synthDriverHandler.getSynth()
	if switch or (synth is not None and synth.name == SYNTH_NAME):
		useSynth(slots)
		return
	answer = MessageDialog.confirm(
		# Translators: Shown after DECtalk USB speech modules were copied while another synthesizer is in use.
		_("Speech modules copied: {names}.\n\nUse DECtalk USB (emulated) now?").format(names=moduleNames(slots)),
		TITLE,
		# Translators: A button that switches NVDA to DECtalk USB (emulated).
		okLabel=_("&Use it now"),
		# Translators: A button that keeps the current synthesizer.
		cancelLabel=_("&Later"),
	)
	if answer == ReturnCode.OK:
		useSynth(slots)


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

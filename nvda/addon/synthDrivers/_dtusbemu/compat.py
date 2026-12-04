# DECtalk USB (emulated) for NVDA: what differs between NVDA versions.
#
# The add-on runs on NVDA 2019.3 and later. Where NVDA has changed something
# the add-on uses, the newer way is used where NVDA has it, and the older one
# otherwise:
#
# * NVDA ran on Python 3.7 until 2024.1. It cannot evaluate annotations such
#   as "int | None" or "dict[int, str]", so every module of the add-on starts
#   with "from __future__ import annotations", which leaves them unevaluated.
# * 2025.1 moved the audio device setting from speech to audio, keeping a
#   device ID there rather than a name: outputDevice.
# * 2025.1 brought gui.message.MessageDialog, with buttons that can be
#   labelled and Escape answering No. Before it, gui.messageBox shows a
#   standard Windows message box: alert, askYesNo, confirm.
# * gui.message.displayDialogAsModal and isModalMessageBoxActive came later
#   than 2019.3, which shows a modal dialog between mainFrame.prePopup and
#   postPopup and notes an open message box in gui.isInMessageBox: showModal,
#   isMessageBoxOpen.
# * gui.settingsDialogs.PANEL_DESCRIPTION_WIDTH came later than 2019.3 too:
#   panelDescriptionWidth.
# * NVDA's configuration folder is NVDAState.WritePaths.configDir in later
#   versions, and globalVars.appArgs.configPath in 2019.3: configDir.

from __future__ import annotations

# Everything NVDA's is imported inside the functions, when they are called:
# the driver loads this module as NVDA starts, possibly before its GUI exists.


def panelDescriptionWidth() -> int:
	"""How wide a settings panel's description is wrapped."""
	try:
		from gui.settingsDialogs import PANEL_DESCRIPTION_WIDTH
	except ImportError:
		return 544  # what later versions give it
	return PANEL_DESCRIPTION_WIDTH


def configDir() -> str:
	"""NVDA's configuration folder, where it keeps the user's settings."""
	try:
		from NVDAState import WritePaths

		return WritePaths.configDir
	except (ImportError, AttributeError):
		import globalVars

		return globalVars.appArgs.configPath


def _version() -> tuple[int, int]:
	import buildVersion

	return buildVersion.version_year, buildVersion.version_major


def outputDevice():
	"""The audio device NVDA speaks through, as this NVDA's player takes it."""
	import config

	if _version() >= (2025, 1):
		return config.conf["audio"]["outputDevice"]
	return config.conf["speech"]["outputDevice"]


def _messageDialog():
	"""gui.message.MessageDialog (2025.1 and later), or None."""
	try:
		from gui.message import MessageDialog
	except ImportError:
		return None
	return MessageDialog


def alert(message: str, caption: str, parent=None):
	"""A message with an OK button."""
	dialogClass = _messageDialog()
	if dialogClass is not None:
		dialogClass.alert(message, caption, parent)
		return
	import gui
	import wx

	gui.messageBox(message, caption, wx.OK | wx.ICON_INFORMATION, parent)


def askYesNo(message: str, caption: str, parent=None) -> bool:
	"""A question with Yes and No buttons; True for Yes. Escape, like closing
	the dialog, answers No; before 2025.1, a Windows Yes/No message box
	cannot be closed but by its buttons."""
	dialogClass = _messageDialog()
	if dialogClass is not None:
		from gui.message import DefaultButtonSet, ReturnCode

		dialog = dialogClass(parent, message, caption, buttons=DefaultButtonSet.YES_NO)
		dialog.setFallbackAction(ReturnCode.NO)
		return dialog.ShowModal() == ReturnCode.YES
	import gui
	import wx

	return gui.messageBox(message, caption, wx.YES_NO | wx.ICON_QUESTION, parent) == wx.YES


def confirm(
	message: str,
	caption: str,
	okLabel: str,
	cancelLabel: str | None = None,
	parent=None,
) -> bool:
	"""A question whose buttons are labelled okLabel and cancelLabel (Cancel
	if None); True for the first. Before 2025.1 the buttons cannot be
	labelled, and they are Yes and No, so the message must read as a
	yes-or-no question."""
	dialogClass = _messageDialog()
	if dialogClass is not None:
		from gui.message import ReturnCode

		answer = dialogClass.confirm(message, caption, parent, okLabel=okLabel, cancelLabel=cancelLabel)
		return answer == ReturnCode.OK
	return askYesNo(message, caption, parent)


def showModal(dialog) -> int:
	"""Show a dialog, such as a file browser, modally; its result."""
	try:
		from gui.message import displayDialogAsModal
	except ImportError:
		pass
	else:
		return displayDialogAsModal(dialog)
	import gui

	# As gui.messageBox does in 2019.3: a dialog with no parent window is
	# brought to the front of NVDA's own.
	popup = dialog.GetParent() is None
	if popup:
		gui.mainFrame.prePopup()
	try:
		return dialog.ShowModal()
	finally:
		if popup:
			gui.mainFrame.postPopup()


def isMessageBoxOpen() -> bool:
	"""Whether one of NVDA's message boxes is open."""
	try:
		from gui.message import isModalMessageBoxActive
	except ImportError:
		import gui

		return bool(getattr(gui, "isInMessageBox", False))
	return isModalMessageBoxActive()

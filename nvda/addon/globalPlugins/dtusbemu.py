# DECtalk USB (emulated): the "DECtalk USB" category in NVDA's settings,
# where the user adds and removes speech modules (firmware files), and the
# DECtalk USB voice manager in NVDA's Tools menu, where custom voices are made.
#
# A global plugin rather than part of the driver, so these are there
# whichever synthesizer is running: the modules have to be installed before
# DECtalk USB (emulated) can run at all. What differs between NVDA versions
# goes through synthDrivers/_dtusbemu/compat.py.

from __future__ import annotations

import os

import addonHandler
import globalPluginHandler
import globalVars
import gui
import wx
from gui import guiHelper
from gui.settingsDialogs import NVDASettingsDialog, SettingsPanel
from logHandler import log

try:
	from synthDrivers._dtusbemu import MODULES, SYNTH_NAME, compat, firmware, firmwareUi, voiceManager
except ImportError:
	firmware = None

addonHandler.initTranslation()


class DECtalkUSBPanel(SettingsPanel):
	# Translators: The DECtalk USB (emulated) category in NVDA's settings dialog.
	title = _("DECtalk USB")

	def makeSettings(self, settingsSizer):
		sHelper = guiHelper.BoxSizerHelper(self, sizer=settingsSizer)
		# Also announced when the category is opened, as NVDA's own panels do.
		self.panelDescription = _(
			# Translators: Introduction in the DECtalk USB settings category.
			"DECtalk USB (emulated) runs the speech modules of Access Solutions' DECtalk USB "
			"firmware, which are not included with the add-on. Add the firmware update, {package}, "
			"to install all six languages, or only the module files you want from it: each "
			"DTU*.BIN file is one language, DTUUSENG.BIN being US English. "
			"Modules you add are copied into {folder}; press OK or Apply to start using them.",
		).format(package=firmware.PACKAGE_NAME, folder=firmware.folderPath())
		intro = sHelper.addItem(wx.StaticText(self, label=self.panelDescription))
		intro.Wrap(self.scaleSize(compat.panelDescriptionWidth()))

		self._modulesList = sHelper.addLabeledControl(
			# Translators: A list of the DECtalk USB speech modules that are installed.
			_("Installed speech &modules:"),
			wx.ListBox,
			choices=[],
		)

		buttons = guiHelper.ButtonHelper(wx.HORIZONTAL)
		# Translators: A button that opens a file browser to choose DECtalk USB speech modules to add.
		addButton = buttons.addButton(self, label=_("A&dd speech modules..."))
		addButton.Bind(wx.EVT_BUTTON, self._onAdd)
		# Translators: A button that removes the DECtalk USB speech module selected in the list.
		self._removeButton = buttons.addButton(self, label=_("&Remove speech module"))
		self._removeButton.Bind(wx.EVT_BUTTON, self._onRemove)
		# Translators: A button that opens the folder the DECtalk USB speech modules are kept in.
		openButton = buttons.addButton(self, label=_("Open the firmware &folder"))
		openButton.Bind(wx.EVT_BUTTON, self._onOpenFolder)
		sHelper.addItem(buttons)

		#: Slots added while the dialog is open, to start using on OK or Apply.
		self._added: set[int] = set()
		#: Whether modules were removed while the dialog is open.
		self._removed = False
		self._refresh()

	def _refresh(self, select: int | None = None):
		"""Fill the list of installed modules, selecting the module in slot
		select, else the one nearest it."""
		#: The slot of each module in the list, in order.
		self._listed = sorted(firmware.installed())
		items = [f"{MODULES[slot].name} ({MODULES[slot].fileName})" for slot in self._listed]
		# Translators: Shown in the list of installed DECtalk USB speech modules when there are none.
		self._modulesList.Set(items or [_("None")])
		index = 0
		if select is not None:
			index = sum(1 for slot in self._listed if slot < select)
			index = min(index, max(len(self._listed) - 1, 0))
		self._modulesList.SetSelection(index)
		self._removeButton.Enable(bool(self._listed))

	def onPanelActivated(self):
		# Modules may have been added since the panel was built.
		self._refresh()
		super().onPanelActivated()

	def _onAdd(self, evt):
		slots = firmwareUi.chooseAndCopy(self)
		if not slots:
			return
		self._added.update(slots)
		self._refresh(select=slots[0])
		# Moving to the list, on the module just added, shows that it is there.
		# (Once the file browser has closed and focus has come back here.)
		wx.CallAfter(self._modulesList.SetFocus)

	def _onRemove(self, evt):
		import synthDriverHandler

		index = self._modulesList.GetSelection()
		if not 0 <= index < len(self._listed):
			return
		slot = self._listed[index]
		module = MODULES[slot]
		synth = synthDriverHandler.getSynth()
		if len(self._listed) == 1 and synth is not None and synth.name == SYNTH_NAME:
			compat.alert(
				_(
					# Translators: Shown when trying to remove the only DECtalk USB speech module while it is speaking.
					"{module} is the only speech module installed, and DECtalk USB (emulated) is "
					"your current synthesizer. Choose another synthesizer before removing it.",
				).format(module=module.name),
				firmwareUi.TITLE,
				self,
			)
			return
		remove = compat.confirm(
			_(
				# Translators: Asks whether to remove a DECtalk USB speech module.
				"Remove {module}? {file} is deleted from the firmware folder. "
				"You can add it again later from the firmware.",
			).format(module=module.name, file=module.fileName),
			firmwareUi.TITLE,
			# Translators: A button that removes a DECtalk USB speech module.
			okLabel=_("&Remove"),
			parent=self,
		)
		if not remove:
			return
		try:
			firmware.remove(slot)
		except OSError as error:
			log.error(f"dtusbemu: removing {module.fileName} failed", exc_info=True)
			compat.alert(
				# Translators: Shown when a DECtalk USB speech module could not be removed.
				_("{module} could not be removed: {error}").format(
					module=module.name,
					error=error.strerror or error,
				),
				firmwareUi.TITLE,
				self,
			)
			return
		self._added.discard(slot)
		self._removed = True
		self._refresh(select=slot)
		# On the list, NVDA reads the module now selected, or that there are none.
		wx.CallAfter(self._modulesList.SetFocus)

	def _onOpenFolder(self, evt):
		path = firmware.folderPath()
		try:
			os.makedirs(path, exist_ok=True)
			os.startfile(path)
		except OSError:
			log.error(f"dtusbemu: cannot open {path}", exc_info=True)

	def onSave(self):
		if self._added or self._removed:
			added = sorted(self._added)
			self._added.clear()
			self._removed = False
			wx.CallAfter(_afterChange, added)


def _afterChange(added: list[int]):
	"""Once the settings dialog has saved: use the modules now installed,
	where added are the ones just copied."""
	if added:
		firmwareUi.afterCopy(added)
		return
	import synthDriverHandler

	synth = synthDriverHandler.getSynth()
	if synth is not None and synth.name == SYNTH_NAME:
		# Restart it, so that its voices are the modules still installed.
		if not synthDriverHandler.setSynth(SYNTH_NAME):
			log.error("dtusbemu: restarting after removing speech modules failed")


class GlobalPlugin(globalPluginHandler.GlobalPlugin):
	def __init__(self):
		super().__init__()
		self._voiceManagerItem = None
		# Secure screens (such as the sign-in screen) must not browse files.
		if globalVars.appArgs.secure:
			return
		if firmware is None:
			log.error("dtusbemu: the synthesizer driver is missing; reinstall the add-on")
			return
		if DECtalkUSBPanel not in NVDASettingsDialog.categoryClasses:
			NVDASettingsDialog.categoryClasses.append(DECtalkUSBPanel)
		try:
			self._voiceManagerItem = gui.mainFrame.sysTrayIcon.toolsMenu.Append(
				wx.ID_ANY,
				# Translators: The item in NVDA's Tools menu that opens the DECtalk USB voice manager,
				# where custom voices are made.
				_("DECtalk USB &voice manager..."),
			)
			gui.mainFrame.sysTrayIcon.Bind(wx.EVT_MENU, self._onVoiceManager, self._voiceManagerItem)
		except Exception:
			log.error("dtusbemu: cannot add the voice manager to the Tools menu", exc_info=True)
		# Each time the add-on is loaded without speech modules (the first time
		# being when NVDA starts just after it was installed), offer to browse
		# for them.
		if not firmware.installed():
			firmwareUi.askLater()

	def _onVoiceManager(self, evt):
		voiceManager.show()

	def terminate(self):
		try:
			NVDASettingsDialog.categoryClasses.remove(DECtalkUSBPanel)
		except ValueError:
			pass
		if self._voiceManagerItem is not None:
			voiceManager.close()
			try:
				gui.mainFrame.sysTrayIcon.toolsMenu.DestroyItem(self._voiceManagerItem)
			except Exception:
				log.debugWarning("dtusbemu: cannot remove the voice manager from the Tools menu", exc_info=True)
			self._voiceManagerItem = None
		super().terminate()

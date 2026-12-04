# DECtalk USB (emulated) for NVDA: the voice manager, in NVDA's Tools menu,
# where custom voices are made, changed, deleted, imported and exported (see
# customVoices).
#
# Each change is saved at once. If DECtalk USB (emulated) is the
# synthesizer, it then reads the voices again, so that NVDA's Voice box and
# settings ring list them as they are: a new voice is switched to, and the
# voice in use, if deleted, gives way to the speaker it was based on.
#
# The editor shows a voice's parameters as they are in one language: the
# Language box's if DECtalk USB (emulated) is the synthesizer, else the one
# saved for it. The speakers' own values are read from that language's
# speech module. Only the parameters the user changes are kept, so what a
# voice does not change stays the speaker's own in every language.

from __future__ import annotations

import os

import addonHandler
import gui
import wx
from gui import guiHelper
from logHandler import log
from wx.lib import scrolledpanel

from . import DEFAULT_SPEAKER, MODULES, SPEAKERS, SYNTH_NAME, US_ENGLISH, compat, customVoices, firmware
from .customVoices import GROUPS, PARAMETERS, CustomVoice
from .firmwareUi import TITLE

addonHandler.initTranslation()

#: The voice manager, while it is open.
_manager = None


def show():
	"""Open the voice manager, or bring it to the front if it is open."""
	global _manager
	if _manager is not None:
		_manager.Raise()
		return
	found = _language()
	if found is None:
		compat.alert(
			# Translators: Shown when the DECtalk USB voice manager is opened while no speech
			# modules are installed.
			_(
				"No DECtalk USB speech modules are installed. Add them in the DECtalk USB "
				"category of NVDA's settings first.",
			),
			TITLE,
		)
		return
	slot, path = found
	definitions = customVoices.speakerDefinitions(path, slot)
	if definitions is None:
		log.error(f"dtusbemu: the speakers' own voice parameters cannot be read from {path}")
		compat.alert(
			# Translators: Shown when the DECtalk USB voice manager cannot read the speakers'
			# own voice parameters from a speech module.
			_(
				"The voices could not be read from the {module} speech module, {file}. "
				"It may not be from firmware 2.13.",
			).format(module=MODULES[slot].name, file=MODULES[slot].fileName),
			TITLE,
		)
		return
	gui.mainFrame.prePopup()
	try:
		_manager = VoiceManager(gui.mainFrame, slot, definitions)
		_manager.Show()
	finally:
		gui.mainFrame.postPopup()


def close():
	"""Close the voice manager if it is open (the add-on is being unloaded)."""
	global _manager
	manager, _manager = _manager, None
	if manager is not None:
		try:
			manager.Destroy()
		except RuntimeError:
			pass  # already gone


def _synth():
	"""DECtalk USB (emulated), if it is NVDA's synthesizer; else None."""
	import synthDriverHandler

	synth = synthDriverHandler.getSynth()
	return synth if synth is not None and synth.name == SYNTH_NAME else None


def _language() -> tuple[int, str] | None:
	"""The slot and file of the speech module to show voices as in, or None
	if none is installed."""
	installed = firmware.installed()
	if not installed:
		return None
	slots = {module.id: slot for slot, module in MODULES.items()}
	synth = _synth()
	if synth is not None:
		slot = slots.get(synth.dtulanguage)
	else:
		try:
			import config

			slot = slots.get(config.conf["speech"][SYNTH_NAME]["dtulanguage"])
		except Exception:
			slot = None  # never used, or no language saved
	if slot not in installed:
		slot = US_ENGLISH if US_ENGLISH in installed else min(installed)
	return slot, installed[slot]


def _uniqueName(name: str, taken: set) -> str:
	"""name, or name (2), name (3)... if it is taken (taken holding names
	casefolded)."""
	candidate = name
	number = 2
	while candidate.casefold() in taken:
		suffix = f" ({number})"
		candidate = name[: customVoices.MAX_NAME - len(suffix)] + suffix
		number += 1
	return candidate


def _fileName(name: str) -> str:
	"""name, as the name of a file."""
	cleaned = "".join("_" if c in '<>:"/\\|?*' or ord(c) < 32 else c for c in name).strip(" .")
	return cleaned or "voice"


class VoiceManager(wx.Dialog):
	def __init__(self, parent, slot: int, definitions: dict[str, dict[str, int]]):
		# Translators: Title of the DECtalk USB voice manager, where custom voices are made.
		super().__init__(parent, title=_("DECtalk USB voice manager"))
		self._slot = slot
		self._definitions = definitions
		self._voices = customVoices.load()
		mainSizer = wx.BoxSizer(wx.VERTICAL)
		sHelper = guiHelper.BoxSizerHelper(self, orientation=wx.VERTICAL)
		self._list = sHelper.addLabeledControl(
			# Translators: The list of custom voices in the DECtalk USB voice manager.
			_("Custom &voices:"),
			wx.ListBox,
			choices=[],
		)
		self._list.SetMinSize((self.GetCharWidth() * 50, self.GetCharHeight() * 12))
		self._list.Bind(wx.EVT_LISTBOX_DCLICK, self._onEdit)

		buttons = guiHelper.ButtonHelper(wx.HORIZONTAL)
		# Translators: A button in the DECtalk USB voice manager that makes a new custom voice.
		newButton = buttons.addButton(self, label=_("&New..."))
		newButton.Bind(wx.EVT_BUTTON, self._onNew)
		# Translators: A button in the DECtalk USB voice manager that changes the voice selected.
		self._editButton = buttons.addButton(self, label=_("&Edit..."))
		self._editButton.Bind(wx.EVT_BUTTON, self._onEdit)
		# Translators: A button in the DECtalk USB voice manager that deletes the voice selected.
		self._deleteButton = buttons.addButton(self, label=_("&Delete"))
		self._deleteButton.Bind(wx.EVT_BUTTON, self._onDelete)
		# Translators: A button in the DECtalk USB voice manager that adds voices from .dtv files.
		importButton = buttons.addButton(self, label=_("&Import..."))
		importButton.Bind(wx.EVT_BUTTON, self._onImport)
		# Translators: A button in the DECtalk USB voice manager that saves the voice selected
		# to a .dtv file.
		self._exportButton = buttons.addButton(self, label=_("E&xport..."))
		self._exportButton.Bind(wx.EVT_BUTTON, self._onExport)
		sHelper.addItem(buttons)

		sHelper.addDialogDismissButtons(self.CreateButtonSizer(wx.CLOSE))
		self.SetEscapeId(wx.ID_CLOSE)
		self.Bind(wx.EVT_BUTTON, lambda evt: self.Close(), id=wx.ID_CLOSE)
		self.Bind(wx.EVT_CLOSE, self._onClose)
		mainSizer.Add(sHelper.sizer, border=guiHelper.BORDER_FOR_DIALOGS, flag=wx.ALL | wx.EXPAND, proportion=1)
		self.SetSizer(mainSizer)
		mainSizer.Fit(self)
		self.CentreOnScreen()
		self._refresh()
		self._list.SetFocus()

	def _onClose(self, evt):
		global _manager
		if _manager is self:
			_manager = None
		self.Destroy()

	def _refresh(self, select: str | None = None):
		"""List the voices, by name, selecting the one with ID select, else the first."""
		self._voices.sort(key=lambda v: v.name.casefold())
		items = [
			# Translators: A custom voice in the DECtalk USB voice manager: its name, and the
			# speaker it is based on.
			_("{name}, based on {speaker}").format(name=v.name, speaker=SPEAKERS[v.base].name)
			for v in self._voices
		]
		# Translators: Shown in the DECtalk USB voice manager's list when there are no custom voices.
		self._list.Set(items or [_("None")])
		index = next((i for i, v in enumerate(self._voices) if v.id == select), 0)
		self._list.SetSelection(index)
		for button in (self._editButton, self._deleteButton, self._exportButton):
			button.Enable(bool(self._voices))

	def _selected(self) -> CustomVoice | None:
		index = self._list.GetSelection()
		if self._voices and 0 <= index < len(self._voices):
			return self._voices[index]
		return None

	def _takenNames(self, exceptId: str | None = None) -> set:
		"""The names a voice may not have, casefolded: the speakers' and the
		other custom voices'."""
		names = {s.name.casefold() for s in SPEAKERS.values()}
		names.update(v.name.casefold() for v in self._voices if v.id != exceptId)
		return names

	def _save(self, voices) -> bool:
		try:
			customVoices.save(voices)
		except OSError as error:
			log.error("dtusbemu: saving the custom voices failed", exc_info=True)
			compat.alert(
				# Translators: Shown when the DECtalk USB custom voices could not be saved.
				_("The custom voices could not be saved: {error}").format(error=error.strerror or error),
				TITLE,
				self,
			)
			return False
		self._voices = list(voices)
		return True

	def _afterChange(self, switchTo: str | None = None):
		"""Let DECtalk USB (emulated), if it is the synthesizer, use the voices
		as saved, switching to the voice with ID switchTo if given."""
		synth = _synth()
		if synth is None:
			return
		import synthDriverHandler

		try:
			synth.reloadCustomVoices()
			# As when a voice is chosen in NVDA's settings ring: the ring lists the
			# voices again, the voice dictionary follows the voice, and the settings
			# are saved.
			synthDriverHandler.changeVoice(synth, switchTo)
			synth.saveSettings()
		except Exception:
			log.error("dtusbemu: the synthesizer could not take the changed voices", exc_info=True)

	def _edit(self, title: str, name: str, base: str, params, exceptId: str | None = None):
		"""Show the voice editor; (name, base, params) on OK, else None."""
		editor = VoiceEditor(
			self,
			title,
			name,
			base,
			params,
			self._definitions,
			self._slot,
			self._takenNames(exceptId),
			self._test,
		)
		try:
			if compat.showModal(editor) != wx.ID_OK:
				return None
			return editor.voiceName, editor.base, editor.params
		finally:
			editor.Destroy()

	def _onNew(self, evt):
		# A new voice starts as the speaker in use, or the one the voice in use is based on.
		synth = _synth()
		voice = synth.voice if synth is not None else DEFAULT_SPEAKER
		base = voice if voice in SPEAKERS else next((v.base for v in self._voices if v.id == voice), DEFAULT_SPEAKER)
		# Translators: Title of the DECtalk USB voice editor, making a new voice.
		result = self._edit(_("New voice"), "", base, ())
		if result is None:
			return
		name, base, params = result
		voice = CustomVoice(customVoices.newId({v.id for v in self._voices}), name, base, params)
		if self._save(self._voices + [voice]):
			self._refresh(select=voice.id)
			self._afterChange(switchTo=voice.id)

	def _onEdit(self, evt):
		voice = self._selected()
		if voice is None:
			return
		# Translators: Title of the DECtalk USB voice editor, changing a voice.
		result = self._edit(_("Edit voice"), voice.name, voice.base, voice.params, exceptId=voice.id)
		if result is None:
			return
		name, base, params = result
		changed = voice._replace(name=name, base=base, params=params)
		if self._save([changed if v.id == voice.id else v for v in self._voices]):
			self._refresh(select=voice.id)
			self._afterChange()

	def _onDelete(self, evt):
		voice = self._selected()
		if voice is None:
			return
		if not compat.confirm(
			# Translators: Asks whether to delete a custom voice in the DECtalk USB voice manager.
			_("Delete the voice {name}?").format(name=voice.name),
			TITLE,
			# Translators: A button that deletes a custom voice in the DECtalk USB voice manager.
			okLabel=_("&Delete"),
			parent=self,
		):
			return
		index = self._voices.index(voice)
		remaining = [v for v in self._voices if v.id != voice.id]
		if not self._save(remaining):
			return
		self._refresh(select=remaining[min(index, len(remaining) - 1)].id if remaining else None)
		self._afterChange()
		self._list.SetFocus()

	def _onImport(self, evt):
		dialog = wx.FileDialog(
			self,
			# Translators: Title of the file browser for importing DECtalk voices.
			_("Import DECtalk voices"),
			wildcard=_dtvWildcard(),
			style=wx.FD_OPEN | wx.FD_FILE_MUST_EXIST | wx.FD_MULTIPLE,
		)
		try:
			if compat.showModal(dialog) != wx.ID_OK:
				return
			paths = dialog.GetPaths()
		finally:
			dialog.Destroy()
		voices = list(self._voices)
		imported = []
		failed = []
		for path in paths:
			try:
				name, base, params = customVoices.readDtv(path)
			except (OSError, ValueError):
				log.debugWarning(f"dtusbemu: {path} is not a voice that can be imported", exc_info=True)
				failed.append(os.path.basename(path))
				continue
			own = self._definitions[base]
			values = dict(own)
			values.update(params)
			taken = {s.name.casefold() for s in SPEAKERS.values()} | {v.name.casefold() for v in voices}
			voice = CustomVoice(
				customVoices.newId({v.id for v in voices}),
				_uniqueName(name, taken),
				base,
				customVoices.changes(values, own),
			)
			voices.append(voice)
			imported.append(voice)
		if imported and self._save(voices):
			self._refresh(select=imported[-1].id)
			self._afterChange()
		if failed:
			compat.alert(
				# Translators: Shown when files chosen for import into the DECtalk USB voice
				# manager are not DECtalk voices.
				_("These files are not DECtalk voices: {files}").format(files=", ".join(failed)),
				TITLE,
				self,
			)

	def _onExport(self, evt):
		voice = self._selected()
		if voice is None:
			return
		dialog = wx.FileDialog(
			self,
			# Translators: Title of the file browser for exporting a DECtalk voice.
			_("Export the voice {name}").format(name=voice.name),
			defaultFile=_fileName(voice.name) + ".dtv",
			wildcard=_dtvWildcard(),
			style=wx.FD_SAVE | wx.FD_OVERWRITE_PROMPT,
		)
		try:
			if compat.showModal(dialog) != wx.ID_OK:
				return
			path = dialog.GetPath()
		finally:
			dialog.Destroy()
		if not os.path.splitext(path)[1]:
			path += ".dtv"
		try:
			customVoices.writeDtv(path, voice.name, voice.base, voice.values(self._definitions[voice.base]))
		except OSError as error:
			log.error(f"dtusbemu: exporting to {path} failed", exc_info=True)
			compat.alert(
				# Translators: Shown when a DECtalk voice could not be exported.
				_("The voice could not be exported: {error}").format(error=error.strerror or error),
				TITLE,
				self,
			)

	def _test(self, editor, base: str, params):
		"""The editor's Test button: speak a sample in the voice being made."""
		synth = _synth()
		if synth is None:
			compat.alert(
				# Translators: Shown when the DECtalk USB voice editor's Test button is pressed while
				# another synthesizer is in use.
				_("A voice can be tested when DECtalk USB (emulated) is NVDA's synthesizer."),
				TITLE,
				editor,
			)
			return
		import speech

		speech.cancelSpeech()
		synth.testVoice(
			base,
			params,
			# Translators: What the DECtalk USB voice editor's Test button says, in the voice being made.
			_("Hello. This is how this voice sounds. The quick brown fox jumps over the lazy dog."),
		)


def _dtvWildcard() -> str:
	return (
		# Translators: A file type in the file browsers for importing and exporting DECtalk voices.
		_("DECtalk voices (*.dtv)")
		+ "|*.dtv|"
		# Translators: A file type in a file browser.
		+ _("All files (*.*)")
		+ "|*.*"
	)


class VoiceEditor(wx.Dialog):
	"""A custom voice's name, base speaker and parameters. On OK, voiceName,
	base and params are the voice's (params as customVoices.clean gives them)."""

	def __init__(
		self,
		parent,
		title: str,
		name: str,
		base: str,
		params,
		definitions: dict[str, dict[str, int]],
		slot: int,
		takenNames: set,
		test,
	):
		super().__init__(parent, title=title, style=wx.DEFAULT_DIALOG_STYLE | wx.RESIZE_BORDER)
		self._definitions = definitions
		self._base = base
		#: What the voice changed before, kept where it stays as it was.
		self._kept = dict(params)
		self._takenNames = takenNames
		self._test = test
		self._speakers = list(SPEAKERS)
		self.voiceName = name
		self.base = base
		self.params = tuple(params)
		values = dict(definitions[base])
		values.update(params)

		mainSizer = wx.BoxSizer(wx.VERTICAL)
		sHelper = guiHelper.BoxSizerHelper(self, orientation=wx.VERTICAL)
		# Translators: The name of a custom voice in the DECtalk USB voice editor.
		self._nameEdit = sHelper.addLabeledControl(_("&Name:"), wx.TextCtrl, value=name)
		self._nameEdit.SetMaxLength(customVoices.MAX_NAME)
		self._baseChoice = sHelper.addLabeledControl(
			# Translators: The DECtalk speaker a custom voice is made from, in the DECtalk USB voice editor.
			_("&Based on:"),
			wx.Choice,
			choices=[SPEAKERS[s].name for s in self._speakers],
		)
		self._baseChoice.SetSelection(self._speakers.index(base))
		self._baseChoice.Bind(wx.EVT_CHOICE, self._onBase)
		note = sHelper.addItem(
			wx.StaticText(
				self,
				label=_(
					# Translators: An explanation in the DECtalk USB voice editor.
					"Values are shown as they are in {language}. What you leave as it is stays the "
					"speaker's own in every language: US English has its own versions of the "
					"speakers, and the other languages share theirs.",
				).format(language=MODULES[slot].name),
			),
		)
		note.Wrap(self.GetCharWidth() * 80)

		panel = scrolledpanel.ScrolledPanel(self)
		columns = wx.BoxSizer(wx.HORIZONTAL)
		self._controls = {}
		for column in ((customVoices.PITCH, customVoices.QUALITY), (customVoices.FORMANTS, customVoices.GAINS)):
			columnSizer = wx.BoxSizer(wx.VERTICAL)
			for group in column:
				groupSizer = wx.StaticBoxSizer(wx.VERTICAL, panel, label=GROUPS[group])
				groupBox = groupSizer.GetStaticBox()
				groupHelper = guiHelper.BoxSizerHelper(groupBox, sizer=groupSizer)
				for parameter in PARAMETERS:
					if parameter.group != group:
						continue
					if parameter.name == "sx":
						control = groupHelper.addLabeledControl(
							parameter.label,
							wx.Choice,
							# Translators: The choices of a DECtalk voice's sex in the DECtalk USB voice editor.
							choices=[_("Male"), _("Female")],
						)
					else:
						control = groupHelper.addLabeledControl(
							parameter.label,
							wx.SpinCtrl,
							min=parameter.minimum,
							max=parameter.maximum,
							initial=values[parameter.name],
						)
					self._controls[parameter.name] = control
				columnSizer.Add(groupSizer, flag=wx.EXPAND)
				columnSizer.AddSpacer(guiHelper.SPACE_BETWEEN_VERTICAL_DIALOG_ITEMS)
			columns.Add(columnSizer, flag=wx.RIGHT, border=guiHelper.BORDER_FOR_DIALOGS)
		self._setValues(values)
		panel.SetSizer(columns)
		panel.SetupScrolling(scroll_x=False)
		# All of it if it fits in most of the screen; else it scrolls.
		best = columns.GetMinSize()
		height = min(best.height, int(wx.GetClientDisplayRect().height * 0.6))
		panel.SetMinSize((best.width + wx.SystemSettings.GetMetric(wx.SYS_VSCROLL_X), height))
		sHelper.addItem(panel, proportion=1)

		buttons = guiHelper.ButtonHelper(wx.HORIZONTAL)
		# Translators: A button in the DECtalk USB voice editor that speaks a sample in the voice being made.
		testButton = buttons.addButton(self, label=_("&Test"))
		testButton.Bind(wx.EVT_BUTTON, self._onTest)
		# Translators: A button in the DECtalk USB voice editor that sets every parameter back to
		# the base speaker's own value.
		resetButton = buttons.addButton(self, label=_("&Reset to the speaker's own"))
		resetButton.Bind(wx.EVT_BUTTON, self._onReset)
		sHelper.addItem(buttons)
		sHelper.addDialogDismissButtons(self.CreateButtonSizer(wx.OK | wx.CANCEL))
		self.Bind(wx.EVT_BUTTON, self._onOk, id=wx.ID_OK)
		mainSizer.Add(sHelper.sizer, border=guiHelper.BORDER_FOR_DIALOGS, flag=wx.ALL | wx.EXPAND, proportion=1)
		self.SetSizer(mainSizer)
		mainSizer.Fit(self)
		self.CentreOnScreen()
		self._nameEdit.SetFocus()

	def _values(self) -> dict[str, int]:
		values = {}
		for parameter in PARAMETERS:
			control = self._controls[parameter.name]
			if parameter.name == "sx":
				values["sx"] = 1 if control.GetSelection() == 0 else 0  # male is 1
			else:
				values[parameter.name] = control.GetValue()
		return values

	def _setValues(self, values: dict[str, int]):
		for parameter in PARAMETERS:
			control = self._controls[parameter.name]
			if parameter.name == "sx":
				control.SetSelection(0 if values["sx"] else 1)
			else:
				control.SetValue(values[parameter.name])

	def _changes(self):
		return customVoices.changes(self._values(), self._definitions[self._base], self._kept)

	def _onBase(self, evt):
		"""Another base speaker: what was the old one's own becomes the new
		one's own, and what the user changed stays."""
		base = self._speakers[self._baseChoice.GetSelection()]
		if base == self._base:
			return
		oldOwn = self._definitions[self._base]
		newOwn = self._definitions[base]
		self._setValues({n: newOwn[n] if v == oldOwn[n] else v for n, v in self._values().items()})
		self._base = base

	def _onReset(self, evt):
		self._setValues(self._definitions[self._base])
		self._kept = {}

	def _onTest(self, evt):
		self._test(self, self._base, self._changes())

	def _onOk(self, evt):
		name = customVoices.cleanName(self._nameEdit.GetValue())
		if not name:
			# Translators: Shown when OK is pressed in the DECtalk USB voice editor without a name.
			problem = _("Type a name for the voice.")
		elif name.casefold() in self._takenNames:
			# Translators: Shown when a custom voice is given the name of another voice.
			problem = _("There is already a voice called {name}. Choose another name.").format(name=name)
		else:
			problem = None
		if problem is not None:
			compat.alert(problem, TITLE, self)
			self._nameEdit.SetFocus()
			self._nameEdit.SelectAll()
			return
		self.voiceName = name
		self.base = self._base
		self.params = self._changes()
		evt.Skip()  # closes the dialog with OK

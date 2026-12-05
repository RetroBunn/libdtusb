"""Test the DECtalk USB (emulated) NVDA add-on outside NVDA.

The driver runs against stand-ins for NVDA's modules (fakenvda.py) and a
player that plays ten times faster than real time, with the real emulator
and firmware. Usage:

    python nvda/tests/test_addon.py [--dll PATH] [--firmware FOLDER]

The firmware folder (default: $DTUSB_FIRMWARE) must hold the six DTU*.BIN
speech modules. Everything the driver played is written to
played.wav in the test folder, to listen to.
"""

import argparse
import importlib
import importlib.util
import json
import math
import os
import re
import shutil
import sys
import tempfile
import threading
import time
import types
import zipfile
import wave

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ADDON = os.path.join(os.path.dirname(HERE), "addon")
ROOT = os.path.dirname(os.path.dirname(HERE))
SR = 11025

results = []


def check(name, ok, detail=""):
	results.append(ok)
	print(f"{'ok' if ok else 'FAIL'}: {name}{f' ({detail})' if detail else ''}", flush=True)
	return ok


class Recorder:
	"""Index and done notifications, with how much had been played at each."""

	def __init__(self, handler, player):
		self.player = player
		self.events = []
		self.cond = threading.Condition()
		handler.synthIndexReached.register(self.onIndex)
		handler.synthDoneSpeaking.register(self.onDone)

	def onIndex(self, synth, index):
		with self.cond:
			self.events.append(("index", index, len(self.player.played)))
			self.cond.notify_all()

	def onDone(self, synth):
		with self.cond:
			self.events.append(("done", None, len(self.player.played)))
			self.cond.notify_all()

	def clear(self):
		with self.cond:
			self.events.clear()

	def indexes(self):
		return [e[1] for e in self.events if e[0] == "index"]

	def dones(self):
		return sum(1 for e in self.events if e[0] == "done")

	def waitFor(self, predicate, timeout=30):
		deadline = time.time() + timeout
		with self.cond:
			while not predicate():
				left = deadline - time.time()
				if left <= 0:
					return False
				self.cond.wait(left)
		return True


def samples(data):
	return np.frombuffer(bytes(data), dtype="<i2").astype(float)


def speechSpan(x, threshold=64):
	loud = np.flatnonzero(np.abs(x) > threshold)
	return (loud[0], loud[-1]) if len(loud) else (0, 0)


def speechSeconds(x):
	first, last = speechSpan(x)
	return (last - first) / SR


def rms(x):
	first, last = speechSpan(x)
	segment = x[first : last + 1]
	return math.sqrt(float(np.mean(segment**2))) if len(segment) else 0.0


def medianPitch(x):
	frame = int(0.04 * SR)
	found = []
	for start in range(0, len(x) - frame, frame // 2):
		f = x[start : start + frame] - x[start : start + frame].mean()
		if np.sqrt(np.mean(f**2)) < 600:
			continue
		ac = np.correlate(f, f, "full")[frame - 1 :]
		lag = 18 + int(np.argmax(ac[18:220]))
		if ac[lag] > 0.5 * ac[0]:
			found.append(SR / lag)
	return float(np.median(found)) if found else 0.0


def hasBeep(x):
	"""A pure tone near 1 kHz lasting at least 25 ms."""
	window = int(0.025 * SR)
	for start in range(0, len(x) - window, window // 2):
		w = x[start : start + window] * np.hanning(window)
		if np.max(np.abs(w)) < 500:
			continue
		spectrum = np.abs(np.fft.rfft(w)) ** 2
		k = int(np.argmax(spectrum))
		freq = k * SR / window
		if 900 < freq < 1100 and spectrum[max(0, k - 2) : k + 3].sum() > 0.9 * spectrum.sum():
			return True
	return False


def checkCompat():
	"""compat.py, as an NVDA older than 2025.1 and as a newer one have it: the
	audio device setting, and the dialogs, with stand-ins for wx and gui shaped
	like NVDA 2019.3's and 2025.1's."""
	compat = importlib.import_module("synthDrivers._dtusbemu.compat")
	buildVersion = sys.modules["buildVersion"]
	devices = {}
	for version in ((2019, 3), (2024, 4), (2025, 1), (2026, 3)):
		buildVersion.version_year, buildVersion.version_major = version
		devices[version] = compat.outputDevice()
	buildVersion.version_year, buildVersion.version_major = 2026, 3
	check(
		"the audio device comes from speech before 2025.1 and from audio after",
		devices == {(2019, 3): "device name", (2024, 4): "device name", (2025, 1): "device ID", (2026, 3): "device ID"},
		str(devices),
	)

	wx = types.ModuleType("wx")
	wx.OK, wx.YES, wx.NO, wx.YES_NO, wx.ICON_QUESTION, wx.ICON_INFORMATION, wx.ID_OK = 4, 2, 8, 10, 0x400, 0x800, 5100
	events = []
	answers = []

	class Frame:
		def prePopup(self):
			events.append("prePopup")

		def postPopup(self):
			events.append("postPopup")

	gui = types.ModuleType("gui")  # NVDA 2019.3's: no gui.message
	gui.mainFrame = Frame()
	gui.isInMessageBox = False

	def messageBox(message, caption, style, parent=None):
		events.append(("messageBox", style))
		return answers.pop(0)

	gui.messageBox = messageBox

	class FileDialog:
		def GetParent(self):
			return None

		def ShowModal(self):
			events.append("ShowModal")
			return wx.ID_OK

	saved = {name: sys.modules.get(name) for name in ("wx", "gui", "gui.message")}
	sys.modules["wx"], sys.modules["gui"] = wx, gui
	sys.modules.pop("gui.message", None)
	try:
		answers[:] = [wx.YES, wx.NO, wx.YES, wx.OK]
		yes, no = compat.askYesNo("Browse?", "t"), compat.askYesNo("Browse?", "t")
		confirmed = compat.confirm("Use it now?", "t", okLabel="&Use it now", cancelLabel="&Later")
		compat.alert("Copied.", "t")
		check(
			"before 2025.1, questions are Windows message boxes with Yes and No, and messages have OK",
			(yes, no, confirmed) == (True, False, True)
			and [e for e in events if isinstance(e, tuple)]
			== [("messageBox", wx.YES_NO | wx.ICON_QUESTION)] * 3 + [("messageBox", wx.OK | wx.ICON_INFORMATION)],
			str(events),
		)
		events.clear()
		check(
			"and a file browser is shown between NVDA's prePopup and postPopup",
			compat.showModal(FileDialog()) == wx.ID_OK and events == ["prePopup", "ShowModal", "postPopup"],
			str(events),
		)
		gui.isInMessageBox = True
		open_ = compat.isMessageBoxOpen()
		gui.isInMessageBox = False
		check("an open message box is seen in gui.isInMessageBox", open_ and not compat.isMessageBoxOpen())
		check("a settings panel's description is 544 wide", compat.panelDescriptionWidth() == 544)
		check(
			"NVDA's configuration folder is appArgs.configPath",
			compat.configDir() == sys.modules["globalVars"].appArgs.configPath,
		)
		sys.modules["NVDAState"] = types.SimpleNamespace(WritePaths=types.SimpleNamespace(configDir="C:\\later"))
		try:
			check("and NVDAState.WritePaths.configDir where NVDA has it", compat.configDir() == "C:\\later")
		finally:
			del sys.modules["NVDAState"]

		# NVDA 2025.1 and later: gui.message.MessageDialog.
		message = types.ModuleType("gui.message")
		message.ReturnCode = types.SimpleNamespace(OK=1, CANCEL=2, YES=3, NO=4)
		message.DefaultButtonSet = types.SimpleNamespace(YES_NO="yes/no")
		made = []

		class MessageDialog:
			def __init__(self, parent, text, caption, buttons=None):
				self.buttons, self.fallback = buttons, None
				made.append(self)

			def setFallbackAction(self, code):
				self.fallback = code

			def ShowModal(self):
				return message.ReturnCode.YES

			@classmethod
			def confirm(cls, text, caption, parent=None, okLabel=None, cancelLabel=None):
				events.append(("confirm", okLabel, cancelLabel))
				return message.ReturnCode.CANCEL

			@classmethod
			def alert(cls, text, caption, parent=None):
				events.append("alert")

		message.MessageDialog = MessageDialog
		message.displayDialogAsModal = lambda dialog: events.append("displayDialogAsModal") or wx.ID_OK
		message.isModalMessageBoxActive = lambda: True
		sys.modules["gui.message"] = gui.message = message
		events.clear()
		yes = compat.askYesNo("Browse?", "t")
		later = compat.confirm("Use it now?", "t", okLabel="&Use it now", cancelLabel="&Later")
		compat.alert("Copied.", "t")
		shown = compat.showModal(FileDialog())
		check(
			"from 2025.1, MessageDialog: Yes and No with Escape meaning No, labelled buttons, and NVDA's own modal display",
			yes is True and made[0].buttons == "yes/no" and made[0].fallback == message.ReturnCode.NO
			and later is False and events[:2] == [("confirm", "&Use it now", "&Later"), "alert"]
			and shown == wx.ID_OK and "displayDialogAsModal" in events and compat.isMessageBoxOpen(),
			str(events),
		)
	finally:
		for name, module in saved.items():
			if module is None:
				sys.modules.pop(name, None)
			else:
				sys.modules[name] = module


def checkCustomVoiceModel(customVoices, speakers, firmwareFolder, configPath, log):
	"""customVoices without the driver: its parameters against the firmware,
	the speakers' own values read from it, the voices file and .dtv files."""
	modules = ["DTUUSENG.BIN", "DTUUKENG.BIN", "DTUCSPAN.BIN", "DTULSPAN.BIN", "DTUFRNCH.BIN", "DTUGERMN.BIN"]
	limits = {p.name: (p.minimum, p.maximum) for p in customVoices.PARAMETERS}
	differing = []
	for name in modules:
		with open(os.path.join(firmwareFolder, name), "rb") as f:
			if customVoices.firmwareLimits(f.read()) != limits:
				differing.append(name)
	check("the voice parameters' limits are the firmware's own, in all six modules", not differing, str(differing))
	check(
		"there are 30, none of them one the unit ignores (bf, the HLSyn ones) or does not know (lo)",
		len(limits) == 30 and not {"bf", "ago", "agvo", "aguo", "chink", "oq", "lo", "save"} & set(limits),
	)

	us = customVoices.speakerDefinitions(os.path.join(firmwareFolder, "DTUUSENG.BIN"), 1)
	paul = us and us["paul"]
	check(
		"the speakers' own values are read from the module's speaker table (Paul: male, 122 Hz, head size 100, f4 3300, loudness 70)",
		us is not None
		and list(us) == list(speakers)
		and (paul["sx"], paul["ap"], paul["hs"], paul["f4"], paul["g5"]) == (1, 122, 100, 3300, 70),
		str(paul),
	)
	check("a value outside what [:dv] takes is given at its limit (Ursula's hat rise: 1 Hz, so 2)", us["ursula"]["hr"] == 2)
	french = customVoices.speakerDefinitions(os.path.join(firmwareFolder, "DTUFRNCH.BIN"), 5)
	check(
		"the other modules share another table (Kit: 285 Hz and 120% in French and German)",
		french is not None
		and (french["kit"]["ap"], french["kit"]["pr"]) == (285, 120)
		and french == customVoices.speakerDefinitions(os.path.join(firmwareFolder, "DTUGERMN.BIN"), 6),
	)
	check(
		"a module read as another language's is not taken for that language's table",
		customVoices.speakerDefinitions(os.path.join(firmwareFolder, "DTUFRNCH.BIN"), 1) is None,
	)

	cleaned = customVoices.clean({"hs": 300, "lo": 50, "bf": 30, "ago": 100, "zz": 5, "AP": "140", "pr": 99.6, "sx": True, "ri": "x"})
	check(
		"a voice keeps only parameters the unit knows, under their [:dv] names, within their limits, in order",
		cleaned == (("ap", 140), ("pr", 100), ("hs", 145), ("g5", 50)),
		str(cleaned),
	)
	check(
		"and they are sent in one [:dv]",
		customVoices.dvCommand(cleaned) == b"[:dv ap 140 pr 100 hs 145 g5 50]" and customVoices.dvCommand(()) == b"",
	)
	check("a voice keeps what differs from its speaker's own", customVoices.changes(dict(paul, hs=115), paul) == (("hs", 115),))
	check(
		"and what it kept before and still has, though that is the speaker's own in the language shown",
		customVoices.changes(dict(paul), paul, kept={"ap": 122, "hs": 120}) == (("ap", 122),),
	)

	path = customVoices.filePath()
	check(
		"the voices are kept in NVDA's configuration folder, and there are none at first",
		os.path.dirname(path) == configPath and not os.path.exists(path) and customVoices.load() == [],
	)
	voices = [
		customVoices.CustomVoice("custom-0000000a", "Deep Paul", "paul", (("ap", 100), ("hs", 115))),
		customVoices.CustomVoice("custom-0000000b", "Caf\u00e9 Kit", "kit", ()),
	]
	customVoices.save(voices)
	check("saved and loaded, voices are as they were, a name with an accent too", customVoices.load() == voices)
	with open(path, "w", encoding="utf-8") as f:
		json.dump(
			{
				"voices": [
					{"id": "custom-1", "name": "  Spaced   out  ", "base": "Huge Harry", "params": {"hs": 120, "bf": 20}},
					{"id": "custom-2", "name": "", "base": "paul"},
					{"id": "custom-3", "name": "No speaker", "base": "chris"},
					{"name": "No ID", "base": "paul"},
					"not a voice",
					{"id": "custom-1", "name": "The same ID", "base": "paul"},
				],
			},
			f,
		)
	loaded = customVoices.load()
	check(
		"a voice the file does not describe fully is left out, and a speaker may be named as DEC named it",
		loaded == [customVoices.CustomVoice("custom-1", "Spaced out", "harry", (("hs", 120),))],
		str(loaded),
	)
	with open(path, "w", encoding="utf-8") as f:
		f.write("{not JSON")
	check(
		"a file that cannot be read is set aside, so that saving does not overwrite it",
		customVoices.load() == []
		and not os.path.exists(path)
		and os.path.exists(os.path.join(configPath, "dtusbemu-voices.damaged.json")),
	)
	# Expected: the damaged file is logged as an error.
	log.records[:] = [r for r in log.records if "cannot be read" not in r[1]]

	dtv = os.path.join(configPath, "Deep Paul.dtv")
	customVoices.writeDtv(dtv, "Deep Paul", "paul", dict(paul, ap=100, hs=115))
	with open(dtv, encoding="utf-8") as f:
		data = json.load(f)
	check(
		"a voice is exported as a .dtv file with every parameter",
		(data["format"], data["version"], data["name"], data["base"], len(data["params"]), data["params"]["hs"])
		== ("dectalk-voice", 1, "Deep Paul", "paul", 30, 115),
		str(data)[:200],
	)
	check("and imported as it was", customVoices.readDtv(dtv) == ("Deep Paul", "paul", dict(paul, ap=100, hs=115)))
	other = os.path.join(configPath, "From elsewhere.dtv")
	with open(other, "w", encoding="utf-8") as f:
		json.dump({"format": "dectalk-voice", "version": 1, "base": "Huge Harry", "params": {"ap": 90, "lo": 60, "bf": 10}}, f)
	check(
		"a .dtv file may name its speaker as DEC did, give only some parameters, lo for g5, and no name",
		customVoices.readDtv(other) == ("From elsewhere", "harry", {"ap": 90, "g5": 60}),
		str(customVoices.readDtv(other)),
	)
	check(
		"or name its speaker by voice command",
		(customVoices.speakerId("np"), customVoices.speakerId("[:nh]"), customVoices.speakerId("val")) == ("paul", "harry", None),
	)
	notVoices = []
	for number, content in enumerate(('{"format": "something else", "params": {}}', '{"name": "No params"}', "not JSON", "[]")):
		notVoice = os.path.join(configPath, f"not{number}.dtv")
		with open(notVoice, "w", encoding="utf-8") as f:
			f.write(content)
		try:
			customVoices.readDtv(notVoice)
		except ValueError:
			notVoices.append(True)
	check("files that are not .dtv voices are turned away", notVoices == [True] * 4)


def main():
	parser = argparse.ArgumentParser()
	parser.add_argument("--dll", default=os.path.join(ROOT, "build", "cmake", "dtusb.dll"))
	parser.add_argument("--firmware", default=os.environ.get("DTUSB_FIRMWARE"))
	args = parser.parse_args()
	if not args.firmware:
		parser.error("give the folder with the speech modules: --firmware FOLDER, or set DTUSB_FIRMWARE")

	work = os.path.join(tempfile.gettempdir(), "dtusbemu-test")
	shutil.rmtree(work, ignore_errors=True)
	addonCopy = os.path.join(work, "addon")
	shutil.copytree(ADDON, addonCopy, ignore=shutil.ignore_patterns("__pycache__"))
	shutil.copy(args.dll, os.path.join(addonCopy, "synthDrivers", "_dtusbemu", "dtusb.dll"))
	configPath = os.path.join(work, "config")
	os.makedirs(configPath)

	sys.path.insert(0, HERE)
	import fakenvda

	log = fakenvda.install(configPath, os.path.join(addonCopy, "synthDrivers"))
	import synthDriverHandler
	from speech.commands import (
		BreakCommand,
		CharacterModeCommand,
		IndexCommand,
		LangChangeCommand,
		PitchCommand,
	)

	firmware = importlib.import_module("synthDrivers._dtusbemu.firmware")
	firmwareUi = importlib.import_module("synthDrivers._dtusbemu.firmwareUi")
	asked = []
	firmwareUi.askLater = lambda chosen=False: asked.append(chosen)
	driver = importlib.import_module("synthDrivers.dtusbemu")

	unit = importlib.import_module("synthDrivers._dtusbemu.unit")
	check(
		"a 64-bit NVDA loads dtusb.dll (a 32-bit one, NVDA 2025 and earlier, loads dtusb32.dll)",
		os.path.basename(unit.DLL_PATH) == ("dtusb.dll" if sys.maxsize > 2**32 else "dtusb32.dll"),
		unit.DLL_PATH,
	)

	# --- firmware handling
	names =["DTUUSENG.BIN", "DTUUKENG.BIN", "DTUCSPAN.BIN", "DTULSPAN.BIN", "DTUFRNCH.BIN", "DTUGERMN.BIN"]
	slots = [firmware.identify(os.path.join(args.firmware, n)) for n in names]
	check("each speech module is recognised by its contents", slots == [1, 2, 3, 4, 5, 6], str(slots))
	# The rest of the firmware update package, where it is there, and any other file.
	otherFiles = [os.path.join(args.firmware, n) for n in ("DTUEE26.IIC", "DTUFLASH.EXE")]
	otherFiles = [p for p in otherFiles if os.path.isfile(p)] + [os.path.join(ROOT, "README.md")]
	others = [firmware.identify(p) for p in otherFiles]
	check("other files are not taken for modules", others == [None] * len(otherFiles), str(others))
	check("nothing is installed in a new add-on", firmware.installed() == {})

	try:
		driver.SynthDriver()
		check("without modules the driver refuses to start", False)
	except RuntimeError:
		check("without modules the driver refuses to start and asks for them", asked == [True])

	download = os.path.join(work, "download")
	os.makedirs(download)
	renamed = os.path.join(download, "french.bin")
	shutil.copy(os.path.join(args.firmware, "DTUFRNCH.BIN"), renamed)
	other = otherFiles[0]
	copied, rejected, wrong = firmware.copyFiles([other, renamed])
	check(
		"one chosen module is installed alone, even renamed, and other files are turned away",
		copied == [5] and rejected == [other] and not wrong and sorted(firmware.installed()) == [5],
		f"{copied} {rejected} {wrong}",
	)
	copied, rejected, wrong = firmware.copyFiles([os.path.join(args.firmware, n) for n in names])
	installed = firmware.installed()
	check("choosing all six installs all six", copied == [1, 2, 3, 4, 5, 6] and not rejected and sorted(installed) == copied)
	firmwareFolder = os.path.join(addonCopy, "synthDrivers", "firmware")
	check(
		"they are kept in the add-on, in synthDrivers/firmware",
		all(os.path.dirname(p) == firmwareFolder for p in installed.values()),
	)
	check("choosing the installed files themselves works", firmware.copyFiles(list(installed.values())) == (copied, [], []))

	# --- the firmware update package, dtufirm_v213.zip
	packageFiles = {
		n: open(os.path.join(args.firmware, n), "rb").read()
		for n in names + ["README.TXT", "FILES.TXT", "VERS.H", "DTUFLASH.EXE", "DTUEE26.IIC"]
		if os.path.isfile(os.path.join(args.firmware, n))
	}

	def makeZip(name: str, files: dict) -> str:
		path = os.path.join(download, name)
		with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
			for entry, data in files.items():
				z.writestr(entry, data)
		return path

	for slot in range(1, 7):
		firmware.remove(slot)
	repacked = makeZip("firmware 2.13.zip", packageFiles)
	copied, rejected, wrong = firmware.copyFiles([repacked])
	installed = firmware.installed()
	check(
		"the firmware update package installs all six, whatever it is called and however it was zipped",
		copied == [1, 2, 3, 4, 5, 6] and not rejected and not wrong and sorted(installed) == copied
		and all(open(installed[s], "rb").read() == packageFiles[names[s - 1]] for s in copied),
		f"{copied} {rejected} {wrong}",
	)
	inFolder = makeZip("in a folder.zip", {"dtufirm_v213/" + n: d for n, d in packageFiles.items()})
	check("and with its files in a folder inside the zip", firmware.packageModules(inFolder) is not None)
	original = os.path.join(ROOT, firmware.PACKAGE_NAME)
	if os.path.isfile(original):
		check(f"{firmware.PACKAGE_NAME} itself is the package", firmware.packageModules(original) is not None)

	altered = dict(packageFiles)
	german = bytearray(altered["DTUGERMN.BIN"])
	german[len(german) // 2] ^= 1
	altered["DTUGERMN.BIN"] = bytes(german)
	notText = os.path.join(download, "not a zip.zip")
	with open(notText, "w") as f:
		f.write("not a zip")
	wrongOnes = [
		makeZip("damaged.zip", altered),
		makeZip("english only.zip", {"DTUUSENG.BIN": packageFiles["DTUUSENG.BIN"]}),
		makeZip("no modules.zip", {"README.TXT": b"readme"}),
		notText,
	]
	before = {s: open(p, "rb").read() for s, p in firmware.installed().items()}
	copied, rejected, wrong = firmware.copyFiles(wrongOnes)
	check(
		"a damaged package, one without all six, one without modules, and a file that is not a zip "
		"are each turned away as the wrong firmware, and nothing installed changes",
		copied == [] and rejected == [] and wrong == wrongOnes
		and {s: open(p, "rb").read() for s, p in firmware.installed().items()} == before,
		f"{copied} {rejected} {[os.path.basename(p) for p in wrong]}",
	)
	import pkgutil

	listed = [name for _, name, _ in pkgutil.iter_modules([os.path.join(addonCopy, "synthDrivers")])]
	check(
		"NVDA does not take the firmware folder for a synthesizer (as it lists them)",
		"firmware" not in listed and "dtusbemu" in listed,
		str(listed),
	)

	# An update: NVDA unpacks the new version beside the installed one, and
	# runs its installTasks.onInstall there.
	spec = importlib.util.spec_from_file_location("installTasks", os.path.join(addonCopy, "installTasks.py"))
	installTasks = importlib.util.module_from_spec(spec)
	spec.loader.exec_module(installTasks)
	addonsDir = os.path.join(work, "addons")
	oldFirmware = os.path.join(addonsDir, "dtusbemu", "synthDrivers", "firmware")
	os.makedirs(oldFirmware)
	for name in ("DTUUSENG.BIN", "DTUGERMN.BIN"):
		shutil.copy(os.path.join(args.firmware, name), oldFirmware)
	pending = os.path.join(addonsDir, "dtusbemu.pendingInstall")
	os.makedirs(os.path.join(pending, "synthDrivers"))
	carried = installTasks.carryFirmwareOver(pending)
	check(
		"an update keeps the speech modules: the new version gets copies of them",
		carried == ["DTUGERMN.BIN", "DTUUSENG.BIN"]
		and sorted(os.listdir(os.path.join(pending, "synthDrivers", "firmware"))) == carried,
		str(carried),
	)
	check(
		"and a first install, with no version before it, has none to copy",
		installTasks.carryFirmwareOver(os.path.join(work, "elsewhere", "dtusbemu.pendingInstall")) == []
		and installTasks.carryFirmwareOver(os.path.join(addonsDir, "dtusbemu")) == [],
	)

	customVoices = importlib.import_module("synthDrivers._dtusbemu.customVoices")
	speakers = importlib.import_module("synthDrivers._dtusbemu").SPEAKERS
	checkCustomVoiceModel(customVoices, speakers, args.firmware, configPath, log)
	os.remove(os.path.join(configPath, "dtusbemu-voices.damaged.json"))

	# --- the driver
	started = time.time()
	synth = driver.SynthDriver()
	check("the driver starts", True, f"{time.time() - started:.2f} s")
	player = synth._player
	check(
		"its player is on the device NVDA 2025.1 and later keep in audio",
		player.outputDevice == "device ID",
		repr(player.outputDevice),
	)
	recorder = Recorder(synthDriverHandler, player)
	settingIds = [s.id for s in synth.supportedSettings]
	check(
		"its settings: a Language box, then voice, rate, pitch, inflection, volume, and its own three",
		settingIds
		== ["dtulanguage", "voice", "rate", "pitch", "inflection", "volume", "outputFilter", "classicVoices", "embeddedCommands"],
		str(settingIds),
	)
	languageSetting = synth.supportedSettings[0]
	check(
		"the Language box has NVDA's own label, and is in the settings ring",
		(languageSetting.displayNameWithAccelerator, languageSetting.displayName, languageSetting.availableInSettingsRing)
		== ("&Language", "Language", True),
	)
	languages = synth.availableDtulanguages
	check(
		"one language per module, with its name and code",
		[(lang, languages[lang].displayName, languages[lang].language) for lang in languages]
		== [
			("useng", "US English", "en_US"),
			("ukeng", "UK English", "en_GB"),
			("cspan", "Castilian Spanish", "es_ES"),
			("lspan", "Latin American Spanish", "es_419"),
			("frnch", "French", "fr_FR"),
			("germn", "German", "de_DE"),
		],
	)
	check(
		"the voices are the DECtalk speakers, without Val and Chris",
		list(synth.availableVoices) == ["paul", "betty", "harry", "frank", "dennis", "kit", "ursula", "rita", "wendy"],
		str(list(synth.availableVoices)),
	)
	voiceNames = [v.displayName for v in synth.availableVoices.values()]
	check(
		"named as DEC named them",
		voiceNames
		== [
			"Perfect Paul",
			"Beautiful Betty",
			"Huge Harry",
			"Frail Frank",
			"Doctor Dennis",
			"Kit the Kid",
			"Uppity Ursula",
			"Rough Rita",
			"Whispering Wendy",
		],
		str(voiceNames),
	)
	try:
		synth.voice = "chris"
		refused = False
	except ValueError:
		refused = True
	check("a saved Val or Chris voice is refused, so NVDA keeps the speaker", refused and synth.voice == "paul")
	check(
		"it starts on US English, Paul, 180 words per minute",
		(synth.dtulanguage, synth.voice, synth.rate, synth.language) == ("useng", "paul", 20, "en_US"),
	)
	check(
		"pitch and inflection start at Paul's own: 122 Hz of 50 to 350, and 100% of 0 to 250",
		(synth.pitch, synth.inflection) == (24, 40),
		f"{synth.pitch}, {synth.inflection}",
	)
	check("embedded commands are off at first", synth.embeddedCommands is False)
	# What NVDA's initSettings does on a first load.
	for setting in settingIds:
		setattr(synth, setting, getattr(synth, setting))
	# NVDA's pitch commands are relative to the configured pitch.
	fakenvda.PROSODY_DEFAULTS["pitch"] = synth.pitch

	def say(sequence, done=1, timeout=30):
		recorder.clear()
		start = len(player.played)
		synth.speak(sequence)
		ok = recorder.waitFor(lambda: recorder.dones() >= done, timeout)
		time.sleep(0.05)
		return ok, samples(player.played[start:]), start

	ok, audio, start = say(["One two three.", IndexCommand(1), " Four five six seven eight nine ten.", IndexCommand(2)])
	check("speech ends with done speaking", ok and recorder.dones() == 1)
	check("both indexes are reported, in order", recorder.indexes() == [1, 2], str(recorder.events))
	positions = {e[1]: e[2] - start for e in recorder.events if e[0] == "index"}
	total = len(audio) * 2
	check(
		"each index is reported when the audio reaches it",
		0.15 * total < positions.get(1, 0) < 0.6 * total and positions.get(2, 0) >= 0.95 * total,
		f"{positions} of {total} bytes",
	)
	first, last = speechSpan(audio)
	check("no long silence is played after the speech", (len(audio) - last) / SR < 0.1, f"{(len(audio) - last) / SR:.3f} s")
	reference = speechSeconds(audio)
	baseRms = rms(audio)
	basePitch = medianPitch(audio)

	# cancel in the middle
	recorder.clear()
	synth.speak(["This is a long sentence that will be interrupted long before it reaches its end, or so we hope.", IndexCommand(10)])
	time.sleep(0.15)
	synth.cancel()
	cancelledAt = len(player.played)
	ok, audio, start = say(["New words.", IndexCommand(11)])
	check("after a cancel, new speech is spoken", ok and recorder.indexes() == [11], str(recorder.events))
	time.sleep(0.3)
	check("the cancelled speech reports nothing more", 10 not in recorder.indexes())
	check("the new speech is not delayed by the cancelled speech", speechSpan(audio)[0] / SR < 0.2)

	# command injection through the text
	ok, audio, _ = say(["One two three.[:rate 600] Four\x03 five six seven eight nine ten.[:index mark 99]", IndexCommand(12)])
	check("brackets and control characters in text are not commands", ok and recorder.indexes() == [12], str(recorder.events))
	# The bracketed words are spoken as text, so this takes longer; at 600
	# words per minute it would have taken about a third of the time.
	check("so the rate did not change", speechSeconds(audio) > reference, f"{speechSeconds(audio):.2f} s against {reference:.2f} s")

	# settings
	synth.volume = 50
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(13)])
	level = 20 * math.log10(rms(audio) / baseRms)
	check("volume 50 is 6 dB down", abs(level + 6) < 1.5, f"{level:.1f} dB")
	synth.volume = 100
	synth.rate = 60
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(14)])
	check("a higher rate speaks faster", speechSeconds(audio) < 0.75 * reference, f"{speechSeconds(audio):.2f} s against {reference:.2f} s")
	synth.rate = 20
	synth.pitch = 41  # 173 Hz
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(15)])
	ratio = medianPitch(audio) / basePitch
	check("pitch 41, 173 Hz, is about half an octave above Paul's 122", 1.25 < ratio < 1.6, f"x{ratio:.2f}")
	synth.pitch = 24
	check("and back at 24 it is Paul's own again", synth._averagePitch is None)

	# The classic voices, by what reaches the unit: a running unit never says
	# a thing exactly the same way twice. (The SAPI test hears the difference.)
	check("the classic voices are on, as when the unit starts", synth.classicVoices is True)
	sent = []
	unitWrite = synth._unit.write
	synth._unit.write = lambda data: (sent.append(bytes(data)), unitWrite(data))[1]
	synth.classicVoices = False
	ok, audio, _ = say(["One two three.", IndexCommand(16)])
	check("turned off, [:mode reading off] goes before the next utterance", ok and b"[:mode reading off]" in b"".join(sent))
	sent.clear()
	synth.classicVoices = True
	ok, audio, _ = say(["One two three.", IndexCommand(17)])
	check("and turned on again, [:mode reading on]", ok and b"[:mode reading on]" in b"".join(sent))

	# Voices, and the pitch and inflection sliders, by what reaches the unit.
	def sentFor(sequence, index):
		sent.clear()
		ok = say(sequence + [IndexCommand(index)])[0]
		return ok, b"".join(sent)

	synth.voice = "betty"
	ok, data = sentFor(["One two three."], 70)
	check(
		"choosing a voice moves the sliders to its own (Betty, 208 Hz and 120%), and no [:dv] changes it",
		ok and (synth.pitch, synth.inflection) == (53, 48) and b"[:nb]" in data and b"[:dv" not in data,
		f"{synth.pitch}, {synth.inflection}: {data[:90]!r}",
	)
	synth.pitch = 0
	synth.inflection = 100
	ok, data = sentFor(["One two three."], 71)
	check("the sliders reach the unit's lowest pitch and widest range", ok and b"[:dv ap 50 pr 250]" in data, repr(data[:110]))
	synth.pitch = 100
	synth.inflection = 0
	ok, data = sentFor(["One two three."], 72)
	check("and its highest pitch, and a monotone", ok and b"[:dv ap 350 pr 0]" in data, repr(data[:110]))
	synth.pitch = 53
	synth.inflection = 48
	check("back at 53 and 48, the sliders are Betty's own again", (synth._averagePitch, synth._pitchRange) == (None, None))
	synth.voice = "kit"
	usKit = (synth.pitch, synth.inflection)
	synth.dtulanguage = "frnch"
	check(
		"at a voice's own, the sliders follow it into another language (Kit: 296 Hz and 180% in US English, 285 and 120 in French)",
		usKit == (82, 72) and (synth.pitch, synth.inflection) == (78, 48),
		f"{usKit}, then {(synth.pitch, synth.inflection)}",
	)
	synth.pitch = 60  # 230 Hz
	synth.dtulanguage = "useng"
	ok, data = sentFor(["One two three."], 73)
	check(
		"a pitch moved away from the voice's own stays where it is in another language",
		ok and synth.pitch == 60 and b"[:dv ap 230]" in data,
		repr(data[:110]),
	)
	synth.voice = "paul"
	ok, data = sentFor(
		[CharacterModeCommand(True), "a", PitchCommand(offset=30), "B", PitchCommand(), "c", CharacterModeCommand(False)],
		74,
	)
	check(
		"a capital is raised on the slider's scale (24 + 30 is 212 Hz), and back to Paul's own exactly",
		ok and b"[:dv ap 212]" in data and b"[:dv ap 122]" in data,
		repr(data),
	)

	# Custom voices (the voice manager's), by what reaches the unit.
	deep = customVoices.CustomVoice("custom-00000001", "Deep Harry", "harry", (("ap", 100), ("hs", 120)))
	customVoices.save([deep])
	synth.reloadCustomVoices()
	voiceIds = list(synth.availableVoices)
	check(
		"a custom voice is listed after the speakers once the voice manager has saved it",
		voiceIds[:9] == list(speakers) and voiceIds[9:] == [deep.id] and synth.availableVoices[deep.id].displayName == "Deep Harry",
		str(voiceIds),
	)
	synth.voice = deep.id
	ok, data = sentFor(["One two three."], 75)
	check(
		"chosen, it is its speaker with its changes, and the sliders go to its own (100 Hz is 17; Harry's 80% is 32)",
		ok and b"[:nh][:dv ap 100 hs 120][:rate" in data and (synth.pitch, synth.inflection) == (17, 32),
		f"{synth.pitch}, {synth.inflection}: {data[:120]!r}",
	)
	synth.pitch = 40  # 170 Hz
	ok, data = sentFor(["One two three."], 76)
	check("a slider moved from its own adds its [:dv] after the voice's", ok and b"[:nh][:dv ap 100 hs 120][:dv ap 170]" in data, repr(data[:140]))
	synth.dtulanguage = "frnch"
	ok, data = sentFor(["Un deux trois."], 77)
	check(
		"in another language it is the same voice, over that language's Harry (90%, so 36)",
		ok and b"[:nh][:dv ap 100 hs 120][:dv ap 170]" in data and synth.inflection == 36 and synth._unit.language() == 5,
		f"{synth.inflection}: {data[:140]!r}",
	)
	synth.dtulanguage = "useng"
	customVoices.save([deep._replace(name="Deeper Harry")])
	synth.reloadCustomVoices()
	check(
		"renamed in the voice manager, it stays in use as it was, sliders and all",
		synth.voice == deep.id and synth.pitch == 40 and synth.availableVoices[deep.id].displayName == "Deeper Harry",
	)
	customVoices.save([deep._replace(params=(("hs", 130),))])
	synth.reloadCustomVoices()
	ok, data = sentFor(["One two three."], 78)
	check(
		"changed, it is used as it now is, with the sliders at its own (Harry's 89 Hz is 13)",
		ok and b"[:nh][:dv hs 130][:rate" in data and synth.pitch == 13,
		f"{synth.pitch}: {data[:120]!r}",
	)
	ok, data = sentFor(
		[CharacterModeCommand(True), "a", PitchCommand(offset=30), "B", PitchCommand(), "c", CharacterModeCommand(False)],
		79,
	)
	check("a capital comes back to its own pitch exactly", ok and b"[:dv ap 89]" in data, repr(data))

	# The voice editor's Test button.
	sent.clear()
	recorder.clear()
	start = len(player.played)
	synth.testVoice("betty", {"hs": 90, "zz": 3}, "Testing, one two three.")
	deadline = time.time() + 10
	heard = len(player.played)
	while time.time() < deadline:
		time.sleep(0.3)
		if len(player.played) == heard and heard > start:
			break
		heard = len(player.played)
	data = b"".join(sent)
	check(
		"the voice editor's Test speaks in the voice being made, and NVDA is not told it ended",
		b"[:nb][:dv hs 90][:rate" in data and b"Testing, one two three." in data and b"zz" not in data
		and len(player.played) - start > SR and recorder.dones() == 0,
		f"{(len(player.played) - start) / 2 / SR:.2f} s; {recorder.events}; {data[:120]!r}",
	)
	ok, data = sentFor(["One two three."], 82)
	check("and the next speech is in the voice in use again", ok and b"[:nh][:dv hs 130]" in data, repr(data[:120]))

	customVoices.save([])
	synth.reloadCustomVoices()
	check(
		"deleted while in use, it gives way to the speaker it was based on",
		synth.voice == "harry" and list(synth.availableVoices) == list(speakers),
	)
	try:
		synth.voice = deep.id
		refused = False
	except ValueError:
		refused = True
	check("and a configuration that still names it keeps the voice in use", refused and synth.voice == "harry")
	synth.voice = "paul"

	# Long text goes to the unit a clause at a time, one piece ahead of the one
	# being spoken, so that a slow PC keeps up (see PACE_BASE).
	paragraph = (
		b"It was the best of times, it was the worst of times, it was the age of wisdom, "
		b"it was the age of foolishness, it was the epoch of belief. Short, very. And so on."
	)
	pieces = driver._clauses(paragraph)
	check(
		"long text is cut after clause punctuation, short clauses joined, and nothing is lost",
		b"".join(pieces) == paragraph
		and len(pieces) > 2
		and all(p.endswith((b", ", b". ")) and len(p) >= driver.MIN_PIECE for p in pieces[:-1]),
		str(pieces),
	)
	bracketed = b"y" * 45 + b"[hx'ehlow, wer'ld], then more."
	check(
		"never inside a [:command] or [phonemes]",
		driver._clauses(bracketed) == [b"y" * 45 + b"[hx'ehlow, wer'ld], ", b"then more."],
		str(driver._clauses(bracketed)),
	)
	check("and short text stays whole", driver._clauses(b"Paste. Control plus V.") == [b"Paste. Control plus V."])
	writes = []
	synth._unit.write = lambda data: (writes.append((bytes(data), len(player.played))), unitWrite(data))[1]
	longText = (
		"It was the best of times, it was the worst of times, it was the age of wisdom, it was the age of "
		"foolishness, it was the epoch of belief, it was the epoch of incredulity, it was the season of Light."
	)
	ok, audio, _ = say([longText, IndexCommand(83)], timeout=60)
	synth._unit.write = lambda data: (sent.append(bytes(data)), unitWrite(data))[1]
	speechWrites = [(d, p) for d, p in writes if b"was the" in d]
	marks = [int(m) for d, _ in speechWrites for m in re.findall(rb"\[:index mark (\d+)\]", d)]
	written = re.sub(rb"\[:index mark \d+\]", b"", b"".join(d for d, _ in writes))
	check(
		"long text goes to the unit in pieces, each ending with a private mark",
		ok
		and len(speechWrites) >= 4
		and longText.encode() in written
		and [m for m in marks if m != 83] and all(31000 <= m < 32000 for m in marks if m != 83),
		f"{len(speechWrites)} pieces, marks {marks}",
	)
	check(
		"the first two go at once, the rest once speech has started",
		speechWrites[0][1] == speechWrites[1][1] and speechWrites[-1][1] > speechWrites[0][1],
		str([p for _, p in speechWrites]),
	)
	check("and NVDA hears only its own index mark", recorder.indexes() == [83], str(recorder.events))

	# A run starts playing once the preroll is made.
	worker = synth._worker
	firstFeed = []
	playerFeed = player.feed

	def feedNoting(data, size=None, onDone=None):
		if not firstFeed:
			firstFeed.append(synth._unit.position())
		return playerFeed(data, size, onDone=onDone)

	before = synth._unit.position()
	player.feed = feedNoting
	ok, audio, _ = say(["One two three.", IndexCommand(84)])
	del player.feed
	check(
		"a run of speech starts playing once 120 ms of it are made",
		ok and firstFeed and firstFeed[0] - before >= driver.PREROLL_START,
		f"{(firstFeed[0] - before) * 1000 // SR if firstFeed else None} ms",
	)
	render = synth._unit.render
	synth._unit.render = lambda frames: (time.sleep(0.07), render(frames))[1]
	ok, audio, _ = say(["One two three four five.", IndexCommand(85)], timeout=60)
	del synth._unit.render
	grown = worker.preroll
	check(
		"falling behind real time makes it hold back more from then on, up to half a second, and says so in the log",
		ok
		and driver.PREROLL_START < grown <= driver.PREROLL_MAX
		and any("behind real time" in r[1] for r in log.records),
		f"{grown * 1000 // SR} ms",
	)
	worker.preroll = driver.PREROLL_START

	# Embedded commands, which also show that only NVDA's index marks are reported.
	synth.embeddedCommands = True
	ok, audio, _ = say(["One two three.[:rate 600] Four\x03 five six seven eight nine ten.[:index mark 77]", IndexCommand(80)])
	check(
		"with embedded commands, a command in the text takes effect, and control characters still do not",
		ok and speechSeconds(audio) < 0.8 * reference and recorder.indexes() == [80],
		f"{speechSeconds(audio):.2f} s against {reference:.2f} s; {recorder.events}",
	)
	check("an index mark in the text is not reported as NVDA's", 77 not in recorder.indexes())
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(81)])
	check(
		"and the next speech is back at the configured rate",
		ok and abs(speechSeconds(audio) - reference) < 0.15 * reference,
		f"{speechSeconds(audio):.2f} s against {reference:.2f} s",
	)
	# What NVDA sends for [aa<1000,15>] with < and > set to be sent always, at
	# its default punctuation level: their names, then the symbols.
	sent.clear()
	ok, audio, _ = say(["[aa less<1000,15 greater>]", IndexCommand(86)])
	data = b"".join(sent)
	check(
		"inside brackets, NVDA's spoken names of symbols are taken out: the unit gets [aa<1000,15>] and sings a second of it, "
		"rather than saying \"command error in phoneme\" (1.85 s)",
		ok and b"[aa<1000,15>]" in data and 0.85 < speechSeconds(audio) < 1.3,
		f"{speechSeconds(audio):.2f} s; {data[-70:]!r}",
	)
	sent.clear()
	ok, audio, _ = say(["Is a less< b? [aa right bracket]", IndexCommand(87)])
	data = b"".join(sent)
	check(
		"outside brackets the names stay; inside, a bracket's own name goes too",
		ok and b"Is a less< b? " in data and b"[aa]" in data,
		repr(data[-70:]),
	)
	synth.embeddedCommands = False
	del synth._unit.write

	# Settings saved by an earlier build: the language was the voice, the
	# speaker the variant, and pitch and inflection were relative, 50 being
	# the speaker's own.
	old = {"voice": "germn", "variant": "betty", "pitch": 50, "inflection": 50, "rate": 30}
	check(
		"an earlier build's settings move: the language to the Language box, the speaker to Voice",
		driver._migrateSettings(old)
		and old == {"voice": "betty", "variant": "betty", "dtulanguage": "germn", "pitch": 53, "inflection": 44, "rate": 30},
		str(old),
	)
	old = {"voice": "useng", "variant": "paul", "pitch": 75, "inflection": 25}
	driver._migrateSettings(old)
	check(
		"an old pitch half an octave up is the same pitch on the new scale (173 Hz, 41), and so is the range (50%, 20)",
		(old["voice"], old["pitch"], old["inflection"]) == ("paul", 41, 20),
		str(old),
	)
	current = {"voice": "betty", "dtulanguage": "germn", "pitch": 53}
	check("settings already in this build's form are left alone", not driver._migrateSettings(current) and current["pitch"] == 53)
	config = sys.modules["config"]
	config.conf["speech"][synth.name] = {"voice": "ukeng", "variant": "harry", "pitch": 50, "inflection": 50, "rate": 20}
	synth.loadSettings()
	check(
		"loading them gives the same language and speaker, at the speaker's own pitch and range",
		(synth.dtulanguage, synth.voice, synth._averagePitch, synth._pitchRange) == ("ukeng", "harry", None, None),
		f"{synth.dtulanguage}, {synth.voice}, {synth._averagePitch}, {synth._pitchRange}",
	)
	del config.conf["speech"][synth.name]
	synth.dtulanguage = "useng"
	synth.voice = "paul"

	# languages
	ok, audio, _ = say([LangChangeCommand("fr-FR"), "Bonjour tout le monde.", IndexCommand(20)])
	check("a language change switches module", ok and recorder.indexes() == [20] and synth._unit.language() == 5, str(recorder.events))
	check("the new module beeps, as the real unit does", hasBeep(audio))
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(21)])
	check("the next utterance is back in US English", ok and synth._unit.language() == 1)
	check("without the US module's spoken greeting", abs(speechSeconds(audio) - reference) < 0.15 * reference, f"{speechSeconds(audio):.2f} s against {reference:.2f} s")
	check("and with its settings restored", abs(medianPitch(audio) / basePitch - 1) < 0.1)
	synth.dtulanguage = "ukeng"
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(22)])
	check("choosing another language switches module", ok and synth._unit.language() == 2 and synth.language == "en_GB")
	synth.dtulanguage = "useng"

	# a cancel while a module is starting
	recorder.clear()
	synth.speak([LangChangeCommand("de"), "Guten Tag, dies ist ein langer Satz auf Deutsch.", IndexCommand(30)])
	time.sleep(0.01)
	synth.cancel()
	ok, audio, _ = say([LangChangeCommand("de"), "Hallo.", IndexCommand(31)])
	check("a cancel during a module switch leaves the unit working", ok and recorder.indexes() == [31] and synth._unit.language() == 6, str(recorder.events))

	# spelling, capital pitch, breaks
	ok, audio, _ = say([CharacterModeCommand(True), "a", PitchCommand(offset=30), "B", PitchCommand(), "c", CharacterModeCommand(False), IndexCommand(40)])
	check("spelling with a raised capital is spoken", ok and recorder.indexes() == [40])
	recorder.clear()
	synth.speak([CharacterModeCommand(True), "abcdefghijklmnopqrstuvwxyz", CharacterModeCommand(False), IndexCommand(41)])
	time.sleep(0.1)
	synth.cancel()
	ok, audio, _ = say(["cat", IndexCommand(42)])
	plain = say(["cat", IndexCommand(43)])[1]
	check("spelling cut off by a cancel does not carry over", abs(speechSeconds(audio) - speechSeconds(plain)) < 0.05, f"{speechSeconds(audio):.2f} s against {speechSeconds(plain):.2f} s")
	ok, audio, _ = say(["Hello", BreakCommand(800), "world", IndexCommand(44)])
	gapless = say(["Hello world", IndexCommand(45)])[1]
	check("a break adds its silence", 0.6 < speechSeconds(audio) - speechSeconds(gapless) < 1.0, f"{speechSeconds(audio) - speechSeconds(gapless):.2f} s")

	# pause
	recorder.clear()
	synth.speak(["One two three. Four five six seven eight nine ten.", IndexCommand(50)])
	time.sleep(0.1)
	synth.pause(True)
	time.sleep(0.05)
	before = len(player.played)
	time.sleep(0.3)
	held = len(player.played) - before
	synth.pause(False)
	ok = recorder.waitFor(lambda: recorder.dones() >= 1)
	check("pause holds the speech and resume finishes it", held <= 512 and ok and recorder.indexes() == [50], f"{held} bytes while paused")

	with wave.open(os.path.join(work, "played.wav"), "wb") as w:
		w.setnchannels(1)
		w.setsampwidth(2)
		w.setframerate(SR)
		w.writeframes(bytes(player.played))

	# removing a module (the settings panel's Remove button)
	firmware.remove(6)
	check("a module can be removed while the unit is running", sorted(firmware.installed()) == [1, 2, 3, 4, 5])
	ok, audio, _ = say([LangChangeCommand("de"), "Hallo.", IndexCommand(60)])
	check("the running unit keeps it until restarted", ok and synth._unit.language() == 6 and recorder.indexes() == [60])

	thread = synth._thread
	synth.terminate()
	check("terminate stops the audio thread", not thread.is_alive() and not synth.saveActionRegistered)
	customVoices.save([deep])
	restarted = driver.SynthDriver()
	check(
		"after a restart it is gone from the languages",
		list(restarted.availableDtulanguages) == ["useng", "ukeng", "cspan", "lspan", "frnch"],
	)
	config.conf["speech"][restarted.name] = {"voice": deep.id, "pitch": 17}
	restarted.loadSettings()
	check(
		"a saved custom voice is there when NVDA starts the synthesizer",
		list(restarted.availableVoices)[9:] == [deep.id] and restarted.voice == deep.id and restarted.pitch == 17,
	)
	del config.conf["speech"][restarted.name]
	restarted.terminate()
	errors = [r for r in log.records if r[0] in ("error", "exception")]
	check("nothing was logged as an error", not errors, str(errors))

	checkCompat()

	failed = results.count(False)
	print(f"{len(results) - failed} ok, {failed} failed; audio in {os.path.join(work, 'played.wav')}")
	sys.exit(1 if failed else 0)


if __name__ == "__main__":
	main()

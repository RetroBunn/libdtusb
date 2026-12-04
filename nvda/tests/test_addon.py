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
import math
import os
import shutil
import sys
import tempfile
import threading
import time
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
	firmwareUi.askLater = lambda: asked.append(True)
	driver = importlib.import_module("synthDrivers.dtusbemu")

	# --- firmware handling
	names = ["DTUUSENG.BIN", "DTUUKENG.BIN", "DTUCSPAN.BIN", "DTULSPAN.BIN", "DTUFRNCH.BIN", "DTUGERMN.BIN"]
	slots = [firmware.identify(os.path.join(args.firmware, n)) for n in names]
	check("each speech module is recognised by its contents", slots == [1, 2, 3, 4, 5, 6], str(slots))
	# The rest of the firmware update package, where it is there, and any other file.
	otherFiles = [os.path.join(args.firmware, n) for n in ("DTUEE26.IIC", "DTUFLASH.EXE")]
	otherFiles = [p for p in otherFiles if os.path.isfile(p)] + [os.path.join(ROOT, "README.md")]
	others = [firmware.identify(p) for p in otherFiles]
	check("other files are not taken for modules", others == [None] * len(otherFiles), str(others))
	check("nothing is installed in a new configuration", firmware.installed() == {})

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
	copied, rejected = firmware.copyFiles([other, renamed])
	check(
		"one chosen module is installed alone, even renamed, and other files are turned away",
		copied == [5] and rejected == [other] and sorted(firmware.installed()) == [5],
		f"{copied} {rejected}",
	)
	copied, rejected = firmware.copyFiles([os.path.join(args.firmware, n) for n in names])
	installed = firmware.installed()
	check("choosing all six installs all six", copied == [1, 2, 3, 4, 5, 6] and not rejected and sorted(installed) == copied)
	check(
		"they are kept in DTUSB in the configuration folder",
		all(os.path.dirname(p) == os.path.join(configPath, "DTUSB") for p in installed.values()),
	)
	check("choosing the installed files themselves works", firmware.copyFiles(list(installed.values())) == (copied, []))

	# --- the driver
	started = time.time()
	synth = driver.SynthDriver()
	check("the driver starts", True, f"{time.time() - started:.2f} s")
	player = synth._player
	recorder = Recorder(synthDriverHandler, player)
	voices = synth.availableVoices
	check(
		"one voice per module, with its language",
		[(v, voices[v].language) for v in voices]
		== [
			("useng", "en_US"),
			("ukeng", "en_GB"),
			("cspan", "es_ES"),
			("lspan", "es_419"),
			("frnch", "fr_FR"),
			("germn", "de_DE"),
		],
	)
	check(
		"the variants are the DECtalk speakers, without Val and Chris",
		list(synth.availableVariants) == ["paul", "betty", "harry", "frank", "dennis", "kit", "ursula", "rita", "wendy"],
		str(list(synth.availableVariants)),
	)
	synth.variant = "chris"
	check("a saved Val or Chris setting leaves the speaker as it was", synth.variant == "paul")
	check("it starts on US English, Paul, 180 words per minute", (synth.voice, synth.variant, synth.rate) == ("useng", "paul", 20))
	# What NVDA's initSettings does on a first load.
	for setting in ("voice", "variant", "rate", "pitch", "inflection", "volume", "outputFilter", "classicVoices"):
		setattr(synth, setting, getattr(synth, setting))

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
	synth.pitch = 75
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(15)])
	ratio = medianPitch(audio) / basePitch
	check("pitch 75 is about half an octave up", 1.25 < ratio < 1.6, f"x{ratio:.2f}")
	synth.pitch = 50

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
	del synth._unit.write

	# languages
	ok, audio, _ = say([LangChangeCommand("fr-FR"), "Bonjour tout le monde.", IndexCommand(20)])
	check("a language change switches module", ok and recorder.indexes() == [20] and synth._unit.language() == 5, str(recorder.events))
	check("the new module beeps, as the real unit does", hasBeep(audio))
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(21)])
	check("the next utterance is back in US English", ok and synth._unit.language() == 1)
	check("without the US module's spoken greeting", abs(speechSeconds(audio) - reference) < 0.15 * reference, f"{speechSeconds(audio):.2f} s against {reference:.2f} s")
	check("and with its settings restored", abs(medianPitch(audio) / basePitch - 1) < 0.1)
	synth.voice = "ukeng"
	ok, audio, _ = say(["One two three. Four five six seven eight nine ten.", IndexCommand(22)])
	check("choosing another voice switches module", ok and synth._unit.language() == 2 and synth.language == "en_GB")
	synth.voice = "useng"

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
	restarted = driver.SynthDriver()
	check("after a restart it is gone from the voices", list(restarted.availableVoices) == ["useng", "ukeng", "cspan", "lspan", "frnch"])
	restarted.terminate()
	errors = [r for r in log.records if r[0] in ("error", "exception")]
	check("nothing was logged as an error", not errors, str(errors))

	failed = results.count(False)
	print(f"{len(results) - failed} ok, {failed} failed; audio in {os.path.join(work, 'played.wav')}")
	sys.exit(1 if failed else 0)


if __name__ == "__main__":
	main()

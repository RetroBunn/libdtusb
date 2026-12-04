"""Stand-ins for the NVDA modules the add-on imports, so the driver can be
tested outside NVDA. Each mirrors the part of the real API the add-on uses
(checked against NVDA's source code).

install(configPath) registers them in sys.modules and makes the add-on's
synthDrivers folder importable as NVDA does (synthDrivers.__path__).
"""

import builtins
import collections
import sys
import threading
import time
import types


def _module(name, **attrs):
	module = types.ModuleType(name)
	module.__dict__.update(attrs)
	sys.modules[name] = module
	return module


class Action:
	"""extensionPoints.Action."""

	def __init__(self):
		self.handlers = []

	def register(self, handler):
		self.handlers.append(handler)

	def unregister(self, handler):
		self.handlers.remove(handler)

	def notify(self, **kwargs):
		for handler in list(self.handlers):
			handler(**kwargs)


class Log:
	def __init__(self):
		self.records = []

	def _add(self, level, msg, *args, **kwargs):
		self.records.append((level, msg % args if args else msg))
		if level in ("error", "exception"):
			print(f"LOG {level}: {self.records[-1][1]}", file=sys.stderr)
			if kwargs.get("exc_info") or level == "exception":
				import traceback

				traceback.print_exc()

	def info(self, msg, *a, **k):
		self._add("info", msg, *a, **k)

	def debug(self, msg, *a, **k):
		self._add("debug", msg, *a, **k)

	def debugWarning(self, msg, *a, **k):
		self._add("debugWarning", msg, *a, **k)

	def warning(self, msg, *a, **k):
		self._add("warning", msg, *a, **k)

	def error(self, msg, *a, **k):
		self._add("error", msg, *a, **k)

	def exception(self, msg="", *a, **k):
		self._add("exception", msg, *a, **k)


class WavePlayer:
	"""nvwave.WavePlayer, playing SPEED times faster than real time.

	As the real one: feed blocks while the buffer is full and calls onDone
	once that chunk has played; stop discards everything queued (no onDone)
	and releases feed, sync and idle; pause holds playback."""

	SPEED = 10.0
	BUFFER_SECONDS = 0.2

	def __init__(self, channels, samplesPerSec, bitsPerSample, outputDevice="", wantDucking=True, purpose=None):
		self.outputDevice = outputDevice
		self.bytesPerSecond = channels * samplesPerSec * bitsPerSample // 8
		self._cond = threading.Condition()
		self._queue = collections.deque()
		self._queuedBytes = 0
		self._playing = False
		self._paused = False
		self._closed = False
		self._epoch = 0
		#: Everything played, in order.
		self.played = bytearray()
		self.feeds = 0
		threading.Thread(target=self._run, daemon=True).start()

	def feed(self, data, size=None, onDone=None):
		data = bytes(data)
		with self._cond:
			epoch = self._epoch
			limit = self.BUFFER_SECONDS * self.bytesPerSecond
			while self._queuedBytes > limit and self._epoch == epoch and not self._closed:
				self._cond.wait(0.05)
			if self._epoch != epoch:
				return
			self._queue.append((data, onDone))
			self._queuedBytes += len(data)
			self.feeds += 1
			self._cond.notify_all()

	def _run(self):
		while True:
			with self._cond:
				while (not self._queue or self._paused) and not self._closed:
					self._cond.wait()
				if self._closed:
					return
				data, onDone = self._queue.popleft()
				self._playing = True
				epoch = self._epoch
			step = 256
			stopped = False
			for offset in range(0, len(data), step):
				with self._cond:
					while self._paused and self._epoch == epoch and not self._closed:
						self._cond.wait(0.05)
					if self._epoch != epoch or self._closed:
						stopped = True
						break
					self.played += data[offset : offset + step]
				time.sleep(min(step, len(data) - offset) / self.bytesPerSecond / self.SPEED)
			with self._cond:
				self._queuedBytes = max(0, self._queuedBytes - len(data))
				self._playing = False
				self._cond.notify_all()
			if not stopped and onDone:
				onDone()

	def sync(self):
		with self._cond:
			epoch = self._epoch
			while (self._queue or self._playing) and self._epoch == epoch and not self._closed:
				self._cond.wait(0.05)

	def idle(self):
		self.sync()

	def stop(self):
		with self._cond:
			self._epoch += 1
			self._queue.clear()
			self._queuedBytes = 0
			self._paused = False
			self._cond.notify_all()

	def pause(self, switch):
		with self._cond:
			self._paused = switch
			self._cond.notify_all()

	def close(self):
		self.stop()
		with self._cond:
			self._closed = True
			self._cond.notify_all()


class _AutoPropertyType(type):
	"""Makes x a property from _get_x / _set_x, as NVDA's AutoPropertyObject does."""

	def __init__(cls, name, bases, namespace):
		super().__init__(name, bases, namespace)
		names = {n[5:] for n in dir(cls) if n.startswith(("_get_", "_set_"))}
		for attr in names:
			getter = getattr(cls, "_get_" + attr, None)
			setter = getattr(cls, "_set_" + attr, None)
			setattr(cls, attr, property(getter, setter))


class _Setting:
	def __init__(self, id, *args, **kwargs):
		self.id = id
		self.args = args
		self.kwargs = kwargs


class VoiceInfo:
	def __init__(self, id, displayName, language=None):
		self.id = id
		self.displayName = displayName
		self.language = language


class SynthDriver(metaclass=_AutoPropertyType):
	name = ""
	description = ""
	supportedSettings = ()
	supportedCommands = frozenset()
	supportedNotifications = frozenset()

	VoiceSetting = classmethod(lambda cls: _Setting("voice"))
	VariantSetting = classmethod(lambda cls: _Setting("variant"))
	RateSetting = classmethod(lambda cls, minStep=1: _Setting("rate"))
	PitchSetting = classmethod(lambda cls, minStep=1: _Setting("pitch"))
	InflectionSetting = classmethod(lambda cls, minStep=1: _Setting("inflection"))
	VolumeSetting = classmethod(lambda cls, minStep=1: _Setting("volume"))

	def __init__(self):
		#: AutoSettings.__init__ registers a config save action; terminate removes it.
		self.saveActionRegistered = True

	def _unregisterConfigSaveAction(self):
		self.saveActionRegistered = False

	def terminate(self):
		self._unregisterConfigSaveAction()

	def _get_availableVoices(self):
		if not hasattr(self, "_availableVoices"):
			self._availableVoices = self._getAvailableVoices()
		return self._availableVoices

	def _get_availableVariants(self):
		if not hasattr(self, "_availableVariants"):
			self._availableVariants = self._getAvailableVariants()
		return self._availableVariants

	def _get_language(self):
		return self.availableVoices[self.voice].language


# speech.commands: the configured values the prosody commands are relative to.
PROSODY_DEFAULTS = {"pitch": 50, "rate": 20, "volume": 100}


class _Command:
	pass


class IndexCommand(_Command):
	def __init__(self, index):
		self.index = index

	def __repr__(self):
		return f"IndexCommand({self.index})"


class CharacterModeCommand(_Command):
	def __init__(self, state):
		self.state = state


class LangChangeCommand(_Command):
	def __init__(self, lang):
		self.lang = lang


class BreakCommand(_Command):
	def __init__(self, time=0):
		self.time = time


class _Prosody(_Command):
	settingName = None

	def __init__(self, offset=0, multiplier=1):
		self._offset = offset
		self._multiplier = multiplier

	@property
	def newValue(self):
		default = PROSODY_DEFAULTS[self.settingName]
		if self._offset:
			return default + self._offset
		return int(default * self._multiplier)


class PitchCommand(_Prosody):
	settingName = "pitch"


class RateCommand(_Prosody):
	settingName = "rate"


class VolumeCommand(_Prosody):
	settingName = "volume"


class PhonemeCommand(_Command):
	def __init__(self, ipa, text=None):
		self.ipa = ipa
		self.text = text


def _normalizeLanguage(lang):
	"""What languageHandler.normalizeLanguage returns: "fr-fr" -> "fr_FR",
	"de" -> "de", private-use tags such as "x-western" -> None."""
	language, *rest = lang.replace("-", "_").split("_")
	language = language.lower()
	if language == "x":
		return None
	if rest:
		rest[0] = rest[0].upper()
	return "_".join([language, *rest])


def install(configPath, synthDriversPath, language="en"):
	builtins._ = lambda text: text
	log = Log()
	_module("logHandler", log=log)
	_module("addonHandler", initTranslation=lambda: None)
	_module("globalVars", appArgs=types.SimpleNamespace(configPath=configPath, secure=False))
	# Where NVDA keeps the audio device: from 2025.1 in audio, as a device ID;
	# before it in speech, as a name. Each has its own here, to tell them apart.
	_module("config", conf={"audio": {"outputDevice": "device ID"}, "speech": {"outputDevice": "device name"}})
	_module("buildVersion", version_year=2026, version_major=3)
	_module("languageHandler", getLanguage=lambda: language, normalizeLanguage=_normalizeLanguage)
	_module("nvwave", WavePlayer=WavePlayer)
	_module("core", postNvdaStartup=Action())
	_module(
		"synthDriverHandler",
		SynthDriver=SynthDriver,
		VoiceInfo=VoiceInfo,
		synthIndexReached=Action(),
		synthDoneSpeaking=Action(),
		getSynth=lambda: None,
		setSynth=lambda name: False,
	)
	_module("autoSettingsUtils")
	_module("autoSettingsUtils.driverSetting", BooleanDriverSetting=_Setting)
	_module("speech")
	_module(
		"speech.commands",
		IndexCommand=IndexCommand,
		CharacterModeCommand=CharacterModeCommand,
		LangChangeCommand=LangChangeCommand,
		BreakCommand=BreakCommand,
		PitchCommand=PitchCommand,
		RateCommand=RateCommand,
		VolumeCommand=VolumeCommand,
		PhonemeCommand=PhonemeCommand,
	)
	synthDrivers = _module("synthDrivers")
	synthDrivers.__path__ = [synthDriversPath]
	return log

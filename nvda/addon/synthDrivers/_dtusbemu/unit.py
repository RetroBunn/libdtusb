# DECtalk USB (emulated) for NVDA: the emulated unit, through libdtusb.
#
# dtusb.dll is libdtusb built as a 64-bit DLL, for NVDA 2026.1 and later, and
# dtusb32.dll the same built as a 32-bit DLL, for NVDA 2019.3 to 2025.4, which
# are 32-bit;
# the one that matches NVDA is loaded. It runs the DECtalk USB's own
# speech-module firmware on an emulated Freescale i.MX1 and returns the audio
# the unit would send to its codec (16-bit mono, 11025 Hz). The host side is
# the unit's serial protocol: DECtalk text and [:commands] in, index replies
# out. See include/dtusb.h in libdtusb.
#
# Threading (from dtusb.h): dtusb_write and dtusb_stop may be called from any
# thread while another thread calls dtusb_render; all other calls must not run
# at the same time as dtusb_render. The driver makes every call except
# setFilter from its one audio thread.

from __future__ import annotations

import ctypes
import os
from ctypes import (
	CFUNCTYPE,
	POINTER,
	Structure,
	byref,
	c_char_p,
	c_int,
	c_int16,
	c_size_t,
	c_uint,
	c_uint64,
	c_void_p,
)

SAMPLE_RATE = 11025

SKIP_GREETING = 0x01
ANALOG_FILTER = 0x02

#: libdtusb for the bitness of NVDA's own Python.
DLL_PATH = os.path.join(
	os.path.dirname(__file__),
	"dtusb.dll" if ctypes.sizeof(c_void_p) == 8 else "dtusb32.dll",
)


class _Options(Structure):
	_fields_ = [
		("flags", c_uint),
		("firmware", c_char_p),
		("language", c_int),
		("settings_file", c_char_p),
	]


IndexCallback = CFUNCTYPE(None, c_void_p, c_int, c_uint64)


class _PowerThrottlingState(Structure):
	"""THREAD_POWER_THROTTLING_STATE"""

	_fields_ = [("Version", c_uint), ("ControlMask", c_uint), ("StateMask", c_uint)]


_THREAD_POWER_THROTTLING = 3  # ThreadPowerThrottling, a THREAD_INFORMATION_CLASS
_EXECUTION_SPEED = 1  # THREAD_POWER_THROTTLING_EXECUTION_SPEED

#: The add-on's own kernel32, so that the argument types set here never
#: change ctypes.windll.kernel32, which all of NVDA shares.
_kernel32 = None


def fullSpeed(on: bool = True):
	"""Ask Windows to run the calling thread at full speed (on), or hand the
	choice back to Windows (off).

	Windows 11 runs work it takes for the background in "efficiency mode": on
	a hybrid processor, on the efficiency cores at low speed. NVDA has no
	window in front, so its threads can be treated so, and there the emulated
	unit made sound at 2.5 times real time instead of about 40, fell behind
	and crackled (measured with the SAPI voices, in NVDA). Windows that do not
	know the request ignore it; Windows 7 lacks the function altogether.
	"""
	global _kernel32
	try:
		if _kernel32 is None:
			k = ctypes.WinDLL("kernel32")
			k.GetCurrentThread.argtypes = []
			k.GetCurrentThread.restype = c_void_p
			k.SetThreadInformation.argtypes = [c_void_p, c_int, c_void_p, c_uint]
			k.SetThreadInformation.restype = c_int
			_kernel32 = k
		state = _PowerThrottlingState(1, _EXECUTION_SPEED if on else 0, 0)
		_kernel32.SetThreadInformation(
			_kernel32.GetCurrentThread(),
			_THREAD_POWER_THROTTLING,
			byref(state),
			ctypes.sizeof(state),
		)
	except (AttributeError, OSError):
		pass


_lib = None


def _library():
	global _lib
	if _lib is None:
		lib = ctypes.CDLL(DLL_PATH)
		lib.dtusb_open_ex.argtypes = [POINTER(_Options)]
		lib.dtusb_open_ex.restype = c_void_p
		lib.dtusb_close.argtypes = [c_void_p]
		lib.dtusb_close.restype = None
		lib.dtusb_last_error.argtypes = []
		lib.dtusb_last_error.restype = c_char_p
		lib.dtusb_write.argtypes = [c_void_p, c_char_p, c_size_t]
		lib.dtusb_write.restype = None
		lib.dtusb_stop.argtypes = [c_void_p]
		lib.dtusb_stop.restype = None
		lib.dtusb_render.argtypes = [c_void_p, POINTER(c_int16), c_size_t]
		lib.dtusb_render.restype = c_size_t
		lib.dtusb_busy.argtypes = [c_void_p]
		lib.dtusb_busy.restype = c_int
		lib.dtusb_set_index_callback.argtypes = [c_void_p, IndexCallback, c_void_p]
		lib.dtusb_set_index_callback.restype = None
		lib.dtusb_set_output_filter.argtypes = [c_void_p, c_int]
		lib.dtusb_set_output_filter.restype = None
		lib.dtusb_get_language.argtypes = [c_void_p]
		lib.dtusb_get_language.restype = c_int
		lib.dtusb_sample_position.argtypes = [c_void_p]
		lib.dtusb_sample_position.restype = c_uint64
		_lib = lib
	return _lib


def _narrowPath(path: str) -> bytes:
	"""path as the DLL's fopen expects it: in the ANSI code page. A path with
	characters the code page lacks is passed in its short (8.3) form."""
	try:
		return path.encode("mbcs", "strict")
	except UnicodeEncodeError:
		pass
	buffer = ctypes.create_unicode_buffer(32768)
	if ctypes.windll.kernel32.GetShortPathNameW(path, buffer, len(buffer)):
		try:
			return buffer.value.encode("mbcs", "strict")
		except UnicodeEncodeError:
			pass
	raise OSError(f"cannot pass the path {path!r} to the emulator")


class Unit:
	"""One emulated DECtalk USB."""

	def __init__(self, firmwareFolder: str, slot: int, outputFilter: bool, onIndex):
		"""Boot a unit with the modules in firmwareFolder, starting the module in
		slot, without its start-up beep or greeting.
		@param onIndex: called as onIndex(index, samplePosition) from inside
			L{render} when the unit reports an index mark.
		@raise RuntimeError: if the unit cannot be started.
		"""
		lib = _library()
		self._lib = lib
		self._callback = IndexCallback(lambda user, index, position: onIndex(index, position))
		options = _Options(
			SKIP_GREETING | (ANALOG_FILTER if outputFilter else 0),
			_narrowPath(firmwareFolder),
			slot,
			None,
		)
		self._handle = lib.dtusb_open_ex(byref(options))
		if not self._handle:
			error = lib.dtusb_last_error() or b"unknown error"
			raise RuntimeError(error.decode("mbcs", "replace"))
		lib.dtusb_set_index_callback(self._handle, self._callback, None)
		self._buffers = {}

	def close(self):
		if self._handle:
			self._lib.dtusb_close(self._handle)
			self._handle = None

	def write(self, data: bytes):
		if data:
			self._lib.dtusb_write(self._handle, data, len(data))

	def stop(self):
		"""Stop speaking and discard everything queued (Ctrl-C)."""
		self._lib.dtusb_stop(self._handle)

	def render(self, frames: int) -> bytes:
		"""Run the unit for frames samples; return them as 16-bit PCM."""
		buffer = self._buffers.get(frames)
		if buffer is None:
			buffer = self._buffers[frames] = (c_int16 * frames)()
		self._lib.dtusb_render(self._handle, buffer, frames)
		return ctypes.string_at(buffer, frames * 2)

	def busy(self) -> bool:
		"""True while input is queued or the unit is speaking."""
		return bool(self._lib.dtusb_busy(self._handle))

	def position(self) -> int:
		"""Samples rendered since the unit was started."""
		return self._lib.dtusb_sample_position(self._handle)

	def language(self) -> int:
		"""The slot of the module the unit is running."""
		return self._lib.dtusb_get_language(self._handle)

	def setFilter(self, on: bool):
		"""Emulate the unit's DAC: shape the output as a real unit's DAC and
		analog output shape it, as measured (any thread)."""
		self._lib.dtusb_set_output_filter(self._handle, 1 if on else 0)

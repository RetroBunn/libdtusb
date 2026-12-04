"""Test dtusbapp's serial mode, the emulated DECtalk USB on a serial port, over a com0com pair.

Starts dtusbapp on one end of the pair and talks to it from the other end, as
a screen reader would, with pyserial. The audio goes to a WAV file, not the
speakers, unless --sound is given.

    python tests/comtest.py --dtusbapp build/dtusbapp.exe --unit COM9 --program COM8

Needs a com0com pair that nothing else has open, pyserial
(pip install pyserial) and the firmware: --firmware, or $DTUSB_FIRMWARE.
"""

import argparse
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
import wave

try:
	import serial
except ImportError:
	sys.exit("comtest needs pyserial: pip install pyserial")

failures = 0


def check(ok, what):
	global failures
	print(("ok   " if ok else "FAIL ") + what)
	if not ok:
		failures += 1


class Port:
	"""The program's end of the cable. A thread collects what the unit
	sends, with the time each byte arrived."""

	def __init__(self, name):
		self.s = serial.Serial(name, 9600, timeout=0.05)
		self.lock = threading.Lock()
		self.got = bytearray()
		self.times = []
		self.running = True
		self.reader = threading.Thread(target=self._read, daemon=True)
		self.reader.start()

	def _read(self):
		while self.running:
			try:
				data = self.s.read(256)
			except serial.SerialException:
				return
			if data:
				now = time.monotonic()
				with self.lock:
					self.got += data
					self.times += [now] * len(data)

	def send(self, data):
		self.s.write(data)
		self.s.flush()

	def clear(self):
		with self.lock:
			self.got.clear()
			self.times.clear()

	def wait_for(self, pattern, timeout):
		"""Time at which `pattern` (bytes) arrived, or None."""
		end = time.monotonic() + timeout
		while time.monotonic() < end:
			with self.lock:
				i = self.got.find(pattern)
				if i >= 0:
					return self.times[i + len(pattern) - 1]
			time.sleep(0.01)
		return None

	def read_bytes(self, n, timeout):
		end = time.monotonic() + timeout
		while time.monotonic() < end:
			with self.lock:
				if len(self.got) >= n:
					data = bytes(self.got[:n])
					del self.got[:n]
					del self.times[:n]
					return data
			time.sleep(0.01)
		with self.lock:
			return bytes(self.got)

	def close(self):
		self.running = False
		self.reader.join()
		self.s.close()


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--dtusbapp", default=os.path.join("build", "dtusbapp.exe"))
	parser.add_argument("--unit", default="COM9", help="the end dtusbapp answers on")
	parser.add_argument("--program", default="COM8", help="the end the program opens")
	parser.add_argument("--firmware", default=os.environ.get("DTUSB_FIRMWARE"))
	parser.add_argument("--sound", action="store_true", help="play through the sound card (about 15 s)")
	args = parser.parse_args()
	if not args.firmware:
		parser.error("give --firmware or set DTUSB_FIRMWARE")
	app = os.path.abspath(args.dtusbapp)
	if not os.path.isfile(app):
		parser.error(f"{app} not found: build it first (cmake --build build)")

	work = tempfile.mkdtemp(prefix="comtest")
	wav_path = os.path.join(work, "out.wav")
	log_path = os.path.join(work, "dtusbapp.log")
	log = open(log_path, "w")
	output = [] if args.sound else ["-o", wav_path]
	unit = subprocess.Popen(
		[app, "--headless", "--mode", "serial", "-f", args.firmware, "-s", "none", *output, "--serial", args.unit],
		stdin=subprocess.PIPE,
		stderr=log,
	)
	port = None
	try:
		# the greeting plays first; the banner is written before it
		time.sleep(1.0)
		with open(log_path) as f:
			banner = f.read()
		check(
			f"should use {args.program}" in banner,
			f"dtusbapp names the other end of the pair ({banner.strip()})",
		)
		port = Port(args.program)
		check(
			port.s.cts and port.s.dsr and port.s.cd,
			"the program sees CTS, DSR and DCD on, for programs that wait for them",
		)
		time.sleep(3.5)  # let "DECtalk U S B ready. R S 232 mode." finish

		port.clear()
		port.send(b"\x01\x02v")
		check(port.wait_for(b"[:dtu200]", 3) is not None, "Ctrl-A Ctrl-B v answers [:dtu200]")

		port.clear()
		sent = time.monotonic()
		port.send(b"[:index mark 1]The quick brown fox jumps over the lazy dog.[:index mark 2]\v")
		t1 = port.wait_for(b"[:index 1]", 3)
		t2 = port.wait_for(b"[:index 2]", 10)
		check(t1 is not None and t1 - sent < 1.0, "first index mark comes back at once")
		check(
			t1 is not None and t2 is not None and t2 - t1 > 1.5,
			"the last one comes back when the sentence has been heard"
			+ (f" ({t2 - t1:.2f} s later)" if t1 and t2 else ""),
		)

		# Ctrl-C in the middle of a long sentence
		long_text = (
			b"[:index mark 3]This is a long sentence that keeps going for quite some time, "
			b"so that there is plenty left to say when the program stops it.[:index mark 4]\v"
		)
		port.clear()
		port.send(long_text)
		port.wait_for(b"[:index 3]", 3)
		time.sleep(1.0)
		port.send(b"\x03")
		stopped = time.monotonic()
		check(port.wait_for(b"\x11\x01", 2) is not None, "Ctrl-C is answered with XON and 01, as the unit's USB chip does")
		port.send(b"[:index mark 5]Yes.[:index mark 6]\v")
		t5 = port.wait_for(b"[:index 5]", 3)
		check(t5 is not None and t5 - stopped < 0.6, "after Ctrl-C, new text is spoken at once")
		check(port.wait_for(b"[:index 6]", 5) is not None, "and to the end")
		time.sleep(1.0)
		check(b"[:index 4]" not in port.got, "the stopped sentence never finishes")

		port.clear()
		port.send(b"\x05")
		check(port.wait_for(b"\x10HBL", 2) is not None, "Ctrl-E is answered with 10 'HBL'")

		# XOFF holds the unit's replies until XON
		port.clear()
		port.send(b"\x13[:index mark 7]Held back.[:index mark 8]\v")
		time.sleep(2.5)
		held = b"[:index" not in port.got
		port.send(b"\x11")
		check(held and port.wait_for(b"[:index 8]", 2) is not None, "XOFF holds the replies, XON lets them go")

		# Ctrl-P and the three bytes after it are ignored
		port.clear()
		port.send(b"\x10[:index mark 9]Ex.[:index mark 10]\v")
		check(
			port.wait_for(b"[:index 10]", 5) is not None and b"[:index 9]" not in port.got,
			"Ctrl-P takes the three bytes after it with it",
		)

		# command mode (Ctrl-X Ctrl-Y): EZ-USB commands, and the raw
		# pass-through a dictionary upload needs, as its data may hold any byte
		port.clear()
		port.send(b"\x18\x19\x16")
		check(port.read_bytes(3, 2) == b"v\x06\x02", "command mode: 16 gives the EZ-USB version, 0206")
		data = bytes((i * 37 + 11) & 0xFF for i in range(300))
		# the pass-through ends at the first 'f' the unit sends, so the sum it
		# replies with must not contain one
		assert b"\x03" in data and b"f" not in (sum(data) & 0xFFFF).to_bytes(2, "little")
		port.send(b"\x0e\x01u")
		time.sleep(0.05)
		port.send(bytes([len(data) & 0xFF, len(data) >> 8]) + data)
		r = port.read_bytes(2, 5)
		check(
			len(r) == 2 and r[0] | r[1] << 8 == sum(data) & 0xFFFF,
			"pass-through (0E): dictionary data with 0x03 in it reaches the unit intact",
		)
		port.send(b"e")
		check(port.read_bytes(1, 3) == b"f", "upload aborted with 'e', unit replies 'f'")
		port.send(b"\x0f")  # back to normal mode
		port.clear()
		port.send(b"[:index mark 11]Still here.[:index mark 12]\v")
		check(port.wait_for(b"[:index 12]", 5) is not None, "0F returns to normal mode, and speech works")

		# the program closes the port and opens it again; dtusbapp stays
		port.close()
		time.sleep(0.5)
		port = Port(args.program)
		port.send(b"[:index mark 13]Back again.[:index mark 14]\v")
		check(port.wait_for(b"[:index 14]", 5) is not None, "works after the program reopens the port")
		port.close()
		port = None

		unit.stdin.close()  # closing its input stops it
		try:
			code = unit.wait(10)
		except subprocess.TimeoutExpired:
			code = None
		check(code == 0, f"dtusbapp stops cleanly (exit code {code})")
		log.close()
		with open(log_path) as f:
			check("dtusbapp: stopped" in f.read(), "and says so")
		if not args.sound:
			with wave.open(wav_path) as w:
				frames = w.readframes(w.getnframes())
				check(
					w.getframerate() == 11025 and w.getnchannels() == 1 and w.getnframes() > 11025 * 3,
					f"the WAV file holds the speech ({w.getnframes() / 11025:.1f} s)",
				)
			check(any(frames[i] or frames[i + 1] for i in range(0, len(frames), 2)), "and it is not silent")
	finally:
		if port:
			port.close()
		if unit.poll() is None:
			unit.kill()
		if not log.closed:
			log.close()
	if failures:
		with open(log_path) as f:
			print("--- dtusbapp said:\n" + f.read())
	print(f"{failures} failed" if failures else "all passed")
	return 1 if failures else 0


if __name__ == "__main__":
	sys.exit(main())

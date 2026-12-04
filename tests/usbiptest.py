"""Test dtusbapp's USB mode, the emulated DECtalk USB over USB/IP, without installing
anything: this script is the USB/IP client. It enumerates the device as
Windows would, then drives its pipes as Access Solutions' driver and DLL do
(text on EP2, commands on EP4, a poll request on EP6 OUT and the answer on
EP6 IN).

    python tests/usbiptest.py --dtusbapp build/dtusbapp.exe

Needs the firmware: --firmware, or $DTUSB_FIRMWARE. The audio goes to a
WAV file, not the speakers.
"""

import argparse
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave

failures = 0


def check(ok, what):
	global failures
	print(("ok   " if ok else "FAIL ") + what)
	if not ok:
		failures += 1


VERSION = 0x0111
OUT, IN = 0, 1


def recv_all(s, n):
	data = b""
	while len(data) < n:
		chunk = s.recv(n - len(data))
		if not chunk:
			raise ConnectionError("closed")
		data += chunk
	return data


def devlist(port):
	with socket.create_connection(("127.0.0.1", port)) as s:
		s.sendall(struct.pack(">HHI", VERSION, 0x8005, 0))
		version, code, status, n = struct.unpack(">HHII", recv_all(s, 12))
		devices = []
		for _ in range(n):
			rec = recv_all(s, 312)
			ninterfaces = rec[311]
			interfaces = recv_all(s, 4 * ninterfaces)
			devices.append((rec, interfaces))
		return version, code, status, devices


class Client:
	"""An attached USB/IP connection. A thread collects the answers."""

	def __init__(self, port, busid="1-1"):
		self.s = socket.create_connection(("127.0.0.1", port))
		self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
		self.s.sendall(struct.pack(">HHI", VERSION, 0x8003, 0) + busid.encode().ljust(32, b"\0"))
		version, code, self.status = struct.unpack(">HHI", recv_all(self.s, 8))
		self.record = recv_all(self.s, 312) if self.status == 0 else None
		self.seq = 0
		self.dirs = {}
		self.done = {}
		self.cond = threading.Condition()
		self.alive = self.status == 0
		if self.alive:
			threading.Thread(target=self._read, daemon=True).start()

	def _read(self):
		try:
			while True:
				h = recv_all(self.s, 48)
				cmd, seq = struct.unpack(">II", h[:8])
				status, actual = struct.unpack(">iI", h[20:28])
				data = b""
				if cmd == 3 and self.dirs.get(seq) == IN and actual:
					data = recv_all(self.s, actual)
				with self.cond:
					self.done[seq] = (cmd, status, data)
					self.cond.notify_all()
		except (ConnectionError, OSError):
			with self.cond:
				self.alive = False
				self.cond.notify_all()

	def submit(self, ep, direction, length=0, data=b"", setup=b"\0" * 8):
		with self.cond:
			self.seq += 1
			seq = self.seq
			self.dirs[seq] = direction
		if direction == OUT:
			length = len(data)
		h = struct.pack(">IIIII", 1, seq, 0x00010002, direction, ep)
		h += struct.pack(">IiiiI", 0, length, 0, -1, 1) + setup
		self.s.sendall(h + (data if direction == OUT else b""))
		return seq

	def wait(self, seq, timeout=5.0):
		end = time.monotonic() + timeout
		with self.cond:
			while seq not in self.done and self.alive:
				left = end - time.monotonic()
				if left <= 0:
					return None
				self.cond.wait(left)
			return self.done.pop(seq, None)

	def unlink(self, target):
		with self.cond:
			self.seq += 1
			seq = self.seq
		h = struct.pack(">IIIIII", 2, seq, 0x00010002, 0, 0, target) + b"\0" * 24
		self.s.sendall(h)
		return self.wait(seq)

	def transfer(self, ep, direction, length=0, data=b"", setup=b"\0" * 8, timeout=5.0):
		r = self.wait(self.submit(ep, direction, length, data, setup), timeout)
		return (None, b"") if r is None else (r[1], r[2])

	def control(self, request_type, request, value=0, index=0, length=0):
		setup = struct.pack("<BBHHH", request_type, request, value, index, length)
		return self.transfer(0, IN if request_type & 0x80 else OUT, length, setup=setup)

	# as dtusbd.dll does it
	def write(self, data):
		for i in range(0, len(data), 64):
			self.transfer(2, OUT, data=data[i : i + 64], timeout=10)

	def command(self, *codes):
		return self.transfer(4, OUT, data=bytes(codes))

	def poll(self):
		"""One poll: request 03 on EP6 OUT, the answer on EP6 IN. The DLL
		drops every 0xFF ("no data")."""
		self.transfer(6, OUT, data=b"\x03")
		status, data = self.transfer(6, IN, 64)
		return data

	def read_until(self, pattern, timeout, got=None):
		"""Poll every 20 ms, as the DLL's reader thread does, until `pattern`
		has come; returns (time it came or None, everything received)."""
		got = bytearray() if got is None else got
		end = time.monotonic() + timeout
		while time.monotonic() < end:
			got += bytes(b for b in self.poll() if b != 0xFF)
			if pattern in got:
				return time.monotonic(), got
			time.sleep(0.02)
		return None, got

	def close(self):
		self.s.close()


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--dtusbapp", default=os.path.join("build", "dtusbapp.exe"))
	parser.add_argument("--port", type=int, default=32400, help="TCP port for the test server")
	parser.add_argument("--firmware", default=os.environ.get("DTUSB_FIRMWARE"))
	args = parser.parse_args()
	if not args.firmware:
		parser.error("give --firmware or set DTUSB_FIRMWARE")
	exe = os.path.abspath(args.dtusbapp)
	if not os.path.isfile(exe):
		parser.error(f"{exe} not found: build it first (cmake --build build)")

	work = tempfile.mkdtemp(prefix="usbiptest")
	wav_path = os.path.join(work, "out.wav")
	log_path = os.path.join(work, "dtusbapp.log")
	log = open(log_path, "w")
	server = subprocess.Popen(
		[exe, "--headless", "--mode", "usb", "-f", args.firmware, "-s", "none", "-o", wav_path, "--port", str(args.port)],
		stdin=subprocess.PIPE,
		stderr=log,
	)
	c = None
	try:
		time.sleep(1.0)
		version, code, status, devices = devlist(args.port)
		ok = version == VERSION and code == 5 and status == 0 and len(devices) == 1
		if ok:
			rec, interfaces = devices[0]
			busid = rec[256:288].rstrip(b"\0")
			vid, pid, bcd = struct.unpack(">HHH", rec[300:306])
			speed = struct.unpack(">I", rec[296:300])[0]
			ok = busid == b"1-1" and (vid, pid, bcd) == (0x0DD0, 0x2001, 0x0206) and speed == 2 and interfaces[0] == 0xFF
		check(ok, "device list: one DECtalk USB, 0DD0:2001 version 2.06, full speed, bus ID 1-1")

		check(Client(args.port, "2-1").status != 0, "an unknown bus ID is refused")
		c = Client(args.port)
		check(c.status == 0 and c.record[300:304] == b"\x0d\xd0\x20\x01", "attach 1-1")
		check(Client(args.port).status != 0, "a second attach is refused while it is attached")

		# enumeration, as Windows does it
		status, d = c.control(0x80, 6, 0x0100, 0, 64)
		check(status == 0 and d == bytes.fromhex("12 01 00 01 00 00 00 40 d0 0d 01 20 06 02 01 02 00 01"),
			"device descriptor")
		status, d = c.control(0x80, 6, 0x0200, 0, 9)
		check(status == 0 and len(d) == 9 and d[2] == 53, "configuration descriptor, first 9 bytes")
		status, d = c.control(0x80, 6, 0x0200, 0, 255)
		eps = [d[i + 2] for i in range(18, 53, 7)]
		check(status == 0 and len(d) == 53 and eps == [0x02, 0x04, 0x06, 0x86, 0x84] and all(d[i + 3] == 3 for i in range(18, 53, 7)),
			"whole configuration: five interrupt endpoints, 02 04 06 86 84")
		status, d = c.control(0x80, 6, 0x0300, 0, 255)
		check(status == 0 and d == b"\x04\x03\x09\x04", "string 0: US English")
		status, d = c.control(0x80, 6, 0x0301, 0x0409, 255)
		check(status == 0 and d[2:].decode("utf-16-le") == "Access Solutions", "string 1: Access Solutions")
		status, d = c.control(0x80, 6, 0x0302, 0x0409, 255)
		check(status == 0 and d[2:].decode("utf-16-le") == "DECtalk USB", "string 2: DECtalk USB")
		status, d = c.control(0x80, 6, 0x0302, 0x0409, 0x0102)
		check(status == 0 and len(d) == 2, "strings use only the low byte of wLength, as the 8051 code does")
		status, d = c.control(0x80, 6, 0x03EE, 0, 18)
		check(status == -32, "no Microsoft OS string (EE): stall")
		status, d = c.control(0xC0, 0x33, 0, 0, 8)
		check(status == -32, "vendor requests stall")
		check(c.control(0x00, 9, 1)[0] == 0, "set configuration 1")
		status, d = c.control(0x80, 8, 0, 0, 1)
		check(status == 0 and d == b"\x01", "get configuration: 1")
		status, d = c.control(0x80, 0, 0, 0, 2)
		check(status == 0 and d == b"\0\0", "get status: bus powered, no remote wakeup")

		time.sleep(2.5)  # "DECtalk U S B ready", from when dtusbapp switched it on
		c.read_until(b"\xfe", 0.3)  # whatever is waiting

		# EZ-USB commands and the EP6 requests
		c.command(0x16)
		check(c.poll() == b"v\x06\x02\xff", "command 16: 'v' 06 02, then FF as there is no more")
		check(c.poll() == b"\xff", "a poll with nothing to read: FF")
		c.transfer(6, OUT, data=b"\x02")
		check(c.transfer(6, IN, 64)[1] == b"\x08", "request 02: port B bit 3, high")
		c.transfer(6, OUT, data=b"\x55")
		status, d = c.transfer(6, IN, 64)
		check(status == 0 and d == b"", "an unknown request: zero-length packet")
		c.transfer(6, OUT, data=b"\x02")
		c.transfer(6, IN, 64)
		c.transfer(6, OUT, data=b"")
		check(c.transfer(6, IN, 64)[1] == b"\x08", "a zero-length request repeats the last one")
		c.command(0x55, 0x16)
		check(c.poll() == b"\xff", "an unknown command ends its packet")

		c.write(b"\x01\x02v")
		t, got = c.read_until(b"[:dtu200]", 3)
		check(t is not None, "Ctrl-A Ctrl-B v on EP2: [:dtu200]")

		# index marks come back when heard
		sent = time.monotonic()
		c.write(b"[:index mark 1]The quick brown fox jumps over the lazy dog.[:index mark 2]\v")
		t1, got = c.read_until(b"[:index 1]", 3)
		t2, got = c.read_until(b"[:index 2]", 10, got)
		check(t1 is not None and t1 - sent < 1.0, "first index mark comes back at once")
		check(t1 is not None and t2 is not None and t2 - t1 > 1.5,
			"the last one comes back when the sentence has been heard" + (f" ({t2 - t1:.2f} s later)" if t1 and t2 else ""))

		# EP2 takes packets no faster than the link sends them
		text = (b"[:index mark 3]" + b"So much text that it takes a while to send down the line. " * 11)[:640]
		start = time.monotonic()
		c.write(text)
		took = time.monotonic() - start
		check(took > 0.25, f"ten 64-byte packets take as long as 19200 baud allows ({took:.2f} s)")

		# stop (command 6) in the middle of it
		c.read_until(b"[:index 3]", 3)
		time.sleep(1.0)
		c.command(6)
		stopped = time.monotonic()
		c.write(b"[:index mark 5]Yes.[:index mark 6]\v")
		t5, got = c.read_until(b"[:index 5]", 3)
		check(t5 is not None and t5 - stopped < 0.6, "after command 6, new text is spoken at once")
		t6, got = c.read_until(b"[:index 6]", 5, got)
		check(t6 is not None, "and to the end")

		# the 64-bit DLL sends each byte a screen reader writes as its own
		# packet; they must not each wait a whole buffer of sound for the link
		c.command(6)
		phrase = b"[:index mark 7]Exit Alt plus F 4[:index mark 8]\v"
		start = time.monotonic()
		for b in phrase:
			c.write(bytes([b]))
		took = time.monotonic() - start
		check(took < 0.3, f"{len(phrase)} one-byte packets, as the 64-bit DLL sends them, are taken at once ({took:.2f} s)")
		t7, got = c.read_until(b"[:index 7]", 3)
		check(t7 is not None and t7 - start < 0.6, "and spoken at once" + (f" ({t7 - start:.2f} s)" if t7 else ""))
		t8, got = c.read_until(b"[:index 8]", 5, got)
		check(t8 is not None, "and to the end")

		# a pending read can be cancelled, and EP4 IN never answers
		seq = c.submit(6, IN, 64)
		seq4 = c.submit(4, IN, 64)
		time.sleep(0.3)
		r = c.unlink(seq)
		check(r is not None and r[0] == 4 and r[1] == -104 and c.wait(seq, 0.3) is None,
			"an EP6 IN read with no request pending waits, and can be unlinked")
		r = c.unlink(seq4)
		check(r is not None and r[1] == -104, "EP4 IN (never enabled) never answers")

		# command 7 restarts the speech processor
		c.command(7)
		time.sleep(3.0)
		c.read_until(b"\xfe", 0.2)
		c.write(b"\x01\x02v")
		check(c.read_until(b"[:dtu200]", 3)[0] is not None, "command 7 restarts the unit, which answers again")

		# unplug in the middle of a sentence and plug in again: like the real
		# unit, whose volume wheel switches it on and off, it stays on meanwhile
		c.write(b"[:index mark 7]This sentence goes on while the cable is out.[:index mark 8]\v")
		c.read_until(b"[:index 7]", 3)
		c.close()
		time.sleep(1.0)
		c = Client(args.port)
		check(c.status == 0, "attach again after detaching")
		t8, got = c.read_until(b"[:index 8]", 6)
		check(t8 is not None, "it kept speaking while unplugged, and kept the reply in its buffer")
		sent = time.monotonic()
		c.write(b"[:index mark 9]Back again.[:index mark 10]\v")
		t9, got = c.read_until(b"[:index 9]", 3)
		check(t9 is not None and t9 - sent < 1.0,
			"plugging in does not restart it: new text is spoken at once, with no greeting")
		check(c.read_until(b"[:index 10]", 5, got)[0] is not None, "and to the end")
		c.close()
		c = None
		time.sleep(0.5)

		server.stdin.close()  # closing its input stops it
		try:
			code = server.wait(10)
		except subprocess.TimeoutExpired:
			code = None
		check(code == 0, f"dtusbapp stops cleanly (exit code {code})")
		log.close()
		with open(log_path) as f:
			text = f.read()
		check(text.count("attached:") == 2 and text.count("detached:") == 2, "two attaches and detaches logged")
		check(text.count("switched on (") == 1, "switched on once, when dtusbapp started")
		with wave.open(wav_path) as w:
			frames = w.readframes(w.getnframes())
			seconds = w.getnframes() / 11025
		check(seconds > 5 and any(frames[i] or frames[i + 1] for i in range(0, len(frames), 2)),
			f"the WAV file holds the speech ({seconds:.1f} s)")
	finally:
		if c:
			c.close()
		if server.poll() is None:
			server.kill()
		if not log.closed:
			log.close()
	if failures:
		with open(log_path) as f:
			print("--- dtusbapp said:\n" + f.read())
	print(f"{failures} failed" if failures else "all passed")
	return 1 if failures else 0


if __name__ == "__main__":
	sys.exit(main())

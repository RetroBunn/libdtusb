"""Build the DECtalk USB (emulated) NVDA add-on.

Packs nvda/addon/ and libdtusb built as a DLL twice: 64-bit, as dtusb.dll, for
NVDA 2026.1 and later, and 32-bit, as dtusb32.dll, for NVDA 2019.3 to 2025.4,
which are 32-bit. The add-on loads the one that matches NVDA. Writes
dtusbemu-<version>.nvda-addon.

Usage:
    python nvda/build.py [--dll PATH] [--dll32 PATH] [--out FOLDER]

By default the 64-bit DLL is build/dtusb.dll (the MinGW build, which runs the
emulator fastest and needs only DLLs that come with Windows), the 32-bit one
build32/dtusb.dll (the 32-bit MinGW build the README describes, which runs
the emulator a third faster than Visual Studio's compiler and also needs
only DLLs that come with Windows), else build32/Release/dtusb.dll (a Visual
Studio build), and the add-on is written to build/.
"""

import argparse
import os
import re
import struct
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ADDON = os.path.join(HERE, "addon")
DLL_IN_ADDON = "synthDrivers/_dtusbemu/dtusb.dll"
DLL32_IN_ADDON = "synthDrivers/_dtusbemu/dtusb32.dll"
X64 = 0x8664
X86 = 0x14C


def defaultDll32():
	ninja = os.path.join(ROOT, "build32", "dtusb.dll")
	return ninja if os.path.isfile(ninja) else os.path.join(ROOT, "build32", "Release", "dtusb.dll")


def machine(path):
	with open(path, "rb") as f:
		head = f.read(4096)
	if head[:2] != b"MZ":
		return None
	pe = struct.unpack_from("<I", head, 0x3C)[0]
	if head[pe : pe + 4] != b"PE\0\0":
		return None
	return struct.unpack_from("<H", head, pe + 4)[0]


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--dll", default=os.path.join(ROOT, "build", "dtusb.dll"), help="64-bit dtusb.dll")
	parser.add_argument(
		"--dll32",
		default=defaultDll32(),
		help="32-bit dtusb.dll",
	)
	parser.add_argument("--out", default=os.path.join(ROOT, "build"))
	args = parser.parse_args()

	# Both, always: a package without the 32-bit DLL would install in NVDA
	# 2025 and earlier and then fail to start.
	for path, kind, bits, users in (
		(args.dll, X64, "64-bit", "NVDA 2026.1 and later"),
		(args.dll32, X86, "32-bit", "NVDA 2025 and earlier"),
	):
		if not os.path.isfile(path):
			sys.exit(f"{path} not found: build libdtusb as a {bits} DLL first (see the README)")
		if machine(path) != kind:
			sys.exit(f"{path} is not a {bits} DLL; the add-on needs one for {users}")

	with open(os.path.join(ADDON, "manifest.ini"), encoding="utf-8") as f:
		version = re.search(r"^version\s*=\s*(\S+)", f.read(), re.M).group(1)
	os.makedirs(args.out, exist_ok=True)
	target = os.path.join(args.out, f"dtusbemu-{version}.nvda-addon")
	# the packages of earlier versions go, so only this one is left
	for name in os.listdir(args.out):
		old = os.path.join(args.out, name)
		if re.fullmatch(r"dtusbemu-.+\.nvda-addon", name) and old != target:
			os.remove(old)
			print(f"removed the old {name}")

	with zipfile.ZipFile(target, "w", zipfile.ZIP_DEFLATED) as z:
		for folder, subfolders, files in os.walk(ADDON):
			# Never the speech modules, if a firmware folder is there: they are
			# Access Solutions' firmware, which the add-on does not include.
			inSynthDrivers = os.path.relpath(folder, ADDON) == "synthDrivers"
			subfolders[:] = sorted(
				d for d in subfolders if d != "__pycache__" and not (inSynthDrivers and d == "firmware")
			)
			for name in sorted(files):
				if name.endswith((".pyc", ".dll")):
					continue
				path = os.path.join(folder, name)
				z.write(path, os.path.relpath(path, ADDON).replace(os.sep, "/"))
		z.write(args.dll, DLL_IN_ADDON)
		z.write(args.dll32, DLL32_IN_ADDON)
		z.write(os.path.join(ROOT, "LICENSE"), "LICENSE")
	print(target)


if __name__ == "__main__":
	main()

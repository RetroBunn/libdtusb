"""Build the DECtalk USB (emulated) NVDA add-on.

Packs nvda/addon/ and a 64-bit dtusb.dll (libdtusb built as a DLL)
into dtusbemu-<version>.nvda-addon. NVDA 2026.1 and later are 64-bit only.

Usage:
    python nvda/build.py [--dll PATH] [--out FOLDER]

By default the DLL is build/cmake/dtusb.dll (the MinGW build, which runs the
emulator fastest and needs only DLLs that come with Windows) and the add-on
is written to build/.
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
	parser.add_argument("--dll", default=os.path.join(ROOT, "build", "cmake", "dtusb.dll"))
	parser.add_argument("--out", default=os.path.join(ROOT, "build"))
	args = parser.parse_args()

	if not os.path.isfile(args.dll):
		sys.exit(f"{args.dll} not found: build libdtusb first (cmake --build build/cmake)")
	if machine(args.dll) != 0x8664:
		sys.exit(f"{args.dll} is not a 64-bit DLL; NVDA 2026.1 and later need one")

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
		z.write(os.path.join(ROOT, "LICENSE"), "LICENSE")
	print(target)


if __name__ == "__main__":
	main()

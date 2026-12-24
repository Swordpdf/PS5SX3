#!/usr/bin/env python3
"""Checks a payload ELF before it ships for the console's ELF loader (127.0.0.1:9021):

  - a little-endian ELF64 for x86-64;
  - it ends exactly at its section header table: the loader takes the ELF from the stream it is sent on, and bytes
    after the table would be read as something else;
  - no section's file contents reach past the end;
  - the launch block PS5SX3 fills in (src/launch.h: the marker, then zeros to the block's end) is there once;
  - with --fw VERSION (2026-12-24), the payload SDK's start-up code in it knows that firmware: its kernel table holds one 32-bit
    version word per firmware (0x14420000 for 14.42), and on a firmware it has no entry the payload exits at once.

Prints the entry point (0x0 is normal for an ELF the payload SDK links) and the SHA-256.

    python3 tools/check-loader-elf.py [--fw 14.42] build/ps5/PS5SX3-Installer.elf

Copyright (C) 2026 swordpdf
SPDX-License-Identifier: GPL-3.0-or-later
"""
import hashlib
import struct
import sys

MARKER = b"PS5SX3-INSTALLER-LAUNCH-1"
BLOCK = 568  # sizeof(installer_launch)


def check(data):
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise SystemExit("not an ELF file")
    if data[4] != 2 or data[5] != 1:
        raise SystemExit("not a little-endian ELF64")
    machine = struct.unpack_from("<H", data, 18)[0]
    if machine != 62:
        raise SystemExit("not an x86-64 ELF (e_machine %d)" % machine)
    entry = struct.unpack_from("<Q", data, 24)[0]
    shoff = struct.unpack_from("<Q", data, 40)[0]
    shentsize, shnum = struct.unpack_from("<HH", data, 58)
    if shentsize != 64 or shnum == 0 or shoff < 64:
        raise SystemExit("no ordinary ELF64 section header table (offset %d, %d entries of %d bytes)" % (shoff, shnum, shentsize))
    end = shoff + shnum * shentsize
    if end != len(data):
        raise SystemExit("the file does not end at its section table (the table ends at %d, the file at %d)" % (end, len(data)))
    for i in range(shnum):
        _name, kind, _flags, _addr, offset, size = struct.unpack_from("<IIQQQQ", data, shoff + i * shentsize)
        if kind != 8 and offset + size > len(data):  # SHT_NOBITS has no bytes in the file
            raise SystemExit("section %d reaches past the end of the file" % i)
    blocks = []
    at = data.find(MARKER)
    while at >= 0:
        if not any(data[at + len(MARKER):at + BLOCK]):
            blocks.append(at)
        at = data.find(MARKER, at + 1)
    if len(blocks) != 1:
        raise SystemExit("the launch block (src/launch.h) is there %d times, not once" % len(blocks))
    return entry, blocks[0]


def check_fw(data, version):
    major, minor = version.split(".")
    word = (int(major, 16) << 24) | (int(minor, 16) << 16)  # "14.42" -> 0x14420000
    if struct.pack("<I", word) not in data:
        raise SystemExit("its start-up code does not know firmware %s (no version word 0x%08x): it was linked with an older payload SDK"
                         % (version, word))


if __name__ == "__main__":
    args = sys.argv[1:]
    fw = None
    if len(args) == 3 and args[0] == "--fw":
        fw, args = args[1], args[2:]
    if len(args) != 1:
        raise SystemExit("usage: check-loader-elf.py [--fw VERSION] FILE")
    sys.argv[1:] = args
    data = open(sys.argv[1], "rb").read()
    entry, block = check(data)
    if fw:
        check_fw(data, fw)
        print("%s: its start-up code knows firmware %s" % (sys.argv[1], fw))
    print("%s: %d bytes, entry 0x%x, ends at its section table, launch block at 0x%x, sha256 %s" % (
        sys.argv[1], len(data), entry, block, hashlib.sha256(data).hexdigest()))

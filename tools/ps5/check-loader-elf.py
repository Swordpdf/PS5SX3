#!/usr/bin/env python3
# PS5SX3: checks that an ELF is one the console's ELF loader (127.0.0.1:9021) takes as the title sends it: a 64-bit x86-64 ELF whose
# program headers lie inside the file and which ends exactly at its section table (the loader reads a payload up to there; a file with
# bytes after it, such as a signed module's tail, is not a payload). With --marker, the launch block the title fills in is in the file
# exactly once. The entry point of the payload SDK's ELFs is 0x0: that is how they are made, and the loader starts them all the same.
# With --imports (PS5SX3 Helper 19), every symbol the ELF takes from the loader (an undefined symbol of its dynamic symbol table) must be
# named in that file (one per line, or `nm -u` lines: the last word counts; '#' starts a comment): a new import the loader cannot give
# would leave the payload unstarted, so the list holds only what payloads that ran on consoles already import.
# With --fw (2026-12-24), the payload SDK's start-up code linked into the ELF must know that firmware: its kernel table holds one 32-bit
# version word per firmware (0x14420000 for 14.42), and on a firmware it has no entry for __kernel_init fails and the payload exits at
# once. A file without the word was linked with an older SDK (the title's v0.42 stops at 13.60).
#
#   tools/ps5/check-loader-elf.py [--marker TEXT] [--imports FILE] [--fw VERSION] FILE...
#
# Prints each file's size, entry point and SHA-256; exits 1 when one is not right.
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-3.0-or-later

import argparse
import hashlib
import struct
import sys


def check(path, marker):
    data = open(path, "rb").read()
    problems = []
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return ["not an ELF file"], data
    if data[4] != 2 or data[5] != 1:
        problems.append("not a 64-bit little-endian ELF")
    (e_type, e_machine, _version, e_entry, e_phoff, e_shoff, _flags, _ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum,
     _shstrndx) = struct.unpack_from("<HHIQQQIHHHHHH", data, 16)
    if e_machine != 0x3E:
        problems.append("machine %#x, not x86-64" % e_machine)
    if e_type not in (2, 3):
        problems.append("type %d, not an executable" % e_type)
    if e_phnum == 0 or e_phentsize != 56 or e_phoff + e_phnum * e_phentsize > len(data):
        problems.append("its program headers are not inside the file")
    else:
        for i in range(e_phnum):
            (_p_type, _p_flags, p_offset, _vaddr, _paddr, p_filesz, _memsz, _align) = struct.unpack_from("<IIQQQQQQ", data, e_phoff + i * 56)
            if p_offset + p_filesz > len(data):
                problems.append("segment %d goes past the end of the file" % i)
    end = e_shoff + e_shnum * e_shentsize
    if e_shentsize != 64 or e_shnum == 0:
        problems.append("no section table")
    elif end != len(data):
        problems.append("the section table ends at %#x, the file at %#x: the loader wants a file that ends at its section table" % (end, len(data)))
    if marker:
        count = data.count(marker.encode())
        if count != 1:
            problems.append("the launch block's marker %r is in the file %d times, not once" % (marker, count))
    print("%s: %d bytes, entry %#x, sha256 %s" % (path, len(data), e_entry, hashlib.sha256(data).hexdigest()))
    return problems, data


def imports(data):
    """The undefined symbols of the dynamic symbol table (what the loader has to give), or None when the file has no readable one."""
    try:
        e_shoff, = struct.unpack_from("<Q", data, 40)
        e_shentsize, e_shnum = struct.unpack_from("<HH", data, 58)
        secs = [struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
        names = set()
        found = False
        for (_name, sh_type, _flags, _addr, sh_offset, sh_size, sh_link, _info, _align, sh_entsize) in secs:
            if sh_type != 11:  # SHT_DYNSYM
                continue
            found = True
            stroff = secs[sh_link][4]
            for i in range(sh_size // (sh_entsize or 24)):
                st_name, _st_info, _st_other, st_shndx = struct.unpack_from("<IBBH", data, sh_offset + i * (sh_entsize or 24))
                if st_name and st_shndx == 0:
                    end = data.index(b"\0", stroff + st_name)
                    names.add(data[stroff + st_name:end].decode("ascii", "replace"))
        return names if found else None
    except (struct.error, IndexError, ValueError):
        return None


def fw_word(version):
    """The payload SDK's version word for a firmware: "14.42" -> 0x14420000 (the digits read as hex)."""
    major, minor = version.split(".")
    return (int(major, 16) << 24) | (int(minor, 16) << 16)


def allowed_imports(path):
    names = set()
    for line in open(path, encoding="utf-8"):
        line = line.split("#", 1)[0].split()
        if line:
            names.add(line[-1])
    return names


def main():
    ap = argparse.ArgumentParser(description="Checks ELFs for the console's ELF loader.")
    ap.add_argument("--marker", help="the launch block's marker, which must be in the file once")
    ap.add_argument("--imports", help="a file naming every symbol the ELF may take from the loader")
    ap.add_argument("--fw", help="the newest firmware the start-up code must know, such as 14.42")
    ap.add_argument("files", nargs="+")
    args = ap.parse_args()
    allowed = allowed_imports(args.imports) if args.imports else None
    bad = 0
    for path in args.files:
        problems, data = check(path, args.marker)
        if args.fw and data[:4] == b"\x7fELF":
            if struct.pack("<I", fw_word(args.fw)) in data:
                print("%s: its start-up code knows firmware %s" % (path, args.fw))
            else:
                problems.append("its start-up code does not know firmware %s (no version word %#010x): it was linked with an older "
                                "payload SDK, and would exit at once on that firmware" % (args.fw, fw_word(args.fw)))
        if allowed is not None and data[:4] == b"\x7fELF":
            got = imports(data)
            if got is None:
                problems.append("no dynamic symbol table to check the imports of")
            else:
                extra = sorted(got - allowed)
                if extra:
                    problems.append("imports the loader has not been seen to give (not in %s): %s" % (args.imports, " ".join(extra)))
                else:
                    print("%s: %d import(s), all in %s" % (path, len(got), args.imports))
        for p in problems:
            print("%s: %s" % (path, p))
        bad += bool(problems)
    if bad:
        return 1
    print("check-loader-elf.py: %d file(s) the loader takes" % len(args.files))
    return 0


sys.exit(main())

#!/usr/bin/env python3
# RPCS3-PS5: generates rpcs3/ps5/video/vk_entry_points.cpp, the Vulkan commands RPCS3 calls by name.
#
# RPCS3 (and its memory allocator, VMA) calls Vulkan through the prototypes in <vulkan/vulkan.h>: on a desktop the
# Vulkan loader defines them. The console has no loader: RADV-PS5 is linked into the title and exports only the
# ICD's vk_icdGetInstanceProcAddr. So every command the code names needs a definition here.
#
# Each one is a jump through a pointer: "vkCmdDraw: jmp *slot(%rip)". A jump, not a call, so the arguments and the
# stack stay as the caller left them and no signature has to be written down (a crash inside the driver even shows
# RPCS3's caller). rpcs3/ps5/video/vk_loader.cpp fills the slots with the driver's functions when the instance
# exists (ps5::vk_loader::bind), and a command the driver does not have jumps to a stub that names it and stops.
#
# The commands are those the sources name: every vk<Name> the scanned files mention that is a command of the
# registry (vk.xml of the Vulkan-Headers the title is built with), except the ones vk_loader.cpp writes by hand
# (they run before an instance exists) and the ones of window-system extensions the PS5 does not have.
#
#   python3 tools/ps5/gen-vk-trampolines.py --registry <Vulkan-Headers>/registry/vk.xml \
#       > rpcs3/ps5/video/vk_entry_points.cpp
#   python3 tools/ps5/gen-vk-trampolines.py --registry ... --check     (exit 1 when the file is out of date)
#
# SPDX-License-Identifier: GPL-2.0-only

import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET

# Written by hand in vk_loader.cpp: global commands (no instance to ask), and the entry point itself.
HAND_WRITTEN = {
    "vkCreateInstance",
    "vkEnumerateInstanceExtensionProperties",
    "vkEnumerateInstanceLayerProperties",
    "vkEnumerateInstanceVersion",
    "vkGetInstanceProcAddr",
}

# Files whose names are not calls: VKProcTable.h lists the extension functions RPCS3 fetches itself with
# vkGetDeviceProcAddr (its VK_FUNC(vkFoo) lines mention them as macro arguments); ps5_gpuprof_vk.cpp (the GPU profile's layer) names
# commands in strings, to find the driver's own and to put wrappers over the slots of the others, and its host test (a fake driver) names
# every command it fakes; ps5_vkq.cpp (m72, "RSX Fast Paths: vkq") wraps commands by name and by slot the same way.
SKIP_FILES = {"VKProcTable.h", "ps5_gpuprof_vk.cpp", "ps5_gpuprof_vk_test.cpp", "ps5_vkq.cpp"}

# Commands a scanned file names only to fetch them with vkGetDeviceProcAddr. They get no slot, so that the GPU profile's wrapper of the
# driver's own copy stays the only one (ps5_gpuprof_vk_test.cpp checks that vkCmdWriteTimestamp has no slot): ps5_framegen.cpp (m73b)
# fetches vkCmdWriteTimestamp for its GPU timer.
FETCHED_BY_NAME = {"vkCmdWriteTimestamp"}

DEFAULT_SCAN = [
    "rpcs3/Emu/RSX/VK",
    "rpcs3/ps5/video",
    "rpcs3/ps5/shelf",
    "rpcs3/ps5/launcher",
    "3rdparty/GPUOpen/VulkanMemoryAllocator/include/vk_mem_alloc.h",
]

NAME = re.compile(r"(?<![A-Za-z0-9_])(vk[A-Z][A-Za-z0-9]*)(?![A-Za-z0-9_])")
COMMENTS = re.compile(r"//[^\n]*|/\*.*?\*/", re.S)


def registry(path):
    """(header version, set of commands the PS5 build can call)."""
    text = open(path, encoding="utf-8").read()
    version = re.search(r"VK_HEADER_VERSION</name>\s*(\d+)", text)
    root = ET.fromstring(text)

    commands = set()
    for c in root.iter("command"):
        name = c.get("name") or c.findtext("proto/name")
        if name:
            commands.add(name)

    # Where each command comes from: core versions, and extensions (with their platform, if a window system's).
    sources = {}
    for feature in root.iter("feature"):
        if "vulkan" not in (feature.get("api") or "vulkan").split(","):
            continue
        for req in feature.iter("require"):
            for c in req.iter("command"):
                sources.setdefault(c.get("name"), []).append(("core", None))
    for ext in root.iter("extension"):
        supported = (ext.get("supported") or "").split(",")
        if "vulkan" not in supported or ext.get("provisional") == "true":
            usable = None
        else:
            usable = ext.get("platform") or ""
        for req in ext.iter("require"):
            for c in req.iter("command"):
                sources.setdefault(c.get("name"), []).append(("ext", usable))

    callable_ = set()
    for name in commands:
        origins = sources.get(name, [])
        # Usable when core, or some extension without a platform that the headers declare.
        if any(kind == "core" or usable == "" for kind, usable in origins):
            callable_.add(name)
    # Aliases (vkFooKHR for vkFoo) are commands of their own in the registry and follow the same rule.
    return (version.group(1) if version else "?"), callable_


def scan(paths, root_dir):
    names = set()
    files = 0
    for path in paths:
        full = path if os.path.isabs(path) else os.path.join(root_dir, path)
        if os.path.isdir(full):
            candidates = []
            for base, _, entries in os.walk(full):
                for entry in entries:
                    if entry.endswith((".cpp", ".h", ".hpp", ".inl", ".c")):
                        candidates.append(os.path.join(base, entry))
        elif os.path.isfile(full):
            candidates = [full]
        else:
            sys.exit(f"gen-vk-trampolines: nothing at {full}")
        for file in sorted(candidates):
            if os.path.basename(file) in SKIP_FILES:
                continue
            files += 1
            text = COMMENTS.sub(" ", open(file, encoding="utf-8", errors="replace").read())
            names.update(NAME.findall(text))
    return files, names


def generate(reg_path, scan_paths, root_dir, extra):
    version, available = registry(reg_path)
    files, mentioned = scan(scan_paths, root_dir)
    names = sorted((mentioned | set(extra)) & available - HAND_WRITTEN - FETCHED_BY_NAME)
    if not names:
        sys.exit("gen-vk-trampolines: no Vulkan command found in the scanned files")

    out = []
    w = out.append
    w("// GENERATED by tools/ps5/gen-vk-trampolines.py: do not edit; run the tool again (--check tells when to).")
    w("//")
    w("// The Vulkan commands RPCS3 and VMA name, as jumps through slots that rpcs3/ps5/video/vk_loader.cpp fills from the")
    w("// driver (see the tool's header). Registry: Vulkan-Headers VK_HEADER_VERSION %s; %d source files scanned;" % (version, files))
    w("// %d commands." % len(names))
    w("//")
    w("// SPDX-License-Identifier: GPL-2.0-only")
    w("")
    w("#include \"vk_loader.h\"")
    w("")
    w("// The jump stubs and the \"missing\" stubs (one per command, %d bytes apart) are in the assembly below." % 16)
    w("extern \"C\"")
    w("{")
    w("\t// One pointer per command; ps5::vk_loader::bind() fills them. Until then, and where the driver has no such command,")
    w("\t// each points at its own stub in ps5_vk_missing_stubs.")
    w("\t__attribute__((visibility(\"hidden\"), used)) void* ps5_vk_slots[%d];" % len(names))
    w("}")
    w("")
    w("namespace ps5::vk_loader")
    w("{")
    w("\tconst char* const entry_names[] =")
    w("\t{")
    for name in names:
        w("\t\t\"%s\"," % name)
    w("\t};")
    w("")
    w("\tconst unsigned entry_count = %d;" % len(names))
    w("}")
    w("")
    w("// Module-level assembly (AT&T syntax). The stubs are position independent: one PC-relative jump each.")
    w("asm(R\"ps5vk(")
    w("\t.text")
    w("\t.p2align 4")
    for i, name in enumerate(names):
        w("\t.globl %s" % name)
        w("\t.type %s,@function" % name)
        w("%s:" % name)
        w("\tjmpq *ps5_vk_slots+%d(%%rip)" % (8 * i))
        w("\t.size %s, .-%s" % (name, name))
        w("\t.p2align 4")
    w("")
    w("\t# One stub per command, 16 bytes each: loads the command's index and reports it (vk_loader.cpp).")
    w("\t.globl ps5_vk_missing_stubs")
    w("\t.hidden ps5_vk_missing_stubs")
    w("\t.type ps5_vk_missing_stubs,@function")
    w("\t.p2align 4")
    w("ps5_vk_missing_stubs:")
    for i in range(len(names)):
        w("\t.p2align 4")
        w("\tmovl $%d, %%edi" % i)
        w("\tjmp ps5_vk_missing@PLT")
    w("\t.p2align 4")
    w("\t.size ps5_vk_missing_stubs, .-ps5_vk_missing_stubs")
    w(")ps5vk\");")
    w("")
    return "\n".join(out)


def main():
    root_dir = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
    parser = argparse.ArgumentParser(description="Generates rpcs3/ps5/video/vk_entry_points.cpp (see the comments at the top of this file).")
    parser.add_argument("--registry", required=True, help="Vulkan-Headers' registry/vk.xml")
    parser.add_argument("--scan", action="append", help="a file or folder to scan (relative to the repository); repeatable")
    parser.add_argument("--extra", action="append", default=[], help="a command to include although no scanned file names it")
    parser.add_argument("--out", default=os.path.join(root_dir, "rpcs3/ps5/video/vk_entry_points.cpp"))
    parser.add_argument("--check", action="store_true", help="compare with --out and exit 1 when it differs")
    args = parser.parse_args()

    text = generate(args.registry, args.scan or DEFAULT_SCAN, root_dir, args.extra)
    if args.check:
        current = open(args.out, encoding="utf-8").read() if os.path.exists(args.out) else ""
        if current != text + "\n":
            print("gen-vk-trampolines: %s is out of date" % args.out, file=sys.stderr)
            return 1
        return 0
    sys.stdout.write(text + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""A tolerant, read-only reader of RPCS3's patch database (patch.yml, format version 1.2), for tools/ps5/make-patch-defaults.py.

  python3 tools/ps5/patch_db.py <patch.yml>        prints what the file holds (counts) and what RPCS3's loader would refuse

It follows what Utilities/bin_patch.cpp patch_engine::load() does and checks what that checks (text only). Why not yaml.safe_load: the real file

  * defines some anchors twice (PyYAML refuses; libyaml and yaml-cpp, which RPCS3 uses, take the latest definition),
  * repeats the top-level key "Anchors" and a few top-level helper keys,
  * writes versions like 01.00 and addresses like 0x00390724 that a resolver turns into floats and integers (the loader wants the text).

So this goes through yaml.compose(): node level, document order and duplicates kept, no implicit typing (every scalar is its text, which is
what yaml-cpp's Scalar() gives the engine). The file is only ever READ. Nothing in this module writes or re-serialises a patch file: the
title ships RPCS3's file byte for byte.

Needs PyYAML (the Linux python3 of the build machine has it).

Copyright (C) 2026 swordpdf
SPDX-License-Identifier: GPL-2.0-only
"""
import re
import sys

import yaml
from yaml.composer import Composer, ComposerError
from yaml.events import AliasEvent
from yaml.nodes import MappingNode, ScalarNode, SequenceNode


class TolerantComposer(Composer):
    """A composer that accepts a second definition of an anchor (the later one wins, as in libyaml and yaml-cpp)."""

    def compose_node(self, parent, index):
        if self.check_event(AliasEvent):
            event = self.get_event()
            anchor = event.anchor
            if anchor not in self.anchors:
                raise ComposerError(None, None, "found undefined alias %r" % anchor, event.start_mark)
            return self.anchors[anchor]
        event = self.peek_event()
        anchor = event.anchor
        self.descend_resolver(parent, index)
        if self.check_event(yaml.ScalarEvent):
            node = self.compose_scalar_node(anchor)
        elif self.check_event(yaml.SequenceStartEvent):
            node = self.compose_sequence_node(anchor)
        elif self.check_event(yaml.MappingStartEvent):
            node = self.compose_mapping_node(anchor)
        self.ascend_resolver()
        return node

    def compose_scalar_node(self, anchor):
        event = self.get_event()
        node = ScalarNode("tag:yaml.org,2002:str", event.value, event.start_mark, event.end_mark, style=event.style)
        if anchor is not None:
            self.anchors[anchor] = node
        return node

    def compose_sequence_node(self, anchor):
        start_event = self.get_event()
        node = SequenceNode("tag:yaml.org,2002:seq", [], start_event.start_mark, None, flow_style=start_event.flow_style)
        if anchor is not None:
            self.anchors[anchor] = node
        index = 0
        while not self.check_event(yaml.SequenceEndEvent):
            node.value.append(self.compose_node(node, index))
            index += 1
        end_event = self.get_event()
        node.end_mark = end_event.end_mark
        return node

    def compose_mapping_node(self, anchor):
        start_event = self.get_event()
        node = MappingNode("tag:yaml.org,2002:map", [], start_event.start_mark, None, flow_style=start_event.flow_style)
        if anchor is not None:
            self.anchors[anchor] = node
        while not self.check_event(yaml.MappingEndEvent):
            key = self.compose_node(node, None)
            value = self.compose_node(node, key)
            node.value.append((key, value))
        end_event = self.get_event()
        node.end_mark = end_event.end_mark
        return node


class Loader(yaml.reader.Reader, yaml.scanner.Scanner, yaml.parser.Parser, TolerantComposer, yaml.resolver.BaseResolver):
    def __init__(self, stream):
        yaml.reader.Reader.__init__(self, stream)
        yaml.scanner.Scanner.__init__(self)
        yaml.parser.Parser.__init__(self)
        TolerantComposer.__init__(self)
        yaml.resolver.BaseResolver.__init__(self)


def load_tree(text):
    loader = Loader(text)
    try:
        return loader.get_single_node()
    finally:
        loader.dispose()


# The engine's own spellings (fmt_class_string<patch_type> in bin_patch.cpp): calloc, jumpl, jumpf, bpex and cutf8. Types that take a 0x offset:
# alloc up to c_utf8 of the enum.
HEX_OFFSET_TYPES = {"alloc", "calloc", "jump", "jumpl", "jumpf", "byte", "le16", "le32", "le64", "lef32", "lef64", "be16", "be32", "bd32",
                    "be64", "bd64", "bef32", "bef64", "bpex", "utf8", "cutf8"}
HEX_OFFSET_TYPES |= {"check"}   # PS5SX3's own (bin_patch.cpp, add_patch_data): writes nothing, the patch is left out where the word is another one
PATCH_TYPES = HEX_OFFSET_TYPES | {"load", "move_file", "hide_file"}
APPVER = re.compile(r"^[0-9]{2}\.[0-9]{2}$")
HASH_KEY = re.compile(r"^(PPU|SPU|PRX|OVL)-|^[A-Z0-9]{9}-")
SIZES = {"byte": 1, "le16": 2, "be16": 2, "le32": 4, "be32": 4, "bd32": 4, "lef32": 4, "bef32": 4, "le64": 8, "be64": 8, "bd64": 8, "lef64": 8, "bef64": 8,
         "jump": 4, "jumpl": 4, "jumpf": 4}


def smap(node):
    """A mapping node as a list of (key text, value node): duplicates and order kept."""
    if not isinstance(node, MappingNode):
        return None
    return [(k.value if isinstance(k, ScalarNode) else None, v) for k, v in node.value]


def first(node, key):
    for k, v in smap(node) or []:
        if k == key:
            return v
    return None


def scalar_text(node):
    return node.value if isinstance(node, ScalarNode) else None


def to_int(text):
    try:
        return int(text, 0)
    except (TypeError, ValueError):
        return None


def row_types(node, issues, depth=0):
    """Counts and checks the data rows of a Patch node: (rows, {type: count}, load references)."""
    rows, counts, loads = 0, {}, 0
    if not isinstance(node, SequenceNode):
        issues.append("Patch is not a sequence")
        return rows, counts, loads
    for row in node.value:
        if not isinstance(row, SequenceNode) or len(row.value) < 2:
            issues.append("bad row")
            continue
        kind = scalar_text(row.value[0])
        counts[kind] = counts.get(kind, 0) + 1
        if kind not in PATCH_TYPES:
            issues.append("invalid type %r" % kind)
            continue
        if kind == "load":
            loads += 1
            if not isinstance(row.value[1], SequenceNode):
                issues.append("load target is not a sequence")
            else:
                r2, c2, l2 = row_types(row.value[1], issues, depth + 1)
                rows += r2
                for k2, v2 in c2.items():
                    counts[k2] = counts.get(k2, 0) + v2
                loads += l2
            continue
        rows += 1
        if len(row.value) < 3 or not isinstance(row.value[2], ScalarNode):
            if kind != "hide_file":
                issues.append("row value is not a scalar")
            continue
        if kind in HEX_OFFSET_TYPES:
            address = scalar_text(row.value[1])
            if address is None or not address.startswith("0x"):
                issues.append("offset %r is not 0x" % (address,))
    return rows, counts, loads


def leaf_rows(node, modifier=0, depth=0):
    """The resolved data rows [type, address or None, value text, size] with `load` anchors expanded (the modifier added), as add_patch_data does."""
    out = []
    if not isinstance(node, SequenceNode) or depth > 8:
        return out
    for row in node.value:
        if not isinstance(row, SequenceNode) or len(row.value) < 2:
            continue
        kind = scalar_text(row.value[0])
        if kind == "load":
            mod = to_int(scalar_text(row.value[2])) if len(row.value) > 2 and isinstance(row.value[2], ScalarNode) else 0
            out.extend(leaf_rows(row.value[1], mod or 0, depth + 1))
            continue
        a = scalar_text(row.value[1]) if isinstance(row.value[1], ScalarNode) else None
        v = scalar_text(row.value[2]) if len(row.value) > 2 and isinstance(row.value[2], ScalarNode) else ""
        if kind in ("move_file", "hide_file"):
            out.append([kind, None, a or "", 0])
            continue
        addr = to_int(a) if a else None
        if addr is not None:
            addr = (addr + modifier) & 0xFFFFFFFF
        size = SIZES.get(kind, 0)
        if kind == "utf8":
            size = len(v.encode("utf-8"))
        elif kind == "cutf8":
            size = len(v.encode("utf-8")) + 1
        out.append([kind, addr, v, size])
    return out


def read_games(games_node, issues, replaced=None):
    """The Games node as [[title, serial, [app versions]]], with what load() refuses in `issues`. A serial that a title names twice keeps its LAST list,
    as RPCS3's loader does (info.titles[title][serial] = ...): the versions only the earlier list names are no units, and go to `replaced` as
    [title, serial, [versions]]."""
    games = []
    where = {}
    if not isinstance(games_node, MappingNode):
        issues.append("Games is not a map")
        return games
    for tk, tv in games_node.value:
        title = tk.value
        if not isinstance(tv, MappingNode):
            issues.append("game %s is not a map" % title)
            continue
        for sk, sv in tv.value:
            serial = sk.value
            versions = [x.value for x in sv.value] if isinstance(sv, SequenceNode) else None
            if versions is None:
                issues.append("serial %s versions not a sequence" % serial)
                continue
            if serial == "All":
                if title != "All":
                    issues.append("All serial under title %s" % title)
                    continue
            elif title == "All":
                issues.append("non-All serial %s under title All" % serial)
                continue
            elif len(serial) != 9 or not serial.isalnum():
                issues.append("serial %r invalid" % serial)
                continue
            good = []
            for v in versions:
                if v != "All" and not APPVER.match(v):
                    issues.append("app version %r invalid" % v)
                    continue
                if v in good:
                    issues.append("duplicate app version %s" % v)
                    continue
                good.append(v)
            if not good:
                issues.append("serial %s: empty versions" % serial)
            elif (title, serial) not in where:
                where[(title, serial)] = len(games)
                games.append([title, serial, good])
            else:
                at = where[(title, serial)]
                gone = [v for v in games[at][2] if v not in good]
                if gone and replaced is not None:
                    replaced.append([title, serial, gone])
                games[at] = [title, serial, good]
    return games


def read(text):
    """Parses the text of a patch file. Returns a dict:

    version, bytes, lines, n_hash_blocks, dup_hash_blocks {hash: [line, ...]}, odd_top [(key, line)], top_key_counts, entries [..]

    Every entry is one patch (a hash block's patch name): hash, name, line, games [[title, serial, [versions]]], author, patch_version, notes, group,
    config_values, rows, types, loads, data (resolved rows), unknown_keys, dup_keys, issues.
    """
    root = load_tree(text)
    entries = []
    top_keys = {}
    version = None
    odd_top = []
    dup_hash = {}
    for knode, vnode in root.value:
        key = knode.value
        top_keys[key] = top_keys.get(key, 0) + 1
        if key == "Version":
            version = vnode.value
            continue
        if key == "Anchors":
            continue
        if not HASH_KEY.match(key):
            odd_top.append((key, knode.start_mark.line + 1))   # a helper map (an anchor holder) the engine turns into an empty container
        if not isinstance(vnode, MappingNode):
            odd_top.append((key + " (not a map)", knode.start_mark.line + 1))
            continue
        dup_hash.setdefault(key, []).append(knode.start_mark.line + 1)
        for pk, pv in vnode.value:
            name = pk.value
            entry = {"hash": key, "name": name, "line": pk.start_mark.line + 1, "issues": [], "replaced": []}
            if not isinstance(pv, MappingNode):
                entry["issues"].append("patch is not a map")
                entries.append(entry)
                continue
            games = first(pv, "Games")
            entry["games"] = read_games(games, entry["issues"], entry["replaced"]) if games is not None else []
            author = first(pv, "Author")
            entry["author"] = scalar_text(author) if author is not None else ""
            patch_version = first(pv, "Patch Version")
            entry["patch_version"] = scalar_text(patch_version) if patch_version is not None else ""
            notes_node = first(pv, "Notes")
            notes = ""
            if isinstance(notes_node, SequenceNode):
                notes = "".join(x.value for x in notes_node.value if isinstance(x, ScalarNode))
            elif isinstance(notes_node, ScalarNode):
                notes = notes_node.value
            entry["notes"] = notes
            group = first(pv, "Group")
            entry["group"] = scalar_text(group) if group is not None else ""
            config_values = first(pv, "Configurable Values")
            entry["config_values"] = []
            if config_values is not None:
                if not isinstance(config_values, MappingNode) or not config_values.value:
                    entry["issues"].append("Configurable Values bad")
                else:
                    for ck, cv in config_values.value:
                        ty, val = first(cv, "Type"), first(cv, "Value")
                        entry["config_values"].append([ck.value, scalar_text(ty) if ty is not None else None, scalar_text(val) if val is not None else None])
            patch = first(pv, "Patch")
            if patch is not None:
                rows, counts, loads = row_types(patch, entry["issues"])
                entry["rows"], entry["types"], entry["loads"], entry["data"] = rows, counts, loads, leaf_rows(patch)
            else:
                entry["rows"], entry["types"], entry["loads"], entry["data"] = 0, {}, 0, []
            keys = [kk for kk, _ in smap(pv)]
            entry["unknown_keys"] = [kk for kk in keys if kk not in ("Games", "Author", "Notes", "Patch Version", "Group", "Patch", "Configurable Values")]
            entry["dup_keys"] = sorted({kk for kk in keys if keys.count(kk) > 1})
            entries.append(entry)
    return {
        "version": version,
        "bytes": len(text.encode("utf-8")),
        "lines": text.count("\n"),
        "top_key_counts": {k: v for k, v in top_keys.items() if v > 1 or not re.match(r"^(PPU|SPU|PRX|OVL)-", k)},
        "odd_top": odd_top,
        "dup_hash_blocks": {k: v for k, v in dup_hash.items() if len(v) > 1},
        "n_hash_blocks": len(dup_hash),
        "entries": entries,
    }


def patches_of(db):
    """The entries that are patches (the helper maps the engine turns into empty containers are not)."""
    odd = {k for k, _ in db["odd_top"]}
    return [e for e in db["entries"] if e["hash"] not in odd]


def units_of(db):
    """The rows of the engine's patch_config map: (entry index, hash, name, title, serial, version)."""
    for i, e in enumerate(patches_of(db)):
        for title, serial, versions in e["games"]:
            for version in versions:
                yield i, e["hash"], e["name"], title, serial, version


def main(argv):
    if len(argv) != 2:
        print(__doc__.split("\n\n")[0])
        return 2
    with open(argv[1], encoding="utf-8", newline="") as f:
        text = f.read()
    db = read(text)
    patches = patches_of(db)
    units = sum(1 for _ in units_of(db))
    bad = [(e["hash"], e["name"], e["issues"]) for e in patches if e["issues"]]
    print("Version %s, %d bytes, %d lines; %d patches in %d hash keys (%d repeated blocks); %d helper maps; %d units; %d patches the loader would refuse" %
          (db["version"], db["bytes"], db["lines"], len(patches), len({e["hash"] for e in patches}), len(db["dup_hash_blocks"]), len(db["odd_top"]), units, len(bad)))
    for h, n, issues in bad[:20]:
        print("  %s / %s: %s" % (h, n, "; ".join(issues[:3])))
    return 1 if bad or db["version"] != "1.2" else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

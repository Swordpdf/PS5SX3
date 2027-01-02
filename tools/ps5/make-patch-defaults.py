#!/usr/bin/env python3
"""Decides which patches of RPCS3's patch database are on by default, and writes what the title ships for it.

  python3 tools/ps5/make-patch-defaults.py                         writes rpcs3/ps5/title/game_patches/patch_defaults.tsv
  python3 tools/ps5/make-patch-defaults.py --check                 changes nothing; fails when the files differ from what this would write
  python3 tools/ps5/make-patch-defaults.py --import NEW.yml        puts a new download of the database in place first (byte for byte), then as above
  python3 tools/ps5/make-patch-defaults.py --profile literal        the other profile (every patch that can run): to compare, not to ship
  python3 tools/ps5/make-patch-defaults.py --review DIR             also writes every verdict and its reason, the numbers, the kinds by name, and the frame-rate report
  python3 tools/ps5/make-patch-defaults.py --list FILE              also writes the readable table: which patches are on for which games, and the frame-rate pairings

Inputs (the working tree):
  rpcs3/ps5/title/game_patches/patch.yml      RPCS3's patch database as RPCS3 distributes it (format 1.2). Shipped byte for byte: this tool reads it
                                              and never writes it, except that --import copies a new download there unchanged.
  tools/ps5/patch-policy.yml                  the rules (which kinds are held back, what a patch's Notes demand, the frame-rate pairing rules, ...)
  rpcs3/ps5/title/game_configs_wiki, game_configs   the settings the title ships for a game: a patch that needs a paired setting is on only if they hold it
                                              (frame-rate patches excepted: they bring their own), and the "old value" the frame-rate report names

Output:
  rpcs3/ps5/title/game_patches/patch_defaults.tsv   hash TAB patch TAB game title TAB serial TAB app version TAB kind TAB pairing: the keys of RPCS3's
                                              patch_config.yml that are on for a game, the policy kind of the patch, and for a frame-rate patch the settings
                                              it needs ('Video/Vblank Rate=120;Video/Frame limit=Off', or '-'). ps5/platform/ps5_patch_defaults.cpp reads it at every boot, puts
                                              the patches under the person's own patch_config.yml (which therefore always wins) and sets the pairing when the
                                              patch is applied
  rpcs3/ps5/title/game_patches/SOURCE.txt          where the database came from (only written by --import)

--strict also fails on a patch name no kind knows, on a sentence of the Notes of a patch that is on which looks like a requirement and has no rule
(tools/ps5/patch-policy.yml, `notes: cues` and `notes: reviewed`), and on a frame-rate patch whose Notes have a sentence no `fps` rule reads: that is how
a new database cannot silently turn a patch on that needs something.

Needs PyYAML (the Linux python3 of the build machine has it).

Copyright (C) 2026 swordpdf
SPDX-License-Identifier: GPL-2.0-only
"""
import argparse
import collections
import hashlib
import os
import re
import sys

import yaml

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fps_pairing  # noqa: E402
import patch_db  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
D_TITLE = os.path.join(ROOT, "rpcs3", "ps5", "title")
DEFAULT_PATCH_YML = os.path.join(D_TITLE, "game_patches", "patch.yml")
DEFAULT_OUT = os.path.join(D_TITLE, "game_patches")
DEFAULT_POLICY = os.path.join(ROOT, "tools", "ps5", "patch-policy.yml")
DEFAULT_GOLDEN = os.path.join(ROOT, "tools", "ps5", "patch-defaults-golden.txt")
WIKI_DIR = os.path.join(D_TITLE, "game_configs_wiki")
SHIP_DIR = os.path.join(D_TITLE, "game_configs")
SUPPORTED_VERSION = "1.2"
UPSTREAM_URL = "https://rpcs3.net/compatibility?patch&api=v1&v=1.2"
NO_PAIRING = "-"


# ----------------------------------------------------------------------------------------------------------------------- policy
class Policy:
    def __init__(self, path):
        with open(path, encoding="utf-8") as f:
            raw = yaml.safe_load(f)
        self.path = path
        self.profiles = raw["profiles"]
        self.kinds = []   # [(name, hold, why, compiled regex)]
        for k in raw["kinds"]:
            self.kinds.append((k["name"], bool(k.get("hold")), k.get("why", ""), re.compile("|".join(k["patterns"]), re.I)))
        self.pairing = [(p["kind"], [self._need(n) for n in p["need"]], p["reason"]) for p in raw["pairing"].values()]
        notes = raw["notes"]
        self.split = re.compile(notes["split"])
        self.negate = re.compile(notes["negate"], re.I)
        self.fps_flags = set(notes.get("fps_flags", []))
        self.note_rules = [(r["flag"], re.compile("|".join(r["patterns"]), re.I)) for r in notes["rules"]]
        self.cues = re.compile("|".join(notes.get("cues", [])), re.I) if notes.get("cues") else None
        self.reviewed = [re.compile(x, re.I) for x in notes.get("reviewed", [])]
        self.needs = {}
        for flag, spec in raw["needs"].items():
            self.needs[flag] = None if spec == "never" else [self._need(n) for n in spec]
        self.holds = raw.get("holds", {})
        self.depends = {flag: re.compile(rx, re.I) for flag, rx in raw.get("depends", {}).items()}
        self.reported = []   # [(id, hash, name, serials or None for all, why)]: patches the test builds' reports tie to a crash
        for r in raw.get("reported") or []:
            self.reported.append((r["id"], r["hash"], r["name"], set(r["serials"]) if r.get("serials") else None, r.get("why", "")))
        self.fps_rules = fps_pairing.Rules(raw["fps"])
        # {(hash, name): Notes} for frame-rate patches that need a setting and have no Notes of their own (AI-assisted)
        self.fps_notes = {(n["hash"], n["name"]): n["notes"] for n in raw["fps"].get("missing_notes") or []}
        known = {f for f, _ in self.note_rules}
        for flag in known:
            if flag in self.needs or flag in ("unstable", "quality", "conflict") or flag.startswith("dep:"):
                continue
            raise SystemExit("%s: the Notes flag '%s' has no entry in `needs`" % (path, flag))

    @staticmethod
    def _need(text):
        m = re.fullmatch(r"([^/]+)/(.+?) (==|>=|>) (.+?)( if set)?", text)
        if not m:
            raise SystemExit("patch-policy.yml: cannot read the requirement '%s'" % text)
        return m.group(1), m.group(2), m.group(3), m.group(4), bool(m.group(5))

    def kind_of(self, name):
        for kind, hold, why, rx in self.kinds:
            if rx.search(name):
                return kind
        return "other"

    def kind_holds(self, kind):
        for name, hold, why, rx in self.kinds:
            if name == kind:
                return hold
        return True   # 'other': a name nobody classified is held back

    def note_flags(self, notes):
        """The typed sentences of a Notes text: [(flag, sentence)] (a sentence says NOT-needed things in `negate`: those are ignored)."""
        out = []
        for sentence in self.split.split(notes):
            sentence = sentence.strip()
            if not sentence or self.negate.search(sentence):
                continue
            for flag, rx in self.note_rules:
                if rx.search(sentence):
                    out.append((flag, sentence))
                    break
        return out

    def unflagged_cues(self, notes):
        """Sentences that look like a requirement, have no rule, and were not reviewed (for --strict)."""
        out = []
        if not self.cues:
            return out
        for sentence in self.split.split(notes):
            sentence = sentence.strip()
            if not sentence or self.negate.search(sentence) or not self.cues.search(sentence):
                continue
            if any(rx.search(sentence) for _, rx in self.note_rules) or any(rx.search(sentence) for rx in self.reviewed):
                continue
            out.append(sentence)
        return out


def need_ok(need, layer):
    """One requirement ('Video/Vblank Rate > 60') against a game's shipped settings {(section, key): text}. A missing setting fails it, unless `if set`."""
    section, key, op, target, if_set = need
    value = layer.get((section, key))
    if value is None:
        return if_set
    if op == "==":
        try:
            return int(value) == int(target)
        except ValueError:
            return value == target
    try:
        a, b = int(value), int(target)
    except ValueError:
        return False
    return a > b if op == ">" else a >= b


# ----------------------------------------------------------------------------------------------------------------------- the shipped layers
def _text(value):
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, float)):
        return str(value)
    if isinstance(value, str):
        return value
    return None


class Layers:
    """The settings the title ships for a game: the config database's file first, the title's own over it (as the launcher merges them)."""

    def __init__(self, wiki_dir, ship_dir):
        self.dirs = [("wiki", wiki_dir), ("shipped", ship_dir)]
        self.cache = {}

    def sources(self, serial):
        """{(section, key): (text, 'wiki' | 'shipped')}: the later layer replaces the earlier one."""
        if serial in self.cache:
            return self.cache[serial]
        merged = {}
        for name, base in self.dirs:
            path = os.path.join(base, "config_%s.yml" % serial)
            if not os.path.isfile(path):
                continue
            with open(path, encoding="utf-8") as f:
                data = yaml.safe_load(f)
            for section, items in (data or {}).items():
                if not isinstance(items, dict):
                    continue
                for key, value in items.items():
                    t = _text(value)
                    if t is not None:
                        merged[(section, key)] = (t, name)
        self.cache[serial] = merged
        return merged

    def settings_for(self, serial):
        return {k: v[0] for k, v in self.sources(serial).items()}


# ----------------------------------------------------------------------------------------------------------------------- conflicts between patches
def write_set(entry):
    """[(start, end, key)] of the rows that write: the key identifies the content."""
    out = []
    for kind, address, value, size in entry.get("data", []):
        if kind in ("move_file", "hide_file"):
            out.append((("vfs", address), ("vfs", address), (kind, value)))
        elif kind in ("bpex", "alloc", "calloc", "check"):
            continue
        elif address is not None and size:
            out.append((address, address + size, (kind, value)))
    return out


def writes_clash(e1, e2):
    for s1, t1, k1 in write_set(e1):
        for s2, t2, k2 in write_set(e2):
            if isinstance(s1, tuple) or isinstance(s2, tuple):
                if s1 == s2 and k1 != k2:
                    return True
                continue
            if s1 < t2 and s2 < t1 and (s1, t1, k1) != (s2, t2, k2):
                return True
    return False


def find_conflicts(patches):
    """{(i, j)}: patches of one executable (same hash) that share a game and write the same bytes with other content."""
    by_hash = collections.defaultdict(list)
    for i, e in enumerate(patches):
        by_hash[e["hash"]].append(i)
    out = {}
    for h, idx in by_hash.items():
        if len(idx) < 2:
            continue
        ctx = {i: {(s, v) for t, s, vs in patches[i]["games"] for v in vs} for i in idx}
        for a in range(len(idx)):
            for b in range(a + 1, len(idx)):
                i, j = idx[a], idx[b]
                shared = ctx[i] & ctx[j]
                if not shared:   # 'All' matches everything
                    for (s1, v1) in ctx[i]:
                        for (s2, v2) in ctx[j]:
                            if (s1 == s2 or s1 == "All" or s2 == "All") and (v1 == v2 or v1 == "All" or v2 == "All"):
                                shared.add((s1, v1))
                if shared and writes_clash(patches[i], patches[j]):
                    out[(i, j)] = sorted(shared)
    return out


def pairing_clash(a, b):
    """Two frame-rate patches of one executable that need another value of the same setting."""
    pa, pb = a["fps"]["pairing"], b["fps"]["pairing"]
    return any(k in pb and pb[k] != v for k, v in pa.items())


# ----------------------------------------------------------------------------------------------------------------------- the decision
def build_units(patches, policy):
    units = []
    for i, e in enumerate(patches):
        kind = policy.kind_of(e["name"])
        flags = policy.note_flags(e["notes"])
        fps_notes = e["notes"] or policy.fps_notes.get((e["hash"], e["name"]), "")
        fps = fps_pairing.parse(policy.fps_rules, fps_notes, e["config_values"]) if kind == "fps" else None
        for title, serial, versions in e["games"]:
            for version in versions:
                units.append({"i": i, "hash": e["hash"], "name": e["name"], "title": title, "serial": serial, "ver": version, "kind": kind,
                              "flags": [f for f, _ in flags], "group": e["group"], "line": e["line"], "rows": e.get("rows", 0), "fps": fps,
                              "holds": [], "verdict": None})
    return units


def decide(patches, units, policy, layers, profile):
    """Fills each unit's `holds` (every reason that holds, in order) and `verdict` (the first reason, or None: the patch is on)."""
    prof = policy.profiles[profile]
    by_context = collections.defaultdict(list)
    for u in units:
        by_context[(u["serial"], u["ver"])].append(u)
    for u in units:
        S = layers.settings_for(u["serial"]) if u["serial"] != "All" else {}
        kind, flags, holds = u["kind"], set(u["flags"]), u["holds"]
        is_fps = kind == "fps"
        if prof.get("reported"):
            for rid, rhash, rname, rserials, _why in policy.reported:
                if u["hash"] == rhash and u["name"] == rname and (rserials is None or u["serial"] in rserials):
                    holds.append("reported:" + rid)
        if prof["kinds"] and policy.kind_holds(kind):
            holds.append("kind:" + kind)
        if not is_fps:
            for f in prof["notes"]:
                if f in flags:
                    holds.append("notes:" + f)
        for pkind, needs, reason in policy.pairing:
            if kind == pkind and not all(need_ok(n, S) for n in needs):
                holds.append(reason)
        if is_fps:
            # The owner's rule of 2026-10-16: a frame-rate patch is on, with the settings its Notes ask for. Held back only when those cannot be turned into
            # settings. (The settings are set when the patch is applied, whichever module it patches: ps5/platform/ps5_patch_defaults.cpp.)
            if u["fps"]["status"] == "held":
                holds.append("fps:" + u["fps"]["issues"][0][0])
        for f in sorted(flags):
            if f in ("unstable", "quality") or f.startswith("dep:"):
                continue
            if f == "conflict" and is_fps:
                continue   # two frame-rate patches that exclude each other: the first in the file stays on (below)
            if is_fps and f in policy.fps_flags:
                continue   # read by the pairing
            if f == "stretch" and kind == "aspect":
                continue   # the same cause as the aspect pairing
            if f == "conflict":
                continue
            needs = policy.needs.get(f)
            if needs is None or not all(need_ok(n, S) for n in needs):
                holds.append("paired:" + f)
        if "conflict" in flags and not is_fps:
            holds.append(policy.holds.get("conflict", "notes:conflict"))
        u["verdict"] = holds[0] if holds else None

    # 'Must be used with X': X must be on in the same game and version (to a fixpoint)
    changed = True
    while changed:
        changed = False
        for u in units:
            if u["verdict"] is not None:
                continue
            for f in u["flags"]:
                rx = policy.depends.get(f)
                if rx is None:
                    continue
                if not any(o["verdict"] is None and o is not u and rx.search(o["name"]) for o in by_context[(u["serial"], u["ver"])]):
                    u["holds"].append("paired:" + f)
                    u["verdict"] = "paired:" + f
                    changed = True

    # Alternatives: per game and version, patches of one Group, and patches that write the same bytes with other content, cannot all be on (the engine
    # runs one of a Group, an arbitrary one). The specific serial and version first, then file order; the first stays on. The same for frame-rate patches
    # whose Notes say they must not be combined, and for those of one executable that need another value of the same setting.
    conflicts = collections.defaultdict(set)
    for (i, j) in find_conflicts(patches):
        conflicts[i].add(j)
        conflicts[j].add(i)
    for members in by_context.values():
        live = [u for u in members if u["verdict"] is None]
        live.sort(key=lambda x: (x["serial"] == "All", x["ver"] == "All", x["line"]))
        kept = []
        for u in live:
            clash = None
            for o in kept:
                if u["group"] and u["group"] == o["group"]:
                    clash = "conflict:group"
                    break
                if o["i"] in conflicts[u["i"]] and o["hash"] == u["hash"]:
                    clash = "conflict:writes"
                    break
                if u["kind"] == "fps" and o["kind"] == "fps":
                    if "conflict" in u["flags"] or "conflict" in o["flags"]:
                        clash = "conflict:notes"
                        break
                    if o["hash"] == u["hash"] and pairing_clash(o, u):
                        clash = "conflict:pairing"
                        break
            if clash:
                u["holds"].append(clash)
                u["verdict"] = clash
            else:
                kept.append(u)
    return units


# ----------------------------------------------------------------------------------------------------------------------- old and new settings
def old_new(policy, layers, serial, pairing):
    """[(key, old, new, where the old value comes from)] for a pairing: the game's shipped file, then the config database's, then RPCS3's own default."""
    out = []
    sources = layers.sources(serial) if serial != "All" else {}
    for key, new in pairing.items():
        section, name = key.split("/", 1)
        if (section, name) in sources:
            old, where = sources[(section, name)]
        else:
            old, where = policy.fps_rules.settings[key]["default"], "RPCS3 default"
        out.append((key, old, new, where))
    return out


# ----------------------------------------------------------------------------------------------------------------------- the files
def tsv_rows(units):
    rows = []
    seen = set()
    for u in sorted((x for x in units if x["verdict"] is None), key=lambda x: x["line"]):
        key = (u["hash"], u["name"], u["title"], u["serial"], u["ver"])
        if key in seen:
            continue
        seen.add(key)
        pairing = fps_pairing.pairing_text(u["fps"]["pairing"]) if u["fps"] and u["fps"]["pairing"] else NO_PAIRING
        row = key + (u["kind"], pairing)
        for field in row:
            if "\t" in field or "\n" in field or "\r" in field:
                raise SystemExit("a tab or a line break in %r: the list cannot hold it" % (row,))
        rows.append(row)
    return rows


def tsv_text(units, patch_sha, profile, version):
    rows = tsv_rows(units)
    fps_rows = sum(1 for r in rows if r[5] == "fps")
    paired = sum(1 for r in rows if r[6] != NO_PAIRING)
    head = [
        "# RPCS3-PS5 recommended patches. Generated by tools/ps5/make-patch-defaults.py from tools/ps5/patch-policy.yml: do not edit.",
        "# profile %s; patch database game_patches/patch.yml: Version %s, sha256 %s; rows %d; frame-rate rows %d; with a pairing %d" % (profile, version, patch_sha, len(rows), fps_rows, paired),
        "# One patch for one game and app version per line: hash, patch, game title, serial, app version (the keys of RPCS3's patch_config.yml), the patch's kind, and",
        "# the settings a frame-rate patch needs ('Section/Key=value' separated by ';', or '-'). It is on unless the person's config/patch_config.yml says",
        "# Enabled: false for it; the settings are set when the patch is applied (ps5/platform/ps5_patch_defaults.cpp).",
    ]
    return "\n".join(head + ["\t".join(r) for r in rows]) + "\n", len(rows)


def source_text(url, date, sha, size, lines, version):
    return "\n".join([
        "RPCS3's patch database, as RPCS3 distributes it: game_patches/patch.yml is that file, unchanged (the credits of every patch's author are inside it).",
        "",
        "url       %s   (the call RPCS3's Patch Manager makes: format version 1.2)" % url,
        "retrieved %s" % date,
        "format    Version: %s" % version,
        "bytes     %d (%d lines)" % (size, lines),
        "sha256    %s" % sha,
        "",
        "Use it: put a newer download over it and run  python3 tools/ps5/make-patch-defaults.py --import <the new file> --url <url> --date <date>",
        "(the patch list in patch_defaults.tsv is made again from it; tools/ps5/check-patch-db.sh checks both). The title reads RPCS3's patch server only when the person asks (System Update > Download patches and settings: <root>/patches/downloaded/patch.yml, loaded before this file).",
        "The file is not changed by any tool of this project.",
        ""])


def write_atomic(path, data):
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def counts_of(db, patches):
    tc = collections.Counter()
    for e in patches:
        for k, v in e["types"].items():
            tc[k] += v
    return {
        "patches": len(patches),
        "hash_keys": len({e["hash"] for e in patches}),
        "units": sum(1 for _ in patch_db.units_of(db)),
        "data_rows": sum(e["rows"] for e in patches),
        "load_refs": tc["load"],
        "helper_maps": len(db["odd_top"]),
        "repeated_blocks": len(db["dup_hash_blocks"]),
        "replaced_units": sum(len(g[2]) for e in patches for g in e["replaced"]),
    }


def summary_of(units):
    on = [u for u in units if u["verdict"] is None]
    return {
        "rows": len(on),
        "patches": len({(u["hash"], u["name"]) for u in on}),
        "games": len({u["serial"] for u in on if u["serial"] != "All"}),
    }


def fps_summary_of(units):
    fps = [u for u in units if u["kind"] == "fps"]
    on = [u for u in fps if u["verdict"] is None]
    paired = [u for u in on if u["fps"]["pairing"]]
    return {
        "fps_rows": len(fps),
        "fps_rows_on": len(on),
        "fps_patches_on": len({(u["hash"], u["name"]) for u in on}),
        "fps_games_on": len({u["serial"] for u in on if u["serial"] != "All"}),
        "fps_rows_paired": len(paired),
        "fps_games_paired": len({u["serial"] for u in paired if u["serial"] != "All"}),
    }


def read_golden(path):
    out = {}
    if os.path.isfile(path):
        for line in open(path, encoding="utf-8"):
            line = line.split("#")[0].strip()
            if line:
                k, v = line.split()
                out[k] = int(v)
    return out


# ----------------------------------------------------------------------------------------------------------------------- reports
def review_files(out_dir, patches, units_rec, units_lit, db, policy, layers):
    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "policy-units.tsv"), "w", encoding="utf-8", newline="\n") as f:
        f.write("hash\tname\ttitle\tserial\tversion\tkind\tgroup\tverdict\tholds\tpairing\n")
        for u in units_rec:
            pairing = fps_pairing.pairing_text(u["fps"]["pairing"]) if u["fps"] and u["fps"]["pairing"] else NO_PAIRING
            f.write("\t".join([u["hash"], u["name"], u["title"], u["serial"], u["ver"], u["kind"], u["group"], u["verdict"] or "ON", ",".join(u["holds"]), pairing]) + "\n")
    by_name = collections.defaultdict(lambda: [0, 0, 0, 0, ""])
    for u in units_rec:
        row = by_name[u["name"]]
        row[1] += 1
        row[2] += 1 if u["verdict"] is None else 0
        row[4] = u["kind"]
    lit_on = collections.Counter(u["name"] for u in units_lit if u["verdict"] is None)
    pcount = collections.Counter(e["name"] for e in patches)
    with open(os.path.join(out_dir, "names-kinds.tsv"), "w", encoding="utf-8", newline="\n") as f:
        f.write("name\tkind\tpatches\tunits\ton_recommended\ton_literal\n")
        for name, row in sorted(by_name.items(), key=lambda kv: (kv[1][4], -kv[1][1], kv[0])):
            f.write("%s\t%s\t%d\t%d\t%d\t%d\n" % (name, row[4], pcount[name], row[1], row[2], lit_on[name]))

    # The frame-rate report: one line per patch (what the parser made of its Notes), one per unit (what happened to it).
    fps_patches = collections.OrderedDict()
    for u in units_rec:
        if u["kind"] != "fps":
            continue
        e = patches[u["i"]]
        row = fps_patches.setdefault(u["i"], {"e": e, "fps": u["fps"], "units": 0, "on": 0, "holds": collections.Counter()})
        row["units"] += 1
        if u["verdict"] is None:
            row["on"] += 1
        else:
            row["holds"][u["verdict"]] += 1
    with open(os.path.join(out_dir, "fps-patches.tsv"), "w", encoding="utf-8", newline="\n") as f:
        f.write("hash\tname\tline\tgroup\tstatus\tpairing\tderived\tissues\tunits\tunits_on\tholds\tnotes\n")
        for i, row in fps_patches.items():
            e, r = row["e"], row["fps"]
            f.write("\t".join([e["hash"], e["name"], str(e["line"]), e["group"], r["status"], fps_pairing.pairing_text(r["pairing"]) or NO_PAIRING,
                               ",".join(r["derived"].keys()), "; ".join("%s: %s" % (c, w) for c, w, _ in r["issues"]) or "-", str(row["units"]), str(row["on"]),
                               ",".join("%s %d" % kv for kv in sorted(row["holds"].items())) or "-", e["notes"].replace("\n", " / ").replace("\t", " ")]) + "\n")


def fps_numbers(units, label):
    out = []
    fps = [u for u in units if u["kind"] == "fps"]
    lock = [u for u in units if u["kind"] == "fps_lock"]
    out.append("#### FRAME-RATE PATCHES (%s profile)" % label)
    out.append("rows of the kind 'fps' (Unlock FPS, 60 FPS, 120 FPS, Variable FPS, timestep and delta-time patches, Native PS3 Timing): %d rows, %d patches" %
               (len(fps), len({(u['hash'], u['name']) for u in fps})))
    out.append("rows of the kind 'fps_lock' (30 FPS, 50 FPS: patches that lock a lower rate; not raise/lift patches, held back): %d" % len(lock))
    status_rows = collections.Counter(u["fps"]["status"] for u in fps)
    status_patches = collections.Counter()
    seen = set()
    for u in fps:
        k = (u["hash"], u["name"])
        if k not in seen:
            seen.add(k)
            status_patches[u["fps"]["status"]] += 1
    out.append("what the parser made of the Notes (rows / patches):")
    out.append("   pairing  (the Notes ask for settings, or describe them): %d rows / %d patches" % (status_rows["pairing"], status_patches["pairing"]))
    out.append("   none     (the Notes ask for nothing, or are empty)     : %d rows / %d patches" % (status_rows["none"], status_patches["none"]))
    out.append("   held     (ambiguous / contradicting / unsupported)     : %d rows / %d patches" % (status_rows["held"], status_patches["held"]))
    keys_rows = collections.Counter()
    keys_patches = collections.Counter()
    seen = set()
    derived_rows = collections.Counter()
    for u in fps:
        for k in u["fps"]["pairing"]:
            keys_rows[k] += 1
            if k in u["fps"]["derived"]:
                derived_rows[k] += 1
        if (u["hash"], u["name"]) not in seen:
            seen.add((u["hash"], u["name"]))
            for k in u["fps"]["pairing"]:
                keys_patches[k] += 1
    out.append("settings named (rows / patches / of the rows, derived from a description):")
    for k in sorted(keys_rows):
        out.append("   %-26s %4d rows / %3d patches / %3d derived" % (k, keys_rows[k], keys_patches[k], derived_rows[k]))
    paired = [u for u in fps if u["fps"]["status"] == "pairing"]
    only_derived = [u for u in paired if all(k in u["fps"]["derived"] for k in u["fps"]["pairing"])]
    out.append("pairing rows whose settings the Notes ask for: %d; whose only setting is worked out from 'half the Vblank frequency': %d" % (len(paired) - len(only_derived), len(only_derived)))
    issue_rows = collections.Counter(code for u in fps for code in {c for c, _, _ in u["fps"]["issues"]})
    out.append("rows held back by what the Notes ask for: %s" % (", ".join("%s %d" % kv for kv in sorted(issue_rows.items())) or "none"))
    verdict = collections.Counter(u["verdict"] or "ON" for u in fps)
    out.append("verdicts of the fps rows:")
    for k, n in verdict.most_common():
        out.append("   %5d  %s" % (n, k))
    s = fps_summary_of(units)
    out.append("ON: %(fps_rows_on)d rows, %(fps_patches_on)d patches, %(fps_games_on)d games; with a pairing: %(fps_rows_paired)d rows, %(fps_games_paired)d games" % s)
    return out


def numbers_text(db, patches, units_rec, units_lit):
    out = []
    c = counts_of(db, patches)
    out.append("#### THE FILE")
    out.append("Version %s, %d bytes, %d lines; patches %d, hash keys %d, units %d, data rows %d, load references %d, helper maps %d, repeated blocks %d" %
               (db["version"], db["bytes"], db["lines"], c["patches"], c["hash_keys"], c["units"], c["data_rows"], c["load_refs"], c["helper_maps"], c["repeated_blocks"]))
    out.append("units RPCS3's loader drops (a serial a game lists twice keeps its last list of versions; the earlier list's other versions are no units): %d" % c["replaced_units"])
    for name, units in (("recommended", units_rec), ("literal", units_lit)):
        s = summary_of(units)
        out.append("")
        out.append("#### %s: units on %d of %d (%.1f%%); patches %d of %d; games %d" % (name, s["rows"], len(units), 100.0 * s["rows"] / len(units), s["patches"],
                                                                                   len({(u['hash'], u['name']) for u in units}), s["games"]))
        verdicts = collections.Counter(u["verdict"] or "ON" for u in units)
        for k, n in verdicts.most_common():
            out.append("%7d  %s" % (n, k))
    # the ladder, from the literal profile (only what cannot run holds a unit back) to the recommended one
    out.append("")
    out.append("#### THE LADDER (units)")
    lit = collections.Counter(u["verdict"] or "ON" for u in units_lit)
    out.append("all units in the file: %d" % len(units_lit))
    paired = {k: n for k, n in lit.items() if k.startswith("paired:")}
    out.append("  - aspect-ratio / field-of-view patches (Stretch To Display Area): %d" % lit["paired:aspect"])
    out.append("  - other hard requirements no shipped layer meets: %d (%s)" % (sum(n for k, n in paired.items() if k != "paired:aspect"),
                                                                                  ", ".join("%s %d" % (k[7:], n) for k, n in sorted(paired.items()) if k != "paired:aspect")))
    out.append("  - frame-rate patches whose Notes cannot be turned into settings: %d (%s)" % (sum(n for k, n in lit.items() if k.startswith("fps:")),
                                                                                              ", ".join("%s %d" % (k[4:], n) for k, n in sorted(lit.items()) if k.startswith("fps:"))))
    out.append("  - cannot be on together: %d (%s)" % (sum(n for k, n in lit.items() if k.startswith("conflict:")),
                                                       ", ".join("%s %d" % (k[9:], n) for k, n in sorted(lit.items()) if k.startswith("conflict:"))))
    out.append("  - Notes that say it conflicts with another patch: %d" % sum(n for k, n in lit.items() if k.startswith("notes:")))
    out.append("  = %d units on in the literal profile" % lit["ON"])
    if sum(n for k, n in lit.items() if k != "ON") + lit["ON"] != len(units_lit) or any(
            not k.startswith(("paired:", "fps:", "conflict:", "notes:")) for k in lit if k != "ON"):
        out.append("  ! the ladder does not add up: a verdict of the literal profile has no line above (%s)" % ", ".join(sorted(k for k in lit if k != "ON")))
    kinds = collections.Counter()
    for u in units_lit:
        if u["verdict"] is not None:
            continue
        flags = set(u["flags"])
        if u["kind"] in ("tool", "taste", "online", "mod", "other", "fps_lock"):
            kinds[u["kind"]] += 1
        elif u["kind"] != "fps" and "unstable" in flags:
            kinds["unstable"] += 1
        elif u["kind"] != "fps" and "quality" in flags:
            kinds["quality"] += 1
    # held back only because a test build's reports tie the patch to a crash (patch-policy.yml, `reported`)
    kinds["reported"] = sum(1 for u in units_rec if (u["verdict"] or "").startswith("reported:") and len(u["holds"]) == 1)
    for k in ("tool", "taste", "online", "mod", "fps_lock", "other", "unstable", "quality", "reported"):
        out.append("  - held back by the recommended profile, %s: %d" % (k, kinds[k]))
    out.append("  = %d units on in the recommended profile" % (lit["ON"] - sum(kinds.values())))
    out.append("")
    out.append("#### BY KIND (patches, units, on in the recommended profile, on in the literal one)")
    kp = collections.Counter()
    ku = collections.Counter()
    kr = collections.Counter()
    kl = collections.Counter()
    seen = set()
    for u in units_rec:
        ku[u["kind"]] += 1
        kr[u["kind"]] += 1 if u["verdict"] is None else 0
        if (u["hash"], u["name"]) not in seen:
            seen.add((u["hash"], u["name"]))
            kp[u["kind"]] += 1
    for u in units_lit:
        kl[u["kind"]] += 1 if u["verdict"] is None else 0
    for k in sorted(ku):
        out.append("  %-8s patches %4d  units %4d  on(recommended) %4d  on(literal) %4d" % (k, kp[k], ku[k], kr[k], kl[k]))
    out.append("")
    out.extend(fps_numbers(units_rec, "recommended"))
    return "\n".join(out) + "\n"


def games_text(units):
    games = collections.OrderedDict()
    for u in units:
        if u["verdict"] is not None or u["serial"] == "All":
            continue
        g = games.setdefault((u["title"], u["serial"]), collections.OrderedDict())
        g.setdefault(u["name"], []).append(u)
    return games


def list_text(units, patches, db, policy, layers):
    """The readable table (PATCH-LIST.txt): per game, the patches that are on (with the frame-rate settings and the values they replace), and what is held."""
    games = games_text(units)
    allpatch = collections.OrderedDict()
    for u in units:
        if u["verdict"] is None and u["serial"] == "All":
            allpatch.setdefault(u["name"], 0)
            allpatch[u["name"]] += 1
    lines = ["Patches that are on by default, per game (from RPCS3's patch database; the person's own config/patch_config.yml always wins).",
             "A frame-rate patch (Unlock FPS, 60 FPS, ...) shows the settings it brings, 'old -> new', where the old value is the one the game had from",
             "its shipped file (shipped), the RPCS3 wiki's file (wiki) or RPCS3's own default (default). New values are set when the patch is applied.", "",
             "%-9s  %-44s  %s" % ("Serial", "Game", "Patches (app versions)")]
    lines.append("-" * 118)
    for (title, serial), patches_on in sorted(games.items(), key=lambda kv: (kv[0][0].lower(), kv[0][1])):
        first = True
        for name, us in patches_on.items():
            vs = sorted({u["ver"] for u in us})
            vtext = "all versions" if vs == ["All"] else ", ".join(vs)
            pairing = us[0]["fps"]["pairing"] if us[0]["fps"] else {}
            extra = ""
            if pairing:
                parts = []
                for key, old, new, where in old_new(policy, layers, serial, pairing):
                    short = key.split("/", 1)[1]
                    parts.append("%s %s -> %s" % (short, old, new) if old != new else "%s %s (as before)" % (short, new))
                extra = "   [" + "; ".join(parts) + "]"
            lines.append("%-9s  %-44s  %s (%s)%s" % (serial if first else "", (title if first else "")[:44], name, vtext, extra))
            first = False
    lines.append("")
    lines.append("Every game: " + (", ".join("%s (%d executables)" % (n, c) for n, c in allpatch.items()) if allpatch else "none"))

    # frame-rate patches that exclude each other: the first in the file stays on
    lines.append("")
    lines.append("FRAME-RATE PATCHES THAT EXCLUDE EACH OTHER (the first one in RPCS3's file stays on; the others are off for that game and version)")
    lines.append("-" * 118)
    by_ctx = collections.defaultdict(list)
    for u in units:
        if u["kind"] == "fps":
            by_ctx[(u["serial"], u["ver"])].append(u)
    n = 0
    for (serial, ver), us in sorted(by_ctx.items()):
        off = [u for u in us if u["verdict"] and u["verdict"].startswith("conflict:")]
        if not off:
            continue
        on = [u for u in us if u["verdict"] is None]
        n += 1
        lines.append("%s %s (%s): on: %s" % (serial, ver, us[0]["title"], "; ".join("%s%s" % (u["name"], " [" + fps_pairing.pairing_text(u["fps"]["pairing"]) + "]" if u["fps"]["pairing"] else "") for u in on) or "none"))
        for u in off:
            lines.append("      off: %s (%s)%s" % (u["name"], u["verdict"], " [" + fps_pairing.pairing_text(u["fps"]["pairing"]) + "]" if u["fps"]["pairing"] else ""))
    if not n:
        lines.append("none")

    # frame-rate patches held back because the Notes cannot be turned into settings
    lines.append("")
    lines.append("FRAME-RATE PATCHES HELD BACK BECAUSE THEIR NOTES CANNOT BE TURNED INTO SETTINGS (game, patch, reason, the Notes)")
    lines.append("-" * 118)
    n = 0
    for u in sorted((x for x in units if x["kind"] == "fps" and x["verdict"] and x["verdict"].startswith("fps:")), key=lambda x: (x["title"].lower(), x["name"])):
        n += 1
        e = patches[u["i"]]
        why = "; ".join("%s: %s" % (c, w) for c, w, _ in u["fps"]["issues"]) if u["fps"]["issues"] else u["verdict"]
        lines.append("%s %s (%s): %s -- %s" % (u["serial"], u["ver"], u["title"], u["name"], why))
        lines.append("      Notes: %s" % (e["notes"].replace("\n", " / ") or "(none)"))
    if not n:
        lines.append("none")

    # patches that lock a lower frame rate
    lines.append("")
    lines.append("PATCHES THAT LOCK A LOWER FRAME RATE (30 FPS, 50 FPS): not raise/lift patches, off")
    lines.append("-" * 118)
    n = 0
    for u in sorted((x for x in units if x["kind"] == "fps_lock"), key=lambda x: (x["title"].lower(), x["name"])):
        n += 1
        lines.append("%s %s (%s): %s" % (u["serial"], u["ver"], u["title"], u["name"]))
    if not n:
        lines.append("none")

    # the values a frame-rate pairing replaces
    lines.append("")
    lines.append("GAMES WHOSE SHIPPED FRAME LIMIT / VBLANK / CLOCKS SCALE / NTSC FIXUP A PAIRING REPLACES (old value from the game's shipped file or the wiki's file)")
    lines.append("-" * 118)
    n = 0
    seen = set()
    for (title, serial), patches_on in sorted(games.items(), key=lambda kv: (kv[0][0].lower(), kv[0][1])):
        for name, us in patches_on.items():
            pairing = us[0]["fps"]["pairing"] if us[0]["fps"] else {}
            for key, old, new, where in old_new(policy, layers, serial, pairing):
                if where != "RPCS3 default" and old != new and (serial, key, new) not in seen:
                    seen.add((serial, key, new))
                    n += 1
                    lines.append("%s %s: %s %s -> %s (%s, set by %s)" % (serial, title, key, old, new, where, name))
    if not n:
        lines.append("none")
    return "\n".join(lines) + "\n"


# ----------------------------------------------------------------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--profile", choices=("recommended", "literal"), default="recommended")
    ap.add_argument("--patch-yml", default=DEFAULT_PATCH_YML)
    ap.add_argument("--policy", default=DEFAULT_POLICY)
    ap.add_argument("--out", default=DEFAULT_OUT)
    ap.add_argument("--golden", default=DEFAULT_GOLDEN)
    ap.add_argument("--wiki", default=WIKI_DIR)
    ap.add_argument("--shipped", default=SHIP_DIR)
    ap.add_argument("--review", metavar="DIR")
    ap.add_argument("--list", metavar="FILE")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--import", dest="import_file", metavar="NEW.yml")
    ap.add_argument("--url", default=UPSTREAM_URL)
    ap.add_argument("--date", default="")
    a = ap.parse_args()

    src_path = a.patch_yml
    imported = None
    if a.import_file:
        with open(a.import_file, "rb") as f:
            imported = f.read()
        src_bytes = imported
    else:
        with open(src_path, "rb") as f:
            src_bytes = f.read()
    # RPCS3's file has LF line endings; git on Windows may write a working copy with CRLF. The sha256 below (and SOURCE.txt's) is of the LF form, the
    # one RPCS3 distributes, so that the checks give the same answer on either.
    canon = src_bytes.replace(b"\r\n", b"\n")
    sha = hashlib.sha256(canon).hexdigest()
    text = canon.decode("utf-8")
    db = patch_db.read(text)
    problems = []

    if db["version"] != SUPPORTED_VERSION:
        problems.append("the database says Version %s, this build reads %s: RPCS3's loader would refuse the whole file" % (db["version"], SUPPORTED_VERSION))
    patches = patch_db.patches_of(db)
    refused = [e for e in patches if e["issues"]]
    if refused:
        problems.append("%d patches the loader would refuse, e.g. %s: %s" % (len(refused), refused[0]["name"], "; ".join(refused[0]["issues"][:2])))
    if problems:
        for p in problems:
            print("make-patch-defaults.py: " + p, file=sys.stderr)
        if a.strict or db["version"] != SUPPORTED_VERSION:
            return 1

    policy = Policy(a.policy)
    layers = Layers(a.wiki, a.shipped)
    units = decide(patches, build_units(patches, policy), policy, layers, a.profile)
    units_rec = units if a.profile == "recommended" else decide(patches, build_units(patches, policy), policy, layers, "recommended")
    units_lit = units if a.profile == "literal" else decide(patches, build_units(patches, policy), policy, layers, "literal")

    other = sorted({u["name"] for u in units if u["kind"] == "other"})
    unflagged = collections.OrderedDict()
    for u in units_rec:
        if u["verdict"] is None and u["kind"] != "fps":
            for s in policy.unflagged_cues(patches[u["i"]]["notes"]):
                unflagged.setdefault(s, patches[u["i"]]["name"])
    unparsed = collections.OrderedDict()
    for u in units_rec:
        if u["kind"] == "fps":
            for code, why, sentence in u["fps"]["issues"]:
                if code == "unparsed":
                    unparsed.setdefault(sentence, patches[u["i"]]["name"])
    if other:
        print("make-patch-defaults.py: %d patch name(s) no kind knows (held back): %s" % (len(other), "; ".join(other[:8])), file=sys.stderr)
    if unflagged:
        print("make-patch-defaults.py: %d sentence(s) of patches that are on look like a requirement and no rule knows them:" % len(unflagged), file=sys.stderr)
        for s, name in list(unflagged.items())[:12]:
            print("   [%s] %s" % (name, s[:160]), file=sys.stderr)
    if unparsed:
        print("make-patch-defaults.py: %d sentence(s) of frame-rate patches look like a requirement and no `fps` rule reads them (those patches are held back):" % len(unparsed), file=sys.stderr)
        for s, name in list(unparsed.items())[:12]:
            print("   [%s] %s" % (name, s[:160]), file=sys.stderr)
    if a.strict and (other or unflagged or unparsed):
        return 1

    tsv, rows = tsv_text(units, sha, a.profile, db["version"])
    summary = summary_of(units)
    fsum = fps_summary_of(units)
    c = counts_of(db, patches)
    print("%s profile: %d of %d rows on; %d patches; %d games (file: %d patches, %d units, %d data rows); frame-rate rows on %d (%d with a pairing, %d games)" %
          (a.profile, summary["rows"], len(units), summary["patches"], summary["games"], c["patches"], c["units"], c["data_rows"], fsum["fps_rows_on"], fsum["fps_rows_paired"],
           fsum["fps_games_paired"]))

    status = 0
    out_dir = a.out
    tsv_path = os.path.join(out_dir, "patch_defaults.tsv")
    source_path = os.path.join(out_dir, "SOURCE.txt")

    if a.check:
        with open(src_path, "rb") as f:
            on_disk = f.read()
        if on_disk != src_bytes:
            print("CHECK: %s is not the file that was read" % src_path)
            status = 1
        if not os.path.isfile(tsv_path) or open(tsv_path, "rb").read().replace(b"\r\n", b"\n") != tsv.encode("utf-8"):
            print("CHECK: %s differs from what the policy gives (run tools/ps5/make-patch-defaults.py and review the change)" % tsv_path)
            status = 1
        if not os.path.isfile(source_path) or sha not in open(source_path, encoding="utf-8").read():
            print("CHECK: %s does not name the sha256 of game_patches/patch.yml (%s)" % (source_path, sha))
            status = 1
        golden = read_golden(a.golden)
        mine = dict(c)
        mine.update({"rows_" + a.profile: summary["rows"], "patches_" + a.profile: summary["patches"], "games_" + a.profile: summary["games"]})
        mine.update({"fps_" + k[4:] + "_" + a.profile if k.startswith("fps_") else k: v for k, v in fsum.items()})
        if a.profile == "recommended":
            lit = summary_of(units_lit)
            mine.update({"rows_literal": lit["rows"], "patches_literal": lit["patches"], "games_literal": lit["games"]})
        for k, v in golden.items():
            if k in mine and mine[k] != v:
                print("CHECK: %s is %d, the golden file says %d" % (k, mine[k], v))
                status = 1
        print("CHECK: %s" % ("all files are what the policy gives" if status == 0 else "FAILED"))
    else:
        if imported is not None and os.path.abspath(a.import_file) != os.path.abspath(src_path):
            os.makedirs(out_dir, exist_ok=True)
            write_atomic(src_path, imported)   # byte for byte
        os.makedirs(out_dir, exist_ok=True)
        write_atomic(tsv_path, tsv.encode("utf-8"))
        if imported is not None or not os.path.isfile(source_path):
            date = a.date or "unknown"
            write_atomic(source_path, source_text(a.url, date, sha, len(canon), db["lines"], db["version"]).encode("utf-8"))
        print("wrote %s (%d bytes, %d rows)%s" % (tsv_path, len(tsv.encode("utf-8")), rows, "" if imported is None else "; the new database is in place"))

    if a.review:
        review_files(a.review, patches, units_rec, units_lit, db, policy, layers)
        with open(os.path.join(a.review, "numbers.txt"), "w", encoding="utf-8", newline="\n") as f:
            f.write(numbers_text(db, patches, units_rec, units_lit))
        print("review files in %s" % a.review)
    if a.list:
        with open(a.list, "w", encoding="utf-8", newline="\n") as f:
            f.write(list_text(units, patches, db, policy, layers))
        print("wrote %s" % a.list)
    return status


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env bash
# RPCS3-PS5: makes the title folder from the linked ELF (build-ps5/rpcs3_ps5.elf).
#
#   package-title.sh --elf FILE --out DIR --work DIR --sdk DIR --vulkan DIR --sce-sys DIR [--helper FILE]
#
# Writes <out>/<title ID>/:
#   eboot.bin              the title: the ELF converted to the console's module format and fake-signed
#   sce_module/libc.prx    the clean-room libc runtime PS5 homebrew titles load
#   sce_sys/               param.json and icon0.png (rpcs3/ps5/title/sce_sys), and pic0.dds when PS5_PIC0 is set
#   game_configs/          the settings known games need (rpcs3/ps5/title/game_configs/config_<title ID>.yml)
#   cheats/                PS5SX3's own cheat files (rpcs3/ps5/title/cheats), some on by default (on_by_default.tsv)
#   Icons/ui/              RPCS3's interface pictures (bin/Icons/ui), which the title copies into <root>/Icons/ui/ for its dialogs
#   PS5SX3-Installer.elf   PS5SX3 TB10: the installer Settings > System Update starts, when PS5_INSTALLER_ELF names it (below)
#   PS5SX3Helper.elf       PS5SX3 TB10: the PS5SX3 Helper (--helper; rpcs3/ps5/helper), which the title sends to the console's ELF loader
#                          when it starts (PS3 discs): a program of its own (GPL-3.0-or-later), never linked into the title. It goes in
#                          after tools/ps5/check-loader-elf.py's check (an ELF that ends at its section table, its launch block once).
#                          Without --helper the title is packaged without it, and says so in its log when it would start it.
# and <out>/<title ID>.sha256, the digests of those files.
#
# PS5_PIC0=FILE (optional) is the home screen's background while the title is selected: a 3840x2160 BC7 DDS.
# It is not kept in this tree (8 MB); the shipped one is the red ribbons picture that goes with icon0.png.
#
# PS5_INSTALLER_ELF=FILE (PS5SX3 TB10) is the installer the title starts for Settings > System Update (tools/ps5/installer: `make ps5` there
# writes build/ps5/PS5SX3-Installer.elf). It goes into the title folder as PS5SX3-Installer.elf, after the same check as its build's (an ELF64
# that ends at its section table, with its launch block once). A program of its own (GPL-3.0-or-later), never linked into the title. Without
# it the title is packaged as before, and Check for updates says the installer is missing when there is an update.
#
# The conversion, signing and runtime come from PS5_Vulkan's host tools (tooling/native there): ps5-native-tool
# and libc_builder, built here from that checkout with the host compiler and the host's zlib, and run with the
# values PS5_Vulkan's and PS5_RetroArch's title builds use. libc.prx is rebuilt from its recorded API surface and
# checked against the digests PS5_Vulkan records for it (tools/rebuild-libc.sh there).
#
# Copyright (C) 2026 swordpdf, Phillow
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

elf="" out="" work="" sdk="" vulkan="" sce_sys="" helper=""

while (( $# )); do
	case $1 in
		--elf) elf=$2; shift 2 ;;
		--out) out=$2; shift 2 ;;
		--work) work=$2; shift 2 ;;
		--sdk) sdk=$2; shift 2 ;;
		--vulkan) vulkan=$2; shift 2 ;;
		--sce-sys) sce_sys=$2; shift 2 ;;
		--helper) helper=$2; shift 2 ;;
		*) echo "package-title.sh: unknown option $1" >&2; exit 2 ;;
	esac
done

for var in elf out work sdk vulkan sce_sys; do
	[[ -n ${!var} ]] || { echo "package-title.sh: --${var//_/-} is required" >&2; exit 2; }
done

[[ -f $elf ]] || { echo "package-title.sh: no ELF at $elf" >&2; exit 2; }
[[ -f $sce_sys/param.json && -f $sce_sys/icon0.png ]] || { echo "package-title.sh: $sce_sys needs param.json and icon0.png" >&2; exit 2; }

native="$vulkan/tooling/native"
module_sdk=0x02000009
companion_sdk=0x08050001
fself_magic=0x1D3D154F
libc_raw_sha256=8ee6e124993e1af26420cb455890fd002f5d6c7e78883c860ce45734e7d002bb
libc_signed_sha256=e6ff45d16adf687855cc3b33b0c8a4132b6504360b221e0a34c7e99fb3ba0036

title_id=$(python3 - "$sce_sys" <<'PY'
import json, re, struct, sys
from pathlib import Path
root = Path(sys.argv[1])
param = json.loads((root / "param.json").read_text())
title = param.get("titleId", "")
if not re.fullmatch(r"PPSA\d{5}", title):
    raise SystemExit("param.json: titleId must be PPSA followed by five digits")
if f"-{title}_" not in param.get("contentId", ""):
    raise SystemExit("param.json: contentId must contain the titleId")
icon = (root / "icon0.png").read_bytes()
if icon[:8] != b"\x89PNG\r\n\x1a\n" or struct.unpack(">II", icon[16:24]) != (512, 512):
    raise SystemExit("icon0.png must be a 512x512 PNG")
print(title)
PY
)

mkdir -p "$work"

# The host tools, rebuilt when their sources or the compiler change.
cxx=${HOST_CXX:-$(command -v clang++ || command -v g++ || true)}
[[ -n $cxx ]] || { echo "package-title.sh: no host C++ compiler (set HOST_CXX)" >&2; exit 2; }

stamp=$({ sha256sum "$native"/*.cpp "$native"/*.hpp "$native"/*.h 2>/dev/null; "$cxx" --version; } | sha256sum | cut -d' ' -f1)
tool="$work/ps5-native-tool"
builder="$work/libc-builder"

if [[ ! -x $tool || ! -x $builder || ! -f $work/host-tools.stamp || $(<"$work/host-tools.stamp") != "$stamp" ]]; then
	echo "package-title.sh: building PS5_Vulkan's host tools with $cxx"
	"$cxx" -std=c++20 -O2 -Wall -Wextra \
		"$native/native_app_builder.cpp" "$native/self_container.cpp" \
		"$native/elf_object.cpp" "$native/sce_module_writer.cpp" \
		-lz -o "$tool"
	"$cxx" -std=c++20 -O2 -Wall -Wextra "$native/libc_builder.cpp" -o "$builder"
	printf '%s\n' "$stamp" > "$work/host-tools.stamp"
fi

# libc.prx, from its recorded API surface.
"$builder" "$native/runtime/api-surface.txt" "$native/runtime/imports.txt" "$work/libc.raw.elf"
raw_hash=$(sha256sum "$work/libc.raw.elf" | cut -d' ' -f1)
[[ $raw_hash == "$libc_raw_sha256" ]] || {
	echo "package-title.sh: libc.prx's raw image is $raw_hash, not the recorded $libc_raw_sha256" >&2
	exit 2
}
"$tool" self --sign --in "$work/libc.raw.elf" --out "$work/libc.prx"
signed_hash=$(sha256sum "$work/libc.prx" | cut -d' ' -f1)
if [[ $signed_hash != "$libc_signed_sha256" ]]; then
	# The raw image matches; the signed container compresses it with the host's zlib, which can differ from
	# the one PS5_Vulkan's release was made with.
	echo "package-title.sh: note: signed libc.prx is $signed_hash (PS5_Vulkan's release: $libc_signed_sha256);" \
		"the raw image matches, the difference is the host's zlib" >&2
fi

# eboot.bin: the ELF in the console's module format, then fake-signed.
# The stub libraries link-title.sh made for a Vulkan title (the console's AGC modules) are named too.
stub_args=()
for stub in "$work"/stubs/*.so; do
	[[ -f $stub ]] && stub_args+=(--stub "$stub")
done
"$tool" link --in "$elf" --out "$work/eboot.elf" --stub-dir "$sdk/target/lib" ${stub_args[@]+"${stub_args[@]}"} \
	--module-sdk "$module_sdk" --companion-sdk "$companion_sdk" --file-name eboot.elf

app="$out/$title_id"
rm -rf -- "$app"
mkdir -p "$app/sce_sys" "$app/sce_module"
"$tool" self --sign --in "$work/eboot.elf" --out "$app/eboot.bin" --magic "$fself_magic"
cp -- "$work/libc.prx" "$app/sce_module/libc.prx"
cp -- "$sce_sys/param.json" "$sce_sys/icon0.png" "$app/sce_sys/"
# The settings known games need (rpcs3/ps5/title/game_configs, next to sce_sys): the launcher merges them into the custom
# configuration it writes for the game (shelf::apply_game_options).
game_configs="$(dirname -- "$sce_sys")/game_configs"
if compgen -G "$game_configs/config_*.yml" > /dev/null; then
	mkdir -p "$app/game_configs"
	cp -- "$game_configs"/config_*.yml "$app/game_configs/"
fi
# PS5SX3 (2026-11-15): the licenses and notices of what the title carries from others besides RPCS3's own (rpcs3/ps5/title/licenses: NVIDIA
# Image Scaling's MIT and Snapdragon GSR's BSD-3-Clause, which asks for its notice with every binary).
licenses="$(dirname -- "$sce_sys")/licenses"
if compgen -G "$licenses/*.txt" > /dev/null; then
	mkdir -p "$app/licenses"
	cp -- "$licenses"/*.txt "$app/licenses/"
fi
# What RPCS3's config database recommends for known games (rpcs3/ps5/title/game_configs_wiki, from tools/ps5/make-wiki-configs.py): read
# under the settings above. Taking this folder out of an installed title turns them off.
game_configs_wiki="$(dirname -- "$sce_sys")/game_configs_wiki"
if compgen -G "$game_configs_wiki/config_*.yml" > /dev/null; then
	mkdir -p "$app/game_configs_wiki"
	cp -- "$game_configs_wiki"/config_*.yml "$app/game_configs_wiki/"
fi
# RPCS3's patch database, as RPCS3 distributes it (rpcs3/ps5/title/game_patches/patch.yml), and the list of the patches that are on by default for each
# game, frame-rate patches with their settings included (patch_defaults.tsv, from tools/ps5/make-patch-defaults.py): the patch engine loads the database
# after the person's own patch files and puts the list under the person's patch_config.yml (ps5/platform/ps5_patch_defaults.cpp). Taking this folder out
# of an installed title turns both off. tools/ps5/check-patch-db.sh checks the folder. PS5SX3's own patches (the ones RPCS3's database does not have,
# ps5sx3_patches.yml) and the list of those that are on by default (ps5sx3_patch_defaults.tsv) go with them.
game_patches="$(dirname -- "$sce_sys")/game_patches"
if [[ -f $game_patches/patch.yml ]]; then
	mkdir -p "$app/game_patches"
	cp -- "$game_patches/patch.yml" "$app/game_patches/patch.yml"
	for extra in patch_defaults.tsv SOURCE.txt ps5sx3_patches.yml ps5sx3_patch_defaults.tsv; do
		[[ -f $game_patches/$extra ]] && cp -- "$game_patches/$extra" "$app/game_patches/$extra"
	done
fi
# PS5SX3 TB8: the "PS5" settings the title ships (rpcs3/ps5/title/ps5-defaults.yml, PS5SX3's choices per game), under the person's own
# config/ps5.yml (ps5/platform/ps5_yml_defaults.h).
ps5_defaults="$(dirname -- "$sce_sys")/ps5-defaults.yml"
if [[ -f $ps5_defaults ]]; then
	cp -- "$ps5_defaults" "$app/ps5-defaults.yml"
fi
# PS5SX3 TB8: the cheat files the title ships (rpcs3/ps5/title/cheats: PS5SX3's own tuning of games as Artemis files, and on_by_default.tsv, the entries
# that start on), read-only beside the person's <root>/cheats/ (ps5/platform/ps5_cheats_runtime.h). Taking this folder out of an installed title
# takes them away.
title_cheats="$(dirname -- "$sce_sys")/cheats"
if [[ -d $title_cheats ]]; then
	cp -R -- "$title_cheats" "$app/cheats"
fi
# RPCS3's own interface pictures (the buttons of its dialogs, the in-game home menu's icons and its trophy list's): its native
# overlays look for them in <root>/Icons/ui/, where the title copies the ones missing (ps5_main.cpp, seed_ui_icons).
icons="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)/bin/Icons/ui"
if [[ -d $icons ]]; then
	rm -rf -- "$app/Icons"
	mkdir -p "$app/Icons"
	cp -R -- "$icons" "$app/Icons/ui"
fi
if [[ -n ${PS5_PIC0:-} ]]; then
	[[ -f $PS5_PIC0 && $(head -c 4 "$PS5_PIC0") == "DDS " ]] || { echo "package-title.sh: PS5_PIC0 ($PS5_PIC0) is not a DDS file" >&2; exit 2; }
	cp -- "$PS5_PIC0" "$app/sce_sys/pic0.dds"
fi
# PS5SX3 TB10: the installer for Settings > System Update (see above).
installer_check="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/installer/tools/check-loader-elf.py"
if [[ -n ${PS5_INSTALLER_ELF:-} ]]; then
	[[ -f $PS5_INSTALLER_ELF ]] || { echo "package-title.sh: PS5_INSTALLER_ELF ($PS5_INSTALLER_ELF) is not there" >&2; exit 2; }
	python3 "$installer_check" "$PS5_INSTALLER_ELF" || { echo "package-title.sh: PS5_INSTALLER_ELF is not an installer the title can send" >&2; exit 2; }
	cp -- "$PS5_INSTALLER_ELF" "$app/PS5SX3-Installer.elf"
else
	echo "package-title.sh: note: no PS5_INSTALLER_ELF: the title has no installer (Settings > System Update can look, not install)" >&2
fi

# PS5SX3 TB10: the PS5SX3 Helper (see above).
if [[ -n $helper ]]; then
	[[ -f $helper ]] || { echo "package-title.sh: --helper $helper is not there" >&2; exit 2; }
	python3 "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)/check-loader-elf.py" --marker PS5SX3-HELPER-LAUNCH "$helper" ||
		{ echo "package-title.sh: $helper is not a helper the title can send to the ELF loader" >&2; exit 2; }
	cp -- "$helper" "$app/PS5SX3Helper.elf"
else
	echo "package-title.sh: note: no --helper: the title has no PS5SX3 Helper (PS3 discs are not copied)" >&2
fi

"$tool" self --inspect --file "$app/eboot.bin" > "$work/eboot.inspect.txt"
"$tool" self --inspect --file "$app/sce_module/libc.prx" > "$work/libc.inspect.txt"

(cd "$app" && find . -type f -print0 | sort -z | xargs -0 sha256sum) > "$out/$title_id.sha256"

echo "package-title.sh: title folder $app (eboot.bin $(stat -c %s "$app/eboot.bin") bytes)"

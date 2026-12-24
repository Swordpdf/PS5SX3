#!/usr/bin/env bash
# RPCS3-PS5: checks that a linked title imports only from modules a title's process has.
#
#   tools/ps5/check-imports.sh ELF [--llvm DIR] [--sdk DIR] [--quiet]
#
# A title's process has libkernel, libSceLibcInternal, libSceSystemService and the modules games use (video out, pad, audio out, user
# service, AGC), but not libkernel_sys or libScePosixForWebKit: a title that imports even one function from either does not start
# (PS5_RetroArch's docs/TROUBLESHOOTING.md; found again when m3e's disk-info code called statfs(), which only libkernel_sys has).
#
# tools/ps5/link-title.sh links the stub libraries of the SDK with --as-needed, in alphabetical order, so a stub library is in the ELF's
# NEEDED list only when a symbol was not found in an earlier one: the NEEDED list says. When it names a module a title cannot load,
# this prints the symbols that only that module provides (the calls to replace) and fails. It also prints the NEEDED list, which is
# what a review of a build's imports starts with (compare it with the last build's).
#
# A module outside both lists (not one a title is known to have: its process may or may not) gets a warning, so that a new import is
# looked at before a build goes to the console.
#
# --llvm defaults to $PS5_LLVM_DIR or <workspace>/toolchain/LLVM-22.1.8-Linux-X64, --sdk to $PS5_PAYLOAD_SDK or
# <workspace>/toolchain/ps5-payload-sdk.
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
workspace=$(cd -- "$root/.." && pwd)
llvm=${PS5_LLVM_DIR:-$workspace/toolchain/LLVM-22.1.8-Linux-X64}
sdk=${PS5_PAYLOAD_SDK:-$workspace/toolchain/ps5-payload-sdk}
quiet=0
elf=""

while (( $# )); do
	case $1 in
		--llvm) llvm=$2; shift 2 ;;
		--sdk) sdk=$2; shift 2 ;;
		--quiet) quiet=1; shift ;;
		-h | --help) sed -n '2,20p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		-*) echo "check-imports.sh: unknown option $1" >&2; exit 2 ;;
		*) elf=$1; shift ;;
	esac
done

[[ -f $elf ]] || { echo "check-imports.sh: no ELF given (or not a file: '$elf')" >&2; exit 2; }
[[ -x $llvm/bin/llvm-readelf && -x $llvm/bin/llvm-nm ]] || { echo "check-imports.sh: no llvm-readelf / llvm-nm under $llvm" >&2; exit 2; }

# The modules a title cannot load (their stubs are in the SDK's target/lib), and the ones a title is known to have (the m3d build's,
# and the pad, audio out and user service modules that the other titles on the console use). libSceNet (m38: the resolver RPCN's
# host name goes through): PS5SX2's title imports it too (sceNetInit, its cover downloads) and runs on the testers' consoles.
forbidden=(libkernel_sys libScePosixForWebKit)
known=(libSceAgc libSceAgcDriver libSceAudioOut libSceLibcInternal libSceNet libScePad libSceSystemService libSceUserService libSceVideoOut libkernel)

needed=$("$llvm/bin/llvm-readelf" -d "$elf" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p')
[[ $quiet == 1 ]] || echo "check-imports.sh: $(basename -- "$elf") needs: $(tr '\n' ' ' <<< "$needed")"

tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
bad=0

while read -r library; do
	module=${library%%.*}
	[[ -n $module ]] || continue
	listed=0

	for name in "${forbidden[@]}" "${known[@]}"; do
		[[ $name == "$module" ]] && listed=1
	done

	[[ $listed == 1 ]] || echo "check-imports.sh: WARNING: $module is in the imports, and it is not one of the modules a title is known to have: does its process have it?" >&2
done <<< "$needed"

for module in "${forbidden[@]}"; do
	grep -q "^$module\." <<< "$needed" || continue
	bad=1
	echo "check-imports.sh: ERROR: the title imports from $module, which a title's process does not have: it would not start." >&2

	stub=$sdk/target/lib/$module.so

	if [[ ! -f $stub ]]; then
		echo "check-imports.sh: (no stub library $stub to say which functions)" >&2
		continue
	fi

	# What the ELF still had to find, what this module defines, and what every other stub library defines: the functions only this
	# module provides are the ones that pulled it in.
	"$llvm/bin/llvm-nm" -D --undefined-only "$elf" 2> /dev/null | sed 's/^ *U //' | sort -u > "$tmp/undefined"
	"$llvm/bin/llvm-nm" -D --defined-only "$stub" 2> /dev/null | awk '{print $NF}' | sort -u > "$tmp/module"

	for other in "$sdk"/target/lib/*.so; do
		[[ $other == "$stub" ]] || "$llvm/bin/llvm-nm" -D --defined-only "$other" 2> /dev/null | awk '{print $NF}'
	done | sort -u > "$tmp/others"

	only=$(comm -12 "$tmp/undefined" "$tmp/module" | comm -23 - "$tmp/others" | tr '\n' ' ')
	echo "check-imports.sh:   only $module has: ${only:-(none found: look at the map file)}" >&2
done

exit $bad

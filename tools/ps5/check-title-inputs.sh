#!/usr/bin/env bash
# PS5SX3: checks that the title link used only inputs whose licences RPCS3's GPL-2.0-only allows (the clean-licence link, 2026-12-04).
#
#   tools/ps5/check-title-inputs.sh MAP [--list FILE]
#
# MAP is ld.lld's link map of the title (tools/ps5/link-title.sh writes <elf>.map). Every input file that put a section into the title is
# listed in it. The check fails, and names the inputs, when one of them is:
#   - the payload SDK's platform library (libps5platform.a, GPL-3.0-or-later), or any other archive or object of the SDK (only its stub
#     libraries may be in the link, and they only name imports);
#   - anything from PS5_Vulkan's tree (its title start-up and C++ runtime objects, its stubs: GPL-3.0-or-later);
#   - MihawkGen or the Lossless Scaling frame generation port (GPL-3.0-or-later; both left this tree with the clean-licence build).
# --list FILE also writes the archives and object folders the title's sections came from, one per line with a count, for a review.
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

map="" list=""
while (( $# )); do
	case $1 in
		--list) list=$2; shift 2 ;;
		-h | --help) sed -n '2,13p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
		-*) echo "check-title-inputs.sh: unknown option $1" >&2; exit 2 ;;
		*) map=$1; shift ;;
	esac
done
[[ -f $map ]] || { echo "check-title-inputs.sh: no link map given (or not a file: '$map')" >&2; exit 2; }

# An input section's line ends in "<file>:(<section>)" or "<archive>(<member>):(<section>)"; the file is everything before ":(".
inputs=$(awk '{ for (i = 1; i <= NF; i++) if (index($i, ":(") > 1) { print substr($i, 1, index($i, ":(") - 1); break } }' "$map" | sort -u)
[[ -n $inputs ]] || { echo "check-title-inputs.sh: no input sections in $map (not an ld.lld map?)" >&2; exit 2; }

bad=$(grep -E -i \
	-e 'libps5platform' \
	-e '/ps5-payload-sdk/.*\.(a|o)(\(|$)' \
	-e '/PS5_Vulkan/' \
	-e '(^|/)(app_crt|app_cpp_runtime)\.' \
	-e 'mihawkgen' \
	-e '(^|/)lsfg[^/]*/' -e '/video/lsfg' -e 'lossless' \
	<<< "$inputs" || true)

if [[ -n $list ]]; then
	# archives by name, objects by folder
	sed -E 's/\(.*$//; t; s|/[^/]*$|/|' <<< "$inputs" | sort | uniq -c | sort -rn > "$list"
fi

if [[ -n $bad ]]; then
	echo "check-title-inputs.sh: the title links inputs RPCS3's GPL-2.0-only licence does not allow:" >&2
	sed 's/^/  /' <<< "$bad" >&2
	exit 1
fi

echo "check-title-inputs.sh: $(wc -l <<< "$inputs") input files, none from the SDK's platform library, PS5_Vulkan, MihawkGen or LSFG"

#!/usr/bin/env bash
# PS5SX3 (TB7): RADV-PS5 with this folder's patches (patch_mesa.py makes them; the .patch files are the same changes as diffs, checked):
#   0001-mesa-cache-db-reads-never-write.patch  a read of the shader cache never writes the index file and never waits more than 20 ms
#                                               for the cache's lock (TB5 and TB6: hangs of 8 s and more with the RSX thread there)
#   0002-radv-ps5-memory-by-kind.patch          the winsys counts its buffers by kind too, for the title's [MEM] lines
# Built in PS5_Vulkan's own release build tree (tools/build-radv.sh release must have built it), from the same Mesa revision
# (47e9eb61ee7e) and with the same toolchain (LLVM 22.1.8): the patched files go in, only what they touch is rebuilt, the archive is
# copied out, and the original files go back and are rebuilt, so that PS5_Vulkan's tree is as it was (checked against PROVENANCE.txt's
# archive hash). The installed archive is never touched. The cache's build ID stays the revision, so the players' caches stay valid.
#
#   tools/ps5/radv/build-radv-patched.sh [OUT DIR, default ~/rps5/radv-tb7]
#
# The title then links it: PS5_RADV_ARCHIVE=<OUT DIR>/libvulkan_radeon.ps5.a (rps5s3-agent/build_in_wsl.sh passes it to CMake).
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -u
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
V=${PS5_VULKAN_DIR:-$HOME/rps5/PS5_Vulkan}
SRC=$V/.deps/work/radv-src
BUILD=$V/.deps/work/radv-build-ps5-release
OUT=${1:-$HOME/rps5/radv-tb7}
revision=47e9eb61ee7e1112194557e1e047178562827bc6
FILES=(src/util/mesa_cache_db.c src/amd/vulkan/winsys/ps5/radv_ps5_bo.c src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$OUT"
LOG=$OUT/build.log
: > "$LOG"

LLVM22=$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin
CONFIG22=$LLVM22/llvm-config
CONFIG21=/usr/bin/llvm-config-21
export LD_LIBRARY_PATH="$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}"
export PATH="$V/.deps/work/radv-clc-bin:$HOME/.local/bin:$PATH"
# The SDK's prospero-clang runs the clang of $LLVM_CONFIG --bindir (else llvm-config-21's: the system's LLVM 21). The installed archive
# is a mix: built in two phases (tools/build-radv.sh under ~/rps5/run_radv.sh), some of its objects come from LLVM 22.1.8 and some from
# the system's clang 21.1.8. Each object rebuilt here is made with the compiler that made its copy in the installed archive
# (compile_like_installed), so that the patched archive differs from the installed one only by the patches, and the restored tree is
# the installed archive again.
ninja=${NINJA:-$HOME/.local/bin/ninja}
INSTALLED=$V/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a
OBJS=(src/util/libmesa_util.a.p/mesa_cache_db.c.o
	src/amd/vulkan/libvulkan_radeon.a.p/winsys_ps5_radv_ps5_bo.c.o
	src/amd/vulkan/libvulkan_radeon.a.p/winsys_ps5_radv_ps5_cs.c.o
	src/amd/vulkan/libvulkan_radeon.a.p/winsys_ps5_radv_ps5_sync.c.o
	src/amd/vulkan/libvulkan_radeon.a.p/winsys_ps5_radv_ps5_winsys.c.o)
[ "$("$CONFIG22" --version 2>/dev/null)" = 22.1.8 ] || { echo "no LLVM 22.1.8 at $CONFIG22" | tee -a "$LOG"; exit 1; }
"$CONFIG21" --version 2>/dev/null | grep -q '^21\.' || { echo "no LLVM 21 at $CONFIG21" | tee -a "$LOG"; exit 1; }
[ "$(cat "$SRC/.revision" 2>/dev/null)" = "$revision" ] || { echo "$SRC is not Mesa $revision" | tee -a "$LOG"; exit 1; }

compile_like_installed() {
	local o ver
	for o in "${OBJS[@]}"; do
		"$LLVM22/llvm-ar" p "$INSTALLED" "$(basename "$o")" > "$work/member.o" || return 1
		ver=$("$LLVM22/llvm-readelf" -p .comment "$work/member.o" | grep -o 'clang version [0-9]*' | head -1 | awk '{print $3}')
		case $ver in
			22) LLVM_CONFIG=$CONFIG22 "$ninja" -C "$BUILD" "$o" >> "$LOG" 2>&1 || return 1 ;;
			21) LLVM_CONFIG=$CONFIG21 "$ninja" -C "$BUILD" "$o" >> "$LOG" 2>&1 || return 1 ;;
			*) echo "$o: the installed copy was made by clang '$ver'" | tee -a "$LOG"; return 1 ;;
		esac
		echo "  $(basename "$o"): clang $ver" >> "$LOG"
	done
	# The archive; nothing else may be rebuilt here (an object outside OBJS would come from LLVM 22 whatever made its installed copy).
	LLVM_CONFIG=$CONFIG22 "$ninja" -C "$BUILD" src/amd/vulkan/libvulkan_radeon.a > "$work/link.log" 2>&1 || { cat "$work/link.log" >> "$LOG"; return 1; }
	cat "$work/link.log" >> "$LOG"
	! grep -q "Compiling" "$work/link.log" || { echo "objects outside the list were rebuilt" | tee -a "$LOG"; return 1; }
}

# The original files from the fork's revision (not from the work tree: patched copies left there by an interrupted run would be kept).
for f in "${FILES[@]}"; do
	mkdir -p "$work/orig/$(dirname "$f")"
	git -C "$V/../PS5_Mesa" show "$revision:$f" > "$work/orig/$f" || { echo "the Mesa fork lacks $revision:$f" | tee -a "$LOG"; exit 1; }
	cmp -s "$SRC/$f" "$work/orig/$f" || echo "note: $SRC/$f was not the fork's file (it is put back at the end)" | tee -a "$LOG"
done

python3 -I "$here/patch_mesa.py" "$work/orig" "$work/patched" >> "$LOG" || { echo "patch_mesa.py failed (see $LOG)"; exit 1; }
check() { # check PATCH FILE...: the generated diff of those files is the stored patch (CR stripped: a Windows checkout may add them)
	local p=$1; shift
	tr -d '\r' < "$here/$p" > "$work/stored.patch"
	(cd "$work/orig" && for f in "$@"; do diff -u --label "a/$f" --label "b/$f" "$f" "../patched/$f"; done) | cmp -s - "$work/stored.patch" \
		|| { echo "the generated changes differ from $p" | tee -a "$LOG"; exit 1; }
}
check 0001-mesa-cache-db-reads-never-write.patch src/util/mesa_cache_db.c
check 0002-radv-ps5-memory-by-kind.patch src/amd/vulkan/winsys/ps5/radv_ps5_winsys.h src/amd/vulkan/winsys/ps5/radv_ps5_bo.c

rc=1
echo "== patched build $(date +%T)" >> "$LOG"

for f in "${FILES[@]}"; do
	cp "$work/patched/$f" "$SRC/$f"
done

if compile_like_installed; then
	cp "$BUILD/src/amd/vulkan/libvulkan_radeon.a" "$OUT/libvulkan_radeon.ps5.a"
	cp "$here"/0001-*.patch "$here"/0002-*.patch "$OUT/"
	echo "patched archive: $(sha256sum "$OUT/libvulkan_radeon.ps5.a")" | tee -a "$LOG"
	rc=0
else
	echo "the patched build failed (see $LOG)" | tee -a "$LOG"
fi

echo "== restore $(date +%T)" >> "$LOG"

for f in "${FILES[@]}"; do
	cp "$work/orig/$f" "$SRC/$f"
done

compile_like_installed || { echo "the restoring build failed" | tee -a "$LOG"; exit 1; }
want=$(sed -n 's/^archive sha256: //p' "$V/.deps/native/radv-release/PROVENANCE.txt")
have=$(sha256sum "$BUILD/src/amd/vulkan/libvulkan_radeon.a" | cut -d' ' -f1)

if [ "$want" = "$have" ]; then
	echo "PS5_Vulkan's build tree is as before (its archive = the installed one, $have)" | tee -a "$LOG"
else
	echo "WARNING: PS5_Vulkan's rebuilt archive $have differs from the installed $want" | tee -a "$LOG"
	rc=1
fi

exit $rc

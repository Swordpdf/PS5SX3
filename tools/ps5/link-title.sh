#!/usr/bin/env bash
# RPCS3-PS5: links the title ELF (build-ps5/rpcs3_ps5.elf). CMake calls this as the link rule of the rpcs3_ps5
# target (rpcs3/ps5/CMakeLists.txt), with the objects and static libraries it computed:
#
#   link-title.sh --out FILE --work DIR --sdk DIR --llvm DIR --libcxx DIR [--radv ARCHIVE]
#                 [--script FILE]... -- OBJECTS-AND-LIBRARIES...
#
# What goes in (PS5SX3's clean-licence link, 2026-12-04: every part of the title is under a licence RPCS3's GPL-2.0-only allows):
#   - CMake's objects and archives: RPCS3, its 3rdparty libraries, the PS5 port, and the title runtime (rpcs3/ps5/platform/runtime:
#     the heap, the thread stacks and the libc functions a title cannot import; MIT, with dlmalloc's MIT-0);
#   - RADV-PS5's archive (MIT, Mesa), linked whole; without the Vulkan renderer an empty archive stands in for it;
#   - our libc++ 22, libc++abi and libunwind (PS5_LIBCXX_DIR) and the compiler's builtins (Apache-2.0 with LLVM's exception);
#   - the stub libraries: the SDK's for the system modules, and ours for the AGC modules (tools/ps5/agc-stubs.txt). They only name
#     functions for the imports; nothing of them is in the title.
# The layout is buildfiles/ps5/rpcs3-ps5.ld (--script). Nothing from the payload SDK's platform library is linked:
# tools/ps5/check-title-inputs.sh reads the link map afterwards and fails the link if anything is.
#
# PS5_LINK_EXTRA adds linker options for a diagnosis (e.g. "--trace-symbol=statfs").
#
# The result is an ELF with symbols, for symbolising console addresses (with the link map beside it);
# tools/ps5/package-title.sh turns it into the title folder.
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

set -euo pipefail

out="" work="" sdk="" llvm="" libcxx="" radv=""
scripts=()

while (( $# )); do
	case $1 in
		--out) out=$2; shift 2 ;;
		--work) work=$2; shift 2 ;;
		--sdk) sdk=$2; shift 2 ;;
		--llvm) llvm=$2; shift 2 ;;
		--libcxx) libcxx=$2; shift 2 ;;
		--radv) radv=$2; shift 2 ;;
		--script) scripts+=(-T "$2"); shift 2 ;;
		--) shift; break ;;
		*) echo "link-title.sh: unknown option $1" >&2; exit 2 ;;
	esac
done

for var in out work sdk llvm libcxx; do
	[[ -n ${!var} ]] || { echo "link-title.sh: --$var is required" >&2; exit 2; }
done
(( ${#scripts[@]} )) || { echo "link-title.sh: no --script (the title layout, buildfiles/ps5/rpcs3-ps5.ld)" >&2; exit 2; }

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
root=$(cd -- "$here/../.." && pwd)
bindings_file="$root/rpcs3/ps5/platform/runtime/bindings.txt"
agc_list="$here/agc-stubs.txt"
for f in "$bindings_file" "$agc_list"; do
	[[ -f $f ]] || { echo "link-title.sh: missing $f" >&2; exit 2; }
done
mkdir -p "$work"

# CMake's link line: objects and archives go through; -Wl, options are unwrapped; the libraries a desktop link
# names (pthread, dl, ...) are the console's system modules here, which the stub libraries below provide.
inputs=()
for arg in "$@"; do
	case $arg in
		-Wl,*)
			IFS=',' read -r -a parts <<< "${arg#-Wl,}"
			inputs+=("${parts[@]}")
			;;
		-lpthread | -ldl | -lm | -lrt | -lc | -pthread) ;;
		-l*)
			echo "link-title.sh: the link names $arg, which the PS5 build does not provide" >&2
			exit 2
			;;
		-*)
			echo "link-title.sh: ignoring the compiler option $arg" >&2
			;;
		*) inputs+=("$arg") ;;
	esac
done

builtins=$("$llvm/bin/clang" --target=x86_64-unknown-linux-gnu -rtlib=compiler-rt --print-libgcc-file-name)
[[ -f $builtins ]] || { echo "link-title.sh: no compiler builtins at $builtins" >&2; exit 2; }
for lib in libc++.a libc++abi.a libunwind.a; do
	[[ -f $libcxx/lib/$lib ]] || { echo "link-title.sh: missing $libcxx/lib/$lib" >&2; exit 2; }
done

with_radv=1
if [[ -z $radv ]]; then
	with_radv=0
	radv="$work/libno-radv.a"
	rm -f "$radv"
	"$llvm/bin/llvm-ar" rc "$radv"
fi
[[ -f $radv ]] || { echo "link-title.sh: no RADV archive at $radv" >&2; exit 2; }

# RADV-PS5's archive carries its own zlib (a meson subproject of Mesa) and is linked whole below, so this tree's
# libz.a, whose members the objects pull in first, would define every zlib symbol a second time ("duplicate
# symbol: adler32"): the link uses the archive's zlib then.
radv_members=$("$llvm/bin/llvm-ar" t "$radv")
if grep -qx 'adler32\.c\.o' <<< "$radv_members"; then
	kept=()
	for f in "${inputs[@]}"; do
		[[ $f == */libz.a ]] || kept+=("$f")
	done
	inputs=("${kept[@]}")
fi

# The AGC modules' stub libraries (RADV imports from both; no stub library of the SDK names them): one shared object per module that
# defines each function of tools/ps5/agc-stubs.txt as an empty one, made here. package-title.sh reads $work/stubs for the conversion.
agc_stubs=()
rm -rf "$work/stubs"
if (( with_radv )); then
	mkdir -p "$work/stubs"
	declare -A agc_functions=()
	while IFS= read -r line; do
		line=${line%$'\r'}
		[[ $line =~ ^[[:space:]]*(#|$) ]] && continue
		module=${line%%:*}
		agc_functions[$module]+=" ${line#*:}"
	done < "$agc_list"
	for module in "${!agc_functions[@]}"; do
		{
			echo "/* Made by tools/ps5/link-title.sh from tools/ps5/agc-stubs.txt: names for the link, never run. */"
			for name in ${agc_functions[$module]}; do
				echo "int $name(void) { return -1; }"
			done
		} > "$work/stubs/$module.c"
		"$llvm/bin/clang" --target=x86_64-unknown-linux-gnu -std=c11 -O2 -fPIC -c "$work/stubs/$module.c" -o "$work/stubs/$module.o"
		"$llvm/bin/ld.lld" -m elf_x86_64 --shared -z max-page-size=0x4000 --hash-style=gnu -soname "$module.prx" \
			-o "$work/stubs/$module.so" "$work/stubs/$module.o"
		agc_stubs+=("$work/stubs/$module.so")
	done
fi

link_flags=()

# Every thread's stack in direct memory, freed when the thread is joined or its detached thread ends (platform/runtime/threads).
link_flags+=(--wrap=pthread_create --wrap=pthread_join --wrap=pthread_detach)
# open_memstream's buffer is published at fflush and fclose (platform/runtime/libc/ps5rt_memstream.cpp): Mesa's u_memstream.
link_flags+=(--wrap=fclose --wrap=fflush)
# Every allocation goes to the title heap in direct memory (memory/ps5_heap_front.cpp over platform/runtime/heap): libc's own heap is
# far too small for RPCS3 and RADV.
for name in malloc calloc realloc free posix_memalign aligned_alloc memalign malloc_usable_size reallocf reallocarray getline getdelim; do
	link_flags+=("--wrap=$name")
done
# What the title creates stays reachable over FTP (rpcs3/ps5/filesystem/ps5_permissions.cpp).
link_flags+=(--wrap=open --wrap=fopen --wrap=mkdir)
# (The program's own list of its threads, rpcs3/ps5/threading/ps5_thread.cpp, is not a link wrap: the runtime already wraps pthread_create
# for the stacks, and two wrappers of one symbol are a duplicate definition. RPCS3's own thread start and end, in Utilities/Thread.cpp, fill
# the list.)
# The ledger of the program's direct-memory allocations (rpcs3/ps5/memory/ps5_direct_ledger.cpp): RPCS3's memory backend, the heap, the
# thread stacks, RADV-PS5's winsys and its video-out swapchain all allocate through these two calls.
link_flags+=(--wrap=sceKernelAllocateDirectMemory --wrap=sceKernelReleaseDirectMemory)
# m61: ps5.yml's "Fast Clock" answers clock_gettime(CLOCK_MONOTONIC) from the TSC (rpcs3/ps5/platform/ps5_fast_clock.cpp): every caller in the
# link goes through it (RADV's query, fence and wait paths, libc++'s steady_clock, RPCS3), and with the switch off it calls libkernel's.
link_flags+=(--wrap=clock_gettime)
# PS5SX3 (AI-assisted): LLVM's PassRegistry::getPassInfo(const void*) const, answered without the registry's lock (rpcs3/ps5/platform/
# ps5_llvm_symbols.cpp), in which the threads that compile a game's PPU code spent most of their time. A build without the LLVM recompilers has
# no such symbol, and ld.lld passes over a --wrap of one.
link_flags+=(--wrap=_ZNK4llvm12PassRegistry11getPassInfoEPKv)
# _Unwind_Backtrace: libunwind's, never the console libc's, so that one unwinder walks a stack (with _Unwind_GetIP and the rest).
link_flags+=(-u _Unwind_Backtrace)

# libc names bound to functions of the title itself, each kept local (a title exports nothing; the converter refuses exports):
# - the title runtime's (platform/runtime/bindings.txt), name=ps5rt_name or name=target;
# - the port's own (rpcs3/ps5/platform/libc/ps5_libc_gaps.cpp, ps5_netdb.cpp for libSceNet's resolver, and ps5_emutls.cpp for emulated TLS
#   in place of compiler-rt's, which frees a thread's thread_locals before their destructors run), name=rpcs3_ps5_name.
# Imports from libkernel_sys or libScePosixForWebKit would keep the title from starting: check-imports.sh below fails the link then.
own_bindings=(accept4 syscall getpagesizes __cxa_thread_atexit pathconf gai_strerror in6addr_any __emutls_get_address
	strsignal posix_madvise getpwnam_r fork wait4 setsid umask statfs fstatfs getaddrinfo freeaddrinfo)
bound=()
while IFS= read -r line; do
	line=${line%$'\r'}
	line=${line%%#*}
	line=${line//[[:space:]]/}
	[[ -n $line ]] || continue
	if [[ $line == *=* ]]; then
		bound+=("$line")
	else
		bound+=("$line=ps5rt_$line")
	fi
done < "$bindings_file"
for name in "${own_bindings[@]}"; do
	bound+=("$name=rpcs3_ps5_$name")
done
{
	printf '/* Made by tools/ps5/link-title.sh: the names bound to the title'"'"'s own functions, and the C++ allocation operators, stay local. */\n'
	printf '{\n    local:\n        _Zn*;\n        _Zd*;\n'
	for b in "${bound[@]}"; do
		link_flags+=("--defsym=$b")
		printf '        %s;\n' "${b%%=*}"
	done
	printf '};\n'
} > "$work/rpcs3-local.map"
link_flags+=(--version-script "$work/rpcs3-local.map")

# --no-dependent-libraries: every library is named here. libc++ asks for librt through a "#pragma comment(lib)"
# where it found one while it was configured; the console has none (clock_gettime is libkernel's).
# A position-independent image with 16 KiB pages and emulated TLS, as every PS5 title link.
"$llvm/bin/ld.lld" \
	-m elf_x86_64 -pie -z max-page-size=0x4000 --hash-style=gnu -mllvm -emulated-tls \
	"${scripts[@]}" \
	--eh-frame-hdr --error-limit=0 --Map="$out.map" \
	--no-dynamic-linker -z nodynamic-undefined-weak \
	--no-dependent-libraries \
	"${link_flags[@]}" \
	--exclude-libs=ALL \
	-e _start -o "$out" \
	"${inputs[@]}" \
	${agc_stubs[@]+"${agc_stubs[@]}"} \
	--whole-archive "$radv" --no-whole-archive \
	--start-group "$libcxx/lib/libc++.a" "$libcxx/lib/libc++abi.a" "$libcxx/lib/libunwind.a" "$builtins" --end-group \
	--as-needed "$sdk"/target/lib/*.so \
	${PS5_LINK_EXTRA:-}

echo "link-title.sh: linked $out ($(stat -c %s "$out") bytes)"

# Only inputs under licences RPCS3's GPL-2.0-only allows: fail the link if the map names one that is not (check-title-inputs.sh).
"$here/check-title-inputs.sh" "$out.map"

# A title that imports from a module its process does not have (libkernel_sys, libScePosixForWebKit) does not start: fail the link, and
# say which functions did it.
"$here/check-imports.sh" "$out" --llvm "$llvm" --sdk "$sdk"

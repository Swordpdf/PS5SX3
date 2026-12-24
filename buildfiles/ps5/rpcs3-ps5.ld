/*
 * PS5SX3: the title's layout (tools/ps5/link-title.sh links with this script alone; written for the clean-licence build, 2026-12-04,
 * in place of the generic homebrew layout the link used before).
 *
 * The console's module converter (package-title.sh, "ps5-native-tool link") wants a position-independent image in four load segments,
 * each starting on its own 16 KiB page, in this order:
 *
 *   code         read + execute   .text (the PLT inside it); the console maps it execute-only, so nothing in it is read as data
 *   constants    read             unwind tables, exception tables, read-only data
 *   relro        read + write     data that relocation fills in at load (vtables, the GOT, the init/fini arrays), and the dynamic
 *                                 symbol and relocation tables, which the converter reads and writes again in its own format
 *   data         read + write     the dynamic section (also its own PT_DYNAMIC), data, .bss
 *
 * The code starts with 16 bytes of int3, so that no function sits at the image's first byte and a jump there stops at once.
 *
 * Symbols for the title's own code (all hidden: nothing here is exported):
 *   __eh_frame_start/_end, __eh_frame_hdr_start/_end   where libunwind finds the unwind tables (it has no dl_iterate_phdr here)
 *   __rpcs3_ps5_text_start/_end                        the execute-only code, for the fault handler (memory/vm_ps5.cpp), the hang
 *                                                      watch and the host profiler
 *   __rpcs3_ps5_bss_start/_end                         .bss, which the start-up code (platform/ps5_start.cpp) clears
 *   __ps5rt_image_start/_end                           the whole image, for dladdr() (platform/runtime/libc/ps5rt_misc.cpp)
 *
 * Copyright (c) 2026 the PS5SX3 authors.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

OUTPUT_FORMAT("elf64-x86-64")
OUTPUT_ARCH(i386:x86-64)

PHDRS
{
	code      PT_LOAD    FLAGS(5);   /* R X */
	constants PT_LOAD    FLAGS(4);   /* R   */
	relro     PT_LOAD    FLAGS(6);   /* R W */
	data      PT_LOAD    FLAGS(6);   /* R W */
	dynamic   PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
	.text 0 : ALIGN(CONSTANT(MAXPAGESIZE))
	{
		PROVIDE_HIDDEN(__ps5rt_image_start = .);
		QUAD(0xcccccccccccccccc)
		QUAD(0xcccccccccccccccc)
		*(.text .text.*)
		*(.plt .plt.*)
	} :code

	/* constants */
	.eh_frame_hdr : ALIGN(CONSTANT(MAXPAGESIZE))
	{
		PROVIDE_HIDDEN(__eh_frame_hdr_start = .);
		KEEP(*(.eh_frame_hdr))
		PROVIDE_HIDDEN(__eh_frame_hdr_end = .);
	} :constants
	.eh_frame :
	{
		PROVIDE_HIDDEN(__eh_frame_start = .);
		KEEP(*(.eh_frame))
		PROVIDE_HIDDEN(__eh_frame_end = .);
	} :constants
	.gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) } :constants
	.rodata : { *(.rodata .rodata.*) } :constants

	/* relro */
	. = ALIGN(CONSTANT(MAXPAGESIZE));
	.data.rel.ro : { *(.data.rel.ro .data.rel.ro.*) } :relro
	.got : { *(.got) } :relro
	.got.plt : { *(.got.plt) } :relro
	.preinit_array :
	{
		PROVIDE_HIDDEN(__preinit_array_start = .);
		KEEP(*(.preinit_array))
		PROVIDE_HIDDEN(__preinit_array_end = .);
	} :relro
	.init_array :
	{
		PROVIDE_HIDDEN(__init_array_start = .);
		KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*) SORT_BY_INIT_PRIORITY(.ctors.*)))
		KEEP(*(.init_array .ctors))
		PROVIDE_HIDDEN(__init_array_end = .);
	} :relro
	.fini_array :
	{
		PROVIDE_HIDDEN(__fini_array_start = .);
		KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*) SORT_BY_INIT_PRIORITY(.dtors.*)))
		KEEP(*(.fini_array .dtors))
		PROVIDE_HIDDEN(__fini_array_end = .);
	} :relro
	.dynsym : { *(.dynsym) } :relro
	.gnu.hash : { *(.gnu.hash) } :relro
	.dynstr : { *(.dynstr) } :relro
	.rela.dyn : { *(.rela.dyn) } :relro
	.rela.plt : { *(.rela.plt) } :relro

	/* data */
	. = ALIGN(CONSTANT(MAXPAGESIZE));
	.dynamic : { *(.dynamic) } :data :dynamic
	.data : { *(.data .data.*) } :data
	.tdata : { *(.tdata .tdata.*) } :data
	.tbss : { *(.tbss .tbss.*) } :data
	.bss :
	{
		*(.bss .bss.*)
		*(COMMON)
	} :data
	PROVIDE_HIDDEN(__ps5rt_image_end = .);
}

PROVIDE_HIDDEN(__rpcs3_ps5_bss_start = ADDR(.bss));
PROVIDE_HIDDEN(__rpcs3_ps5_bss_end = ADDR(.bss) + SIZEOF(.bss));
PROVIDE_HIDDEN(__rpcs3_ps5_text_start = ADDR(.text));
PROVIDE_HIDDEN(__rpcs3_ps5_text_end = ADDR(.text) + SIZEOF(.text));

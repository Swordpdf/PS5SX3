// RPCS3-PS5 (m80): Mozilla's CA list (lg_cacert.pem, made by make-cacert.sh), compiled in: the relay's certificate is
// checked against it. LG_CACERT_PEM names the file (rpcs3/ps5/CMakeLists.txt, tools/ps5/host/test-session-logger.sh).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#ifndef LG_CACERT_PEM
#error LG_CACERT_PEM must name lg_cacert.pem
#endif

__asm__(".section .rodata.lg_cacert,\"a\",@progbits\n"
        ".balign 16\n"
        ".global lg_cacert_pem\n"
        "lg_cacert_pem:\n"
        ".incbin \"" LG_CACERT_PEM "\"\n"
        ".global lg_cacert_pem_end\n"
        "lg_cacert_pem_end:\n"
        ".byte 0\n"
        ".previous\n");

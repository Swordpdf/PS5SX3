/* RPCS3-PS5: the entropy that seeds wolfSSL's random generator (2026-10-02, m38: RPCN's TLS connection), and since m39
 * the random bytes a PS3 game asks the system for.
 * 3rdparty/wolfssl/CMakeLists.txt force-includes this into wolfSSL's sources and names the function as its
 * CUSTOM_RAND_GENERATE_SEED; ps5_entropy.cpp defines it.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-2.0-only */
#ifndef RPCS3_PS5_ENTROPY_H
#define RPCS3_PS5_ENTROPY_H

#ifdef __cplusplus
extern "C" {
#endif

/* Fills output with size bytes from the CPU's random number generator; 0, or -1 when it has none or it fails. */
int rpcs3_ps5_wolfssl_seed(unsigned char* output, unsigned int size);

/* m39: random bytes for the emulated PS3 (sys_ss_random_number_generator, which reads /dev/urandom elsewhere: a title
 * cannot open it). RDRAND first (fast, and what the PS3's own generator stands in for), RDSEED when it fails; the same
 * checks as above. 0, or -1. */
int rpcs3_ps5_random_bytes(unsigned char* output, unsigned long long size);

#ifdef __cplusplus
}
#endif

#endif

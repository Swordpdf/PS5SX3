/* PS5SX3 Installer: Mbed TLS 3.6 settings on top of the library's default configuration
 * (MBEDTLS_USER_CONFIG_FILE is read at the end of mbedtls_config.h).
 *
 * The installer is a TLS client only: HTTPS to the update Worker (latest.json) and to wherever the zip is (GitHub's
 * release downloads, Dropbox). Everything that touches the platform goes through our own code:
 *   - sockets: src/net.c (no MBEDTLS_NET_C);
 *   - entropy: mbedtls_hardware_poll() in src/tls.c with plat_random() (the kernel's random: sysctl kern.arandom on
 *     the PS5, getrandom() on the host); no platform entropy guess, no fallback to the clock;
 *   - no files: the CA list is compiled in (cacert_data.c, made from rpcs3/ps5/session_logger/lg_cacert.pem).
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef PS5SX3_INSTALLER_MBEDTLS_USER_CONFIG_H
#define PS5SX3_INSTALLER_MBEDTLS_USER_CONFIG_H

/* Platform glue we don't use. */
#undef MBEDTLS_NET_C
#undef MBEDTLS_TIMING_C
#undef MBEDTLS_FS_IO
#undef MBEDTLS_PSA_ITS_FILE_C
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C

/* Entropy: only the kernel's random numbers (see above). */
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

/* Client only: no server side, no DTLS. */
#undef MBEDTLS_SSL_SRV_C
#undef MBEDTLS_SSL_PROTO_DTLS
#undef MBEDTLS_SSL_DTLS_ANTI_REPLAY
#undef MBEDTLS_SSL_DTLS_HELLO_VERIFY
#undef MBEDTLS_SSL_DTLS_CLIENT_PORT_REUSE
#undef MBEDTLS_SSL_DTLS_CONNECTION_ID
#undef MBEDTLS_SSL_DTLS_SRTP
#undef MBEDTLS_SSL_COOKIE_C
#undef MBEDTLS_SSL_CACHE_C
#undef MBEDTLS_SSL_TICKET_C
#undef MBEDTLS_SSL_EARLY_DATA

/* Size. */
#undef MBEDTLS_SELF_TEST
#undef MBEDTLS_DEBUG_C

#endif

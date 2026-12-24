/* RPCS3-PS5: non-blocking sockets in a title (2026-10-02, m41).
 *
 * In a title, fcntl(F_SETFL, O_NONBLOCK) on a socket (m39's console run) and ioctl(FIONBIO) (m40's) both answer EACCES:
 * LittleBigPlanet ended at its first RPCN connection both times, and the games' own sockets stayed blocking. Sony's own way
 * is a socket option, libSceNet's sceNetSetsockopt(SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO) (0xffff, 0x1200).
 * rpcs3_ps5_set_socket_nonblocking() tries that through libkernel's setsockopt, then through libSceNet, then FIONBIO, then
 * fcntl, and says once in the log which way the console takes. When none does, the socket gets 50 ms receive and send
 * timeouts: a wait then ends with EAGAIN, as on a non-blocking socket, so a thread that waits on it still sees its stop flag.
 * Needs proper testing on the console.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-2.0-only */
#ifndef RPCS3_PS5_SOCKET_H
#define RPCS3_PS5_SOCKET_H

#ifdef __cplusplus
extern "C" {
#endif

/* 0: the socket is non-blocking; 1: it isn't, but its waits end after 50 ms (EAGAIN); -1: neither (errno says why). */
int rpcs3_ps5_set_socket_nonblocking(int fd);

#ifdef __cplusplus
}
#endif

#endif

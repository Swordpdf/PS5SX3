// RPCS3-PS5 (m80): the session logger's HTTPS POST (see lg.h).
//
// The console's own SSL library does not work for a homebrew process after a jailbreak, so the logger brings its
// own TLS: wolfSSL (RPCS3's 3rdparty copy; in the title the one RPCS3 links, in the ELF loader's program a client-only
// build of the same sources, see user_settings.h), checking the server against Mozilla's CA list compiled in
// (lg_cacert.c). One request per connection; the answer's status and the start of its body are kept.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "lg.h"

#ifdef WOLFSSL_USER_SETTINGS
#include "user_settings.h"
#else
#include <wolfssl/options.h>
#endif
#include <wolfssl/ssl.h>

#include "lg_tls_clock.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

extern const char lg_cacert_pem[];
extern const char lg_cacert_pem_end[];

static WOLFSSL_CTX* s_ctx;
static int s_told_clock; // PS5SX3 TB11: the log has said that a certificate starting after the console's clock was taken

static void set_error(lg_http_result* r, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

static void set_error(lg_http_result* r, const char* fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	vsnprintf(r->error, sizeof(r->error), fmt, args);
	va_end(args);
}

// "https://host[:port]/path" into its parts.
static int split_url(const char* url, char* host, size_t host_size, int* port, const char** path)
{
	if (strncmp(url, "https://", 8) != 0)
	{
		return -1;
	}

	const char* h = url + 8;
	const char* end = h + strcspn(h, ":/");

	if (end == h || (size_t)(end - h) >= host_size)
	{
		return -1;
	}

	for (const char* c = h; c < end; c++)
	{
		if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '-'))
		{
			return -1;
		}
	}

	memcpy(host, h, (size_t)(end - h));
	host[end - h] = 0;
	*port = 443;

	if (*end == ':')
	{
		*port = atoi(end + 1);
		end += 1 + strspn(end + 1, "0123456789");
	}

	*path = *end == '/' ? end : "/";
	return *port > 0 && *port < 65536 ? 0 : -1;
}

static int tcp_connect(const char* host, int port, lg_http_result* r)
{
	struct addrinfo hints, *found = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET; // the console's resolver answers IPv4
	hints.ai_socktype = SOCK_STREAM;
	char service[8];
	snprintf(service, sizeof(service), "%d", port);

	if (getaddrinfo(host, service, &hints, &found) != 0 || !found)
	{
		set_error(r, "%s: the name did not resolve (no network?)", host);
		return -1;
	}

	const int fd = socket(found->ai_family, SOCK_STREAM, 0);

	if (fd < 0)
	{
		freeaddrinfo(found);
		set_error(r, "socket: errno %d", errno);
		return -1;
	}

	// A connection in 15 s, then 30 s at most for each read and write.
	const int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	int rc = connect(fd, found->ai_addr, found->ai_addrlen);
	freeaddrinfo(found);

	if (rc != 0 && errno == EINPROGRESS)
	{
		struct pollfd p = {fd, POLLOUT, 0};
		rc = poll(&p, 1, 15000) == 1 ? 0 : -1;
		int err = 0;
		socklen_t len = sizeof(err);

		if (rc == 0 && (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err))
		{
			errno = err;
			rc = -1;
		}
	}

	if (rc != 0)
	{
		set_error(r, "%s:%d: no connection (errno %d)", host, port, errno);
		close(fd);
		return -1;
	}

	fcntl(fd, F_SETFL, flags);
	struct timeval tv = {30, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	const int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
	setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
	return fd;
}

static int io_recv(WOLFSSL* ssl, char* buf, int size, void* ctx)
{
	(void)ssl;
	const ssize_t n = recv(*(int*)ctx, buf, (size_t)size, 0);

	if (n > 0)
	{
		return (int)n;
	}

	if (n == 0)
	{
		return WOLFSSL_CBIO_ERR_CONN_CLOSE;
	}

	return errno == EINTR ? WOLFSSL_CBIO_ERR_ISR : (errno == EAGAIN || errno == EWOULDBLOCK) ? WOLFSSL_CBIO_ERR_TIMEOUT : WOLFSSL_CBIO_ERR_GENERAL;
}

static int io_send(WOLFSSL* ssl, char* buf, int size, void* ctx)
{
	(void)ssl;
#ifdef MSG_NOSIGNAL
	const ssize_t n = send(*(int*)ctx, buf, (size_t)size, MSG_NOSIGNAL);
#else
	const ssize_t n = send(*(int*)ctx, buf, (size_t)size, 0);
#endif

	if (n > 0)
	{
		return (int)n;
	}

	return errno == EINTR ? WOLFSSL_CBIO_ERR_ISR : (errno == EAGAIN || errno == EWOULDBLOCK) ? WOLFSSL_CBIO_ERR_TIMEOUT : WOLFSSL_CBIO_ERR_CONN_RST;
}

static int ensure_ctx(lg_http_result* r)
{
	if (s_ctx)
	{
		return 0;
	}

	wolfSSL_Init();
	s_ctx = wolfSSL_CTX_new(wolfSSLv23_client_method());

	if (!s_ctx)
	{
		set_error(r, "TLS: no context");
		return -1;
	}

	wolfSSL_CTX_set_verify(s_ctx, WOLFSSL_VERIFY_PEER, NULL);
	const long size = (long)(lg_cacert_pem_end - lg_cacert_pem);
	const int loaded = wolfSSL_CTX_load_verify_buffer(s_ctx, (const unsigned char*)lg_cacert_pem, size, WOLFSSL_FILETYPE_PEM);

	if (loaded != WOLFSSL_SUCCESS)
	{
		set_error(r, "TLS: the CA list did not load (%d)", loaded);
		wolfSSL_CTX_free(s_ctx);
		s_ctx = NULL;
		return -1;
	}

	// The host tests' own CA (their relay's certificate); never on the console.
	const char* extra = lg_plat_test_env("LOGGER_TEST_CA_FILE");

	if (extra)
	{
		lg_buf pem = {0};

		if (lg_read_capped(extra, 1 << 20, 0, &pem) == 0 && pem.len)
		{
			wolfSSL_CTX_load_verify_buffer(s_ctx, (const unsigned char*)pem.p, (long)pem.len, WOLFSSL_FILETYPE_PEM);
		}

		lg_buf_free(&pem);
	}

	return 0;
}

void lg_https_cleanup(void)
{
	if (s_ctx)
	{
		wolfSSL_CTX_free(s_ctx);
		s_ctx = NULL;
		wolfSSL_Cleanup();
	}
}

static int ssl_write_all(WOLFSSL* ssl, const char* data, size_t len)
{
	while (len)
	{
		const int chunk = len > 16384 ? 16384 : (int)len;
		const int n = wolfSSL_write(ssl, data, chunk);

		if (n <= 0)
		{
			return -1;
		}

		data += n;
		len -= (size_t)n;
	}

	return 0;
}

int lg_https_post(const char* url, const char* const* headers, int header_count, const char* body, size_t len, lg_http_result* r)
{
	memset(r, 0, sizeof(*r));
	char host[128];
	int port = 443;
	const char* path = "/";

	if (split_url(url, host, sizeof(host), &port, &path) != 0)
	{
		set_error(r, "not an https:// address: %.80s", url);
		return -1;
	}

	if (ensure_ctx(r) != 0)
	{
		return -1;
	}

	int fd = tcp_connect(host, port, r);

	if (fd < 0)
	{
		return -1;
	}

	WOLFSSL* ssl = wolfSSL_new(s_ctx);

	if (!ssl)
	{
		close(fd);
		set_error(r, "TLS: no session");
		return -1;
	}

	wolfSSL_SSLSetIORecv(ssl, io_recv);
	wolfSSL_SSLSetIOSend(ssl, io_send);
	wolfSSL_SetIOReadCtx(ssl, &fd);
	wolfSSL_SetIOWriteCtx(ssl, &fd);
	wolfSSL_UseSNI(ssl, WOLFSSL_SNI_HOST_NAME, host, (unsigned short)strlen(host));
	wolfSSL_check_domain_name(ssl, host);
	// PS5SX3 TB11: a certificate that starts after the console's clock is taken (lg_tls_clock.h: that error only, the chain and the host
	// name still checked); a console with an old date sent no report at all, the relay's certificate being weeks old.
	lg_tls_clock_ctx clock_ctx = {host, 0};
	wolfSSL_set_verify(ssl, WOLFSSL_VERIFY_PEER, lg_tls_clock_verify);
	wolfSSL_SetCertCbCtx(ssl, &clock_ctx);
	int rc = -1;

	if (wolfSSL_connect(ssl) != WOLFSSL_SUCCESS)
	{
		const int err = wolfSSL_get_error(ssl, 0);
		char text[96];
		wolfSSL_ERR_error_string_n((unsigned long)err, text, sizeof(text));
		set_error(r, "TLS with %s failed: %s (%d)%s", host, text, err,
			err == ASN_AFTER_DATE_E || err == ASN_BEFORE_DATE_E ? "; is the console's date and time right?" : "");
		goto done;
	}

	if (clock_ctx.accepted && !s_told_clock)
	{
		s_told_clock = 1;
		lg_log("TLS with %s: its certificate starts after the console's clock (is the date right?); taken, its chain and name being right", host);
	}

	lg_buf req = {0};
	lg_buf_printf(&req, "POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: PS5SX3-logger/%s\r\nConnection: close\r\nAccept-Encoding: identity\r\nContent-Length: %zu\r\n",
		path, host, LG_VERSION, len);

	for (int i = 0; i < header_count; i++)
	{
		lg_buf_printf(&req, "%s\r\n", headers[i]);
	}

	lg_buf_str(&req, "\r\n");
	const int sent = !req.failed && ssl_write_all(ssl, req.p, req.len) == 0 && ssl_write_all(ssl, body, len) == 0;
	lg_buf_free(&req);

	if (!sent)
	{
		set_error(r, "the report could not be sent to %s (the connection broke)", host);
		goto done;
	}

	// The answer: the status line, the headers, and the start of the body.
	char answer[4096];
	size_t got = 0;

	while (got < sizeof(answer) - 1)
	{
		const int n = wolfSSL_read(ssl, answer + got, (int)(sizeof(answer) - 1 - got));

		if (n <= 0)
		{
			break;
		}

		got += (size_t)n;
	}

	answer[got] = 0;

	if (sscanf(answer, "HTTP/1.%*d %d", &r->status) != 1)
	{
		set_error(r, "%s gave no HTTP answer", host);
		goto done;
	}

	const char* text_start = strstr(answer, "\r\n\r\n");

	if (text_start)
	{
		snprintf(r->body, sizeof(r->body), "%s", text_start + 4);

		for (char* c = r->body; *c; c++)
		{
			*c = (*c == '\r' || *c == '\n') ? ' ' : *c;
		}
	}

	rc = 0;

done:
	wolfSSL_shutdown(ssl);
	wolfSSL_free(ssl);
	close(fd);
	return rc;
}

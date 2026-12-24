// RPCS3-PS5 (PS5SX3 TB11): a server certificate that starts after the console's clock, taken by the title's wolfSSL clients.
//
// A console whose date is behind (a dead clock battery, a date set back on purpose) refused every certificate issued after that date:
// Cloudflare's and Let's Encrypt's are a few weeks old at most (the update Worker's started on 2026-09-28), so the update check
// (Settings > System Update: ps5/platform/ps5_updates.cpp, fetch_https) and the session reports (lg_https.c) failed there with
// ASN_BEFORE_DATE_E. The installer was fixed the same way in mbedTLS (tools/ps5/installer/src/tls.c: only MBEDTLS_X509_BADCERT_FUTURE
// is let through).
//
// The verify callback below takes that one error and nothing else, and only for a certificate wolfSSL has otherwise checked: wolfSSL's
// ParseCertRelative returns a date error only after the certificate's signer was found among the trusted or already checked ones, its
// signature verified and its name constraints applied (wolfcrypt/src/asn.c: cert->badDate is returned at the very end). The one check that
// comes after the date there, an unknown critical extension, is done here again (the certificate parsed without dates: ASN_CRIT_EXT_E
// refuses it). For the server's own certificate (depth 0) the host name is checked here too, against its DNS names (its common name when
// it has none), rather than trusting that wolfSSL's own name check still runs after a date error was overridden (in wolfSSL 5.9.4 it
// does). An expired certificate (ASN_AFTER_DATE_E), an unknown signer, a bad signature and every other error stay refused.
//
// Use: include after <wolfssl/ssl.h>; give each session the callback and a lg_tls_clock context with the host it asked for:
//
//   lg_tls_clock_ctx clock_ctx = {host, 0};
//   wolfSSL_set_verify(ssl, WOLFSSL_VERIFY_PEER, lg_tls_clock_verify);
//   wolfSSL_SetCertCbCtx(ssl, &clock_ctx);
//
// After the handshake clock_ctx.accepted counts the certificates taken that way; the caller logs it (once a run is enough).
// Plain C (the session logger) and C++ (the title's update client); tools/ps5/tests/test-tls-clock-ps5.sh tests it with lg_https.c.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/asn_public.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

#include <stdlib.h>
#include <string.h>

typedef struct lg_tls_clock_ctx
{
	const char* host; // the name the connection asked for
	int accepted;     // certificates taken although they start after the console's clock
} lg_tls_clock_ctx;

static inline char lg_tls_lower(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static inline int lg_tls_same(const char* a, const char* b, size_t len)
{
	for (size_t i = 0; i < len; i++)
	{
		if (lg_tls_lower(a[i]) != lg_tls_lower(b[i]))
		{
			return 0;
		}
	}

	return 1;
}

// A certificate's name against the host, without regard to case. "*." covers exactly one whole label on the left ("*.example.com" names
// a.example.com, not example.com nor a.b.example.com), and only below at least two labels ("*.com" names nothing).
static inline int lg_tls_name_matches(const char* name, size_t len, const char* host)
{
	const size_t host_len = strlen(host);

	if (len == 0 || host_len == 0 || memchr(name, 0, len))
	{
		return 0;
	}

	if (len >= 2 && name[0] == '*' && name[1] == '.')
	{
		const char* dot = strchr(host, '.');

		if (!dot || dot == host || !memchr(name + 2, '.', len - 2))
		{
			return 0;
		}

		const size_t rest = host_len - (size_t)(dot - host);
		return rest == len - 1 && lg_tls_same(dot, name + 1, rest);
	}

	return len == host_len && lg_tls_same(name, host, len);
}

// The certificate (DER) parsed without its dates and without its signer: 0 when it has an unknown critical extension or does not parse,
// otherwise whether it names the host (`host` NULL: no name to check, 1).
static inline int lg_tls_cert_ok(const unsigned char* der, unsigned len, const char* host)
{
	DecodedCert* cert = (DecodedCert*)malloc(sizeof(DecodedCert));

	if (!cert)
	{
		return 0;
	}

	wc_InitDecodedCert(cert, der, len, NULL);
	int ok = wc_ParseCert(cert, CERT_TYPE, NO_VERIFY, NULL) == 0;

	if (ok && host)
	{
		ok = 0;

		if (cert->altNames)
		{
			for (const DNS_entry* e = cert->altNames; e && !ok; e = e->next)
			{
				ok = e->type == ASN_DNS_TYPE && e->name && e->len > 0 && lg_tls_name_matches(e->name, (size_t)e->len, host);
			}
		}
		else if (cert->subjectCN && cert->subjectCNLen > 0)
		{
			ok = lg_tls_name_matches(cert->subjectCN, (size_t)cert->subjectCNLen, host);
		}
	}

	wc_FreeDecodedCert(cert);
	free(cert);
	return ok;
}

static inline int lg_tls_clock_verify(int preverify, WOLFSSL_X509_STORE_CTX* store)
{
	if (preverify)
	{
		return 1;
	}

	if (!store || store->error != ASN_BEFORE_DATE_E)
	{
		return 0;
	}

	lg_tls_clock_ctx* ctx = (lg_tls_clock_ctx*)store->userCtx;
	const int depth = store->error_depth;

	if (!ctx || !ctx->host || !ctx->host[0] || !store->certs || depth < 0 || depth >= store->totalCerts || !store->certs[depth].buffer)
	{
		return 0;
	}

	if (!lg_tls_cert_ok(store->certs[depth].buffer, store->certs[depth].length, depth == 0 ? ctx->host : NULL))
	{
		return 0;
	}

	ctx->accepted++;
	return 1;
}

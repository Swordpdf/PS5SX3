/* PS5SX3 Installer: latest.json, and the download of the zip it names (size and SHA-256 checked).
 *
 * From the PS5SX2 Installer 1.3's github.c (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3: the
 * release is announced by latest.json instead of GitHub's release API, and the zip may come from any HTTPS host.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "manifest.h"

#include "app.h"
#include "config.h"
#include "fsx.h"
#include "http.h"
#include "json.h"
#include "log.h"
#include "plat.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mbedtls/sha256.h"

static int collect(void *ctx, const void *data, size_t len) {
  sbuf *b = ctx;
  if (b->len + len > MAX_MANIFEST_BYTES) {
    err_set("latest.json is too big");
    return -1;
  }
  return sb_append(b, data, len);
}

/* "TB10" or "TB10.1": TB, then the number, then a dot and the hotfix (digits only, no leading zero). */
static int build_ok(const char *s) {
  if (strncmp(s, "TB", 2) != 0)
    return 0;
  const char *p = s + 2;
  for (int part = 0; part < 2; part++) {
    if (!isdigit((unsigned char)*p) || (*p == '0' && isdigit((unsigned char)p[1])))
      return 0;
    while (isdigit((unsigned char)*p))
      p++;
    if (*p == '\0')
      return 1;
    if (*p != '.' || part == 1)
      return 0;
    p++;
  }
  return 0;
}

int manifest_parse(const char *text, size_t len, release_info *out) {
  char source[sizeof(out->source)];
  str_copy(source, sizeof(source), out->source);
  memset(out, 0, sizeof(*out));
  str_copy(out->source, sizeof(out->source), source);

  js_node *root = js_parse(text, len);
  if (!root) {
    char why[300];
    str_copy(why, sizeof(why), err_get());
    err_set("latest.json can't be read (%s)", why);
    return -1;
  }
  int rc = -1;
  if (root->type != JS_OBJ) {
    err_set("latest.json isn't an object");
    goto done;
  }
  const char *build = js_str(js_get(root, "build"));
  long long number = 0, hotfix = 0, size = 0;
  if (!build || strlen(build) >= sizeof(out->build) || !build_ok(build)) {
    err_set("latest.json has no usable build name (TB<number>)");
    goto done;
  }
  if (js_int64(js_get(root, "number"), &number) != 0 || number < 1 || number > 99999) {
    err_set("latest.json has no usable build number");
    goto done;
  }
  const js_node *hf = js_get(root, "hotfix");
  if (hf && hf->type != JS_NULL && (js_int64(hf, &hotfix) != 0 || hotfix < 0 || hotfix > 9999)) {
    err_set("latest.json's hotfix isn't a number");
    goto done;
  }
  {
    char expect[40];
    build_name(expect, sizeof(expect), (int)number, (int)hotfix);
    if (strcmp(expect, build) != 0) {
      err_set("latest.json says %s, but its number and hotfix make %s", build, expect);
      goto done;
    }
  }
  const char *zip = js_str(js_get(root, "zip"));
  if (!zip || strncmp(zip, "https://", 8) != 0 || strlen(zip) >= sizeof(out->zip_url)) {
    err_set("latest.json's zip isn't an https:// address");
    goto done;
  }
  for (const char *c = zip; *c; c++)
    if ((unsigned char)*c <= 0x20 || (unsigned char)*c >= 0x7f) {
      err_set("latest.json's zip address has a character we don't accept");
      goto done;
    }
  if (js_int64(js_get(root, "size"), &size) != 0 || size < 1024 || (unsigned long long)size > MAX_ZIP_BYTES) {
    err_set("latest.json's size isn't plausible");
    goto done;
  }
  const char *sha = js_str(js_get(root, "sha256"));
  if (!sha || strlen(sha) != 64 || !hex_is(sha, 64)) {
    err_set("latest.json gives no SHA-256 for the zip, so it can't be checked (not installed)");
    goto done;
  }
  const char *notes = js_str(js_get(root, "notes"));
  const char *version = js_str(js_get(root, "version"));

  str_copy(out->build, sizeof(out->build), build);
  out->number = (int)number;
  out->hotfix = (int)hotfix;
  str_copy(out->zip_url, sizeof(out->zip_url), zip);
  snprintf(out->zip_name, sizeof(out->zip_name), "PS5SX3-%s.zip", build);
  out->zip_size = size;
  str_copy(out->zip_sha256, sizeof(out->zip_sha256), sha);
  str_lower(out->zip_sha256);
  str_ascii(out->notes, sizeof(out->notes), notes ? notes : "");
  if (version && strlen(version) < sizeof(out->version) && version_ok(version))
    str_copy(out->version, sizeof(out->version), version);
  str_copy(out->shown, sizeof(out->shown), out->version[0] ? out->version : out->build);
  rc = 0;
done:
  js_free(root);
  return rc;
}

int manifest_fetch(const char *url, release_info *out) {
  memset(out, 0, sizeof(*out));
  str_copy(out->source, sizeof(out->source), url);
  static const char *const headers[] = {"Accept: application/json", "Cache-Control: no-cache", NULL};
  sbuf body;
  sb_init(&body);
  http_resp resp;
  http_resp_init(&resp);
  http_req rq;
  memset(&rq, 0, sizeof(rq));
  rq.method = "GET";
  rq.url = url;
  rq.headers = headers;
  rq.sink = collect;
  rq.ctx = &body;
  rq.max_redirects = MAX_REDIRECTS;
  rq.allow_host = NULL; /* any https:// server (http:// is never followed) */
  int rc = -1;
  if (http_do(&rq, &resp) != 0) {
    char why[600];
    str_copy(why, sizeof(why), err_get());
    err_set("couldn't reach the update server: %s", why);
    goto done;
  }
  if (resp.status == 404) {
    err_set("no build is published yet (the update server has no latest.json)");
    goto done;
  }
  if (resp.status != 200) {
    err_set("the update server answered HTTP %d", resp.status);
    goto done;
  }
  if (manifest_parse(body.data ? body.data : "", body.len, out) != 0)
    goto done;
  str_copy(out->source, sizeof(out->source), url);
  rc = 0;
done:
  sb_free(&body);
  http_resp_free(&resp);
  return rc;
}

/* ---- download ---- */

typedef struct {
  int fd;
  uint64_t got, total;
  mbedtls_sha256_context sha;
  dl_progress_fn progress;
  void *ctx;
} dl_ctx;

static int dl_headers(void *ctx, const http_resp *resp) {
  dl_ctx *d = ctx;
  if (resp->content_length >= 0 && (uint64_t)resp->content_length != d->total) {
    err_set("the server's size (%lld bytes) isn't latest.json's (%llu bytes)", (long long)resp->content_length,
            (unsigned long long)d->total);
    return -1;
  }
  return 0;
}

static int dl_sink(void *ctx, const void *data, size_t len) {
  dl_ctx *d = ctx;
  if (d->got + len > d->total) {
    err_set("the download is bigger than latest.json says");
    return -1;
  }
  if (fs_write_all(d->fd, data, len) != 0) {
    err_set("can't write the download: %s", strerror(errno));
    return -1;
  }
  mbedtls_sha256_update(&d->sha, data, len);
  d->got += len;
  if (d->progress)
    d->progress(d->ctx, d->got, d->total);
  return 0;
}

int manifest_download(const release_info *rel, const char *dest, dl_progress_fn progress, void *ctx) {
  char part[1100];
  snprintf(part, sizeof(part), "%s.part", dest);
  dl_ctx d;
  memset(&d, 0, sizeof(d));
  d.fd = fs_create_work_file(part, 0666);
  if (d.fd < 0)
    return -1;
  d.total = (uint64_t)rel->zip_size;
  d.progress = progress;
  d.ctx = ctx;
  mbedtls_sha256_init(&d.sha);
  mbedtls_sha256_starts(&d.sha, 0);

  static const char *const headers[] = {"Accept: application/octet-stream, application/zip, */*", NULL};
  http_resp resp;
  http_resp_init(&resp);
  http_req rq;
  memset(&rq, 0, sizeof(rq));
  rq.method = "GET";
  rq.url = rel->zip_url;
  rq.headers = headers;
  rq.sink = dl_sink;
  rq.on_headers = dl_headers;
  rq.ctx = &d;
  rq.max_redirects = MAX_REDIRECTS;
  rq.allow_host = NULL; /* GitHub's and Dropbox's downloads redirect to their file servers; https:// only */
  int rc = -1;
  if (http_do(&rq, &resp) != 0) {
    char why[600];
    str_copy(why, sizeof(why), err_get());
    err_set("the download failed: %s", why);
  } else if (resp.status != 200) {
    err_set("the download failed: HTTP %d from %s", resp.status, resp.final_host);
  } else if (d.got != d.total) {
    err_set("the download is incomplete (%llu of %llu bytes)", (unsigned long long)d.got,
            (unsigned long long)d.total);
  } else {
    unsigned char digest[32];
    char hex[65];
    mbedtls_sha256_finish(&d.sha, digest);
    hex_encode(hex, digest, 32);
    if (strcmp(hex, rel->zip_sha256) != 0) {
      err_set("the download is damaged: its SHA-256 isn't the one latest.json gives");
      log_line("download: sha256 %s, expected %s", hex, rel->zip_sha256);
    } else if (fsync(d.fd) != 0) {
      err_set("can't save the download: %s", strerror(errno));
    } else {
      rc = 0;
    }
  }
  if (rc == 0)
    log_line("download: %llu bytes from %s (last server %s), SHA-256 checked", (unsigned long long)d.got,
             rel->zip_url, resp.final_host);
  mbedtls_sha256_free(&d.sha);
  close(d.fd);
  http_resp_free(&resp);
  if (rc == 0 && rename(part, dest) != 0) {
    err_set("can't save the download: %s", strerror(errno));
    rc = -1;
  }
  if (rc != 0)
    fs_remove_work_file(part);
  return rc;
}

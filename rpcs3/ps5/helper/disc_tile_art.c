/* PS5SX3 Helper, version 19: the disc tile's pictures (disc_tile.h). From a PS3 game's ICON0.PNG (320x176, with alpha) and PIC1.PNG
 * (1920x1080, the XMB background):
 *   - icon0.png, 512x512 RGB: PIC1 filling the square (its middle), darkened, with ICON0 over it, as wide as the square allows; without
 *     PIC1, a blurred, darkened ICON0 behind ICON0. Written as a PNG of stored deflate blocks (no compressor needed).
 *   - pic0.dds, 3840x2160 BC7 (mode 6 only), the home screen's background while the tile is selected: PIC1 over the whole screen. Only
 *     with a PIC1.
 * The picture code is PS5SX2's disc tiles' (tile.c: bilinear blits, the box blur, the PNG and BC7 writers), the decoding stb_image's.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "disc_tile.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ASSERT(x) ((void)0)
#if defined(__GNUC__) || defined(__clang__)
/* (for the whole file: GCC says "declared static but never defined" of stb's unused GIF entry at the end of the file) */
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "stb_image.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#define DT_PNG_MAX (16u << 20) /* a PS3 game's pictures are well under this */

typedef struct {
    int w, h, ch; /* ch: 3 (RGB) or 4 (RGBA) */
    uint8_t *px;
} img;

static uint8_t *slurp(const char *path, size_t *n_out) {
    if (!path || !path[0]) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    const long n = ftell(f);
    if (n <= 8 || (unsigned long)n > DT_PNG_MAX || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    uint8_t *buf = (uint8_t *)malloc((size_t)n);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    if (buf) *n_out = (size_t)n;
    return buf;
}

static const uint8_t k_png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

int dt_png_ok(const char *path) {
    size_t n = 0;
    uint8_t *b = slurp(path, &n);
    if (!b) return 0;
    int w = 0, h = 0, comp = 0;
    const int ok = memcmp(b, k_png_sig, 8) == 0 && stbi_info_from_memory(b, (int)n, &w, &h, &comp) && w > 0 && h > 0 && w <= 8192 && h <= 8192;
    free(b);
    return ok;
}

static int load(const char *path, int ch, img *im) {
    memset(im, 0, sizeof(*im));
    size_t n = 0;
    uint8_t *b = slurp(path, &n);
    if (!b) return -1;
    int comp = 0, w = 0, h = 0;
    if (memcmp(b, k_png_sig, 8) != 0 || !stbi_info_from_memory(b, (int)n, &w, &h, &comp) || w <= 0 || h <= 0 || w > 8192 || h > 8192) {
        free(b);
        return -1;
    }
    im->px = stbi_load_from_memory(b, (int)n, &im->w, &im->h, &comp, ch);
    free(b);
    im->ch = ch;
    return im->px ? 0 : -1;
}

static int alloc_img(img *im, int w, int h, int ch) {
    im->w = w;
    im->h = h;
    im->ch = ch;
    im->px = (uint8_t *)calloc((size_t)w * (size_t)h, (size_t)ch);
    return im->px ? 0 : -1;
}

static void free_img(img *im) {
    if (im->px) stbi_image_free(im->px);
    im->px = NULL;
}

/* bilinear: the source rectangle (cx, cy, cw, chh) of src into the rectangle (dx, dy, w, h) of dst; the same channel count */
static void blit(const img *src, float cx, float cy, float cw, float chh, img *dst, int dx, int dy, int w, int h) {
    const int ch = src->ch;
    for (int y = 0; y < h; y++) {
        const int Y = dy + y;
        if (Y < 0 || Y >= dst->h) continue;
        float fy = cy + (y + 0.5f) * chh / h - 0.5f;
        if (fy < 0) fy = 0;
        if (fy > src->h - 1) fy = (float)(src->h - 1);
        const int y0 = (int)fy, y1 = y0 + 1 < src->h ? y0 + 1 : y0;
        const float ty = fy - y0;
        for (int x = 0; x < w; x++) {
            const int X = dx + x;
            if (X < 0 || X >= dst->w) continue;
            float fx = cx + (x + 0.5f) * cw / w - 0.5f;
            if (fx < 0) fx = 0;
            if (fx > src->w - 1) fx = (float)(src->w - 1);
            const int x0 = (int)fx, x1 = x0 + 1 < src->w ? x0 + 1 : x0;
            const float tx = fx - x0;
            uint8_t *o = dst->px + ((size_t)Y * dst->w + X) * dst->ch;
            for (int c = 0; c < ch; c++) {
                const float a = src->px[((size_t)y0 * src->w + x0) * ch + c], b = src->px[((size_t)y0 * src->w + x1) * ch + c];
                const float d = src->px[((size_t)y1 * src->w + x0) * ch + c], e = src->px[((size_t)y1 * src->w + x1) * ch + c];
                o[c] = (uint8_t)((a + (b - a) * tx) * (1 - ty) + (d + (e - d) * tx) * ty + 0.5f);
            }
        }
    }
}

static void stretch(const img *src, img *dst) { blit(src, 0, 0, (float)src->w, (float)src->h, dst, 0, 0, dst->w, dst->h); }

/* src cropped (centred) to dst's shape, over all of dst */
static void cover_crop(const img *src, img *dst) {
    float cw = (float)src->w, chh = (float)src->h;
    if (cw * dst->h > chh * dst->w) cw = chh * dst->w / dst->h;
    else chh = cw * dst->h / dst->w;
    blit(src, (src->w - cw) / 2, (src->h - chh) / 2, cw, chh, dst, 0, 0, dst->w, dst->h);
}

/* a box blur of radius r, three passes, edges clamped */
static void box_blur3(img *im, int r) {
    if (r < 1 || im->w < 3 || im->h < 3) return;
    const int w = im->w, h = im->h, ch = im->ch;
    uint8_t *tmp = (uint8_t *)malloc((size_t)w * h * ch);
    if (!tmp) return;
    for (int pass = 0; pass < 3; pass++) {
        dt_guard_yield(); /* (version 22: a pass takes a while on the console: the guard looks between them) */
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                for (int c = 0; c < ch; c++) {
                    int sum = 0;
                    for (int k = -r; k <= r; k++) {
                        const int xx = x + k < 0 ? 0 : (x + k >= w ? w - 1 : x + k);
                        sum += im->px[((size_t)y * w + xx) * ch + c];
                    }
                    tmp[((size_t)y * w + x) * ch + c] = (uint8_t)(sum / (2 * r + 1));
                }
        dt_guard_yield();
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                for (int c = 0; c < ch; c++) {
                    int sum = 0;
                    for (int k = -r; k <= r; k++) {
                        const int yy = y + k < 0 ? 0 : (y + k >= h ? h - 1 : y + k);
                        sum += tmp[((size_t)yy * w + x) * ch + c];
                    }
                    im->px[((size_t)y * w + x) * ch + c] = (uint8_t)(sum / (2 * r + 1));
                }
    }
    free(tmp);
}

/* RGB from RGB or RGBA (alpha dropped over black) */
static int to_rgb(const img *src, img *dst) {
    if (alloc_img(dst, src->w, src->h, 3) != 0) return -1;
    for (size_t i = 0; i < (size_t)src->w * src->h; i++) {
        const uint8_t *s = src->px + i * src->ch;
        const unsigned a = src->ch == 4 ? s[3] : 255u;
        for (int c = 0; c < 3; c++) dst->px[i * 3 + c] = (uint8_t)(s[c] * a / 255u);
    }
    return 0;
}

/* a soft, darkened copy of src over all of dst: through a picture 1/div of the size and back */
static void blurred(const img *src, img *dst, int div, int keep_percent) {
    img small;
    const int sw = dst->w / div > 4 ? dst->w / div : 4, sh = dst->h / div > 4 ? dst->h / div : 4;
    if (alloc_img(&small, sw, sh, src->ch) != 0) return;
    cover_crop(src, &small);
    box_blur3(&small, (sw < sh ? sw : sh) / 12 > 1 ? (sw < sh ? sw : sh) / 12 : 1);
    stretch(&small, dst);
    free(small.px);
    for (size_t i = 0; i < (size_t)dst->w * dst->h * dst->ch; i++) dst->px[i] = (uint8_t)(dst->px[i] * keep_percent / 100);
}

static void darken(img *im, int keep_percent) {
    for (size_t i = 0; i < (size_t)im->w * im->h * im->ch; i++) im->px[i] = (uint8_t)(im->px[i] * keep_percent / 100);
}

/* an RGBA picture fitted inside the box (bx, by, bw, bh) of an RGB one, centred, blended by its alpha */
static void overlay_fit(const img *rgba, img *dst, int bx, int by, int bw, int bh) {
    int w = bw, h = (int)((float)rgba->h * bw / rgba->w);
    if (h > bh) {
        h = bh;
        w = (int)((float)rgba->w * bh / rgba->h);
    }
    img tmp;
    if (w <= 0 || h <= 0 || alloc_img(&tmp, w, h, 4) != 0) return;
    stretch(rgba, &tmp);
    const int ox = bx + (bw - w) / 2, oy = by + (bh - h) / 2;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const int X = ox + x, Y = oy + y;
            if (X < 0 || Y < 0 || X >= dst->w || Y >= dst->h) continue;
            const uint8_t *s = tmp.px + ((size_t)y * w + x) * 4;
            uint8_t *d = dst->px + ((size_t)Y * dst->w + X) * 3;
            for (int c = 0; c < 3; c++) d[c] = (uint8_t)((s[c] * s[3] + d[c] * (255 - s[3])) / 255);
        }
    free(tmp.px);
}

/* ---- PNG writer: RGB8, stored (uncompressed) deflate blocks ---- */
static uint32_t crc_table[256];
static void crc_init(void) {
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    c = ~c;
    while (n--) c = crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}
static void be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static int put_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len) {
    uint8_t hdr[8];
    be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    uint32_t c = crc(0, hdr + 4, 4);
    c = crc(c, data, len);
    uint8_t tail[4];
    be32(tail, c);
    return fwrite(hdr, 1, 8, f) == 8 && (len == 0 || fwrite(data, 1, len, f) == len) && fwrite(tail, 1, 4, f) == 4;
}

static int write_png(const char *path, const uint8_t *rgb, int w, int h) {
    crc_init();
    const size_t raw_len = (size_t)h * (1 + (size_t)w * 3);
    const size_t blocks = (raw_len + 65534) / 65535;
    const size_t z_len = 2 + raw_len + blocks * 5 + 4;
    uint8_t *z = (uint8_t *)malloc(z_len);
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!z || !raw) {
        free(z);
        free(raw);
        return -1;
    }
    for (int y = 0; y < h; y++) {
        raw[(size_t)y * (1 + (size_t)w * 3)] = 0;
        memcpy(raw + (size_t)y * (1 + (size_t)w * 3) + 1, rgb + (size_t)y * w * 3, (size_t)w * 3);
    }
    size_t o = 0;
    z[o++] = 0x78;
    z[o++] = 0x01;
    uint32_t s1 = 1, s2 = 0;
    for (size_t i = 0; i < raw_len; i++) {
        s1 = (s1 + raw[i]) % 65521;
        s2 = (s2 + s1) % 65521;
    }
    for (size_t off = 0; off < raw_len; off += 65535) {
        const uint32_t n = raw_len - off > 65535 ? 65535 : (uint32_t)(raw_len - off);
        z[o++] = off + n >= raw_len ? 1 : 0;
        z[o++] = (uint8_t)(n & 0xFF);
        z[o++] = (uint8_t)(n >> 8);
        z[o++] = (uint8_t)(~n & 0xFF);
        z[o++] = (uint8_t)((~n >> 8) & 0xFF);
        memcpy(z + o, raw + off, n);
        o += n;
    }
    be32(z + o, (s2 << 16) | s1);
    o += 4;
    free(raw);
    FILE *f = fopen(path, "wb");
    if (!f) {
        free(z);
        return -1;
    }
    uint8_t ihdr[13];
    be32(ihdr, (uint32_t)w);
    be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;
    ihdr[9] = 2;
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    int ok = fwrite(k_png_sig, 1, 8, f) == 8 && put_chunk(f, "IHDR", ihdr, 13) && put_chunk(f, "IDAT", z, (uint32_t)o) && put_chunk(f, "IEND", NULL, 0);
    ok = fclose(f) == 0 && ok;
    free(z);
    return ok ? 0 : -1;
}

/* ---- BC7 mode 6 ---- */
static const int kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

typedef struct {
    uint64_t lo, hi;
    int pos;
} bits;
static void put(bits *b, uint32_t v, int n) {
    for (int i = 0; i < n; i++, b->pos++) {
        const uint64_t bit = (v >> i) & 1;
        if (b->pos < 64) b->lo |= bit << b->pos;
        else b->hi |= bit << (b->pos - 64);
    }
}

static void bc7_block(const uint8_t px[16][3], uint8_t out[16]) {
    int mn[3] = {255, 255, 255}, mx[3] = {0, 0, 0};
    for (int i = 0; i < 16; i++)
        for (int c = 0; c < 3; c++) {
            if (px[i][c] < mn[c]) mn[c] = px[i][c];
            if (px[i][c] > mx[c]) mx[c] = px[i][c];
        }
    /* p-bit 1 on both endpoints so alpha is 255: the endpoints are the odd values (v7 << 1 | 1) */
    int e[2][3];
    for (int c = 0; c < 3; c++) {
        e[0][c] = mn[c] >> 1;
        e[1][c] = mx[c] >> 1;
    }
    int ev[2][3];
    for (int k = 0; k < 2; k++)
        for (int c = 0; c < 3; c++) ev[k][c] = (e[k][c] << 1) | 1;
    int idx[16];
    const int d[3] = {ev[1][0] - ev[0][0], ev[1][1] - ev[0][1], ev[1][2] - ev[0][2]};
    const int dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
    for (int i = 0; i < 16; i++) {
        if (dd == 0) {
            idx[i] = 0;
            continue;
        }
        const int t = (px[i][0] - ev[0][0]) * d[0] + (px[i][1] - ev[0][1]) * d[1] + (px[i][2] - ev[0][2]) * d[2];
        const float f = (float)t / dd * 64.0f;
        int best = 0;
        float bd = 1e9f;
        for (int j = 0; j < 16; j++) {
            const float df = f - kW4[j];
            if (df * df < bd) {
                bd = df * df;
                best = j;
            }
        }
        idx[i] = best;
    }
    if (idx[0] & 8) { /* the anchor index keeps its top bit 0: the endpoints swapped, the indices mirrored */
        for (int c = 0; c < 3; c++) {
            const int t = e[0][c];
            e[0][c] = e[1][c];
            e[1][c] = t;
        }
        for (int i = 0; i < 16; i++) idx[i] = 15 - idx[i];
    }
    bits b = {0, 0, 0};
    put(&b, 1u << 6, 7);
    for (int c = 0; c < 3; c++) {
        put(&b, (uint32_t)e[0][c], 7);
        put(&b, (uint32_t)e[1][c], 7);
    }
    put(&b, 127, 7);
    put(&b, 127, 7);
    put(&b, 1, 1);
    put(&b, 1, 1);
    put(&b, (uint32_t)idx[0], 3);
    for (int i = 1; i < 16; i++) put(&b, (uint32_t)idx[i], 4);
    for (int i = 0; i < 8; i++) {
        out[i] = (uint8_t)(b.lo >> (8 * i));
        out[8 + i] = (uint8_t)(b.hi >> (8 * i));
    }
}

/* the 148-byte header of a PS5 sce_sys pic0.dds (DX10, BC7_UNORM, one mip) */
static void dds_header(uint8_t h[148], int w, int hgt) {
    memset(h, 0, 148);
    memcpy(h, "DDS ", 4);
    uint32_t d[31];
    memset(d, 0, sizeof(d));
    d[0] = 124;
    d[1] = 0xA1007;
    d[2] = (uint32_t)hgt;
    d[3] = (uint32_t)w;
    d[4] = (uint32_t)w * (uint32_t)hgt;
    d[6] = 1;
    d[18] = 32;
    d[19] = 4;
    memcpy(&d[20], "DX10", 4);
    d[26] = 0x1000;
    memcpy(h + 4, d, sizeof(d));
    const uint32_t x[5] = {98, 3, 0, 1, 0};
    memcpy(h + 128, x, sizeof(x));
}

static int write_bc7_dds(const char *path, const uint8_t *rgb, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint8_t hdr[148];
    dds_header(hdr, w, h);
    int ok = fwrite(hdr, 1, 148, f) == 148;
    const int bw = w / 4;
    uint8_t *row = (uint8_t *)malloc((size_t)bw * 16);
    ok = ok && row;
    for (int by = 0; ok && by < h / 4; by++) {
        if ((by & 15) == 15) dt_guard_yield(); /* (version 22: a picture's BC7 takes up to ~1 s: the guard looks every 16 block rows) */
        for (int bx = 0; bx < bw; bx++) {
            uint8_t px[16][3];
            for (int y = 0; y < 4; y++)
                for (int x = 0; x < 4; x++) memcpy(px[y * 4 + x], rgb + ((size_t)(by * 4 + y) * w + bx * 4 + x) * 3, 3);
            bc7_block((const uint8_t(*)[3])px, row + (size_t)bx * 16);
        }
        ok = fwrite(row, 1, (size_t)bw * 16, f) == (size_t)bw * 16;
    }
    free(row);
    ok = fclose(f) == 0 && ok;
    return ok ? 0 : -1;
}

int dt_write_plain_pic(const char *path) {
    uint8_t *rgb = (uint8_t *)malloc((size_t)3840 * 2160 * 3);
    if (!rgb) return -1;
    for (size_t i = 0; i < (size_t)3840 * 2160; i++) {
        rgb[i * 3] = 18;
        rgb[i * 3 + 1] = 18;
        rgb[i * 3 + 2] = 22;
    }
    const int rc = write_bc7_dds(path, rgb, 3840, 2160);
    free(rgb);
    return rc;
}

int dt_make_art(const char *icon0_png, const char *pic1_png, const char *icon_out, const char *pic_out, char *used, size_t used_size) {
    img icon, pic1;
    const int have_icon = load(icon0_png, 4, &icon) == 0;
    const int have_pic1 = load(pic1_png, 3, &pic1) == 0;
    int made = 0;
    if (used && used_size) snprintf(used, used_size, "%s%s%s", have_icon ? "ICON0" : "", have_icon && have_pic1 ? " + " : "", have_pic1 ? "PIC1" : "");
    if (icon_out && (have_icon || have_pic1)) {
        img sq;
        if (alloc_img(&sq, 512, 512, 3) == 0) {
            if (have_pic1) {
                cover_crop(&pic1, &sq);
                darken(&sq, have_icon ? 62 : 100);
            } else {
                img rgb;
                if (to_rgb(&icon, &rgb) == 0) {
                    blurred(&rgb, &sq, 16, 45);
                    free(rgb.px);
                }
            }
            if (have_icon) overlay_fit(&icon, &sq, 16, 16, 480, 480);
            if (write_png(icon_out, sq.px, 512, 512) == 0) made |= 1;
            free(sq.px);
        }
    }
    if (pic_out && (have_pic1 || have_icon)) {
        img bg;
        if (alloc_img(&bg, 3840, 2160, 3) == 0) {
            if (have_pic1) {
                cover_crop(&pic1, &bg);
            } else { /* (version 20: no PIC1: ICON0 over a blurred, darkened copy of itself, on the right where the home screen shows nothing) */
                img rgb;
                if (to_rgb(&icon, &rgb) == 0) {
                    blurred(&rgb, &bg, 24, 35);
                    free(rgb.px);
                }
                overlay_fit(&icon, &bg, 1900, 640, 1600, 880);
            }
            if (write_bc7_dds(pic_out, bg.px, 3840, 2160) == 0) made |= 2;
            free(bg.px);
        }
    }
    if (have_icon) free_img(&icon);
    if (have_pic1) free_img(&pic1);
    return made;
}

/*
   SPDX-License-Identifier: MIT
   wpa.c — WPA2-PSK 密码学底座（硬件无关）
   SHA1 / HMAC-SHA1 / PBKDF2 / PRF-512，外加自检。
*/
#include "wpa.h"
#include "string.h"

typedef struct {
    uint32_t h[5];
    uint64_t len;
    uint8_t buf[64];
} sha1_ctx;

static uint32_t rol32(uint32_t x, int n)
{
    return (x << n) | (x >> (32 - n));
}

static void sha1_block(sha1_ctx *c, const uint8_t *p)
{
    uint32_t w[80], a, b, d, e, f, k, t, cc;
    for (int i = 0; i < 16; i++)
        w[i] =
            ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    for (int i = 16; i < 80; i++)
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    a = c->h[0];
    b = c->h[1];
    cc = c->h[2];
    d = c->h[3];
    e = c->h[4];
    for (int i = 0; i < 80; i++) {
        if (i < 20) {
            f = (b & cc) | ((~b) & d);
            k = 0x5A827999;
        } else if (i < 40) {
            f = b ^ cc ^ d;
            k = 0x6ED9EBA1;
        } else if (i < 60) {
            f = (b & cc) | (b & d) | (cc & d);
            k = 0x8F1BBCDC;
        } else {
            f = b ^ cc ^ d;
            k = 0xCA62C1D6;
        }
        t = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = cc;
        cc = rol32(b, 30);
        b = a;
        a = t;
    }
    c->h[0] += a;
    c->h[1] += b;
    c->h[2] += cc;
    c->h[3] += d;
    c->h[4] += e;
}

static void sha1_init(sha1_ctx *c)
{
    c->h[0] = 0x67452301;
    c->h[1] = 0xEFCDAB89;
    c->h[2] = 0x98BADCFE;
    c->h[3] = 0x10325476;
    c->h[4] = 0xC3D2E1F0;
    c->len = 0;
}

static void sha1_update(sha1_ctx *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    size_t fill = c->len & 63;
    c->len += n;
    if (fill) {
        size_t k = 64 - fill < n ? 64 - fill : n;
        memcpy(c->buf + fill, p, k);
        p += k;
        n -= k;
        if (fill + k == 64)
            sha1_block(c, c->buf);
        else
            return;
    }
    while (n >= 64) {
        sha1_block(c, p);
        p += 64;
        n -= 64;
    }
    if (n)
        memcpy(c->buf, p, n);
}

static void sha1_final(sha1_ctx *c, uint8_t out[20])
{
    uint64_t bits = c->len * 8;
    size_t fill = c->len & 63;
    uint8_t *b = c->buf + fill;
    b[0] = 0x80;
    fill++;
    if (fill > 56) {
        memset(c->buf + fill, 0, 64 - fill);
        sha1_block(c, c->buf);
        fill = 0;
    }
    memset(c->buf + fill, 0, 56 - fill);
    for (int i = 0; i < 8; i++)
        c->buf[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha1_block(c, c->buf);
    for (int i = 0; i < 5; i++) {
        out[i * 4] = c->h[i] >> 24;
        out[i * 4 + 1] = c->h[i] >> 16;
        out[i * 4 + 2] = c->h[i] >> 8;
        out[i * 4 + 3] = c->h[i];
    }
}

static void hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[20])
{
    uint8_t k[64] = { 0 }, ipad[64], opad[64], inner[20];
    sha1_ctx c;
    if (klen > 64) {
        sha1_init(&c);
        sha1_update(&c, key, klen);
        sha1_final(&c, k);
    } else
        memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5c;
    }
    sha1_init(&c);
    sha1_update(&c, ipad, 64);
    sha1_update(&c, msg, mlen);
    sha1_final(&c, inner);
    sha1_init(&c);
    sha1_update(&c, opad, 64);
    sha1_update(&c, inner, 20);
    sha1_final(&c, out);
}

/* EAPOL-Key MIC：HMAC-SHA1-128(KCK, 整个 EAPOL 帧，MIC 字段先清零) */
void wifi_wpa_mic(const uint8_t *kck, const uint8_t *buf, size_t len, uint8_t mic[16])
{
    uint8_t h[20];
    hmac_sha1(kck, 16, buf, len, h);
    memcpy(mic, h, 16);
}

static void pbkdf2_sha1(const uint8_t *pass, size_t plen, const uint8_t *ssid, size_t slen, uint32_t iters,
                        uint8_t *out, size_t olen)
{
    uint8_t u[20], t[20];
    uint32_t block = 1;
    while (olen) {
        uint8_t salt[64];
        size_t n = slen < 60 ? slen : 60;
        memcpy(salt, ssid, n);
        salt[n] = (uint8_t)(block >> 24);
        salt[n + 1] = (uint8_t)(block >> 16);
        salt[n + 2] = (uint8_t)(block >> 8);
        salt[n + 3] = (uint8_t)block;
        hmac_sha1(pass, plen, salt, n + 4, u);
        memcpy(t, u, 20);
        for (uint32_t i = 1; i < iters; i++) {
            hmac_sha1(pass, plen, u, 20, u);
            for (int j = 0; j < 20; j++)
                t[j] ^= u[j];
        }
        size_t k = olen < 20 ? olen : 20;
        memcpy(out, t, k);
        out += k;
        olen -= k;
        block++;
    }
}

void wifi_wpa_derive_pmk(const char *ssid, const char *psk, uint8_t pmk[32])
{
    pbkdf2_sha1((const uint8_t *)psk, strlen(psk), (const uint8_t *)ssid, strlen(ssid), 4096, pmk, 32);
}

void wifi_wpa_derive_ptk(const uint8_t pmk[32], const uint8_t *ap, const uint8_t *sta, const uint8_t *anonce,
                         const uint8_t *snonce, uint8_t ptk[64])
{
    /*
       IEEE 802.11i 8.5.1.2 / hostap sha1_prf：
       PTK = PRF-512(PMK, "Pairwise key expansion",
                     Min(AA,SPA) || Max(AA,SPA) ||
                     Min(ANonce,SNonce) || Max(ANonce,SNonce))
       其中 PRF 的输入是 label||0x00 || data || counter(1 字节)。
       label 的 0x00 是字符串自带的结尾，不是额外的分隔符。
    */
    static const char label[] = "Pairwise key expansion";
    uint8_t msg[sizeof(label) + 2 * 6 + 2 * 32 + 1];
    uint8_t out[80];
    size_t off = sizeof(label); /* 23：22 字符 + NUL */

    memcpy(msg, label, sizeof(label));

    if (memcmp(ap, sta, 6) <= 0) {
        memcpy(msg + off, ap, 6);
        memcpy(msg + off + 6, sta, 6);
    } else {
        memcpy(msg + off, sta, 6);
        memcpy(msg + off + 6, ap, 6);
    }
    off += 12;

    if (memcmp(anonce, snonce, 32) <= 0) {
        memcpy(msg + off, anonce, 32);
        memcpy(msg + off + 32, snonce, 32);
    } else {
        memcpy(msg + off, snonce, 32);
        memcpy(msg + off + 32, anonce, 32);
    }
    off += 64;

    for (int i = 0; i < 4; i++) {
        msg[off] = (uint8_t)i;
        hmac_sha1(pmk, 32, msg, off + 1, out + i * 20);
    }
    memcpy(ptk, out, 64);
}

/* ── AES-128（RFC 3394 key unwrap 需要；CCMP 也会用）────────────── */
static const uint8_t aes_sbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9,
    0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f,
    0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15, 0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07,
    0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3,
    0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58,
    0xcf, 0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3,
    0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec, 0x5f,
    0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73, 0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88,
    0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac,
    0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a,
    0xae, 0x08, 0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a, 0x70,
    0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf, 0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42,
    0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const uint8_t aes_rsbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb, 0x7c, 0xe3, 0x39,
    0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb, 0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2,
    0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e, 0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76,
    0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25, 0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc,
    0x5d, 0x65, 0xb6, 0x92, 0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d,
    0x84, 0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06, 0xd0, 0x2c,
    0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b, 0x3a, 0x91, 0x11, 0x41, 0x4f,
    0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73, 0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85,
    0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e, 0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62,
    0x0e, 0xaa, 0x18, 0xbe, 0x1b, 0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd,
    0x5a, 0xf4, 0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f, 0x60,
    0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef, 0xa0, 0xe0, 0x3b, 0x4d,
    0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61, 0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6,
    0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

static uint8_t aes_xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x >> 7) ? 0x1b : 0));
}

static uint8_t aes_mul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1)
            p ^= a;
        a = aes_xtime(a);
        b >>= 1;
    }
    return p;
}

static void aes128_expand(const uint8_t key[16], uint8_t rk[176])
{
    uint8_t rcon = 1;

    memcpy(rk, key, 16);
    for (int i = 16; i < 176; i += 4) {
        uint8_t t0 = rk[i - 4], t1 = rk[i - 3], t2 = rk[i - 2], t3 = rk[i - 1];

        if ((i & 15) == 0) {
            uint8_t tmp = t0;
            t0 = aes_sbox[t1] ^ rcon;
            t1 = aes_sbox[t2];
            t2 = aes_sbox[t3];
            t3 = aes_sbox[tmp];
            rcon = aes_xtime(rcon);
        }
        rk[i + 0] = rk[i - 16 + 0] ^ t0;
        rk[i + 1] = rk[i - 16 + 1] ^ t1;
        rk[i + 2] = rk[i - 16 + 2] ^ t2;
        rk[i + 3] = rk[i - 16 + 3] ^ t3;
    }
}

static void aes_add_rk(uint8_t s[16], const uint8_t *rk)
{
    for (int i = 0; i < 16; i++)
        s[i] ^= rk[i];
}

static void aes_sub_bytes(uint8_t s[16])
{
    for (int i = 0; i < 16; i++)
        s[i] = aes_sbox[s[i]];
}

static void aes_inv_sub_bytes(uint8_t s[16])
{
    for (int i = 0; i < 16; i++)
        s[i] = aes_rsbox[s[i]];
}

/* 状态按列优先：s[4*c + r] */
static void aes_shift_rows(uint8_t s[16])
{
    uint8_t t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t[4 * c + r] = s[4 * ((c + r) & 3) + r];
    memcpy(s, t, 16);
}

static void aes_inv_shift_rows(uint8_t s[16])
{
    uint8_t t[16];
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
            t[4 * c + r] = s[4 * ((c - r + 4) & 3) + r];
    memcpy(s, t, 16);
}

static void aes_mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++) {
        uint8_t *p = s + 4 * c;
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        p[0] = aes_xtime(a0) ^ aes_xtime(a1) ^ a1 ^ a2 ^ a3;
        p[1] = a0 ^ aes_xtime(a1) ^ aes_xtime(a2) ^ a2 ^ a3;
        p[2] = a0 ^ a1 ^ aes_xtime(a2) ^ aes_xtime(a3) ^ a3;
        p[3] = aes_xtime(a0) ^ a0 ^ a1 ^ a2 ^ aes_xtime(a3);
    }
}

static void aes_inv_mix_columns(uint8_t s[16])
{
    for (int c = 0; c < 4; c++) {
        uint8_t *p = s + 4 * c;
        uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
        p[0] = aes_mul(a0, 14) ^ aes_mul(a1, 11) ^ aes_mul(a2, 13) ^ aes_mul(a3, 9);
        p[1] = aes_mul(a0, 9) ^ aes_mul(a1, 14) ^ aes_mul(a2, 11) ^ aes_mul(a3, 13);
        p[2] = aes_mul(a0, 13) ^ aes_mul(a1, 9) ^ aes_mul(a2, 14) ^ aes_mul(a3, 11);
        p[3] = aes_mul(a0, 11) ^ aes_mul(a1, 13) ^ aes_mul(a2, 9) ^ aes_mul(a3, 14);
    }
}

static void aes128_encrypt(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    aes_add_rk(s, rk);
    for (int r = 1; r < 10; r++) {
        aes_sub_bytes(s);
        aes_shift_rows(s);
        aes_mix_columns(s);
        aes_add_rk(s, rk + 16 * r);
    }
    aes_sub_bytes(s);
    aes_shift_rows(s);
    aes_add_rk(s, rk + 160);
    memcpy(out, s, 16);
}

static void aes128_decrypt(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    memcpy(s, in, 16);
    aes_add_rk(s, rk + 160);
    for (int r = 9; r > 0; r--) {
        aes_inv_shift_rows(s);
        aes_inv_sub_bytes(s);
        aes_add_rk(s, rk + 16 * r);
        aes_inv_mix_columns(s);
    }
    aes_inv_shift_rows(s);
    aes_inv_sub_bytes(s);
    aes_add_rk(s, rk);
    memcpy(out, s, 16);
}

/*
   RFC 3394 AES Key Unwrap（msg3 的 key data 用它包着 GTK）。
   返回 0 成功，明文写入 out（out 至少 in_len-8 字节），*out_len 写长度。
*/
int wifi_wpa_aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t in_len, uint8_t *out, size_t *out_len)
{
    uint8_t rk[176], a[8], r[64][8], b[16];
    size_t n;

    if (in_len < 24 || (in_len & 7))
        return -1;
    n = in_len / 8 - 1;
    if (n > 64)
        return -1;

    aes128_expand(kek, rk);
    memcpy(a, in, 8);
    for (size_t i = 0; i < n; i++)
        memcpy(r[i], in + 8 + 8 * i, 8);

    for (int j = 5; j >= 0; j--) {
        for (int i = (int)n; i >= 1; i--) {
            uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;

            for (int k = 0; k < 8; k++)
                b[k] = a[k] ^ (uint8_t)(t >> (56 - 8 * k));
            memcpy(b + 8, r[i - 1], 8);
            aes128_decrypt(rk, b, b);
            memcpy(a, b, 8);
            memcpy(r[i - 1], b + 8, 8);
        }
    }

    static const uint8_t icv[8] = { 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6, 0xa6 };
    if (memcmp(a, icv, 8))
        return -1;

    for (size_t i = 0; i < n; i++)
        memcpy(out + 8 * i, r[i], 8);
    *out_len = n * 8;
    return 0;
}

/* 自检：SHA1/PBKDF2/AES-128/RFC3394 key unwrap 标准向量 */
int wifi_wpa_selftest(char *msg, size_t len)
{
    uint8_t d[20];
    int ok = 1;
    static const uint8_t sha1_abc[20] = { 0xa9, 0x99, 0x3e, 0x36, 0x47, 0x06, 0x81, 0x6a, 0xba, 0x3e,
                                          0x25, 0x71, 0x78, 0x50, 0xc2, 0x6c, 0x9c, 0xd0, 0xd8, 0x9d };
    static const uint8_t pbkdf2_v[20] = { 0x0c, 0x60, 0xc8, 0x0f, 0x96, 0x1f, 0x0e, 0x71, 0xf3, 0xa9,
                                          0xb5, 0x24, 0xaf, 0x60, 0x12, 0x06, 0x2f, 0xe0, 0x37, 0xa6 };
    static const uint8_t aes_key[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                         0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
    static const uint8_t aes_pt[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
    static const uint8_t aes_ct[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                        0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
    static const uint8_t kek[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                     0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
    static const uint8_t wrap[24] = { 0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47, 0xae, 0xf3, 0x4b, 0xd8,
                                      0xfb, 0x5a, 0x7b, 0x82, 0x9d, 0x3e, 0x86, 0x23, 0x71, 0xd2, 0xcf, 0xe5 };
    static const uint8_t plain[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                       0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
    uint8_t rk[176], enc[16], dec[16], unwrapped[32];
    size_t ulen = 0;
    sha1_ctx c;

    sha1_init(&c);
    sha1_update(&c, "abc", 3);
    sha1_final(&c, d);
    if (memcmp(d, sha1_abc, 20))
        ok = 0;
    pbkdf2_sha1((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 1, d, 20);
    if (memcmp(d, pbkdf2_v, 20))
        ok = 0;

    aes128_expand(aes_key, rk);
    aes128_encrypt(rk, aes_pt, enc);
    if (memcmp(enc, aes_ct, 16))
        ok = 0;
    aes128_decrypt(rk, enc, dec);
    if (memcmp(dec, aes_pt, 16))
        ok = 0;
    if (wifi_wpa_aes_unwrap(kek, wrap, sizeof(wrap), unwrapped, &ulen) || ulen != 16 || memcmp(unwrapped, plain, 16))
        ok = 0;

    if (msg && len)
        msg[0] = 0;
    return ok;
}

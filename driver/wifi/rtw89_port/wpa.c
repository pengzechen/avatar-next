/*
   SPDX-License-Identifier: MIT
   wpa.c — WPA2-PSK 密码学底座（M4 第一步）
   SHA1 / HMAC-SHA1 / PBKDF2 / PRF-512，外加自检。
*/
#include "rtw89_os.h"

typedef struct { u32 h[5]; u64 len; u8 buf[64]; } sha1_ctx;

static u32 rol32(u32 x, int n) { return (x << n) | (x >> (32 - n)); }

static void sha1_block(sha1_ctx *c, const u8 *p)
{
    u32 w[80], a, b, d, e, f, k, t, cc;
    for (int i = 0; i < 16; i++)
        w[i] = ((u32)p[i*4]<<24)|((u32)p[i*4+1]<<16)|((u32)p[i*4+2]<<8)|p[i*4+3];
    for (int i = 16; i < 80; i++)
        w[i] = rol32(w[i-3]^w[i-8]^w[i-14]^w[i-16], 1);
    a=c->h[0]; b=c->h[1]; cc=c->h[2]; d=c->h[3]; e=c->h[4];
    for (int i = 0; i < 80; i++) {
        if (i < 20) { f=(b&cc)|((~b)&d); k=0x5A827999; }
        else if (i < 40) { f=b^cc^d; k=0x6ED9EBA1; }
        else if (i < 60) { f=(b&cc)|(b&d)|(cc&d); k=0x8F1BBCDC; }
        else { f=b^cc^d; k=0xCA62C1D6; }
        t=rol32(a,5)+f+e+k+w[i]; e=d; d=cc; cc=rol32(b,30); b=a; a=t;
    }
    c->h[0]+=a; c->h[1]+=b; c->h[2]+=cc; c->h[3]+=d; c->h[4]+=e;
}

static void sha1_init(sha1_ctx *c)
{
    c->h[0]=0x67452301; c->h[1]=0xEFCDAB89; c->h[2]=0x98BADCFE;
    c->h[3]=0x10325476; c->h[4]=0xC3D2E1F0; c->len=0;
}

static void sha1_update(sha1_ctx *c, const void *data, size_t n)
{
    const u8 *p = data; size_t fill = c->len & 63;
    c->len += n;
    if (fill) {
        size_t k = 64 - fill < n ? 64 - fill : n;
        memcpy(c->buf + fill, p, k); p += k; n -= k;
        if (fill + k == 64) sha1_block(c, c->buf);
        else return;
    }
    while (n >= 64) { sha1_block(c, p); p += 64; n -= 64; }
    if (n) memcpy(c->buf, p, n);
}

static void sha1_final(sha1_ctx *c, u8 out[20])
{
    u64 bits = c->len * 8; size_t fill = c->len & 63; u8 *b = c->buf + fill;
    b[0] = 0x80; fill++;
    if (fill > 56) { memset(c->buf + fill, 0, 64 - fill); sha1_block(c, c->buf); fill = 0; }
    memset(c->buf + fill, 0, 56 - fill);
    for (int i = 0; i < 8; i++) c->buf[56+i] = (u8)(bits >> (56 - 8*i));
    sha1_block(c, c->buf);
    for (int i = 0; i < 5; i++) {
        out[i*4]=c->h[i]>>24; out[i*4+1]=c->h[i]>>16; out[i*4+2]=c->h[i]>>8; out[i*4+3]=c->h[i];
    }
}

static void hmac_sha1(const u8 *key, size_t klen, const u8 *msg, size_t mlen, u8 out[20])
{
    u8 k[64] = {0}, ipad[64], opad[64], inner[20];
    sha1_ctx c;
    if (klen > 64) { sha1_init(&c); sha1_update(&c,key,klen); sha1_final(&c,k); }
    else memcpy(k,key,klen);
    for (int i=0;i<64;i++){ipad[i]=k[i]^0x36;opad[i]=k[i]^0x5c;}
    sha1_init(&c); sha1_update(&c,ipad,64); sha1_update(&c,msg,mlen); sha1_final(&c,inner);
    sha1_init(&c); sha1_update(&c,opad,64); sha1_update(&c,inner,20); sha1_final(&c,out);
}

static void pbkdf2_sha1(const u8 *pass, size_t plen, const u8 *ssid, size_t slen,
                        u32 iters, u8 *out, size_t olen)
{
    u8 u[20], t[20]; u32 block = 1;
    while (olen) {
        u8 salt[64]; size_t n = slen < 60 ? slen : 60;
        memcpy(salt, ssid, n);
        salt[n]=(u8)(block>>24); salt[n+1]=(u8)(block>>16); salt[n+2]=(u8)(block>>8); salt[n+3]=(u8)block;
        hmac_sha1(pass, plen, salt, n+4, u);
        memcpy(t, u, 20);
        for (u32 i = 1; i < iters; i++) {
            hmac_sha1(pass, plen, u, 20, u);
            for (int j = 0; j < 20; j++) t[j] ^= u[j];
        }
        size_t k = olen < 20 ? olen : 20;
        memcpy(out, t, k); out += k; olen -= k; block++;
    }
}

void rtw89_wpa_derive_pmk(const char *ssid, const char *psk, u8 pmk[32])
{
    pbkdf2_sha1((const u8 *)psk, strlen(psk), (const u8 *)ssid, strlen(ssid), 4096, pmk, 32);
}

void rtw89_wpa_derive_ptk(const u8 pmk[32], const u8 *ap, const u8 *sta,
                          const u8 *anonce, const u8 *snonce, u8 ptk[64])
{
    u8 data[76], out[64]; const char *label = "Pairwise key expansion"; u8 msg[128];
    size_t l = strlen(label), off = 0;
    memcpy(msg, label, l); off = l;
    for (int i = 0; i < 6; i++) msg[off+i] = ap[i] < sta[i] ? ap[i] : sta[i]; off += 6;
    for (int i = 0; i < 6; i++) msg[off+i] = ap[i] < sta[i] ? sta[i] : ap[i]; off += 6;
    const u8 *lo = memcmp(anonce, snonce, 32) < 0 ? anonce : snonce;
    const u8 *hi = lo == anonce ? snonce : anonce;
    memcpy(msg+off, lo, 32); off += 32; memcpy(msg+off, hi, 32); off += 32;
    for (int i = 0; i < 4; i++) {
        msg[off] = 0; msg[off+1] = (u8)i;
        hmac_sha1(pmk, 32, msg, off+2, out + i*20);
    }
    memcpy(ptk, out, 64);
    (void)data;
}

/* 自检：SHA1("abc") 与 PBKDF2("password","salt",1,20) 标准向量 */
int rtw89_wpa_selftest(char *msg, size_t len)
{
    u8 d[20]; int ok = 1;
    static const u8 sha1_abc[20] = {0xa9,0x99,0x3e,0x36,0x47,0x06,0x81,0x6a,0xba,0x3e,
                                    0x25,0x71,0x78,0x50,0xc2,0x6c,0x9c,0xd0,0xd8,0x9d};
    static const u8 pbkdf2_v[20] = {0x0c,0x60,0xc8,0x0f,0x96,0x1f,0x0e,0x71,0xf3,0xa9,
                                    0xb5,0x24,0xaf,0x60,0x12,0x06,0x2f,0xe0,0x37,0xa6};
    sha1_ctx c; sha1_init(&c); sha1_update(&c, "abc", 3); sha1_final(&c, d);
    if (memcmp(d, sha1_abc, 20)) ok = 0;
    pbkdf2_sha1((const u8*)"password",8,(const u8*)"salt",4,1,d,20);
    if (memcmp(d, pbkdf2_v, 20)) ok = 0;
    if (msg && len) msg[0] = 0;
    return ok;
}

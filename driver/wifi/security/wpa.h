/*
   SPDX-License-Identifier: MIT

   wpa.h — WPA2-PSK 密码学接口（硬件无关）
*/

#ifndef WIFI_SECURITY_WPA_H
#define WIFI_SECURITY_WPA_H

#include "types.h"

/* PMK = PBKDF2-SHA1(passphrase, ssid, 4096, 32) */
void wifi_wpa_derive_pmk(const char *ssid, const char *psk, uint8_t pmk[32]);

/* PTK = PRF-512(PMK, "Pairwise key expansion", ...) */
void wifi_wpa_derive_ptk(const uint8_t pmk[32], const uint8_t *ap, const uint8_t *sta, const uint8_t *anonce,
                         const uint8_t *snonce, uint8_t ptk[64]);

/* EAPOL-Key MIC = HMAC-SHA1-128(KCK, eapol_frame_with_zero_mic) */
void wifi_wpa_mic(const uint8_t *kck, const uint8_t *buf, size_t len, uint8_t mic[16]);

/* RFC 3394 AES Key Unwrap（msg3 的加密 key data） */
int wifi_wpa_aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t in_len, uint8_t *out, size_t *out_len);

/* 标准向量自检；成功返回 1，msg 可为 NULL。 */
int wifi_wpa_selftest(char *msg, size_t len);

#endif /* WIFI_SECURITY_WPA_H */

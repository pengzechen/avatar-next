/*
   SPDX-License-Identifier: MIT

   wpa.h — WPA2-PSK 密码学接口（M4）
*/

#ifndef RTW89_PORT_WPA_H
#define RTW89_PORT_WPA_H

#include "rtw89_os.h"

/* PMK = PBKDF2-SHA1(passphrase, ssid, 4096, 32) */
void rtw89_wpa_derive_pmk(const char *ssid, const char *psk, u8 pmk[32]);

/* PTK = PRF-512(PMK, "Pairwise key expansion", ...) */
void rtw89_wpa_derive_ptk(const u8 pmk[32], const u8 *ap, const u8 *sta,
                          const u8 *anonce, const u8 *snonce, u8 ptk[64]);

/* EAPOL-Key MIC = HMAC-SHA1-128(KCK, eapol_frame_with_zero_mic) */
void rtw89_wpa_mic(const u8 *kck, const u8 *buf, size_t len, u8 mic[16]);

/* RFC 3394 AES Key Unwrap（msg3 的加密 key data） */
int rtw89_wpa_aes_unwrap(const u8 kek[16], const u8 *in, size_t in_len,
                         u8 *out, size_t *out_len);

#endif

/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   frame.c — 802.11 帧头的构造

   原来同一段“24 字节管理帧头”在 join.c 里，“24 字节数据帧头”在
   data.c 和 eapol.c 各抄一份，LLC/SNAP 又在 station.c 和 eapol.c 各拼
   一次——每处都自己推进 g_seq，改一个字段要改三遍。

   这里收成三个纯函数：只往给定 buffer 写字节、推进 sequence number，
   不分配内存、不睡眠、不碰硬件。加密（CCMP）和 ToDS/FromDS 语义仍由
   调用方决定（fc1 和 payload 由调用方给）。
*/

#include "station_internal.h"

/*
   管理帧：addr1 = addr3 = BSSID，addr2 = 本机 MAC。
   auth/assoc/deauth 只有 subtype 和帧体不同，头是一样的。
*/
uint8_t *mlme_put_mgmt_hdr(uint8_t *p, uint8_t fc0, uint8_t fc1, const uint8_t *bssid)
{
    *p++ = fc0;
    *p++ = fc1;
    *p++ = 0; /* duration */
    *p++ = 0;
    memcpy(p, bssid, 6); /* addr1: DA = BSSID */
    p += 6;
    memcpy(p, g_mlme_dev->efuse.addr, 6); /* addr2: SA */
    p += 6;
    memcpy(p, bssid, 6); /* addr3: BSSID */
    p += 6;
    *p++ = (uint8_t)((g_seq << 4) & 0xff);
    *p++ = (uint8_t)(((g_seq << 4) >> 8) & 0xff);
    g_seq++;

    return p;
}

/*
   数据帧（STA → AP，ToDS）：addr1 = BSSID，addr2 = 本机 MAC，
   addr3 = 以太网目的地址。fc1 由调用方给：
     0x01 = Data, ToDS                （EAPOL，未加密）
     0x41 = Data, ToDS, Protected     （CCMP 数据帧）
*/
uint8_t *mlme_put_data_hdr(uint8_t *p, uint8_t fc1, const uint8_t *bssid, const uint8_t *da)
{
    *p++ = 0x08;
    *p++ = fc1;
    *p++ = 0; /* duration */
    *p++ = 0;
    memcpy(p, bssid, 6); /* addr1: BSSID */
    p += 6;
    memcpy(p, g_mlme_dev->efuse.addr, 6); /* addr2: SA */
    p += 6;
    memcpy(p, da, 6); /* addr3: DA */
    p += 6;
    *p++ = (uint8_t)((g_seq << 4) & 0xff);
    *p++ = (uint8_t)(((g_seq << 4) >> 8) & 0xff);
    g_seq++;

    return p;
}

uint8_t *mlme_put_data_hdr_qos(uint8_t *p, uint8_t fc1, const uint8_t *bssid, const uint8_t *da)
{
    uint8_t *h = mlme_put_data_hdr(p, fc1, bssid, da);
    h[-24] = 0x88; /* Data + QoS */
    *h++ = 0;
    *h++ = 0; /* QoS control TID0 */
    return h;
}

/* 8 字节 LLC/SNAP：AA AA 03 00 00 00 + ethertype。 */
uint8_t *mlme_put_llc_snap(uint8_t *p, uint16_t ethertype)
{
    *p++ = 0xaa;
    *p++ = 0xaa;
    *p++ = 0x03;
    *p++ = 0;
    *p++ = 0;
    *p++ = 0;
    *p++ = (uint8_t)(ethertype >> 8);
    *p++ = (uint8_t)ethertype;

    return p;
}

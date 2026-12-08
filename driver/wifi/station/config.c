/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   config.c — WiFi station 的启动配置

   优先级：
     1. /boot/wifi.conf  （FAT boot 分区 p1，插到 Windows 上可直接编辑）
     2. /etc/wifi.conf   （rootfs 回退，SSH 可改）

   两个文件都会读：/boot 缺的字段可以用 /etc 补；/boot 里已有 ssid+psk
   时不再看 /etc。这样把 SD 卡插到 Windows 上改 /boot/wifi.conf 就能
   直接生效，不需要动 rootfs。

   格式（每行 key=value，# 开头为注释）：
     ssid=my-ap
     psk=passphrase

   SSID 1..32 字节，PSK 8..63 字节（WPA2 passphrase）。改完重启生效。
*/

#include "station_internal.h"

#include "fs/fs_read.h"
#include "klog.h"
#include "string.h"

#define WIFI_CFG_BUF_SIZE 512

static char *cfg_trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;

    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n'))
        *--end = '\0';

    return s;
}

/* 去掉值两端可选的 "..."，返回真正的值起点。 */
static char *cfg_value(char *v)
{
    v = cfg_trim(v);

    size_t n = strlen(v);
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
        v[n - 1] = '\0';
        v++;
    }

    return v;
}

static int cfg_parse_file(const char *path, bool *have_ssid, bool *have_psk)
{
    char buf[WIFI_CFG_BUF_SIZE + 1];
    int n = fs_read_file_head(path, buf, WIFI_CFG_BUF_SIZE, NULL);

    /* 路径不存在/读失败/空文件：让调用者继续看下一个路径。 */
    if (n <= 0)
        return -ENOENT;

    buf[n] = '\0';

    /* Windows 记事本可能带 UTF-8 BOM；跳过，否则第一个 key 会变成
       "\xef\xbb\xbfssid"。 */
    char *p = buf;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
        p += 3;
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');

        if (nl) {
            *nl = '\0';
            p = nl + 1;
        } else {
            p += strlen(p);
        }

        char *s = cfg_trim(line);
        if (!*s || *s == '#')
            continue;

        char *eq = strchr(s, '=');
        if (!eq)
            continue;

        *eq = '\0';
        char *key = cfg_trim(s);
        char *val = cfg_value(eq + 1);
        size_t vlen = strlen(val);

        if (!strcmp(key, "ssid")) {
            if (vlen == 0 || vlen > 32) {
                KLOG_ERROR("[wifi] %s: bad ssid length %u (need 1..32)\n", path, (unsigned)vlen);
                return -EINVAL;
            }
            memcpy(rtw89_wpa_ssid, val, vlen + 1);
            *have_ssid = true;
        } else if (!strcmp(key, "bssid")) {
            uint8_t mac[6];
            bool ok = vlen == 17;
            for (int i = 0; ok && i < 6; i++) {
                char hi = val[i * 3], lo = val[i * 3 + 1];
                int h = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10 : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : -1;
                int l = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10 : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : -1;
                if (h < 0 || l < 0 || (i < 5 && val[i * 3 + 2] != ':'))
                    ok = false;
                mac[i] = (uint8_t)((h << 4) | l);
            }
            if (ok) {
                memcpy(rtw89_wpa_bssid, mac, 6);
                rtw89_wpa_bssid_set = true;
            } else {
                KLOG_ERROR("[wifi] %s: bad bssid\n", path);
            }
        } else if (!strcmp(key, "psk")) {
            if (vlen < 8 || vlen > 63) {
                KLOG_ERROR("[wifi] %s: bad psk length %u (need 8..63)\n", path, (unsigned)vlen);
                return -EINVAL;
            }
            memcpy(rtw89_wpa_psk, val, vlen + 1);
            *have_psk = true;
        }
    }

    return 0;
}

int wifi_station_config_load(void)
{
    static const char *paths[] = {
        "/boot/wifi.conf", /* FAT p1：Windows 可直接编辑 */
        "/etc/wifi.conf",  /* rootfs 回退 */
    };
    bool have_ssid = false;
    bool have_psk = false;

    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        int rc = cfg_parse_file(paths[i], &have_ssid, &have_psk);
        if (rc == -EINVAL)
            return rc;
        if (have_ssid && have_psk)
            break;
    }

    if (!have_ssid || !have_psk) {
        KLOG_ERROR("[wifi] missing %s%s; put ssid=/psk= in /boot/wifi.conf (or /etc/wifi.conf)\n",
                   have_ssid ? "" : "ssid ", have_psk ? "" : "psk");
        return -EINVAL;
    }

    /* 不打印 PSK 内容，只打印长度。 */
    KLOG_INFO("[wifi] config: ssid='%s' psk=%u bytes\n", rtw89_wpa_ssid,
              (unsigned)strlen(rtw89_wpa_psk));
    return 0;
}

// SPDX-FileCopyrightText: 2026 Yo-yo-ooo
// SPDX-License-Identifier: GPL-2.0-only
/* ============================================================================
 * tools/pcap_dump.c —— 把 pcap 的前 24 帧按以太网头打出来
 * ============================================================================
 * 原来是 res/scripts/test/_pcap.py，用来看 net.pcap 里抓到的帧长什么样
 * （MAC / ethertype / IP 协议）。路径参数化：argv[1] > SKYLINE_PCAP 环境变量
 * > /mnt/c/ZSY/SkylineSystem/net.pcap。
 * ==========================================================================*/
#include "skytool.h"

int main(int argc, char **argv)
{
    const char *path = (argc > 1) ? argv[1] : getenv("SKYLINE_PCAP");
    if (!path || !*path) path = "/mnt/c/ZSY/SkylineSystem/net.pcap";

    void *blob;
    size_t len;
    if (sky_read_file(path, &blob, &len) != 0)
        sky_die("cannot read %s", path);
    const unsigned char *d = (const unsigned char *)blob;

    size_t off = 24;
    int n = 0;
    while (off + 16 <= len && n < 24) {
        uint32_t incl, orig;
        memcpy(&incl, d + off + 8, 4);
        memcpy(&orig, d + off + 12, 4);
        (void)orig;
        off += 16;
        if (off + incl > len) break;
        const unsigned char *frame = d + off;
        off += incl;
        if (incl >= 14) {
            char dst[32], src[32];
            for (int i = 0; i < 6; i++) {
                snprintf(dst + i * 3, 4, "%02x%s", frame[i], i < 5 ? ":" : "");
                snprintf(src + i * 3, 4, "%02x%s", frame[6 + i], i < 5 ? ":" : "");
            }
            unsigned et = ((unsigned)frame[12] << 8) | frame[13];
            const char *kind;
            char hexbuf[16];
            if (et == 0x0800) kind = "IPv4";
            else if (et == 0x0806) kind = "ARP";
            else if (et == 0x8100) kind = "802.1Q";
            else { snprintf(hexbuf, sizeof hexbuf, "0x%x", et); kind = hexbuf; }

            char extra[32] = "";
            if (et == 0x0800 && incl >= 34) {
                int proto = frame[23];
                if (proto == 1) snprintf(extra, sizeof extra, "ICMP");
                else if (proto == 17) snprintf(extra, sizeof extra, "UDP");
                else if (proto == 6) snprintf(extra, sizeof extra, "TCP");
                else snprintf(extra, sizeof extra, "IPproto=%d", proto);
            }
            printf("n=%d %uB %s -> %s %s %s\n", n, incl, src, dst, kind, extra);
        }
        n++;
    }
    printf("total frames: %d\n", n);
    free(blob);
    return 0;
}

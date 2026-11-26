/*
 * PCStream-PS3 v1.10 (session 13) - Wake-on-LAN (see wol.h).
 *
 * Plain PSL1GHT net sockets - the same stack moonlight's enet
 * build uses (socket/sendto/setsockopt from <sys/socket.h>,
 * descriptors closed with close()).
 */
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/systime.h> /* sysUsleep */
#include <netinet/in.h>
#include <arpa/inet.h>

#include "wol.h"
#include "applog.h"

#define WOL_PORT 9

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse "74:56:3C:9C:E3:1C" / "74-56-..." into 6 bytes. */
static int mac_parse(const char *in, unsigned char mac[6]) {
    int byte = 0, hi = -1;
    const char *p = in;
    while (*p && byte < 6) {
        int v = hexval(*p);
        if (v >= 0) {
            if (hi < 0) hi = v;
            else { mac[byte++] = (unsigned char)((hi << 4) | v); hi = -1; }
            p++;
        } else if (*p == ':' || *p == '-') {
            if (hi >= 0) return -1;
            p++;
        } else {
            return -1;
        }
    }
    return (byte == 6 && hi < 0 && !*p) ? 0 : -1;
}

int wol_send(const char *mac_str) {
    unsigned char mac[6];
    unsigned char pkt[102];
    int fd, i, round, sent = 0;
    int bc = 1;
    struct sockaddr_in dst;

    if (mac_parse(mac_str, mac) != 0) {
        app_logf("wol: bad MAC string \"%s\" - not sending", mac_str);
        return -1;
    }
    memset(pkt, 0xFF, 6);
    for (i = 0; i < 16; i++)
        memcpy(pkt + 6 + i * 6, mac, 6);

    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        app_log("wol: socket() failed - not sending");
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bc, sizeof(bc)) != 0)
        app_log("wol: WARNING - SO_BROADCAST failed; sending anyway");

    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(WOL_PORT);

    for (round = 0; round < 3; round++) {
        dst.sin_addr.s_addr = inet_addr("255.255.255.255");
        if (sendto(fd, pkt, sizeof(pkt), 0,
                   (struct sockaddr *)&dst, sizeof(dst)) == (ssize_t)sizeof(pkt))
            sent++;
        dst.sin_addr.s_addr = inet_addr("192.168.1.255");
        if (sendto(fd, pkt, sizeof(pkt), 0,
                   (struct sockaddr *)&dst, sizeof(dst)) == (ssize_t)sizeof(pkt))
            sent++;
        if (round < 2) sysUsleep(100000);
    }
    close(fd);
    app_logf("wol: magic packet for %s sent (%d/6 broadcasts, port %d)",
             mac_str, sent, WOL_PORT);
    return sent > 0 ? 0 : -1;
}

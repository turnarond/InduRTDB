/**
 * @file s5_uds_probe.c
 * @brief P6/P9 现场 UDS probe：CAPS + 订阅 + SNAPSHOT_DONE 真事件触发。
 *
 * 用法: s5_uds_probe <socket-path> <point-id>
 * 输出: 每行 KEY=VALUE，供主机脚本落机器证据；不写产品共享内存。
 */
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <rtdbd/protocol.h>

static bool send_req(int fd, uint16_t opcode, const void* payload, uint32_t len)
{
    rtdbd_req_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.magic = RTDBD_MAGIC;
    h.version = RTDBD_PROTO_VERSION;
    h.opcode = opcode;
    h.payload_len = len;
    ssize_t nh = send(fd, &h, sizeof(h), 0);
    if (nh != (ssize_t)sizeof(h)) {
        fprintf(stderr, "hdr send=%d errno=%d\n", (int)nh, errno);
        return false;
    }
    if (len && payload) {
        ssize_t np = send(fd, payload, len, 0);
        if (np != (ssize_t)len) {
            fprintf(stderr, "payload send=%d errno=%d\n", (int)np, errno);
            return false;
        }
    }
    return true;
}


static bool recv_all(int fd, void* out, size_t len)
{
    size_t got = 0u;
    while (got < len) {
        ssize_t n = recv(fd, (char*)out + got, len - got, 0);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}


int main(int argc, char** argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: s5_uds_probe <socket-path> <point-id>\n");
        return 2;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { printf("CONNECT=0\n"); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, argv[1], sizeof(addr.sun_path) - 1u);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        printf("CONNECT=0\n"); close(fd); return 1;
    }
    printf("CONNECT=1\n");

    rtdbd_resp_hdr_t rh;
    if (!send_req(fd, RTDBD_OP_PING, NULL, 0u) ||
        !recv_all(fd, &rh, sizeof(rh))) {
        printf("PING=0\n"); close(fd); return 1;
    }
    printf("PING=1 status=%u\n", (unsigned)rh.status);

    if (!send_req(fd, RTDBD_OP_CAPS, NULL, 0u)) { printf("CAPS=0\n"); close(fd); return 1; }
    if (!recv_all(fd, &rh, sizeof(rh))) {
        printf("CAPS=0 RECV=0\n"); close(fd); return 1;
    }
    printf("CAPS_RESP status=%u payload=%u\n", (unsigned)rh.status, (unsigned)rh.payload_len);
    if (rh.status != RTDBD_ST_OK) { printf("CAPS=0\n"); close(fd); return 1; }
    rtdbd_caps_t caps;
    if (!recv_all(fd, &caps, sizeof(caps))) { printf("CAPS=0\n"); close(fd); return 1; }
    printf("CAPS=1 PROTO=%u\n", (unsigned)caps.proto_version);

    uint32_t point_id = (uint32_t)strtoul(argv[2], NULL, 10);
    uint8_t set_subs_payload[8] = {0};
    memcpy(set_subs_payload, &point_id, sizeof(point_id)); /* count=1 + id */
    memcpy(set_subs_payload + 4, &point_id, sizeof(point_id)); /* 占位，下面覆盖 count */
    uint32_t one = 1u;
    memcpy(set_subs_payload, &one, sizeof(one));
    if (!send_req(fd, RTDBD_OP_SET_SUBS, set_subs_payload, sizeof(set_subs_payload)) ||
        !recv_all(fd, &rh, sizeof(rh)) || rh.status != RTDBD_ST_OK) {
        printf("SET_SUBS=0 status=%u\n", rh.status); close(fd); return 1;
    }
    printf("SET_SUBS=1 POINT=%u\n", point_id);

    int done = 0u;
    for (int i = 0; i < 200 && !done; ++i) {
        struct pollfd pfd = {fd, POLLIN, 0};
        if (poll(&pfd, 1, 25) <= 0) continue;
        rtdbd_req_hdr_t ph;
        if (!recv_all(fd, &ph, sizeof(ph))) break;
        if (ph.magic != RTDBD_MAGIC) continue;
        if (ph.opcode == RTDBD_OP_SNAPSHOT_DONE) {
            rtdbd_snapshot_done_t d;
            if (recv_all(fd, &d, sizeof(d))) {
                printf("DONE=1 COUNT=%u FLAGS=%u\n", (unsigned)d.count, (unsigned)d.flags);
                done = 1;
            }
        } else if (ph.payload_len <= 4096u) {
            char buf[4096];
            (void)recv_all(fd, buf, ph.payload_len);
        }
    }
    if (!done) printf("DONE=0\n");
    close(fd);
    return done ? 0 : 1;
}

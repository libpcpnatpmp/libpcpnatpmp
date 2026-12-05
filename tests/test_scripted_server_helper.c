#ifdef HAVE_CONFIG_H
#include "config.h"
#else
#include "default_config.h"
#endif

#include "test_scripted_server_helper.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcp_msg_structs.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "unp.h"

// a PCP request header and the shortest MAP body (version 1, no nonce)
#define MIN_MAP_REQUEST (24 + 24)

PCP_SOCKET scripted_server_try_open(const char *ip, int *port) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    PCP_SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);

    TEST(sock != PCP_INVALID_SOCKET);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)*port);
    inet_pton(AF_INET, ip, &addr.sin_addr);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        CLOSE(sock);
        return PCP_INVALID_SOCKET;
    }
    TEST(getsockname(sock, (struct sockaddr *)&addr, &len) == 0);
    *port = ntohs(addr.sin_port);
    return sock;
}

PCP_SOCKET scripted_server_open(int *port) {
    PCP_SOCKET sock;

    *port = 0;
    sock = scripted_server_try_open("127.0.0.1", port);
    TEST(sock != PCP_INVALID_SOCKET);
    return sock;
}

pcp_ctx_t *scripted_client(uint8_t version, int port) {
    char server[32];
    pcp_ctx_t *ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);

    TEST(snprintf(server, sizeof(server), "127.0.0.1:%d", port) <
         (int)sizeof(server));
    TEST(pcp_add_server(ctx, Sock_pton(server), version) == 0);
    return ctx;
}

int scripted_server_wait(pcp_ctx_t *ctx, PCP_SOCKET server) {
    struct timeval tout = {0, 10000};
    fd_set fds;

    pcp_pulse(ctx, NULL);
    FD_ZERO(&fds);
    FD_SET(server, &fds);
    return select((int)server + 1, &fds, NULL, NULL, &tout) > 0;
}

// `*end` gets the time `ms` milliseconds from now.
static void deadline(int ms, struct timeval *end) {
    gettimeofday(end, NULL);
    end->tv_sec += ms / 1000;
    end->tv_usec += (ms % 1000) * 1000;
    timeval_align(end);
}

int scripted_server_pump(pcp_ctx_t *ctx, PCP_SOCKET server, int ms,
                         uint8_t *buf, size_t buf_len,
                         struct sockaddr_storage *from) {
    struct timeval end, now;
    int got = 0;

    deadline(ms, &end);
    for (gettimeofday(&now, NULL); timeval_comp(&now, &end) < 0;
         gettimeofday(&now, NULL)) {
        if (scripted_server_wait(ctx, server) && !got) {
            socklen_t from_len = sizeof(*from);
            got = (int)recvfrom(server, (char *)buf, (int)buf_len, 0,
                                (struct sockaddr *)from, &from_len);
            TEST(got >= MIN_MAP_REQUEST);
        }
    }
    return got;
}

int scripted_server_run(pcp_ctx_t *ctx, PCP_SOCKET server, int ms,
                        scripted_answer_fn answer) {
    struct timeval end, now;
    int sum = 0;

    deadline(ms, &end);
    for (gettimeofday(&now, NULL); timeval_comp(&now, &end) < 0;
         gettimeofday(&now, NULL)) {
        if (scripted_server_wait(ctx, server)) {
            uint8_t req[1100];
            struct sockaddr_storage from;
            socklen_t from_len = sizeof(from);
            int got = (int)recvfrom(server, (char *)req, sizeof(req), 0,
                                    (struct sockaddr *)&from, &from_len);

            if (got >= 2) {
                sum += answer(server, req, got, &from);
            }
        }
    }
    return sum;
}

pcp_flow_t *scripted_new_flow(pcp_ctx_t *ctx, int i) {
    char addr[32];
    pcp_flow_t *flow;

    TEST(snprintf(addr, sizeof(addr), "127.0.0.1:%d", 1234 + i) <
         (int)sizeof(addr));
    flow =
        pcp_new_flow(ctx, Sock_pton(addr), NULL, NULL, IPPROTO_TCP, 3600, NULL);
    TEST(flow != NULL);
    return flow;
}

pcp_flow_t *scripted_map(pcp_ctx_t *ctx, PCP_SOCKET server, uint8_t *req,
                         size_t req_len, struct sockaddr_storage *from) {
    pcp_flow_t *flow = scripted_new_flow(ctx, 0);

    TEST(scripted_server_pump(ctx, server, 500, req, req_len, from) > 0);
    return flow;
}

size_t scripted_response(uint8_t *resp, const uint8_t *req, uint8_t result,
                         uint32_t lifetime, uint32_t epoch) {
    uint8_t version = req[0];
    // MAP and PEER bodies; version 1 has no 12-octet nonce
    size_t body =
        req[1] == 2 ? (version == 1 ? 44 : 56) : (version == 1 ? 24 : 36);
    uint32_t lifetime_be = htonl(lifetime);
    uint32_t epoch_be = htonl(epoch);

    memset(resp, 0, SCRIPTED_HEADER_LEN);
    resp[0] = version;
    resp[1] = (uint8_t)(0x80 | req[1]); // MAP or PEER response
    resp[3] = result;
    memcpy(resp + 4, &lifetime_be, 4);
    memcpy(resp + 8, &epoch_be, 4);
    memcpy(resp + SCRIPTED_HEADER_LEN, req + SCRIPTED_HEADER_LEN, body);
    return SCRIPTED_HEADER_LEN + body;
}

void scripted_server_send(PCP_SOCKET server, const uint8_t *resp, size_t len,
                          const struct sockaddr_storage *to) {
    TEST(sendto(server, (const char *)resp, (int)len, 0,
                (const struct sockaddr *)to,
                SA_LEN((struct sockaddr *)to)) == (int)len);
}

void scripted_answer_announce(PCP_SOCKET server,
                              const struct sockaddr_storage *to,
                              uint16_t result, uint8_t external_ip_octet,
                              uint32_t epoch) {
    uint8_t resp[12] = {0};
    uint32_t epoch_be = htonl(epoch);
    uint16_t code = htons(result);

    resp[1] = 0x80 | NATPMP_OPCODE_ANNOUNCE;
    memcpy(resp + 2, &code, sizeof(code));
    memcpy(resp + 4, &epoch_be, sizeof(epoch_be));
    resp[8] = resp[9] = resp[10] = resp[11] = external_ip_octet;
    scripted_server_send(server, resp, sizeof(resp), to);
}

pcp_flow_info_t scripted_flow_info(pcp_flow_t *flow) {
    size_t count = 0;
    pcp_flow_info_t *info = pcp_flow_get_info(flow, &count);
    pcp_flow_info_t first;

    TEST(info != NULL && count == 1);
    first = info[0];
    free(info);
    return first;
}

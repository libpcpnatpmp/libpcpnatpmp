/*
 *------------------------------------------------------------------
 * test_natpmp_one_at_a_time.c
 *
 * November 9, 2026
 *
 *------------------------------------------------------------------
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#else
#include "default_config.h"
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pcpnatpmp.h"

#include "pcp_client_db.h"
#include "pcp_socket.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "test_scripted_server_helper.h"
#include "unp.h"

// The test plays a slow NAT-PMP gateway (RFC 6886): it answers each MAP
// request 200 ms after it arrives, and counts requests that arrive while an
// earlier one is still unanswered. Section 3.1 has a client send them one
// at a time.
#define FLOWS 3
#define ANSWER_AFTER_MS 200

// Reads every request waiting at a NAT-PMP gateway. The external address
// request gets success; a MAP is counted in seen[] by internal port
// 1234 + index, and answered with success if bit index of `answer` is set.
static void gateway(PCP_SOCKET server, unsigned answer, int seen[FLOWS]) {
    uint8_t req[1100];
    struct sockaddr_storage client;
    struct timeval tout = {0, 0};
    fd_set fds;

    FD_ZERO(&fds);
    FD_SET(server, &fds);
    while (select((int)server + 1, &fds, NULL, NULL, &tout) > 0) {
        socklen_t len = sizeof(client);
        int got = (int)recvfrom(server, (char *)req, sizeof(req), 0,
                                (struct sockaddr *)&client, &len);
        uint8_t resp[16] = {0};
        uint32_t epoch = htonl(1000);
        uint16_t port;
        int i;

        FD_SET(server, &fds);
        if (got < 2 || req[0] != 0) {
            continue;
        }
        resp[1] = (uint8_t)(0x80 | req[1]);
        memcpy(resp + 4, &epoch, 4);
        if (req[1] == 0) {
            scripted_answer_announce(server, &client, 0, 9);
            continue;
        }
        TEST(got >= 12);
        memcpy(&port, req + 4, 2);
        i = ntohs(port) - 1234;
        if (i < 0 || i >= FLOWS) {
            continue;
        }
        seen[i]++;
        if (answer & (1u << i)) {
            memcpy(resp + 8, req + 4, 2);
            resp[10] = 0x9c;
            memcpy(resp + 12, req + 8, 4);
            scripted_server_send(server, resp, 16, &client);
        }
    }
}

static pcp_flow_t *map(pcp_ctx_t *ctx, int i) {
    char addr[32];
    pcp_flow_t *flow;

    TEST(snprintf(addr, sizeof(addr), "127.0.0.1:%d", 1234 + i) <
         (int)sizeof(addr));
    flow =
        pcp_new_flow(ctx, Sock_pton(addr), NULL, NULL, IPPROTO_TCP, 3600, NULL);
    TEST(flow != NULL);
    return flow;
}

static void run(pcp_ctx_t *ctx, int ms) {
    for (; ms > 0; ms -= 10) {
        struct timeval tout = {0, 10000};

        pcp_pulse(ctx, NULL);
#ifdef WIN32
        // select() with no socket fails at once on Windows, without waiting
        Sleep((DWORD)(tout.tv_usec / 1000));
#else
        select(0, NULL, NULL, NULL, &tout);
#endif
    }
}

// Only a request waiting at the same gateway holds a request back: with one
// gateway silent and another, on another address, answering, both mappings
// reach the second.
static void other_gateway_does_not_hold(void) {
    char addr[32];
    int seen_a[FLOWS] = {0}, seen_b[FLOWS] = {0}, ms, port_a, port_b = 0;
    PCP_SOCKET a = scripted_server_open(&port_a), b;
    pcp_ctx_t *ctx = scripted_client(0, port_a);

    // macOS has only 127.0.0.1 on its loopback interface
    b = scripted_server_try_open("127.0.0.2", &port_b);
    if (b == PCP_INVALID_SOCKET) {
        printf("other_gateway_does_not_hold: skipped, 127.0.0.2 is not a "
               "local address\n");
        pcp_terminate(ctx, 0);
        CLOSE(a);
        return;
    }
    TEST(snprintf(addr, sizeof(addr), "127.0.0.2:%d", port_b) <
         (int)sizeof(addr));
    TEST(pcp_add_server(ctx, Sock_pton(addr), 0) == 1);
    map(ctx, 0);
    map(ctx, 1);
    for (ms = 0; ms < 1000; ms += 10) {
        run(ctx, 10);
        gateway(a, 0, seen_a);
        gateway(b, ~0u, seen_b);
    }
    if (!seen_b[0] || !seen_b[1]) {
        printf("gateway B asked for %d and %d times\n", seen_b[0], seen_b[1]);
        TEST(0);
    }
    pcp_terminate(ctx, 0);
    CLOSE(b);
    CLOSE(a);
}

// A request whose answer never comes holds the next one back only until it
// gives up. Of two new mappings, the one the gateway gets first is the lost
// one: the client may send either first. Waits are cut short by moving the
// flows' and the server's timeouts to now, instead of waiting them out.
static void lost_answer_does_not_block(void) {
    int seen[FLOWS] = {0}, i, port, lost, next;
    PCP_SOCKET server = scripted_server_open(&port);
    pcp_ctx_t *ctx = scripted_client(0, port);
    pcp_flow_t *flows[FLOWS];

    flows[0] = map(ctx, 0);
    for (i = 0;
         i < 20 && scripted_flow_info(flows[0]).result != pcp_state_succeeded;
         i++) {
        run(ctx, 10);
        gateway(server, ~0u, seen);
    }
    TEST(scripted_flow_info(flows[0]).result == pcp_state_succeeded);
    flows[1] = map(ctx, 1);
    flows[2] = map(ctx, 2);
    for (i = 0; i < 20 && !seen[1] && !seen[2]; i++) {
        run(ctx, 10);
        gateway(server, 1u, seen); // answers neither
    }
    TEST(seen[1] + seen[2] == 1);
    lost = seen[1] ? 1 : 2;
    next = 3 - lost;
    for (i = 0; i < 40 && !seen[next]; i++) {
        pcp_server_t *s = get_pcp_server(ctx, 0);

        gettimeofday(&flows[lost]->timeout, NULL);
        if (s) {
            s->next_timeout = flows[lost]->timeout;
        }
        run(ctx, 10);
        gateway(server, ~(1u << lost), seen); // never answers the lost one
        if (seen[next] &&
            scripted_flow_info(flows[lost]).result != pcp_state_failed) {
            printf("the next request went out before the lost one gave up\n");
            TEST(0);
        }
    }
    if (!seen[next]) {
        printf("the next request never went out; lost one sent %d times\n",
               seen[lost]);
        TEST(0);
    }
    pcp_terminate(ctx, 0);
    CLOSE(server);
}

// A PCP server is not a NAT-PMP gateway: requests to it are not held back.
// It answers the first MAP, which is also the client's ping, and no other;
// the other mappings' requests must all go out at once.
static void pcp_not_serialized(void) {
    char addr[32];
    uint8_t req[1100];
    struct sockaddr_storage client;
    int port;
    PCP_SOCKET server = scripted_server_open(&port);
    pcp_ctx_t *ctx = scripted_client(2, port);
    int i, ms, answered = 0, seen[FLOWS] = {0}, ports = 0;

    for (i = 0; i < FLOWS; i++) {
        TEST(snprintf(addr, sizeof(addr), "127.0.0.1:%d", 1234 + i) <
             (int)sizeof(addr));
        TEST(pcp_new_flow(ctx, Sock_pton(addr), NULL, NULL, IPPROTO_TCP, 3600,
                          NULL) != NULL);
    }
    for (ms = 0; ms < 500; ms += 10) {
        if (scripted_server_wait(ctx, server)) {
            socklen_t len = sizeof(client);
            int got = (int)recvfrom(server, (char *)req, sizeof(req), 0,
                                    (struct sockaddr *)&client, &len);
            uint16_t port;

            if (got < 60 || req[0] != 2 || req[1] != 1) {
                continue;
            }
            memcpy(&port, req + 24 + 16, 2);
            i = ntohs(port) - 1234;
            if (i >= 0 && i < FLOWS) {
                seen[i] = 1;
            }
            if (!answered) {
                uint8_t resp[SCRIPTED_HEADER_LEN + SCRIPTED_MAX_BODY_LEN];
                uint32_t lifetime;
                size_t resp_len;

                memcpy(&lifetime, req + 4, 4);
                resp_len =
                    scripted_response(resp, req, 0, ntohl(lifetime), 1000);
                scripted_server_send(server, resp, resp_len, &client);
                answered = 1;
            }
        }
    }
    for (i = 0; i < FLOWS; i++) {
        ports += seen[i];
    }
    if (ports != FLOWS) {
        printf("%d of %d PCP mappings asked for\n", ports, FLOWS);
        TEST(0);
    }
    pcp_terminate(ctx, 0);
    CLOSE(server);
}

int main(void) {
    char addr[32];
    uint8_t req[1100], pending[16];
    int port;
    struct sockaddr_storage client;
    PCP_SOCKET server;
    pcp_ctx_t *ctx;
    pcp_flow_t *flows[FLOWS];
    int i, ms, has_pending = 0, pending_since = 0, overlaps = 0, answered = 0;

    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();
    memset(&client, 0, sizeof(client));
    server = scripted_server_open(&port);
    ctx = scripted_client(0, port);
    for (i = 0; i < FLOWS; i++) {
        TEST(snprintf(addr, sizeof(addr), "127.0.0.1:%d", 1234 + i) <
             (int)sizeof(addr));
        flows[i] = pcp_new_flow(ctx, Sock_pton(addr), NULL, NULL, IPPROTO_TCP,
                                3600, NULL);
        TEST(flows[i] != NULL);
    }

    for (ms = 0; ms < 2000; ms += 10) {
        if (has_pending && ms - pending_since >= ANSWER_AFTER_MS) {
            scripted_server_send(server, pending, 16, &client);
            has_pending = 0;
            answered++;
        }
        if (scripted_server_wait(ctx, server)) {
            socklen_t len = sizeof(client);
            int got = (int)recvfrom(server, (char *)req, sizeof(req), 0,
                                    (struct sockaddr *)&client, &len);
            uint32_t epoch = htonl(1000);

            if (got < 2 || req[0] != 0) {
                continue;
            }
            if (req[1] == 0) {
                // external address request: answer at once with 9.9.9.9
                scripted_answer_announce(server, &client, 0, 9);
            } else if (got >= 12) {
                if (has_pending &&
                    memcmp(pending + 8, req + 4, 2) != 0) { // another port
                    overlaps++;
                    continue;
                }
                // success: internal port, external port 40000 + n, lifetime
                memset(pending, 0, sizeof(pending));
                pending[1] = (uint8_t)(0x80 | req[1]);
                memcpy(pending + 4, &epoch, 4);
                memcpy(pending + 8, req + 4, 2);
                pending[10] = 0x9c;
                pending[11] = (uint8_t)(0x40 + answered);
                memcpy(pending + 12, req + 8, 4);
                if (!has_pending) {
                    pending_since = ms;
                }
                has_pending = 1;
            }
        }
    }

    if (overlaps) {
        printf("%d requests arrived while another was unanswered\n", overlaps);
        TEST(0);
    }
    for (i = 0; i < FLOWS; i++) {
        TEST(scripted_flow_info(flows[i]).result == pcp_state_succeeded);
    }

    pcp_terminate(ctx, 0);
    CLOSE(server);

    pcp_not_serialized();
    other_gateway_does_not_hold();
    lost_answer_does_not_block();
    PD_SOCKET_CLEANUP();
    return 0;
}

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
    PD_SOCKET_CLEANUP();
    return 0;
}

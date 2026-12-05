/*
 *------------------------------------------------------------------
 * test_natpmp_unsupported.c
 *
 * November 10, 2026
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
#ifdef WIN32
#include <winsock2.h>

#include <windows.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "pcpnatpmp.h"

#include "pcp_socket.h"
#include "test_macro.h"
#include "test_scripted_server_helper.h"
#include "unp.h"

// The test plays a NAT-PMP-only gateway (RFC 6886) on a port the system
// picks, so tests running at the same time do not collide.
#if PCP_MIN_SUPPORTED_VERSION == 0
#define NATPMP_MAP_REQ_LEN 12

#define RES_UNSUPP_OPCODE 4
#define RES_UNSUPP_OPTION 5
#define RES_UNSUPP_PROTOCOL 9

static int server_port;
static uint32_t last_lifetime; // of the last mapping request, host order

// Answers like a NAT-PMP-only gateway: Unsupported Version to any request
// whose version is not 0, the public address to opcode 0, and success to a
// mapping request. Returns 1 for a NAT-PMP mapping request.
static int answer(PCP_SOCKET server, const uint8_t *req, int len,
                  const struct sockaddr_storage *to) {
    uint8_t resp[16];
    uint32_t epoch = htonl(1000);

    if (req[0] == 0 && req[1] == 0) {
        scripted_answer_announce(server, to, 0, 7);
        return 0;
    }
    memset(resp, 0, sizeof(resp));
    resp[1] = (uint8_t)(req[1] | 0x80);
    memcpy(resp + 4, &epoch, 4);
    if (req[0] != 0) {
        resp[3] = 1; // Unsupported Version
        scripted_server_send(server, resp, 8, to);
        return 0;
    }
    TEST(len == NATPMP_MAP_REQ_LEN);
    memcpy(&last_lifetime, req + 8, 4);
    last_lifetime = ntohl(last_lifetime);
    memcpy(resp + 8, req + 4, 4);  // internal and external port
    memcpy(resp + 12, req + 8, 4); // lifetime
    scripted_server_send(server, resp, sizeof(resp), to);
    return 1;
}

typedef enum {
    CASE_MAP,
    CASE_PEER,
    CASE_PROTOCOL,
    CASE_PREFER_FAILURE,
    CASE_FILTER,
    CASE_THIRD_PARTY,
    CASE_FILTER_DELETE,
    CASE_FILTER_MAPPED
} case_e;

// Sends the flow of `c` to the gateway, which is known to speak NAT-PMP
// when `version` is 0 and found to after a PCP request when it is 2.
// `result_code` 0 means the flow must be mapped, anything else that it
// must fail with that code and without a mapping request. CASE_FILTER_DELETE
// must send one delete (lifetime 0), as the option does not apply to it.
// CASE_FILTER_MAPPED must refuse FILTER on the mapped flow and leave it
// unchanged, so closing it sends one delete.
static void check_case(case_e c, uint8_t version, uint8_t result_code) {
    struct sockaddr_storage internal, peer, ext, other;
    PCP_SOCKET server = scripted_server_open(&server_port);
    pcp_ctx_t *ctx = scripted_client(version, server_port);
    pcp_flow_t *flow;
    pcp_flow_info_t info;
    int map_requests;

    TEST(sock_pton("127.0.0.1:1234", (struct sockaddr *)&internal) == 0);
    TEST(sock_pton("8.8.8.8:9", (struct sockaddr *)&peer) == 0);
    TEST(sock_pton("0.0.0.0:5555", (struct sockaddr *)&ext) == 0);
    TEST(sock_pton("10.0.0.5", (struct sockaddr *)&other) == 0);

    flow =
        pcp_new_flow(ctx, (struct sockaddr *)&internal,
                     c == CASE_PEER ? (struct sockaddr *)&peer : NULL,
                     c == CASE_PREFER_FAILURE ? (struct sockaddr *)&ext : NULL,
                     c == CASE_PROTOCOL ? 47 : IPPROTO_TCP, 3600, NULL);
    TEST(flow != NULL);
    switch (c) {
    case CASE_PREFER_FAILURE:
        TEST(pcp_flow_set_prefer_failure_opt(flow) == PCP_ERR_SUCCESS);
        break;
    case CASE_FILTER:
    case CASE_FILTER_DELETE:
        TEST(pcp_flow_set_filter_opt(flow, (struct sockaddr *)&other, 8) ==
             PCP_ERR_SUCCESS);
        if (c == CASE_FILTER_DELETE) {
            pcp_flow_set_lifetime(flow, 0);
        }
        break;
    case CASE_THIRD_PARTY:
        TEST(pcp_flow_set_3rd_party_opt(flow, (struct sockaddr *)&other) ==
             PCP_ERR_SUCCESS);
        break;
    default:
        break;
    }

    map_requests = scripted_server_run(ctx, server, 500, answer);
    info = scripted_flow_info(flow);
    if (c == CASE_FILTER_DELETE) {
        TEST(map_requests == 1);
        TEST(last_lifetime == 0);
    } else if (c == CASE_FILTER_MAPPED) {
        TEST(map_requests == 1);
        TEST(info.result == pcp_state_succeeded);
        TEST(pcp_flow_set_filter_opt(flow, (struct sockaddr *)&other, 8) ==
             PCP_ERR_UNSUP_VERSION);
        TEST(scripted_flow_info(flow).result == pcp_state_succeeded);
        pcp_close_flow(flow);
        TEST(scripted_server_run(ctx, server, 500, answer) == 1);
        TEST(last_lifetime == 0);
    } else if (result_code == 0) {
        TEST(map_requests == 1);
        TEST(info.result == pcp_state_succeeded);
    } else {
        TEST(map_requests == 0);
        TEST(info.result == pcp_state_failed);
        TEST(info.pcp_result_code == result_code);
    }

    pcp_terminate(ctx, 0);
    CLOSE(server);
}
#endif

int main(void) {
    uint8_t version;

    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();

#if PCP_MIN_SUPPORTED_VERSION > 0
    (void)version;
    printf("NAT-PMP support is disabled; nothing to test.\n");
#else
    // version 0: NAT-PMP from the start; 2: after falling back to it
    for (version = 0; version <= 2; version += 2) {
        check_case(CASE_MAP, version, 0);
        check_case(CASE_PEER, version, RES_UNSUPP_OPCODE);
        check_case(CASE_PROTOCOL, version, RES_UNSUPP_PROTOCOL);
        check_case(CASE_PREFER_FAILURE, version, RES_UNSUPP_OPTION);
        check_case(CASE_FILTER, version, RES_UNSUPP_OPTION);
        check_case(CASE_THIRD_PARTY, version, RES_UNSUPP_OPTION);
        check_case(CASE_FILTER_DELETE, version, 0);
        check_case(CASE_FILTER_MAPPED, version, 0);
    }
#endif

    PD_SOCKET_CLEANUP();
    return 0;
}

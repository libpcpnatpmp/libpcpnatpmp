/*
 *------------------------------------------------------------------
 * test_third_party_response.c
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
#include "test_macro.h"
#include "test_scripted_server_helper.h"
#include "unp.h"

// The test plays the PCP server itself, to send success responses with
// and without the THIRD_PARTY option.
// the external port in a MAP or PEER body; version 1 has no 12-octet nonce
#define EXT_PORT_AT(version) ((version) == 1 ? 6 : 18)
#define OPT_HDR_LEN 4
#define THIRD_PARTY 1
#define UNKNOWN_OPTIONAL 200

// the port of the scripted server
static int server_port;

// Appends a THIRD_PARTY option for the IPv4 address `ip` at `at`.
static size_t put_third_party(uint8_t *at, const char *ip) {
    uint16_t len = htons(16);
    struct in_addr ip4;

    at[0] = THIRD_PARTY;
    at[1] = 0;
    memcpy(at + 2, &len, 2);
    memset(at + OPT_HDR_LEN, 0, 10);
    memset(at + OPT_HDR_LEN + 10, 0xff, 2);
    inet_pton(AF_INET, ip, &ip4);
    memcpy(at + OPT_HDR_LEN + 12, &ip4, 4);
    return OPT_HDR_LEN + 16;
}

// Answers the MAP or PEER request in `req` with success in the request's
// version, assigning external port `ext_port`, and the `opts_len` octets of
// options in `opts`.
static void send_success(PCP_SOCKET server, const uint8_t *req,
                         const struct sockaddr_storage *to, uint16_t ext_port,
                         const uint8_t *opts, size_t opts_len) {
    uint8_t resp[SCRIPTED_HEADER_LEN + SCRIPTED_MAX_BODY_LEN + 64];
    size_t len = scripted_response(resp, req, 0, 3600, 1000);
    uint16_t port = htons(ext_port);

    TEST(len + opts_len <= sizeof(resp));
    memcpy(resp + SCRIPTED_HEADER_LEN + EXT_PORT_AT(req[0]), &port, 2);
    if (opts_len > 0) {
        memcpy(resp + len, opts, opts_len);
    }
    scripted_server_send(server, resp, len + opts_len, to);
}

// A client of the scripted server, a PCP server of `version`.
static pcp_ctx_t *start_client(uint8_t version, PCP_SOCKET *server) {
    *server = scripted_server_open(&server_port);
    return scripted_client(version, server_port);
}

// A MAP, or a PEER to 127.0.0.1:4321, for 192.0.2.5 (THIRD_PARTY) to a PCP
// server of `version` takes only a success response that carries THIRD_PARTY
// 192.0.2.5.
static void check(uint8_t version, int peer) {
    uint8_t req[1100], opts[64];
    size_t n;
    struct sockaddr_storage client, internal, remote, third;
    PCP_SOCKET server;
    pcp_ctx_t *ctx = start_client(version, &server);
    pcp_flow_t *flow;

    TEST(sock_pton("127.0.0.1:1234", (struct sockaddr *)&internal) == 0);
    TEST(sock_pton("127.0.0.1:4321", (struct sockaddr *)&remote) == 0);
    TEST(sock_pton("192.0.2.5", (struct sockaddr *)&third) == 0);
    flow = pcp_new_flow(ctx, (struct sockaddr *)&internal,
                        peer ? (struct sockaddr *)&remote : NULL, NULL,
                        IPPROTO_TCP, 3600, NULL);
    TEST(flow != NULL);
    pcp_flow_set_3rd_party_opt(flow, (struct sockaddr *)&third);
    TEST(scripted_server_pump(ctx, server, 500, req, sizeof(req), &client) > 0);
    TEST(req[0] == version);
    TEST(req[1] == (peer ? 2 : 1));

    // no THIRD_PARTY: a mapping of the client itself
    send_success(server, req, &client, 40001, NULL, 0);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).result != pcp_state_succeeded);

    // THIRD_PARTY for another internal host
    n = put_third_party(opts, "192.0.2.6");
    send_success(server, req, &client, 40002, opts, n);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).result != pcp_state_succeeded);

    // THIRD_PARTY cut off by the end of the message
    n = put_third_party(opts, "192.0.2.5");
    send_success(server, req, &client, 40003, opts, n - 4);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).result != pcp_state_succeeded);

    // THIRD_PARTY with the right address but a length other than 16
    n = put_third_party(opts, "192.0.2.5");
    opts[3] = 12;
    send_success(server, req, &client, 40009, opts, n);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).result != pcp_state_succeeded);

    // the flow's THIRD_PARTY, after an option of 2 octets padded to 4
    memset(opts, 0, OPT_HDR_LEN + 4);
    opts[0] = UNKNOWN_OPTIONAL;
    opts[3] = 2;
    n = OPT_HDR_LEN + 4;
    n += put_third_party(opts + n, "192.0.2.5");
    send_success(server, req, &client, 40004, opts, n);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).result == pcp_state_succeeded);
    TEST(scripted_flow_info(flow).ext_port == htons(40004));

    // a later mapping update without THIRD_PARTY is for another mapping
    send_success(server, req, &client, 40005, NULL, 0);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).ext_port == htons(40004));

    pcp_terminate(ctx, 0);
    CLOSE(server);
}

// An ordinary MAP for 127.0.0.1:1234, then a MAP for 192.0.2.5 (THIRD_PARTY)
// from the same address and port: the two share a lookup key, and the
// ordinary flow comes first in the lookup. Each success response updates
// only the flow it is for. The ordinary flow's request is also the server's
// ping, so it is answered first.
static void check_shared_key(uint8_t version) {
    uint8_t req_own[1100], req_third[1100], opts[64];
    size_t n;
    struct sockaddr_storage client, internal, third;
    PCP_SOCKET server;
    pcp_ctx_t *ctx = start_client(version, &server);
    pcp_flow_t *own, *for_third;

    TEST(sock_pton("127.0.0.1:1234", (struct sockaddr *)&internal) == 0);
    TEST(sock_pton("192.0.2.5", (struct sockaddr *)&third) == 0);
    own = pcp_new_flow(ctx, (struct sockaddr *)&internal, NULL, NULL,
                       IPPROTO_TCP, 3600, NULL);
    TEST(own != NULL);
    TEST(scripted_server_pump(ctx, server, 500, req_own, sizeof(req_own),
                              &client) > 0);
    TEST(req_own[0] == version);
    send_success(server, req_own, &client, 40010, NULL, 0);
    scripted_server_pump(ctx, server, 200, req_own, sizeof(req_own), &client);
    TEST(scripted_flow_info(own).result == pcp_state_succeeded);

    for_third = pcp_new_flow(ctx, (struct sockaddr *)&internal, NULL, NULL,
                             IPPROTO_TCP, 3600, NULL);
    TEST(for_third != NULL);
    pcp_flow_set_3rd_party_opt(for_third, (struct sockaddr *)&third);
    TEST(scripted_server_pump(ctx, server, 500, req_third, sizeof(req_third),
                              &client) > 0);

    n = put_third_party(opts, "192.0.2.5");
    send_success(server, req_third, &client, 40011, opts, n);
    scripted_server_pump(ctx, server, 200, req_third, sizeof(req_third),
                         &client);
    TEST(scripted_flow_info(for_third).result == pcp_state_succeeded);
    TEST(scripted_flow_info(for_third).ext_port == htons(40011));
    TEST(scripted_flow_info(own).ext_port == htons(40010));

    // a mapping update without THIRD_PARTY is for the ordinary flow
    send_success(server, req_own, &client, 40012, NULL, 0);
    scripted_server_pump(ctx, server, 200, req_own, sizeof(req_own), &client);
    TEST(scripted_flow_info(own).ext_port == htons(40012));
    TEST(scripted_flow_info(for_third).ext_port == htons(40011));

    pcp_terminate(ctx, 0);
    CLOSE(server);
}

int main(void) {
    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();
    check(2, 0);
    check(2, 1);
    check(1, 0);
    check(1, 1);
    check_shared_key(1);
    check_shared_key(2);
    PD_SOCKET_CLEANUP();
    return 0;
}

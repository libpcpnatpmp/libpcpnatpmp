/*
 *------------------------------------------------------------------
 * test_response_validation.c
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

// The test plays the PCP server itself, to send responses that RFC 6887
// section 8.3 says a client drops.
#define HEADER_LEN 24
#define MAP_LEN 36
#define MAX_LEN 1100

// counts warnings, the level every dropped response is logged at
static int warnings;

static void count_warnings(pcp_loglvl_e level, const char *msg) {
    (void)msg;
    if (level == PCP_LOGLVL_WARN) {
        warnings++;
    }
}

// Answers the MAP request in `req` with success from `sock`, padded with
// zero octets to `len` octets.
static void send_success(PCP_SOCKET sock, const uint8_t *req,
                         const struct sockaddr_storage *to, size_t len) {
    uint8_t resp[MAX_LEN + 4];

    TEST(len >= HEADER_LEN + MAP_LEN && len <= sizeof(resp));
    memset(resp, 0, sizeof(resp));
    scripted_response(resp, req, 0, 3600, 1000);
    scripted_server_send(sock, resp, len, to);
}

// The client drops the success of `len` octets that `sock` sends for the
// request `req`, and logs a warning.
static void check_dropped(pcp_ctx_t *ctx, pcp_flow_t *flow, PCP_SOCKET server,
                          PCP_SOCKET sock, const uint8_t *req,
                          struct sockaddr_storage *client, size_t len) {
    uint8_t buf[MAX_LEN];

    send_success(sock, req, client, len);
    warnings = 0;
    scripted_server_pump(ctx, server, 200, buf, sizeof(buf), client);
    TEST(scripted_flow_info(flow).result != pcp_state_succeeded);
    TEST(warnings > 0);
}

int main(void) {
    uint8_t req[MAX_LEN];
    struct sockaddr_storage client;
    PCP_SOCKET server, other_port, other_addr;
    int port = 0, unused = 0;
    pcp_ctx_t *ctx;
    pcp_flow_t *flow;

    pcp_log_level = PCP_LOGLVL_WARN;
    pcp_set_loggerfn(count_warnings);
    PD_SOCKET_STARTUP();
    server = scripted_server_open(&port);
    other_port = scripted_server_open(&unused);
    // macOS has only 127.0.0.1 on loopback; that case is skipped there
    other_addr = scripted_server_try_open("127.0.0.2", &port);
    ctx = scripted_client(2, port);
    flow = scripted_map(ctx, server, req, sizeof(req), &client);

    // from the server's address, but not from its port
    check_dropped(ctx, flow, server, other_port, req, &client,
                  HEADER_LEN + MAP_LEN);

    // from the server's port, but not from its address
    if (other_addr != PCP_INVALID_SOCKET) {
        check_dropped(ctx, flow, server, other_addr, req, &client,
                      HEADER_LEN + MAP_LEN);
    } else {
        printf("127.0.0.2 cannot be bound here; skipping the response from "
               "another address\n");
    }

    // not a multiple of 4 octets
    check_dropped(ctx, flow, server, server, req, &client,
                  HEADER_LEN + MAP_LEN + 2);

    // longer than 1100 octets
    check_dropped(ctx, flow, server, server, req, &client, MAX_LEN + 4);

    // valid, and exactly 1100 octets; taking it also shows the source port
    // check compares the two ports in the same byte order
    send_success(server, req, &client, MAX_LEN);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).result == pcp_state_succeeded);

    pcp_terminate(ctx, 0);
    if (other_addr != PCP_INVALID_SOCKET) {
        CLOSE(other_addr);
    }
    CLOSE(other_port);
    CLOSE(server);
    PD_SOCKET_CLEANUP();
    return 0;
}

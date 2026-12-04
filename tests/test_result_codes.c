/*
 *------------------------------------------------------------------
 * test_result_codes.c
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
#include <time.h>

#include "pcpnatpmp.h"

#include "pcp_socket.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "test_scripted_server_helper.h"
#include "unp.h"

// The test plays the PCP server itself, to answer with result codes the
// bundled test server does not send.
#define HEADER_LEN 24
#define MAP_LEN 36

// the port of the scripted server
static int server_port;
// when open_server() ran; the server's epoch counts the seconds since, as a
// server that has not restarted does (RFC 6887 section 8.5)
static time_t server_started;

static PCP_SOCKET open_server(void) {
    server_started = time(NULL);
    return scripted_server_open(&server_port);
}

// Answers the MAP request in `req` with `result` and a lifetime of
// `seconds`.
static void send_result(PCP_SOCKET server, const uint8_t *req,
                        const struct sockaddr_storage *to, uint8_t result,
                        uint32_t seconds) {
    uint8_t resp[SCRIPTED_HEADER_LEN + SCRIPTED_MAX_BODY_LEN];
    size_t len =
        scripted_response(resp, req, result, seconds,
                          1000 + (uint32_t)(time(NULL) - server_started));

    scripted_server_send(server, resp, len, to);
}

// A MAP answered with `result` fails at once and reports that code; with
// `renewing`, the code answers the renewal of a mapping granted for 4 s.
// That renewal comes halfway, with 2 s left, which the client still waits
// for as a renewal; with less left it would send a new request instead.
static void check_fails(uint8_t result, int renewing) {
    uint8_t req[1100];
    struct sockaddr_storage client;
    PCP_SOCKET server = open_server();
    pcp_ctx_t *ctx = scripted_client(2, server_port);
    pcp_flow_t *flow;
    pcp_flow_info_t *info;
    size_t count = 0;

    flow = scripted_map(ctx, server, req, sizeof(req), &client);

    if (renewing) {
        send_result(server, req, &client, 0, 4);
        TEST(scripted_server_pump(ctx, server, 100, req, sizeof(req),
                                  &client) == 0);
        info = pcp_flow_get_info(flow, &count);
        TEST(info != NULL && info[0].result == pcp_state_succeeded);
        free(info);
        // renewed halfway through the lifetime
        TEST(scripted_server_pump(ctx, server, 2500, req, sizeof(req),
                                  &client) > 0);
    }
    send_result(server, req, &client, result, 1800);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    info = pcp_flow_get_info(flow, &count);
    TEST(info != NULL && count == 1);
    if (info[0].result != pcp_state_failed ||
        info[0].pcp_result_code != result) {
        printf("result code %u%s: state %d, reported code %u\n", result,
               renewing ? " on renewal" : "", info[0].result,
               info[0].pcp_result_code);
        TEST(0);
    }
    free(info);

    pcp_terminate(ctx, 0);
    CLOSE(server);
}

int main(void) {
    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();

    // MALFORMED_OPTION, a long lifetime error (RFC 6887 section 7.4)
    check_fails(6, 0);
    check_fails(6, 1);
    // codes RFC 6887 does not define
    check_fails(14, 0);
    check_fails(14, 1);
    check_fails(255, 0);

    PD_SOCKET_CLEANUP();
    return 0;
}

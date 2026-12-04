/*
 *------------------------------------------------------------------
 * test_prefer_failure_response.c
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

// The test plays the PCP server itself, to send a success response that
// assigns something other than what the request suggested.
#define HEADER_LEN 24
#define MAP_LEN 36
#define EXT_PORT_AT (HEADER_LEN + 18)
#define EXT_IP_AT (HEADER_LEN + 20)

// the port of the scripted server
static int server_port;

// Answers the MAP request in `req` with success, assigning ext_ip:ext_port.
static void send_success(PCP_SOCKET server, const uint8_t *req,
                         const struct sockaddr_storage *to, const char *ext_ip,
                         uint16_t ext_port) {
    uint8_t resp[SCRIPTED_HEADER_LEN + SCRIPTED_MAX_BODY_LEN];
    size_t len = scripted_response(resp, req, 0, 3600, 1000);
    uint16_t port = htons(ext_port);
    struct in_addr ip4;

    memcpy(resp + EXT_PORT_AT, &port, 2);
    memset(resp + EXT_IP_AT, 0, 10);
    memset(resp + EXT_IP_AT + 10, 0xff, 2);
    inet_pton(AF_INET, ext_ip, &ip4);
    memcpy(resp + EXT_IP_AT + 12, &ip4, 4);
    scripted_server_send(server, resp, len, to);
}

// A MAP with PREFER_FAILURE suggesting `suggested`. The first success
// response assigns `wrong_ip`:`wrong_port` and must be ignored; the second
// assigns `assigned_ip`:5678 and must be taken.
static void check_case(const char *suggested, const char *wrong_ip,
                       uint16_t wrong_port, const char *assigned_ip) {
    uint8_t req[1100];
    struct sockaddr_storage client, internal, ext;
    PCP_SOCKET server = scripted_server_open(&server_port);
    pcp_ctx_t *ctx = scripted_client(2, server_port);
    pcp_flow_t *flow;
    pcp_flow_info_t info;

    // separate buffers: Sock_pton() returns the same static one every call
    TEST(sock_pton("127.0.0.1:1234", (struct sockaddr *)&internal) == 0);
    TEST(sock_pton(suggested, (struct sockaddr *)&ext) == 0);
    flow = pcp_new_flow(ctx, (struct sockaddr *)&internal, NULL,
                        (struct sockaddr *)&ext, IPPROTO_TCP, 3600, NULL);
    TEST(flow != NULL);
    TEST(pcp_flow_set_prefer_failure_opt(flow) == PCP_ERR_SUCCESS);

    TEST(scripted_server_pump(ctx, server, 500, req, sizeof(req), &client) > 0);

    send_success(server, req, &client, wrong_ip, wrong_port);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    TEST(scripted_flow_info(flow).result != pcp_state_succeeded);

    send_success(server, req, &client, assigned_ip, 5678);
    scripted_server_pump(ctx, server, 200, req, sizeof(req), &client);
    info = scripted_flow_info(flow);
    TEST(info.result == pcp_state_succeeded);
    TEST(info.ext_port == htons(5678));

    pcp_terminate(ctx, 0);
    CLOSE(server);
}

int main(void) {
    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();

    // a suggested address must be assigned as well as the port
    check_case("8.8.8.8:5678", "9.9.9.9", 40000, "8.8.8.8");
    check_case("8.8.8.8:5678", "9.9.9.9", 5678, "8.8.8.8");
    check_case("8.8.8.8:5678", "8.8.8.8", 40000, "8.8.8.8");
    // a zero address asks for none in particular, so only the port counts
    check_case("0.0.0.0:5678", "9.9.9.9", 40000, "7.7.7.7");

    PD_SOCKET_CLEANUP();
    return 0;
}

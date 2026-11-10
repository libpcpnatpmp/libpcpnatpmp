/*
 *------------------------------------------------------------------
 * test_server_reping.c
 *
 * May, 2013, ptatrai
 *
 * Copyright (c) 2013-2013 by cisco Systems, Inc.
 * All rights reserved.
 *
 *------------------------------------------------------------------
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#else
#include "default_config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef WIN32
#include <winsock2.h>

#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "pcpnatpmp.h"

#include "test_pcp_server_helper.h"

#include "pcp_client_db.h"
#include "pcp_socket.h"
#include "test_macro.h"
#include "unp.h"

// A client of the PCP server at `server`, with a MAP flow for TCP port
// `source`; `*s` gets the server.
static pcp_flow_t *start_flow(pcp_ctx_t **ctx, pcp_server_t **s,
                              const char *server,
                              struct sockaddr_storage *source) {
    *ctx = pcp_init(0, NULL);
    *s = get_pcp_server(*ctx, pcp_add_server(*ctx, Sock_pton(server), 2));
    return pcp_new_flow(*ctx, (struct sockaddr *)source, NULL, NULL, 6, 10,
                        NULL);
}

// Sends the flow's request, the server's ping, and lets the server read it.
static void send_ping(pcp_ctx_t *ctx, pcp_server_t *s,
                      test_pcp_server_sequence_t *sequence) {
    pcp_pulse(ctx, NULL);
    TEST(test_pcp_server_sequence_pulse(sequence, 0) >= 0);
    TEST(s->server_state == pss_wait_ping_resp);
}

// Lets the flow's next transmission come due and runs the client.
static void run_after_update(pcp_ctx_t *ctx, pcp_flow_t *flow) {
    pcp_flow_updated(flow);
    test_sleep_ms(1000);
    pcp_pulse(ctx, NULL);
}

// Makes the flow the server's ping, unanswered since its first request
// long ago, and runs the client once the ping is due again.
static void resend_ping(pcp_ctx_t *ctx, pcp_server_t *s, pcp_flow_t *flow) {
    s->server_state = pss_wait_ping_resp;
    s->ping_flow_msg = flow;
    pcp_flow_updated(flow);
    // after pcp_flow_updated(), which would make it send anew
    flow->state = pfs_wait_resp;
    flow->first_sent.tv_sec = 0;
    flow->first_sent.tv_usec = 0;
    test_sleep_ms(1000);
    pcp_pulse(ctx, NULL);
}

int main(void) {
    pcp_server_t *s = NULL;
    struct sockaddr_storage source_ip4;
    pcp_flow_t *flow = NULL;
    pcp_ctx_t *ctx;
    test_pcp_server_sequence_t server_sequence;
    test_pcp_server_config_t server_config;

    PD_SOCKET_STARTUP();
    pcp_log_level = PCP_LOGLVL_DEBUG;

    test_pcp_server_config_init(&server_config);
    server_config.server_port = "5351";
    server_config.server_address = "0.0.0.0";
    server_config.server_info.end_after_recv = 4;
    test_pcp_server_sequence_init(&server_sequence, &server_config, 1);
    test_sleep_ms(100);

    printf("\n");
    printf("#############################################\n");
    printf("####   *****************************     ####\n");
    printf("####   * Begin server timeout test *     ####\n");
    printf("####   *****************************     ####\n");
    printf("#############################################\n");

    sock_pton(":1111", (struct sockaddr *)&source_ip4);
    flow = start_flow(&ctx, &s, "127.0.0.1:5351", &source_ip4);

    send_ping(ctx, s, &server_sequence);
    s->server_state = pss_not_working;
    test_sleep_ms(1000);
    TEST(test_pcp_wait_with_servers(flow, 9000, &server_sequence) ==
         pcp_state_succeeded);

    TEST(s->server_state == pss_wait_io);
    pcp_terminate(ctx, 1);

    flow = start_flow(&ctx, &s, "127.0.0.1:5351", &source_ip4);

    send_ping(ctx, s, &server_sequence);

    pcp_db_rem_flow(flow);
    flow->kd.nonce.n[0]++;
    pcp_db_add_flow(flow);

    test_sleep_ms(1000);
    TEST(test_pcp_wait_with_servers(flow, 9000, &server_sequence) ==
         pcp_state_succeeded);

    printf("Server state %d\n", s->server_state);
    TEST(s->server_state == pss_wait_io);
    pcp_terminate(ctx, 1);
    test_pcp_server_sequence_stop(&server_sequence);

    flow = start_flow(&ctx, &s, "127.0.0.1:5351", &source_ip4);

    TEST(pcp_wait(flow, 43000, 0) == pcp_state_failed);

    TEST(s->next_timeout.tv_sec >=
         time(NULL) + PCP_SERVER_DISCOVERY_RETRY_DELAY - 2);
    s->next_timeout.tv_sec = (long)time(NULL) + 1;
    test_sleep_ms(2000);
    pcp_pulse(ctx, NULL);
    TEST(pcp_wait(flow, 43000, 0) == pcp_state_failed);
    TEST(s->server_state == pss_ping);

    pcp_terminate(ctx, 1);

    flow = start_flow(&ctx, &s, "1.1.1.1:5351", &source_ip4);
    TEST(pcp_wait(flow, 40000, 0) == pcp_state_failed);
    TEST(s->server_state == pss_not_working);

    s->server_state = pss_ping;
    s->pcp_version++;
    run_after_update(ctx, flow);
    TEST(s->server_state == pss_ping);

    s->server_state = pss_ping;
    run_after_update(ctx, flow);
    TEST(s->server_state == pss_ping);

    s->server_state = pss_ping;
    pcp_flow_updated(flow);
    s->ping_flow_msg = NULL;
    test_sleep_ms(1000);
    pcp_pulse(ctx, NULL);
    TEST(s->server_state == pss_ping);

    s->server_state = pss_wait_io;
    flow->state = pfs_wait_for_lifetime_renew;
    run_after_update(ctx, flow);
    TEST(flow->state == pfs_failed);

    s->server_state = pss_wait_io;
    flow->state = pfs_wait_resp;
    run_after_update(ctx, flow);
    TEST(flow->state == pfs_failed);

    s->server_state = pss_wait_ping_resp;
    s->ping_flow_msg = NULL;
    run_after_update(ctx, flow);
    TEST(s->server_state == pss_ping);

    s->server_state = pss_version_negotiation;
    s->next_version = s->pcp_version;
    s->ping_flow_msg = NULL;
    run_after_update(ctx, flow);
    TEST(s->server_state == pss_ping);
    TEST(s->pcp_version == PCP_MAX_SUPPORTED_VERSION);

    s->server_state = pss_version_negotiation;
    s->ping_flow_msg = NULL;
    s->pcp_version = 0;
    run_after_update(ctx, flow);
    TEST(s->server_state == pss_not_working);

    s->pcp_version = PCP_MAX_SUPPORTED_VERSION;
    s->server_state = pss_wait_ping_resp;
    s->ping_flow_msg = NULL;
    run_after_update(ctx, flow);
    TEST(s->server_state == pss_ping);

    // without a time limit a PCP ping is resent, the server not given up on
    pcp_set_response_timeout(ctx, 0);
    resend_ping(ctx, s, flow);
    TEST(s->server_state == pss_wait_ping_resp);

    // a ping unanswered past the time limit gives up on the server
    pcp_set_response_timeout(ctx, 1);
    resend_ping(ctx, s, flow);
    TEST(s->server_state == pss_not_working);

    PD_SOCKET_CLEANUP();

    return 0;
}

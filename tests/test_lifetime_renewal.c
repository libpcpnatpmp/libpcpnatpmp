/*
 *------------------------------------------------------------------
 * test_lifetime_renewal.c
 *
 * March 15th, 2013, mbagljas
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

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#ifndef WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include "pcpnatpmp.h"

#include "test_pcp_server_helper.h"

#include "pcp_socket.h"
#include "pcp_utils.h"
#include "unp.h"
#include <time.h>

// terminal colors
#define KNRM "\x1B[0m"
#define KRED "\x1B[31m"
#define KGRN "\x1B[32m"

int main(int argc, char *argv[] UNUSED) {

    struct sockaddr_in destination_ip4;
    struct sockaddr_in source_ip4;
    struct sockaddr_in ext_ip4;
    time_t finish_time;
    time_t cur_time;
    pcp_flow_t *flow = NULL;

    const char *dest_ip = "0.0.0.0";
    const char *src_ip = "127.0.0.1";
    const char *ext_ip = "10.20.30.40";
    uint16_t dest_port = 1234;
    uint16_t src_port = 1235;
    uint8_t protocol = 6;
    uint32_t lifetime = 10;
    pcp_ctx_t *ctx;
    test_pcp_server_config_t server_configs[2];
    test_pcp_server_sequence_t server_sequence;

    //    pcp_log_level = PCP_LOGLVL_DEBUG;

    PD_SOCKET_STARTUP();

    destination_ip4.sin_family = AF_INET;
    destination_ip4.sin_port = htons(dest_port);
    inet_pton(AF_INET, dest_ip, &destination_ip4.sin_addr.s_addr);

    source_ip4.sin_family = AF_INET;
    source_ip4.sin_port = htons(src_port);
    inet_pton(AF_INET, src_ip, &source_ip4.sin_addr.s_addr);

    ext_ip4.sin_family = AF_INET;
    ext_ip4.sin_port = htons(1235);
    inet_pton(AF_INET, ext_ip, &ext_ip4.sin_addr.s_addr);

    printf("####################################\n");
    printf("####   Lifetime renewal test    ####\n");
    printf("####################################\n");
    printf(">>> Test parameters  \n");
    printf(">>> dest_ip = 0.0.0.0 \n");
    printf(">>> src_ip = 127.0.0.1 \n");
    printf(">>> ext_ip = 10.20.30.40 \n");
    printf(">>> dest_port = 1234 \n");
    printf(">>> src_port = 1235 \n");
    printf(">>> protocol = 6 \n");
    printf(">>> lifetime = 10 \n");

    pcp_log_level = argc > 1 ? PCP_LOGLVL_DEBUG : PCP_LOGLVL_INFO;

    test_pcp_server_config_init(&server_configs[0]);
    server_configs[0].server_port = "5351";
    server_configs[0].server_address = "0.0.0.0";
    server_configs[0].server_info.end_after_recv = 4;

    test_pcp_server_config_init(&server_configs[1]);
    server_configs[1].server_port = "5351";
    server_configs[1].server_address = "0.0.0.0";
    server_configs[1].server_info.end_after_recv = 1;

    test_pcp_server_sequence_init(&server_sequence, server_configs, 2);
    test_sleep_ms(100);

    ctx = pcp_init(0, NULL);
    pcp_add_server(ctx, Sock_pton("127.0.0.1"), 2);

    flow = pcp_new_flow(ctx, (struct sockaddr *)&source_ip4,
                        (struct sockaddr *)&destination_ip4,
                        (struct sockaddr *)&ext_ip4, protocol, lifetime, NULL);

    finish_time = time(NULL) + 21;

    while ((cur_time = time(NULL)) < finish_time) {

        switch (test_pcp_wait_with_servers(
            flow, (int)(finish_time - cur_time + 1) * 1000, &server_sequence)) {
        case pcp_state_processing:
            printf("\nFlow signaling timed out.\n" KNRM);
            break;
        case pcp_state_succeeded:
            printf("\nFlow signaling succeeded.\n");
            break;
        case pcp_state_short_lifetime_error: // LCOV_EXCL_START
            printf("\nFlow signaling failed. Short lifetime error received.\n");
            break;
        case pcp_state_failed:
            printf("\nFlow signaling failed.\n");
            break;
        default:
            break;
        } // LCOV_EXCL_STOP
    }

    pcp_close_flow(flow);
    pcp_delete_flow(flow);
    flow = NULL;
    pcp_terminate(ctx, 1);
    test_pcp_server_sequence_stop(&server_sequence);

    PD_SOCKET_CLEANUP();

    return 0;
}

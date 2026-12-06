/*
 *------------------------------------------------------------------
 * test_pcp_api.c
 *
 * May 10, 2013, ptatrai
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

#include "pcp_client_db.h"
#include "pcp_msg.h"
#include "pcp_socket.h"
#include "test_macro.h"
#include "unp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(PCP_USE_IPV6_SOCKET) && !defined(WIN32)
#include <ifaddrs.h>
#include <net/if.h>

#include "findsaddr.h"

// A server at a link-local address gets a global source of the same
// interface when it has one; a mapping of a link-local address is useless.
static void test_link_local_server_src(void) {
    struct ifaddrs *list, *a, *b;
    struct in6_addr kernel_pick;
    int have_kernel_pick =
        findsaddr6((struct sockaddr_in6 *)Sock_pton("[2001:db8::1]:1"),
                   &kernel_pick, NULL) == NULL;

    TEST(getifaddrs(&list) == 0);
    for (a = list; a != NULL; a = a->ifa_next) {
        struct sockaddr_in6 server;
        const struct in6_addr *src;
        pcp_ctx_t *ctx;
        int has_global = 0, src_is_global = 0, kernel_pick_here = 0;

        if (a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET6 ||
            !IN6_IS_ADDR_LINKLOCAL(
                &((struct sockaddr_in6 *)a->ifa_addr)->sin6_addr)) {
            continue;
        }
        memcpy(&server, a->ifa_addr, sizeof(server));
        // BSDs keep the scope in bytes 2-3 of a link-local address
        server.sin6_addr.s6_addr[2] = server.sin6_addr.s6_addr[3] = 0;
        server.sin6_scope_id = if_nametoindex(a->ifa_name);
        server.sin6_port = htons(5351);

        ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
        TEST(pcp_add_server(ctx, (struct sockaddr *)&server, 2) == 0);
        src = (const struct in6_addr *)get_pcp_server(ctx, 0)->src_ip;
        for (b = list; b != NULL; b = b->ifa_next) {
            const struct in6_addr *ip;

            if (b->ifa_addr == NULL || b->ifa_addr->sa_family != AF_INET6 ||
                strcmp(b->ifa_name, a->ifa_name) != 0) {
                continue;
            }
            ip = &((struct sockaddr_in6 *)b->ifa_addr)->sin6_addr;
            if (!IN6_IS_ADDR_LINKLOCAL(ip)) {
                has_global = 1;
                src_is_global |= IN6_ARE_ADDR_EQUAL(ip, src);
                kernel_pick_here |=
                    have_kernel_pick && IN6_ARE_ADDR_EQUAL(ip, &kernel_pick);
            }
        }
        printf("%s: %s\n", a->ifa_name,
               has_global ? "has a global address" : "link-local only");
        TEST(has_global ? src_is_global : IN6_IS_ADDR_LINKLOCAL(src));
        // of several, the one the kernel picks for a global destination,
        // the temporary one when the host prefers those (RFC 6724, rule 7)
        if (kernel_pick_here) {
            TEST(IN6_ARE_ADDR_EQUAL(&kernel_pick, src));
        }
        pcp_terminate(ctx, 1);
    }
    freeifaddrs(list);
}
#endif

int main(void) {
    pcp_flow_t *f1, *f2;
    pcp_ctx_t *ctx;
    struct sockaddr_storage internal, suggested, no_family;
    struct sockaddr_storage int_port0, int_port1, peer_port0, peer_port1;
    struct sockaddr_storage int6, peer6;

    pcp_log_level = PCP_LOGLVL_NONE;

    PD_SOCKET_STARTUP();
    // test pcp_init & terminate
    ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    TEST(get_pcp_server(ctx, 0) == NULL);
    pcp_terminate(ctx, 1);
    ctx = pcp_init(ENABLE_AUTODISCOVERY, NULL);
    TEST(get_pcp_server(ctx, 0) != NULL);
    pcp_terminate(ctx, 1);
    TEST(get_pcp_server(ctx, 0) == NULL);

    ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    TEST(pcp_add_server(ctx, Sock_pton("127.0.0.1:5351"), 2) == 0);
#ifdef PCP_USE_IPV6_SOCKET
    TEST(pcp_add_server(ctx, Sock_pton("[::1]:5351"), 1) == 1);
#endif
    pcp_terminate(ctx, 1);

#ifdef PCP_SADSCP
    // TEST learn DSCP
    {
        pcp_flow_t *l1;
        ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
        TEST((l1 = pcp_learn_dscp(ctx, 1, 1, 1, NULL)) ==
             NULL); // NO PCP server to send req

        TEST(pcp_add_server(ctx, Sock_pton("127.0.0.1:5351"), 2) == 0);
        TEST((l1 = pcp_learn_dscp(ctx, 1, 1, 1, NULL)) != NULL);
        TEST(l1->kd.operation == PCP_OPCODE_SADSCP);
        TEST(l1->sadscp_app_name == NULL);
        TEST(l1->sadscp.app_name_length == 0);
        TEST(l1->sadscp.toler_fields == 84);
        pcp_close_flow(l1);
        pcp_delete_flow(l1);

        TEST((l1 = pcp_learn_dscp(ctx, 2, 2, 2, "test")) != NULL);
        TEST(l1->sadscp.app_name_length == 4);
        TEST(strncmp(l1->sadscp_app_name, "test", l1->sadscp.app_name_length) ==
             0);
        TEST(l1->sadscp.toler_fields == 168);

        pcp_terminate(ctx, 1);
    }
#endif

    ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    TEST(pcp_add_server(ctx, Sock_pton("127.0.0.1:5351"), 2) == 0);
    // no IPv6 server; separate buffers, as Sock_pton() returns the same
    // static one each call
    TEST(sock_pton("[::1]:1234", (struct sockaddr *)&int6) == 0);
    TEST(sock_pton("[::1]:4321", (struct sockaddr *)&peer6) == 0);
    TEST((pcp_new_flow(ctx, (struct sockaddr *)&int6, (struct sockaddr *)&peer6,
                       NULL, IPPROTO_TCP, 100, NULL)) == NULL);

    pcp_pulse(NULL, NULL);
    pcp_pulse(ctx, NULL);
    pcp_flow_get_info(NULL, NULL);

    // PCP PEER/MAP tests
    TEST(pcp_new_flow(NULL, NULL, NULL, NULL, 0, 0, NULL) == NULL);
    TEST(pcp_new_flow(ctx, NULL, NULL, NULL, 0, 0, NULL) == NULL);
    // a MAP for all protocols (0) is for all ports too
    TEST(pcp_new_flow(ctx, Sock_pton("127.0.0.1:1234"), NULL, NULL, 0, 100,
                      NULL) == NULL);
    TEST((f1 = pcp_new_flow(ctx, Sock_pton("127.0.0.1"), NULL, NULL, 0, 100,
                            NULL)) != NULL);
    pcp_delete_flow(f1);

    // a PEER needs a protocol, an internal port and a remote peer port
    TEST(sock_pton("127.0.0.1", (struct sockaddr *)&int_port0) == 0);
    TEST(sock_pton("127.0.0.1:1234", (struct sockaddr *)&int_port1) == 0);
    TEST(sock_pton("127.0.0.2", (struct sockaddr *)&peer_port0) == 0);
    TEST(sock_pton("127.0.0.2:4321", (struct sockaddr *)&peer_port1) == 0);
    TEST(pcp_new_flow(ctx, (struct sockaddr *)&int_port1,
                      (struct sockaddr *)&peer_port1, NULL, 0, 100,
                      NULL) == NULL);
    TEST(pcp_new_flow(ctx, (struct sockaddr *)&int_port0,
                      (struct sockaddr *)&peer_port1, NULL, IPPROTO_TCP, 100,
                      NULL) == NULL);
    TEST(pcp_new_flow(ctx, (struct sockaddr *)&int_port1,
                      (struct sockaddr *)&peer_port0, NULL, IPPROTO_TCP, 100,
                      NULL) == NULL);
    TEST((f1 = pcp_new_flow(ctx, (struct sockaddr *)&int_port1,
                            (struct sockaddr *)&peer_port1, NULL, IPPROTO_TCP,
                            100, NULL)) != NULL);
    pcp_delete_flow(f1);

    TEST((f1 = pcp_new_flow(ctx, (struct sockaddr *)&int_port1,
                            (struct sockaddr *)&peer_port1, NULL, IPPROTO_TCP,
                            100, NULL)) != NULL);
    TEST((f2 = pcp_new_flow(ctx, Sock_pton("127.0.0.1:1234"), NULL, NULL,
                            IPPROTO_TCP, 100, NULL)) != NULL);
    // PREFER_FAILURE goes only into a MAP that suggests an external port
    TEST(pcp_flow_set_prefer_failure_opt(NULL) == PCP_ERR_BAD_ARGS);
    TEST(pcp_flow_set_prefer_failure_opt(f1) == PCP_ERR_BAD_ARGS);
    TEST(f1->pfailure_option_present == 0);
    TEST(pcp_flow_set_prefer_failure_opt(f2) == PCP_ERR_BAD_ARGS);
    TEST(f2->pfailure_option_present == 0);
    pcp_delete_flow(f2);
    // separate buffers: Sock_pton() returns the same static one every call
    TEST(sock_pton("127.0.0.1:1234", (struct sockaddr *)&internal) == 0);
    TEST(sock_pton("0.0.0.0:5678", (struct sockaddr *)&suggested) == 0);
    TEST((f2 = pcp_new_flow(ctx, (struct sockaddr *)&internal, NULL,
                            (struct sockaddr *)&suggested, IPPROTO_TCP, 100,
                            NULL)) != NULL);
    TEST(f2->map_peer.ext_port == htons(5678));
    TEST(pcp_flow_set_prefer_failure_opt(f2) == PCP_ERR_SUCCESS);
    TEST(pcp_flow_set_prefer_failure_opt(f2) == PCP_ERR_SUCCESS);
    TEST(f2->pfailure_option_present == 1);
    // THIRD_PARTY names another host, never the flow's own source address
    TEST(pcp_flow_set_3rd_party_opt(NULL, Sock_pton("192.0.2.5")) ==
         PCP_ERR_BAD_ARGS);
    TEST(pcp_flow_set_3rd_party_opt(f2, NULL) == PCP_ERR_BAD_ARGS);
    memset(&no_family, 0, sizeof(no_family));
    no_family.ss_family = AF_UNSPEC;
    TEST(pcp_flow_set_3rd_party_opt(f2, (struct sockaddr *)&no_family) ==
         PCP_ERR_BAD_ARGS);
    TEST(pcp_flow_set_3rd_party_opt(f2, Sock_pton("127.0.0.1")) ==
         PCP_ERR_BAD_ARGS);
    TEST(f2->third_party_option_present == 0);
    TEST(pcp_flow_set_3rd_party_opt(f2, Sock_pton("192.0.2.5")) ==
         PCP_ERR_SUCCESS);
    TEST(f2->third_party_option_present == 1);
    // a flow from 0.0.0.0 takes the address that reaches its server, here
    // 127.0.0.1, and THIRD_PARTY may not name that address either
    {
        pcp_flow_t *any;

        TEST((any = pcp_new_flow(ctx, Sock_pton("0.0.0.0:1235"), NULL, NULL,
                                 IPPROTO_TCP, 100, NULL)) != NULL);
        TEST(pcp_flow_set_3rd_party_opt(any, Sock_pton("127.0.0.1")) ==
             PCP_ERR_BAD_ARGS);
        TEST(any->third_party_option_present == 0);
        // only MAP and PEER carry THIRD_PARTY; an ANNOUNCE ping does not
        any->kd.operation = PCP_OPCODE_ANNOUNCE;
        TEST(pcp_flow_set_3rd_party_opt(any, Sock_pton("192.0.2.5")) ==
             PCP_ERR_BAD_ARGS);
        TEST(any->third_party_option_present == 0);
        any->kd.operation = PCP_OPCODE_MAP;
        pcp_delete_flow(any);
    }
    // FILTER goes only into a MAP (f2), never a PEER (f1)
    TEST(pcp_flow_set_filter_opt(NULL, Sock_pton("8.8.8.8:4444"), 120) ==
         PCP_ERR_BAD_ARGS);
    TEST(pcp_flow_set_filter_opt(f2, NULL, 120) == PCP_ERR_BAD_ARGS);
    TEST(pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 120) ==
         PCP_ERR_BAD_ARGS);
    TEST(f1->filter_option_present == 0);
    TEST(pcp_flow_set_filter_opt(f2, Sock_pton("8.8.8.8:4444"), 120) ==
         PCP_ERR_SUCCESS);
    TEST(f2->filter_option_present == 1);

    pcp_flow_set_lifetime(f1, 1000);
    TEST((f1->lifetime) >= 99);
    TEST((f1->timeout.tv_sec > 0) || (f1->timeout.tv_usec > 0));

    f1->timeout.tv_sec = 0;
    f1->timeout.tv_usec = 0;
    pcp_flow_set_lifetime(f1, 0);
    TEST(f1->lifetime == 0);
    TEST((f1->timeout.tv_sec > 0) || (f1->timeout.tv_usec > 0));

    // regression test: explicitly set nonce for all child flows and serialize
    {
        uint32_t nonce_words_be[3] = {htonl(0x00112233), htonl(0x44556677),
                                      htonl(0x8899aabb)};
        pcp_request_t *req;
        pcp_map_v2_t *map;

        pcp_terminate(ctx, 1);
        ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
        TEST(pcp_add_server(ctx, Sock_pton("127.0.0.1:5351"), 2) == 0);
        TEST(pcp_add_server(ctx, Sock_pton("127.0.0.2:5351"), 2) == 1);
        // a refused PREFER_FAILURE leaves the flow for every server unchanged
        {
            struct sockaddr_storage peer;
            pcp_flow_t *fp;

            TEST(sock_pton("127.0.0.3:4321", (struct sockaddr *)&peer) == 0);
            TEST((fp = pcp_new_flow(ctx, (struct sockaddr *)&internal,
                                    (struct sockaddr *)&peer, NULL, IPPROTO_TCP,
                                    100, NULL)) != NULL);
            TEST(fp->next_child != NULL);
            TEST(pcp_flow_set_prefer_failure_opt(fp) == PCP_ERR_BAD_ARGS);
            TEST(fp->pfailure_option_present == 0);
            TEST(fp->next_child->pfailure_option_present == 0);
            pcp_delete_flow(fp);
        }
        TEST((f1 = pcp_new_flow(ctx, Sock_pton("127.0.0.1:1234"), NULL, NULL,
                                IPPROTO_TCP, 100, NULL)) != NULL);
        TEST(f1->next_child != NULL);
        TEST(f1->next_child->next_child == NULL);
        TEST(pcp_flow_set_nonce(NULL, nonce_words_be) == 1);
        TEST(pcp_flow_set_nonce(f1, NULL) == 1);
        TEST(pcp_flow_set_nonce(f1, nonce_words_be) == 0);
        TEST(memcmp(f1->kd.nonce.n, nonce_words_be, sizeof(f1->kd.nonce.n)) ==
             0);
        TEST(memcmp(f1->next_child->kd.nonce.n, nonce_words_be,
                    sizeof(f1->next_child->kd.nonce.n)) == 0);
        // a reply carrying the new nonce finds its flow
        TEST(pcp_get_flow(&f1->kd, get_pcp_server(ctx, f1->pcp_server_indx)) ==
             f1);
        TEST(pcp_get_flow(
                 &f1->next_child->kd,
                 get_pcp_server(ctx, f1->next_child->pcp_server_indx)) ==
             f1->next_child);

        req = (pcp_request_t *)build_pcp_msg(f1);
        TEST(req != NULL);
        TEST(req->ver == 2);
        TEST((req->r_opcode & 0x7f) == PCP_OPCODE_MAP);
        map = (pcp_map_v2_t *)req->next_data;
        TEST(memcmp(map->nonce.n, nonce_words_be, sizeof(map->nonce.n)) == 0);

        req = (pcp_request_t *)build_pcp_msg(f1->next_child);
        TEST(req != NULL);
        map = (pcp_map_v2_t *)req->next_data;
        TEST(memcmp(map->nonce.n, nonce_words_be, sizeof(map->nonce.n)) == 0);
    }

    // FILTER prefix length on the wire (RFC 6887 section 13.3)
    {
        struct sockaddr_storage unspec;

        // IPv4 1..32 is sent plus 96, on every child flow
        pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 12);
        TEST(f1->filter_option_present == 1);
        TEST(f1->filter_prefix == 108);
        TEST(f1->filter_port == htons(4444));
        TEST(IN6_IS_ADDR_V4MAPPED(&f1->filter_ip));
        TEST(f1->next_child->filter_option_present == 1);
        TEST(f1->next_child->filter_prefix == 108);
        pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 1);
        TEST(f1->filter_prefix == 97);
        pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 32);
        TEST(f1->filter_prefix == 128);
        // IPv4 96..128 is taken as already adjusted; 96 is any IPv4 peer
        pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 100);
        TEST(f1->filter_prefix == 100);
        pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 96);
        TEST(f1->filter_prefix == 96);
        TEST(IN6_IS_ADDR_V4MAPPED(&f1->filter_ip));
        // 0 removes all filters: ::/0, port 0, whatever peer is given
        pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 0);
        TEST(f1->filter_prefix == 0);
        TEST(f1->filter_port == 0);
        TEST(IN6_IS_ADDR_UNSPECIFIED(&f1->filter_ip));
        TEST(f1->next_child->filter_prefix == 0);
        TEST(IN6_IS_ADDR_UNSPECIFIED(&f1->next_child->filter_ip));
        // IPv4 given as IPv4-mapped IPv6 is adjusted the same way
        pcp_flow_set_filter_opt(f1, Sock_pton("[::ffff:8.8.8.8]:4444"), 12);
        TEST(f1->filter_prefix == 108);
        pcp_flow_set_filter_opt(f1, Sock_pton("[::ffff:8.8.8.8]:4444"), 32);
        TEST(f1->filter_prefix == 128);
        // IPv6 is sent unchanged
        pcp_flow_set_filter_opt(f1, Sock_pton("[2001:db8::1]:4444"), 64);
        TEST(f1->filter_prefix == 64);
        TEST(!IN6_IS_ADDR_V4MAPPED(&f1->filter_ip));
        pcp_flow_set_filter_opt(f1, Sock_pton("[2001:db8::1]:4444"), 0);
        TEST(f1->filter_prefix == 0);
        TEST(f1->filter_port == 0);
        TEST(IN6_IS_ADDR_UNSPECIFIED(&f1->filter_ip));
        pcp_flow_set_filter_opt(f1, Sock_pton("[2001:db8::1]:4444"), 128);
        TEST(f1->filter_prefix == 128);

        // invalid input leaves the flow unchanged
        TEST(pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 33) ==
             PCP_ERR_BAD_ARGS);
        TEST(f1->filter_prefix == 128);
        TEST(!IN6_IS_ADDR_V4MAPPED(&f1->filter_ip));
        TEST(pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 95) ==
             PCP_ERR_BAD_ARGS);
        TEST(f1->filter_prefix == 128);
        TEST(pcp_flow_set_filter_opt(f1, Sock_pton("8.8.8.8:4444"), 129) ==
             PCP_ERR_BAD_ARGS);
        TEST(f1->filter_prefix == 128);
        TEST(pcp_flow_set_filter_opt(f1, Sock_pton("[2001:db8::1]:4444"),
                                     200) == PCP_ERR_BAD_ARGS);
        TEST(f1->filter_prefix == 128);
        TEST(pcp_flow_set_filter_opt(f1, NULL, 12) == PCP_ERR_BAD_ARGS);
        TEST(f1->filter_prefix == 128);
        TEST(pcp_flow_set_filter_opt(NULL, Sock_pton("8.8.8.8:4444"), 12) ==
             PCP_ERR_BAD_ARGS);
        memset(&unspec, 0, sizeof(unspec));
        unspec.ss_family = AF_UNSPEC;
        TEST(pcp_flow_set_filter_opt(f1, (struct sockaddr *)&unspec, 12) ==
             PCP_ERR_BAD_ARGS);
        TEST(f1->filter_prefix == 128);
        TEST(!IN6_IS_ADDR_V4MAPPED(&f1->filter_ip));

        // an invalid call on a flow without the option does not add it
        TEST(f1->next_child->next_child == NULL);
        TEST((f2 = pcp_new_flow(ctx, Sock_pton("127.0.0.1:1235"), NULL, NULL,
                                IPPROTO_TCP, 100, NULL)) != NULL);
        TEST(pcp_flow_set_filter_opt(f2, Sock_pton("8.8.8.8:4444"), 64) ==
             PCP_ERR_BAD_ARGS);
        TEST(f2->filter_option_present == 0);
    }

    pcp_terminate(ctx, 1);

    // regression test: pcp_terminate(close_flows=1) closes and removes flows
    ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    TEST(pcp_add_server(ctx, Sock_pton("127.0.0.1:5351"), 2) == 0);
    TEST((f1 = pcp_new_flow(ctx, Sock_pton("127.0.0.1:1234"), NULL, NULL,
                            IPPROTO_TCP, 100, NULL)) != NULL);
    TEST(ctx->pcp_db.flow_cnt > 0);
    pcp_terminate(ctx, 1);
    TEST(ctx->pcp_db.flow_cnt == 0);

    // regression test: a global source keeps no scope, whatever the caller
    // passed, since replies arrive at a global address and carry none; only
    // a link-local source has one, which must be the server's
    {
        struct sockaddr_in6 global_src;
        struct sockaddr_in6 link_local_src;

        memcpy(&global_src, Sock_pton("[2001:db8::1]:1234"),
               sizeof(global_src));
        global_src.sin6_scope_id = 1;
        memcpy(&link_local_src, Sock_pton("[fe80::2]:1234"),
               sizeof(link_local_src));
        link_local_src.sin6_scope_id = 2;

        ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
        TEST(pcp_add_server(ctx, Sock_pton("[::1]:5351"), 2) == 0);
        TEST((f1 = pcp_new_flow(ctx, (struct sockaddr *)&global_src, NULL, NULL,
                                IPPROTO_TCP, 100, NULL)) != NULL);
        TEST(f1->kd.scope_id == 0);
        TEST(pcp_new_flow(ctx, (struct sockaddr *)&link_local_src, NULL, NULL,
                          IPPROTO_TCP, 100, NULL) == NULL);
        pcp_terminate(ctx, 1);
    }

    // a flow to a nonce-free server keeps the server's nonce, under which the
    // answers, which carry none, are looked up
    for (int version = 0; version < 2; ++version) {
        uint32_t nonce_words_be[3] = {htonl(0x00112233), htonl(0x44556677),
                                      htonl(0x8899aabb)};
        pcp_server_t *natpmp;

        ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
        TEST(pcp_add_server(ctx, Sock_pton("127.0.0.1:5351"), 2) == 0);
        TEST(pcp_add_server(ctx, Sock_pton("127.0.0.2:5351"), 2) == 1);
        natpmp = get_pcp_server(ctx, 1);
        natpmp->pcp_version = version;
        TEST((f1 = pcp_new_flow(ctx, Sock_pton("127.0.0.1:1234"), NULL, NULL,
                                IPPROTO_TCP, 100, NULL)) != NULL);
        TEST(f1->next_child != NULL);
        TEST(pcp_flow_set_nonce(f1, nonce_words_be) == 0);
        TEST(memcmp(f1->kd.nonce.n, nonce_words_be, sizeof(f1->kd.nonce.n)) ==
             0);
        TEST(memcmp(&f1->next_child->kd.nonce, &natpmp->nonce,
                    sizeof(natpmp->nonce)) == 0);
        pcp_terminate(ctx, 1);
    }

    ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    TEST(ctx != NULL);
    pcp_set_restart_delay(ctx, UINT32_MAX);
    TEST(ctx->restart_delay_max_ms == 5000);
    pcp_set_restart_delay(ctx, 0);
    TEST(ctx->restart_delay_max_ms == 0);
    // a silent server is given 10 s by default; any value is kept, 0 too
    TEST(ctx->response_timeout_ms == 10000);
    pcp_set_response_timeout(ctx, 2500);
    TEST(ctx->response_timeout_ms == 2500);
    pcp_set_response_timeout(ctx, 0);
    TEST(ctx->response_timeout_ms == 0);
    pcp_set_response_timeout(NULL, 1000);
    // pcp_set_server_version() changes every server added so far
    TEST(pcp_add_server(ctx, Sock_pton("127.0.0.1:5351"), 2) == 0);
#ifdef PCP_USE_IPV6_SOCKET
    TEST(pcp_add_server(ctx, Sock_pton("[::1]:5351"), 1) == 1);
#endif
    TEST(pcp_set_server_version(ctx, 0) == PCP_ERR_SUCCESS);
    TEST(get_pcp_server(ctx, 0)->pcp_version == 0);
#ifdef PCP_USE_IPV6_SOCKET
    // NAT-PMP is IPv4 only: the IPv6 server keeps its version
    TEST(get_pcp_server(ctx, 1)->pcp_version == 1);
#endif
    TEST(pcp_set_server_version(ctx, PCP_MAX_SUPPORTED_VERSION + 1) ==
         PCP_ERR_UNSUP_VERSION);
    TEST(get_pcp_server(ctx, 0)->pcp_version == 0);
    TEST(pcp_set_server_version(NULL, 0) == PCP_ERR_BAD_ARGS);
    TEST(pcp_add_server(ctx, Sock_pton("[::2]:5351"), 0) ==
         PCP_ERR_UNSUP_VERSION);
    TEST(pcp_add_server(ctx, Sock_pton("[::ffff:127.0.0.2]:5351"), 0) >= 0);
    pcp_terminate(ctx, 1);

#if defined(PCP_USE_IPV6_SOCKET) && !defined(WIN32)
    test_link_local_server_src();
#endif

    printf("Tests succeeded.\n\n");

    PD_SOCKET_CLEANUP();
    return 0;
}

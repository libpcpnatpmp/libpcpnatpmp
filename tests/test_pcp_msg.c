/*
 *------------------------------------------------------------------
 * test_pcp_msg.c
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

#include "pcpnatpmp.h"

#include "pcp_socket.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "unp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    pcp_ctx_t *ctx;
    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();
    ctx = pcp_init(0, NULL);
#ifndef PCP_DISABLE_NATPMP
    { // TEST NAT-PMP - parsing
        nat_pmp_announce_resp_t natpmp_a;
        nat_pmp_map_resp_t natpmp_mt;
        nat_pmp_map_resp_t natpmp_mu;
        pcp_recv_msg_t msg;

        natpmp_a.ver = 0;
        natpmp_a.opcode = 0;
        natpmp_a.result = htons(11);
        natpmp_a.epoch = htonl(1234);
        natpmp_a.ext_ip = 0x01020304;

        natpmp_mt.ver = 0;
        natpmp_mt.opcode = NATPMP_OPCODE_MAP_TCP;
        natpmp_mt.result = htons(11);
        natpmp_mt.epoch = htonl(1234);
        natpmp_mt.ext_port = htons(1234);
        natpmp_mt.int_port = htons(3456);
        natpmp_mt.lifetime = htonl(2233);

        natpmp_mu.ver = 0;
        natpmp_mu.opcode = NATPMP_OPCODE_MAP_UDP;
        natpmp_mu.result = htons(11);
        natpmp_mu.epoch = htonl(1234);
        natpmp_mu.ext_port = htons(1234);
        natpmp_mu.int_port = htons(3456);
        natpmp_mu.lifetime = htonl(2233);

        memset(&msg, 0, sizeof(msg));
        memcpy(&msg.pcp_msg_buffer, &natpmp_a, sizeof(natpmp_a));
        msg.pcp_msg_len = sizeof(natpmp_a);
        TEST(parse_response(&msg) == PCP_ERR_SUCCESS);
        TEST(msg.recv_version == 0);
        TEST(msg.recv_epoch == 1234);
        TEST(msg.recv_result == 255);
        msg.pcp_msg_len = sizeof(natpmp_a) - 1;
        TEST(parse_response(&msg) != PCP_ERR_SUCCESS);

        // the same octets as PCP versions 1 and 2: too short for NAT-PMP
        // MAP, a PCP response header with result 11
        for (natpmp_a.ver = 1; natpmp_a.ver <= 2; natpmp_a.ver++) {
            memset(&msg, 0, sizeof(msg));
            memcpy(&msg.pcp_msg_buffer, &natpmp_a, sizeof(natpmp_a));
            msg.pcp_msg_len = sizeof(natpmp_a);
            TEST(parse_response(&msg) != PCP_ERR_SUCCESS);

            msg.pcp_msg_len = sizeof(pcp_response_t);
            TEST(parse_response(&msg) == PCP_ERR_SUCCESS);
            TEST(msg.recv_version == natpmp_a.ver);
            TEST(msg.recv_result == 11);
        }

        memset(&msg, 0, sizeof(msg));
        memcpy(&msg.pcp_msg_buffer, &natpmp_mt, sizeof(natpmp_mt));
        msg.pcp_msg_len = sizeof(natpmp_mt);
        TEST(parse_response(&msg) == PCP_ERR_SUCCESS);
        TEST(msg.assigned_ext_port == htons(1234));
        TEST(msg.kd.map_peer.src_port == htons(3456));
        TEST(msg.kd.map_peer.protocol == IPPROTO_TCP);
        TEST(msg.recv_version == 0);
        TEST(msg.recv_epoch == 1234);
        TEST(msg.recv_lifetime == 2233);
        // NAT-PMP defines no code 11: the undefined, fatal PCP code 255
        TEST(msg.recv_result == 255);

        memset(&msg, 0, sizeof(msg));
        memcpy(&msg.pcp_msg_buffer, &natpmp_mu, sizeof(natpmp_mu));
        msg.pcp_msg_len = sizeof(natpmp_mu);
        TEST(parse_response(&msg) == PCP_ERR_SUCCESS);
        TEST(msg.assigned_ext_port == htons(1234));
        TEST(msg.kd.map_peer.src_port == htons(3456));
        TEST(msg.kd.map_peer.protocol == IPPROTO_UDP);
        TEST(msg.recv_version == 0);
        TEST(msg.recv_epoch == 1234);
        TEST(msg.recv_lifetime == 2233);
        // NAT-PMP defines no code 11: the undefined, fatal PCP code 255
        TEST(msg.recv_result == 255);

        msg.pcp_msg_len = sizeof(natpmp_mu) - 1;
        TEST(parse_response(&msg) != PCP_ERR_SUCCESS);

        natpmp_mu.opcode = 3;
        memset(&msg, 0, sizeof(msg));
        memcpy(&msg.pcp_msg_buffer, &natpmp_mu, sizeof(natpmp_mu));

        msg.pcp_msg_len = sizeof(natpmp_mu);
        TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
    }
    { // NAT-PMP result codes (RFC 6886 section 3.5) as the PCP codes
      // (RFC 6887 section 7.4) with the same meaning, in a MAP response and
      // in an Unsupported Version response
        static const struct {
            uint16_t natpmp;
            uint32_t pcp;
        } codes[] = {{0, PCP_RES_SUCCESS},
                     {1, PCP_RES_UNSUPP_VERSION},
                     {2, PCP_RES_NOT_AUTHORIZED},
                     {3, PCP_RES_NETWORK_FAILURE},
                     {4, PCP_RES_NO_RESOURCES},
                     {5, PCP_RES_UNSUPP_OPCODE},
                     {6, 255},
                     {9, 255}};
        nat_pmp_announce_resp_t announce;
        nat_pmp_map_resp_t map;
        nat_pmp_inv_version_resp_t inv;
        pcp_recv_msg_t msg;
        size_t i;

        for (i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
            memset(&announce, 0, sizeof(announce));
            announce.opcode = 0x80 | NATPMP_OPCODE_ANNOUNCE;
            announce.result = htons(codes[i].natpmp);
            memset(&msg, 0, sizeof(msg));
            memcpy(&msg.pcp_msg_buffer, &announce, sizeof(announce));
            msg.pcp_msg_len = sizeof(announce);
            TEST(parse_response(&msg) == PCP_ERR_SUCCESS);
            TEST(msg.recv_result == codes[i].pcp);

            memset(&map, 0, sizeof(map));
            map.opcode = 0x80 | NATPMP_OPCODE_MAP_TCP;
            map.result = htons(codes[i].natpmp);
            memset(&msg, 0, sizeof(msg));
            memcpy(&msg.pcp_msg_buffer, &map, sizeof(map));
            msg.pcp_msg_len = sizeof(map);
            TEST(parse_response(&msg) == PCP_ERR_SUCCESS);
            TEST(msg.recv_result == codes[i].pcp);

            memset(&inv, 0, sizeof(inv));
            inv.opcode = 0x80 | NATPMP_OPCODE_MAP_TCP;
            inv.result = htons(codes[i].natpmp);
            memset(&msg, 0, sizeof(msg));
            memcpy(&msg.pcp_msg_buffer, &inv, sizeof(inv));
            msg.pcp_msg_len = sizeof(inv);
            TEST(parse_response(&msg) == PCP_ERR_SUCCESS);
            TEST(msg.recv_result == codes[i].pcp);
        }
    }
#endif
    { // TEST validate MSG
        pcp_recv_msg_t msg;
        pcp_response_t *resp = (pcp_response_t *)msg.pcp_msg_buffer;
        size_t len;

        memset(&msg, 0, sizeof(msg));
        resp->r_opcode = 0x81;
        resp->ver = 1;
        msg.pcp_msg_len = sizeof(pcp_response_t);

        TEST(validate_pcp_msg(&msg));
        msg.pcp_msg_len = sizeof(pcp_response_t) - 1;
        TEST(!validate_pcp_msg(&msg));
        msg.pcp_msg_len = sizeof(pcp_response_t) - 4;
        TEST(validate_pcp_msg(&msg));
        msg.pcp_msg_len = 1104;
        TEST(!validate_pcp_msg(&msg));
        msg.pcp_msg_len = 0;
        TEST(!validate_pcp_msg(&msg));

        msg.pcp_msg_len = sizeof(pcp_response_t);
        resp->ver = 2;
        TEST(validate_pcp_msg(&msg));
        resp->ver = 3;
        TEST(!validate_pcp_msg(&msg));
        resp->ver = 2;
        resp->r_opcode = 0x1;
        TEST(!validate_pcp_msg(&msg));
        resp->r_opcode = 0x7f;
        TEST(!validate_pcp_msg(&msg));

        // a header one octet short or long, for each opcode and version
        for (len = sizeof(pcp_response_t) - 1;
             len <= sizeof(pcp_response_t) + 1; len += 2) {
            resp->r_opcode = 0x81;
            msg.pcp_msg_len = len;
            resp->ver = 1;
            TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
            resp->ver = 2;
            TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
            resp->r_opcode = 0x82;
            TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
            resp->ver = 1;
            TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
            resp->r_opcode = 0x83;
            resp->ver = 2;
            TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
        }

        msg.pcp_msg_len = sizeof(pcp_response_t);
        resp->r_opcode = 0x84;
        resp->ver = 2;
        TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
        resp->ver = 1;
        TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
        resp->ver = 3;
        resp->r_opcode = 0x82;
        TEST(parse_response(&msg) != PCP_ERR_SUCCESS);
    }
    { // TEST build msg
        struct pcp_flow_s fs;
        pcp_server_t *s;

        memset(&fs, 0, sizeof(fs));
        fs.ctx = ctx;
        TEST(build_pcp_msg(&fs) == NULL);
        fs.pcp_server_indx = pcp_add_server(ctx, Sock_pton("127.0.0.1"), 1);
        s = get_pcp_server(ctx, fs.pcp_server_indx);
        fs.kd.operation = PCP_OPCODE_ANNOUNCE;
        TEST(build_pcp_msg(&fs) != NULL);
        fs.kd.operation = 0x7f;
        TEST(build_pcp_msg(&fs) == NULL);
        fs.kd.operation = PCP_OPCODE_SADSCP;
        TEST(build_pcp_msg(&fs) == NULL);
        s->pcp_version = 3;
        TEST(build_pcp_msg(&fs) == NULL);
        fs.kd.operation = PCP_OPCODE_MAP;
        TEST(build_pcp_msg(&fs) == NULL);
        fs.kd.operation = PCP_OPCODE_PEER;
        TEST(build_pcp_msg(&fs) == NULL);
        s->pcp_version = 2;
#ifdef PCP_EXPERIMENTAL
        {
            uint16_t i;

            pcp_db_add_md(&fs, 0, NULL, sizeof("string"));
            pcp_db_add_md(&fs, 1, "string", 0);
            for (i = 2; i < 256; ++i) {
                pcp_db_add_md(&fs, i, "string", sizeof("string"));
            }
            TEST(build_pcp_msg(&fs) != NULL);
            TEST(fs.pcp_msg_len <= PCP_MAX_LEN);
            // no FILTER option fits after them: the request is not built, as
            // without one the mapping is open to every peer
            {
                struct pcp_flow_filter filter;

                memset(&filter, 0, sizeof(filter));
                filter.prefix = 128;
                fs.kd.operation = PCP_OPCODE_MAP;
                fs.lifetime = 100;
                fs.filters = &filter;
                fs.filter_count = 1;
                TEST(build_pcp_msg(&fs) == NULL);
                // nor after the FILTER that removes the server's filters
                fs.filter_reset = 1;
                TEST(build_pcp_msg(&fs) == NULL);
                // that FILTER is written first, so it always has room: a
                // flow with no filters left removes the server's
                fs.filters = NULL;
                fs.filter_count = 0;
                TEST(build_pcp_msg(&fs) != NULL);
                TEST(fs.filter_reset_sent == 1);
                fs.filter_reset = 0;
            }
        }
#endif
        TEST(build_pcp_msg(NULL) == NULL);
    }
    { // TEST a MAP or PEER delete request suggests no external address or
      // port
        /* ::ffff:0.0.0.0 */
        static const uint8_t v4_any[16] = {0, 0, 0, 0, 0,    0,
                                           0, 0, 0, 0, 0xff, 0xff};
        static const uint8_t v6_any[16] = {0};
        struct pcp_flow_s fs;
        pcp_server_t *s;
        uint8_t version;
        int kind;

        memset(&fs, 0, sizeof(fs));
        fs.ctx = ctx;
        fs.pcp_server_indx = pcp_add_server(ctx, Sock_pton("127.0.0.2"), 2);
        s = get_pcp_server(ctx, fs.pcp_server_indx);
        TEST(s != NULL);
        fs.kd.map_peer.protocol = IPPROTO_UDP;
        fs.kd.map_peer.src_port = htons(3456);
        fs.kd.map_peer.dst_port = htons(4567);

        /* MAP and PEER, each in versions 1 and 2 */
        for (kind = 0; kind < 4; kind++) {
            int peer = kind >= 2, v6;

            version = (uint8_t)(1 + kind % 2);
            fs.kd.operation = peer ? PCP_OPCODE_PEER : PCP_OPCODE_MAP;
            s->pcp_version = version;
            for (v6 = 0; v6 <= 1; v6++) {
                const uint8_t *any = v6 ? v6_any : v4_any;
                uint32_t *ext_ip;
                uint16_t *ext_port;
                pcp_request_t *req;

                /* the assigned external address and port, as a response
                 * leaves them on the flow */
                memcpy(&fs.map_peer.ext_ip, any, sizeof(fs.map_peer.ext_ip));
                fs.map_peer.ext_ip.s6_addr[15] = 9;
                fs.map_peer.ext_port = htons(1234);

                fs.lifetime = 0;
                req = (pcp_request_t *)build_pcp_msg(&fs);
                TEST(req != NULL);
                if (peer && version == 1) {
                    pcp_peer_v1_t *m = (pcp_peer_v1_t *)req->next_data;
                    ext_ip = m->ext_ip;
                    ext_port = &m->ext_port;
                } else if (peer) {
                    pcp_peer_v2_t *m = (pcp_peer_v2_t *)req->next_data;
                    ext_ip = m->ext_ip;
                    ext_port = &m->ext_port;
                } else if (version == 1) {
                    pcp_map_v1_t *m = (pcp_map_v1_t *)req->next_data;
                    ext_ip = m->ext_ip;
                    ext_port = &m->ext_port;
                } else {
                    pcp_map_v2_t *m = (pcp_map_v2_t *)req->next_data;
                    ext_ip = m->ext_ip;
                    ext_port = &m->ext_port;
                }
                TEST(req->req_lifetime == 0);
                TEST(*ext_port == 0);
                TEST(memcmp(ext_ip, any, 16) == 0);
                /* the flow keeps them */
                TEST(fs.map_peer.ext_port == htons(1234));
                TEST(fs.map_peer.ext_ip.s6_addr[15] == 9);

                /* a renewal still suggests them */
                fs.lifetime = 3600;
                req = (pcp_request_t *)build_pcp_msg(&fs);
                TEST(req != NULL);
                TEST(*ext_port == htons(1234));
                TEST(memcmp(ext_ip, &fs.map_peer.ext_ip, 16) == 0);
            }
        }
#ifndef PCP_DISABLE_NATPMP
        {
            nat_pmp_map_req_t *m;

            fs.kd.operation = PCP_OPCODE_MAP;
            s->pcp_version = 0;
            fs.lifetime = 0;
            m = (nat_pmp_map_req_t *)build_pcp_msg(&fs);
            TEST(m != NULL);
            TEST(m->lifetime == 0);
            TEST(m->int_port == htons(3456));
            TEST(m->ext_port == 0);
            TEST(fs.map_peer.ext_port == htons(1234));

            fs.lifetime = 3600;
            m = (nat_pmp_map_req_t *)build_pcp_msg(&fs);
            TEST(m != NULL);
            TEST(m->ext_port == htons(1234));
        }
#endif
        free(fs.pcp_msg_buffer);
    }

    PD_SOCKET_CLEANUP();
    return 0;
}

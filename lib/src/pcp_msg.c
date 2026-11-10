/*
 Copyright (c) 2014 by Cisco Systems, Inc.
 All rights reserved.

 Redistribution and use in source and binary forms, with or without
 modification, are permitted provided that the following conditions are met:

 1. Redistributions of source code must retain the above copyright notice, this
 list of conditions and the following disclaimer.
 2. Redistributions in binary form must reproduce the above copyright notice,
 this list of conditions and the following disclaimer in the documentation
 and/or other materials provided with the distribution.

 THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
 ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
 ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#else
#include "default_config.h"
#endif

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef WIN32
#include "pcp_win_defines.h"
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif // WIN32
#include "pcpnatpmp.h"

#include "pcp_logger.h"
#include "pcp_msg.h"
#include "pcp_msg_structs.h"
#include "pcp_utils.h"

static void *add_filter_option(pcp_flow_t *f, void *cur,
                               const struct pcp_flow_filter *filter) {
    pcp_filter_option_t *filter_op = (pcp_filter_option_t *)cur;
    size_t used = (size_t)((const char *)cur - f->pcp_msg_buffer);

    if (used + sizeof(*filter_op) > PCP_MAX_LEN) {
        return NULL;
    }
    filter_op->option = PCP_OPTION_FILTER;
    filter_op->reserved = 0;
    filter_op->len =
        htons(sizeof(pcp_filter_option_t) - sizeof(pcp_options_hdr_t));
    filter_op->reserved2 = 0;
    filter_op->filter_prefix = filter->prefix;
    filter_op->filter_peer_port = filter->port;
    memcpy(&filter_op->filter_peer_ip, &filter->ip,
           sizeof(filter_op->filter_peer_ip));
    return filter_op->next_data;
}

/* A pending reset: a FILTER with prefix length 0 removes the filters the
 * server has (RFC 6887 section 13.3), the ones after it are added. It is the
 * first option written, so it always fits. */
static void *add_filter_removal(pcp_flow_t *f, void *cur) {
    struct pcp_flow_filter none;

    if (!f->filter_reset || f->lifetime == 0) {
        return cur;
    }
    memset(&none, 0, sizeof(none));
    return add_filter_option(f, cur, &none);
}

/* the FILTER options the server does not have yet, as many as fit in
 * PCP_MAX_LEN; the rest go in the next requests (see
 * fhndl_received_success()). It is the last option written, so the space
 * check covers the options before it. Returns NULL when the request would
 * leave the server without the flow's filters: the server has no filter and
 * none fits. */
static void *add_filter_options(pcp_flow_t *f, void *cur) {
    uint16_t i, written = 0, pending = 0, held, room;
    int full = 0;
    void *next;

    /* forget what an earlier request carried: it is sent again unless the
     * server accepted it */
    pcp_flow_filters_request_lost(f);
    f->filter_last_total = 0;
    /* RFC 6887 section 13.3: a MAP request with a lifetime of 0 (a delete)
     * which carries a FILTER option is MALFORMED_OPTION; the server has the
     * peers of the mapping anyway */
    if (f->lifetime == 0) {
        return cur;
    }

    /* the filters the server has after this request, and how many new ones
     * it may take (filter_try_total, after EXCESSIVE_REMOTE_PEERS) */
    held = f->filter_reset ? 0 : pcp_flow_filters_accepted(f);
    room = UINT16_MAX;
    if (f->filter_try_total) {
        room = f->filter_try_total > held ? f->filter_try_total - held : 0;
    }

    /* add_filter_removal() wrote it */
    f->filter_reset_sent = f->filter_reset;
    for (i = 0; i < f->filter_count; i++) {
        if (f->filters[i].state != PCP_FILTER_PENDING) {
            continue;
        }
        pending++;
        if (written >= room) {
            continue; /* over the server's limit */
        }
        next = full ? NULL : add_filter_option(f, cur, &f->filters[i]);
        if (next == NULL) {
            full = 1; /* no room left in the message, only counting */
            continue;
        }
        cur = next;
        f->filters[i].state = PCP_FILTER_IN_REQUEST;
        f->filter_sent = 1;
        written++;
    }
    f->filter_last_total = held + written;
    if (written == 0 && full && held == 0) {
        PCP_LOG(PCP_LOGLVL_WARN, "%s", "no room for a FILTER option");
        return NULL;
    }
    if (written < pending) {
        /* a filter that cannot go in any request (the message is full of
         * other options, or the server's known limit is reached) is not
         * sent until the filters are sent again */
        int never = (written == 0 && full) ||
                    (f->filter_server_limit && written >= room);
        pcp_loglvl_e level = never ? PCP_LOGLVL_WARN : PCP_LOGLVL_DEBUG;

        PCP_LOG(level, "%u of %u pending FILTER options in the request%s",
                (unsigned)written, (unsigned)pending,
                never ? ", the rest are not sent"
                      : ", the rest go in the next ones");
        if (never) {
            for (i = 0; i < f->filter_count; i++) {
                if (f->filters[i].state == PCP_FILTER_PENDING) {
                    f->filters[i].state = PCP_FILTER_REFUSED;
                }
            }
        }
    }
    return cur;
}

static void *add_prefer_failure_option(void *cur) {
    pcp_prefer_fail_option_t *pfailure_op = (pcp_prefer_fail_option_t *)cur;

    pfailure_op->option = PCP_OPTION_PREF_FAIL;
    pfailure_op->reserved = 0;
    pfailure_op->len =
        htons(sizeof(pcp_prefer_fail_option_t) - sizeof(pcp_options_hdr_t));
    cur = pfailure_op->next_data;

    return cur;
}

static void *add_third_party_option(pcp_flow_t *f, void *cur) {
    pcp_3rd_party_option_t *tp_op = (pcp_3rd_party_option_t *)cur;

    tp_op->option = PCP_OPTION_3RD_PARTY;
    tp_op->reserved = 0;
    memcpy(tp_op->ip, &f->third_party_ip, sizeof(f->third_party_ip));
    tp_op->len = htons(sizeof(*tp_op) - sizeof(pcp_options_hdr_t));
    cur = tp_op->next_data;

    return cur;
}

#ifdef PCP_EXPERIMENTAL
static void *add_userid_option(pcp_flow_t *f, void *cur) {
    pcp_userid_option_t *userid_op = (pcp_userid_option_t *)cur;

    userid_op->option = PCP_OPTION_USERID;
    userid_op->len =
        htons(sizeof(pcp_userid_option_t) - sizeof(pcp_options_hdr_t));
    memcpy(&(userid_op->userid[0]), &(f->f_userid.userid[0]), MAX_USER_ID);
    cur = userid_op + 1;

    return cur;
}

static void *add_location_option(pcp_flow_t *f, void *cur) {
    pcp_location_option_t *location_op = (pcp_location_option_t *)cur;

    location_op->option = PCP_OPTION_LOCATION;
    location_op->len =
        htons(sizeof(pcp_location_option_t) - sizeof(pcp_options_hdr_t));
    memcpy(&(location_op->location[0]), &(f->f_location.location[0]),
           MAX_GEO_STR);
    cur = location_op + 1;

    return cur;
}

static void *add_deviceid_option(pcp_flow_t *f, void *cur) {
    pcp_deviceid_option_t *deviceid_op = (pcp_deviceid_option_t *)cur;

    deviceid_op->option = PCP_OPTION_DEVICEID;
    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);
    deviceid_op->len =
        htons(sizeof(pcp_deviceid_option_t) - sizeof(pcp_options_hdr_t));
    memcpy(&(deviceid_op->deviceid[0]), &(f->f_deviceid.deviceid[0]),
           MAX_DEVICE_ID);
    cur = deviceid_op + 1;

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return cur;
}
#endif

#ifdef PCP_FLOW_PRIORITY
static void *add_flowp_option(pcp_flow_t *f, void *cur) {
    pcp_flow_priority_option_t *flowp_op = (pcp_flow_priority_option_t *)cur;

    flowp_op->option = PCP_OPTION_FLOW_PRIORITY;
    flowp_op->len =
        htons(sizeof(pcp_flow_priority_option_t) - sizeof(pcp_options_hdr_t));
    flowp_op->dscp_up = f->flowp_dscp_up;
    flowp_op->dscp_down = f->flowp_dscp_down;
    cur = flowp_op->next_data;

    return cur;
}
#endif

#ifdef PCP_EXPERIMENTAL
static inline pcp_metadata_option_t *
add_md_option(pcp_flow_t *f, pcp_metadata_option_t *md_opt, md_val_t *md) {
    size_t len_md = md->val_len;
    uint32_t padding = (4 - (len_md % 4)) % 4;
    size_t pcp_msg_len = ((const char *)md_opt) - f->pcp_msg_buffer;

    if ((pcp_msg_len + (sizeof(pcp_metadata_option_t) + len_md + padding)) >
        PCP_MAX_LEN) {
        return md_opt;
    }

    md_opt->option = PCP_OPTION_METADATA;
    md_opt->metadata_id = htonl(md->md_id);
    memcpy(md_opt->metadata, md->val_buf, len_md);
    md_opt->len =
        htons(sizeof(*md_opt) - sizeof(pcp_options_hdr_t) + len_md + padding);

    return (pcp_metadata_option_t *)(((uint8_t *)(md_opt + 1)) + len_md +
                                     padding);
}

static void *add_md_options(pcp_flow_t *f, void *cur) {
    uint32_t i;
    md_val_t *md;
    pcp_metadata_option_t *md_opt = (pcp_metadata_option_t *)cur;

    for (i = f->md_val_count, md = f->md_vals; i > 0 && md != NULL; --i, ++md) {
        if (md->val_len) {
            md_opt = add_md_option(f, md_opt, md);
        }
    }
    return md_opt;
}
#endif

static pcp_errno build_pcp_options(pcp_flow_t *flow, void *cur) {
    cur = add_filter_removal(flow, cur);
#ifdef PCP_FLOW_PRIORITY
    if (flow->flowp_option_present) {
        cur = add_flowp_option(flow, cur);
    }
#endif
    if (flow->pfailure_option_present) {
        cur = add_prefer_failure_option(cur);
    }
    if (flow->third_party_option_present) {
        cur = add_third_party_option(flow, cur);
    }
#ifdef PCP_EXPERIMENTAL
    if (flow->f_deviceid.deviceid[0] != '\0') {
        cur = add_deviceid_option(flow, cur);
    }

    if (flow->f_userid.userid[0] != '\0') {
        cur = add_userid_option(flow, cur);
    }

    if (flow->f_location.location[0] != '\0') {
        cur = add_location_option(flow, cur);
    }

    if (flow->md_val_count > 0) {
        cur = add_md_options(flow, cur);
    }
#endif
    /* last, see add_filter_options() */
    cur = add_filter_options(flow, cur);
    if (cur == NULL) {
        return PCP_ERR_MAX_SIZE;
    }

    {
        ptrdiff_t msg_len = ((char *)cur) - flow->pcp_msg_buffer;
        if (msg_len < 0 || msg_len > UINT32_MAX) {
            return PCP_ERR_NO_MEM;
        }
        flow->pcp_msg_len = (uint32_t)msg_len;
    }

    // TODO: implement building all pcp options into msg
    return PCP_ERR_SUCCESS;
}

/* The suggested external address and port of a MAP or PEER request: the
 * flow's own, or zero when the request deletes the mapping (lifetime 0), as
 * RFC 6887 section 15.1 wants. The zero address keeps the flow's address
 * family, ::ffff:0.0.0.0 for IPv4. Returns the port; the request structs are
 * packed, so the caller copies both into them. */
static uint16_t suggested_ext(const pcp_flow_t *flow, struct in6_addr *ext_ip) {
    *ext_ip = flow->map_peer.ext_ip;
    if (flow->lifetime != 0) {
        return flow->map_peer.ext_port;
    }
    if (IN6_IS_ADDR_V4MAPPED(ext_ip)) {
        S6_ADDR32(ext_ip)[3] = 0;
    } else {
        memset(ext_ip, 0, sizeof(*ext_ip));
    }
    return 0;
}

static pcp_errno build_pcp_peer(pcp_server_t *server, pcp_flow_t *flow,
                                void *peer_loc) {
    void *next = NULL;
    struct in6_addr ext_ip;

    if (server->pcp_version == 1) {
        pcp_peer_v1_t *peer_info = (pcp_peer_v1_t *)peer_loc;

        peer_info->protocol = flow->kd.map_peer.protocol;
        peer_info->int_port = flow->kd.map_peer.src_port;
        peer_info->ext_port = suggested_ext(flow, &ext_ip);
        memcpy(peer_info->ext_ip, &ext_ip, sizeof(peer_info->ext_ip));
        peer_info->peer_port = flow->kd.map_peer.dst_port;
        memcpy(peer_info->peer_ip, &flow->kd.map_peer.dst_ip,
               sizeof(peer_info->peer_ip));
        next = peer_info + 1;
    } else if (server->pcp_version == 2) {
        pcp_peer_v2_t *peer_info = (pcp_peer_v2_t *)peer_loc;

        peer_info->protocol = flow->kd.map_peer.protocol;
        peer_info->int_port = flow->kd.map_peer.src_port;
        peer_info->ext_port = suggested_ext(flow, &ext_ip);
        memcpy(peer_info->ext_ip, &ext_ip, sizeof(peer_info->ext_ip));
        peer_info->peer_port = flow->kd.map_peer.dst_port;
        memcpy(peer_info->peer_ip, &flow->kd.map_peer.dst_ip,
               sizeof(peer_info->peer_ip));
        peer_info->nonce = flow->kd.nonce;
        next = peer_info + 1;
    } else {
        return PCP_ERR_UNSUP_VERSION;
    }
    return build_pcp_options(flow, next);
}

static pcp_errno build_pcp_map(pcp_server_t *server, pcp_flow_t *flow,
                               void *map_loc) {
    void *next = NULL;
    struct in6_addr ext_ip;

    if (server->pcp_version == 1) {
        pcp_map_v1_t *map_info = (pcp_map_v1_t *)map_loc;

        map_info->protocol = flow->kd.map_peer.protocol;
        map_info->int_port = flow->kd.map_peer.src_port;
        map_info->ext_port = suggested_ext(flow, &ext_ip);
        memcpy(map_info->ext_ip, &ext_ip, sizeof(map_info->ext_ip));
        next = map_info + 1;
    } else if (server->pcp_version == 2) {
        pcp_map_v2_t *map_info = (pcp_map_v2_t *)map_loc;

        map_info->protocol = flow->kd.map_peer.protocol;
        map_info->int_port = flow->kd.map_peer.src_port;
        map_info->ext_port = suggested_ext(flow, &ext_ip);
        memcpy(map_info->ext_ip, &ext_ip, sizeof(map_info->ext_ip));
        map_info->nonce = flow->kd.nonce;
        next = map_info + 1;
    } else {
        return PCP_ERR_UNSUP_VERSION;
    }

    return build_pcp_options(flow, next);
}

#ifdef PCP_SADSCP
static pcp_errno build_pcp_sadscp(pcp_server_t *server, pcp_flow_t *flow,
                                  void *sadscp_loc) {
    void *next = NULL;

    if (server->pcp_version == 1) {
        return PCP_ERR_UNSUP_VERSION;
    } else if (server->pcp_version == 2) {
        size_t fill_len;
        pcp_sadscp_req_t *sadscp = (pcp_sadscp_req_t *)sadscp_loc;

        sadscp->nonce = flow->kd.nonce;
        sadscp->tolerance_fields = flow->sadscp.toler_fields;

        // app name fill size to multiple of 4
        fill_len = (4 - ((flow->sadscp.app_name_length + 2) % 4)) % 4;

        sadscp->app_name_length = flow->sadscp.app_name_length + fill_len;
        if (flow->sadscp_app_name) {
            memcpy(sadscp->app_name, flow->sadscp_app_name,
                   flow->sadscp.app_name_length);
        } else {
            memset(sadscp->app_name, 0, flow->sadscp.app_name_length);
        }

        next = ((uint8_t *)sadscp_loc) + sizeof(pcp_sadscp_req_t) +
               sadscp->app_name_length;
    } else {
        return PCP_ERR_UNSUP_VERSION;
    }

    return build_pcp_options(flow, next);
}
#endif

#ifndef PCP_DISABLE_NATPMP
// Fails a flow that a NAT-PMP request cannot express. The PCP result code in
// `result` is what the flow reports, as if a PCP server had refused it.
static pcp_errno refuse_natpmp(pcp_flow_t *flow, uint8_t result,
                               const char *why) {
    PCP_LOG(PCP_LOGLVL_WARN, "NAT-PMP cannot send flow %d: %s",
            flow->key_bucket, why);
    flow->recv_result = result;
    return PCP_ERR_UNSUP_VERSION;
}

static pcp_errno build_natpmp_msg(pcp_flow_t *flow) {
    nat_pmp_announce_req_t *ann_msg;
    nat_pmp_map_req_t *map_info;

    switch (flow->kd.operation) {
    case PCP_OPCODE_ANNOUNCE:
        ann_msg = (nat_pmp_announce_req_t *)flow->pcp_msg_buffer;
        ann_msg->ver = 0;
        ann_msg->opcode = NATPMP_OPCODE_ANNOUNCE;
        flow->pcp_msg_len = sizeof(*ann_msg);
        return PCP_RES_SUCCESS;

    case PCP_OPCODE_MAP:
        // NAT-PMP has no options; sent without them, the mapping would
        // ignore the asked-for port, open to every peer, or be for this
        // host. A delete (lifetime 0) needs none, so it always goes out.
        if (flow->lifetime != 0) {
            if (flow->pfailure_option_present) {
                return refuse_natpmp(flow, PCP_RES_UNSUPP_OPTION,
                                     "it has no PREFER_FAILURE option");
            }
            if (flow->filter_count) {
                return refuse_natpmp(flow, PCP_RES_UNSUPP_OPTION,
                                     "it has no FILTER option");
            }
            if (flow->third_party_option_present) {
                return refuse_natpmp(flow, PCP_RES_UNSUPP_OPTION,
                                     "it has no THIRD_PARTY option");
            }
        }
        map_info = (nat_pmp_map_req_t *)flow->pcp_msg_buffer;
        switch (flow->kd.map_peer.protocol) {
        case IPPROTO_TCP:
            map_info->opcode = NATPMP_OPCODE_MAP_TCP;
            break;
        case IPPROTO_UDP:
            map_info->opcode = NATPMP_OPCODE_MAP_UDP;
            break;
        default:
            return refuse_natpmp(flow, PCP_RES_UNSUPP_PROTOCOL,
                                 "it maps only TCP and UDP");
        }
        map_info->ver = 0;
        map_info->lifetime = htonl(flow->lifetime);
        map_info->int_port = flow->kd.map_peer.src_port;
        /* RFC 6886 section 3.4: 0 in a request that deletes the mapping */
        map_info->ext_port = flow->lifetime ? flow->map_peer.ext_port : 0;
        flow->pcp_msg_len = sizeof(*map_info);
        return PCP_RES_SUCCESS;

    default:
        return refuse_natpmp(flow, PCP_RES_UNSUPP_OPCODE,
                             "it has no PEER or SADSCP request");
    }
}
#endif

void *build_pcp_msg(pcp_flow_t *flow) {
    ssize_t ret = -1;
    pcp_server_t *pcp_server = NULL;
    pcp_request_t *req;
    // pointer used for referencing next data structure in linked list
    void *next_data = NULL;

    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);

    if (!flow) {
        return NULL;
    }

    pcp_server = get_pcp_server(flow->ctx, flow->pcp_server_indx);

    if (!pcp_server) {
        return NULL;
    }

    if (!flow->pcp_msg_buffer) {
        flow->pcp_msg_buffer = (char *)calloc(1, PCP_MAX_LEN);
        if (flow->pcp_msg_buffer == NULL) {
            PCP_LOG(PCP_LOGLVL_ERR, "%s",
                    "Malloc can't allocate enough memory for the pcp_flow.");
            PCP_LOG_END(PCP_LOGLVL_DEBUG);
            return NULL;
        }
    }

    req = (pcp_request_t *)flow->pcp_msg_buffer;

    if (pcp_server->pcp_version == 0) {
        // NATPMP
#ifndef PCP_DISABLE_NATPMP
        ret = build_natpmp_msg(flow);
#endif
    } else {

        req->ver = pcp_server->pcp_version;

        req->r_opcode |= (uint8_t)(flow->kd.operation & 0x7f); // set  opcode
        req->req_lifetime = htonl((uint32_t)flow->lifetime);

        memcpy(&req->ip, &flow->kd.src_ip, 16);
        // next data in the packet
        next_data = req->next_data;
        {
            ptrdiff_t msg_len = (uint8_t *)next_data - (uint8_t *)req;
            if (msg_len < 0 || msg_len > UINT32_MAX) {
                PCP_LOG(PCP_LOGLVL_ERR, "%s",
                        "PCP message header length overflow");
                PCP_LOG_END(PCP_LOGLVL_DEBUG);
                return NULL;
            }
            flow->pcp_msg_len = (uint32_t)msg_len;
        }

        switch (flow->kd.operation) {
        case PCP_OPCODE_PEER:
            ret = build_pcp_peer(pcp_server, flow, next_data);
            break;
        case PCP_OPCODE_MAP:
            ret = build_pcp_map(pcp_server, flow, next_data);
            break;
#ifdef PCP_SADSCP
        case PCP_OPCODE_SADSCP:
            ret = build_pcp_sadscp(pcp_server, flow, next_data);
            break;
#endif
        case PCP_OPCODE_ANNOUNCE:
            ret = 0;
            break;
        }
    }

    if (ret < 0) {
        // refuse_natpmp() has logged why
        if (pcp_server->pcp_version != 0) {
            PCP_LOG(PCP_LOGLVL_ERR, "%s", "Unsupported operation.");
        }
        free(flow->pcp_msg_buffer);
        flow->pcp_msg_buffer = NULL;
        flow->pcp_msg_len = 0;
        req = NULL;
    }

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return req;
}

int validate_pcp_msg(pcp_recv_msg_t *f) {
    pcp_response_t *resp;

    // check size
    if (((f->pcp_msg_len & 3) != 0) || (f->pcp_msg_len < 4) ||
        (f->pcp_msg_len > PCP_MAX_LEN)) {
        PCP_LOG(PCP_LOGLVL_WARN, "Received packet with invalid size %d)",
                f->pcp_msg_len);
        return 0;
    }

    resp = (pcp_response_t *)f->pcp_msg_buffer;
    if ((resp->ver) && !(resp->r_opcode & 0x80)) {
        PCP_LOG(PCP_LOGLVL_WARN, "%s",
                "Received packet without response bit set");
        return 0;
    }

    if (resp->ver > PCP_MAX_SUPPORTED_VERSION) {
        PCP_LOG(PCP_LOGLVL_WARN,
                "Received PCP msg using unsupported PCP version %d", resp->ver);
        return 0;
    }

    return 1;
}

// Notes where a response's options start, for pcp_msg_has_filter(), and
// the options the client acts on here: THIRD_PARTY. Parsing stops at an
// option that runs past the end of the message.
static pcp_errno parse_options(pcp_recv_msg_t *f, void *r) {
    const uint8_t *cur = (const uint8_t *)r;
    const uint8_t *end = (const uint8_t *)f->pcp_msg_buffer + f->pcp_msg_len;

    f->options_offset = (uint32_t)((char *)r - f->pcp_msg_buffer);

    while (end - cur >= (ptrdiff_t)sizeof(pcp_options_hdr_t)) {
        const pcp_options_hdr_t *hdr = (const pcp_options_hdr_t *)cur;
        size_t len = ntohs(hdr->len);
        // RFC 6887 section 7.3: option data is padded to 4 octets
        size_t padded = (len + 3) & ~(size_t)3;

        if ((size_t)(end - cur) - sizeof(*hdr) < padded) {
            break;
        }
        if (hdr->code == PCP_OPTION_3RD_PARTY &&
            len == sizeof(struct in6_addr)) {
            f->opt_flags |= optf_3rd_party;
            memcpy(&f->third_party_ip, cur + sizeof(*hdr),
                   sizeof(f->third_party_ip));
        }
        cur += sizeof(*hdr) + padded;
    }
    return PCP_ERR_SUCCESS;
}

int pcp_msg_has_filter(const pcp_recv_msg_t *msg,
                       const struct pcp_flow_filter *filter) {
    uint32_t off = msg->options_offset;

    if (off == 0) {
        return 0;
    }
    while (off + sizeof(pcp_options_hdr_t) <= msg->pcp_msg_len) {
        const pcp_options_hdr_t *hdr =
            (const pcp_options_hdr_t *)(msg->pcp_msg_buffer + off);
        uint32_t len = ntohs(hdr->len);
        // RFC 6887 section 7.3: option data is padded to 4 octets
        uint32_t padded = (len + 3) & ~(uint32_t)3;

        if (off + sizeof(*hdr) + padded > msg->pcp_msg_len) {
            break;
        }
        if (hdr->code == PCP_OPTION_FILTER &&
            sizeof(*hdr) + len >= sizeof(pcp_filter_option_t)) {
            const pcp_filter_option_t *opt = (const pcp_filter_option_t *)hdr;

            if (opt->filter_prefix == filter->prefix &&
                opt->filter_peer_port == filter->port &&
                memcmp(opt->filter_peer_ip, &filter->ip,
                       sizeof(opt->filter_peer_ip)) == 0) {
                return 1;
            }
        }
        off += sizeof(*hdr) + padded;
    }
    return 0;
}

static pcp_errno parse_v1_map(pcp_recv_msg_t *f, void *r) {
    pcp_map_v1_t *m;
    size_t rest_size = f->pcp_msg_len - (((char *)r) - f->pcp_msg_buffer);

    if (rest_size < sizeof(pcp_map_v1_t)) {
        return PCP_ERR_RECV_FAILED;
    }

    m = (pcp_map_v1_t *)r;
    f->kd.map_peer.src_port = m->int_port;
    f->kd.map_peer.protocol = m->protocol;
    f->assigned_ext_port = m->ext_port;
    memcpy(&f->assigned_ext_ip, m->ext_ip, sizeof(f->assigned_ext_ip));

    if (rest_size > sizeof(pcp_map_v1_t)) {
        return parse_options(f, m + 1);
    }
    return PCP_ERR_SUCCESS;
}

static pcp_errno parse_v2_map(pcp_recv_msg_t *f, void *r) {
    pcp_map_v2_t *m;
    size_t rest_size = f->pcp_msg_len - (((char *)r) - f->pcp_msg_buffer);

    if (rest_size < sizeof(pcp_map_v2_t)) {
        return PCP_ERR_RECV_FAILED;
    }

    m = (pcp_map_v2_t *)r;
    f->kd.nonce = m->nonce;
    f->kd.map_peer.src_port = m->int_port;
    f->kd.map_peer.protocol = m->protocol;
    f->assigned_ext_port = m->ext_port;
    memcpy(&f->assigned_ext_ip, m->ext_ip, sizeof(f->assigned_ext_ip));

    if (rest_size > sizeof(pcp_map_v2_t)) {
        return parse_options(f, m + 1);
    }
    return PCP_ERR_SUCCESS;
}

static pcp_errno parse_v1_peer(pcp_recv_msg_t *f, void *r) {
    pcp_peer_v1_t *m;
    size_t rest_size = f->pcp_msg_len - (((char *)r) - f->pcp_msg_buffer);

    if (rest_size < sizeof(pcp_peer_v1_t)) {
        return PCP_ERR_RECV_FAILED;
    }

    m = (pcp_peer_v1_t *)r;
    f->kd.map_peer.src_port = m->int_port;
    f->kd.map_peer.protocol = m->protocol;
    f->kd.map_peer.dst_port = m->peer_port;
    f->assigned_ext_port = m->ext_port;
    memcpy(&f->kd.map_peer.dst_ip, m->peer_ip, sizeof(f->kd.map_peer.dst_ip));
    memcpy(&f->assigned_ext_ip, m->ext_ip, sizeof(f->assigned_ext_ip));

    if (rest_size > sizeof(pcp_peer_v1_t)) {
        return parse_options(f, m + 1);
    }
    return PCP_ERR_SUCCESS;
}

static pcp_errno parse_v2_peer(pcp_recv_msg_t *f, void *r) {
    pcp_peer_v2_t *m;
    size_t rest_size = f->pcp_msg_len - (((char *)r) - f->pcp_msg_buffer);

    if (rest_size < sizeof(pcp_peer_v2_t)) {
        return PCP_ERR_RECV_FAILED;
    }

    m = (pcp_peer_v2_t *)r;
    f->kd.nonce = m->nonce;
    f->kd.map_peer.src_port = m->int_port;
    f->kd.map_peer.protocol = m->protocol;
    f->kd.map_peer.dst_port = m->peer_port;
    f->assigned_ext_port = m->ext_port;
    memcpy(&f->kd.map_peer.dst_ip, m->peer_ip, sizeof(f->kd.map_peer.dst_ip));
    memcpy(&f->assigned_ext_ip, m->ext_ip, sizeof(f->assigned_ext_ip));

    if (rest_size > sizeof(pcp_peer_v2_t)) {
        return parse_options(f, m + 1);
    }
    return PCP_ERR_SUCCESS;
}

#ifdef PCP_SADSCP
static pcp_errno parse_sadscp(pcp_recv_msg_t *f, void *r) {
    pcp_sadscp_resp_t *d;
    size_t rest_size = f->pcp_msg_len - (((char *)r) - f->pcp_msg_buffer);

    if (rest_size < sizeof(pcp_sadscp_resp_t)) {
        return PCP_ERR_RECV_FAILED;
    }
    d = (pcp_sadscp_resp_t *)r;
    f->kd.nonce = d->nonce;
    f->recv_dscp = d->a_r_dscp & (0x3f); // mask 6 lower bits

    return PCP_ERR_SUCCESS;
}
#endif

#ifndef PCP_DISABLE_NATPMP
// A NAT-PMP result code (RFC 6886 section 3.5) as the PCP result code
// (RFC 6887 section 7.4) with the same meaning, as flows act on PCP codes.
// An undefined NAT-PMP code MUST be treated as a fatal error; 255 is
// undefined in PCP too, so it fails the flow.
static uint32_t natpmp_result(uint16_t code) {
    switch (code) {
    case 0:
        return PCP_RES_SUCCESS;
    case 1:
        return PCP_RES_UNSUPP_VERSION;
    case 2:
        return PCP_RES_NOT_AUTHORIZED;
    case 3:
        return PCP_RES_NETWORK_FAILURE;
    case 4:
        return PCP_RES_NO_RESOURCES;
    case 5:
        return PCP_RES_UNSUPP_OPCODE;
    default:
        return 255;
    }
}

static pcp_errno parse_v0_resp(pcp_recv_msg_t *f, pcp_response_t *resp) {
    switch (f->kd.operation) {
    case PCP_OPCODE_ANNOUNCE:
        if (f->pcp_msg_len == sizeof(nat_pmp_announce_resp_t)) {
            nat_pmp_announce_resp_t *r = (nat_pmp_announce_resp_t *)resp;

            f->recv_epoch = ntohl(r->epoch);
            f->recv_result = natpmp_result(ntohs(r->result));
            f->recv_lifetime = 0;
            S6_ADDR32(&f->assigned_ext_ip)[0] = 0;
            S6_ADDR32(&f->assigned_ext_ip)[1] = 0;
            S6_ADDR32(&f->assigned_ext_ip)[2] = htonl(0xFFFF);
            S6_ADDR32(&f->assigned_ext_ip)[3] = r->ext_ip;

            return PCP_ERR_SUCCESS;
        }
        break;
    case NATPMP_OPCODE_MAP_TCP:
    case NATPMP_OPCODE_MAP_UDP:
        if (f->pcp_msg_len == sizeof(nat_pmp_map_resp_t)) {
            nat_pmp_map_resp_t *r = (nat_pmp_map_resp_t *)resp;

            f->assigned_ext_port = r->ext_port;
            f->kd.map_peer.src_port = r->int_port;
            f->recv_epoch = ntohl(r->epoch);
            f->recv_lifetime = ntohl(r->lifetime);
            f->recv_result = natpmp_result(ntohs(r->result));
            f->kd.map_peer.protocol = f->kd.operation == NATPMP_OPCODE_MAP_TCP
                                          ? IPPROTO_TCP
                                          : IPPROTO_UDP;
            f->kd.operation = PCP_OPCODE_MAP;
            return PCP_ERR_SUCCESS;
        }
        break;
    default:
        break;
    }

    if (f->pcp_msg_len == sizeof(nat_pmp_inv_version_resp_t)) {
        nat_pmp_inv_version_resp_t *r = (nat_pmp_inv_version_resp_t *)resp;

        f->recv_result = natpmp_result(ntohs(r->result));
        f->recv_epoch = ntohl(r->epoch);
        return PCP_ERR_SUCCESS;
    }

    return PCP_ERR_RECV_FAILED;
}
#endif

static pcp_errno parse_v1_resp(pcp_recv_msg_t *f, pcp_response_t *resp) {
    if (f->pcp_msg_len < sizeof(pcp_response_t)) {
        return PCP_ERR_RECV_FAILED;
    }

    f->recv_lifetime = ntohl(resp->lifetime);
    f->recv_epoch = ntohl(resp->epochtime);

    switch (f->kd.operation) {
    case PCP_OPCODE_ANNOUNCE:
        return PCP_ERR_SUCCESS;
    case PCP_OPCODE_MAP:
        return parse_v1_map(f, resp->next_data);
    case PCP_OPCODE_PEER:
        return parse_v1_peer(f, resp->next_data);
    default:
        return PCP_ERR_RECV_FAILED;
    }
}

static pcp_errno parse_v2_resp(pcp_recv_msg_t *f, pcp_response_t *resp) {
    if (f->pcp_msg_len < sizeof(pcp_response_t)) {
        return PCP_ERR_RECV_FAILED;
    }

    f->recv_lifetime = ntohl(resp->lifetime);
    f->recv_epoch = ntohl(resp->epochtime);

    switch (f->kd.operation) {
    case PCP_OPCODE_ANNOUNCE:
        return PCP_ERR_SUCCESS;
    case PCP_OPCODE_MAP:
        return parse_v2_map(f, resp->next_data);
    case PCP_OPCODE_PEER:
        return parse_v2_peer(f, resp->next_data);
#ifdef PCP_SADSCP
    case PCP_OPCODE_SADSCP:
        return parse_sadscp(f, resp->next_data);
#endif
    default:
        return PCP_ERR_RECV_FAILED;
    }
}

pcp_errno parse_response(pcp_recv_msg_t *f) {
    pcp_response_t *resp = (pcp_response_t *)f->pcp_msg_buffer;

    f->recv_version = resp->ver;
    f->recv_result = resp->result_code;
    memset(&f->kd, 0, sizeof(f->kd));
    f->opt_flags = 0;

    f->kd.operation = resp->r_opcode & 0x7f;
    f->options_offset = 0;

    PCP_LOG(PCP_LOGLVL_DEBUG, "parse_response: version: %d", f->recv_version);
    PCP_LOG(PCP_LOGLVL_DEBUG, "parse_response: result: %d", f->recv_result);

    switch (f->recv_version) {
#ifndef PCP_DISABLE_NATPMP
    case 0:
        return parse_v0_resp(f, resp);
        break;
#endif
    case 1:
        return parse_v1_resp(f, resp);
        break;
    case 2:
        return parse_v2_resp(f, resp);
        break;
    }
    return PCP_ERR_UNSUP_VERSION;
}

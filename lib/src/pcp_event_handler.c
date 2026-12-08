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

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef WIN32
#include "pcp_gettimeofday.h"
#include "pcp_win_defines.h"
#else
//#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include "pcpnatpmp.h"

#include "pcp_event_handler.h"
#include "pcp_logger.h"
#include "pcp_msg.h"
#include "pcp_msg_structs.h"
#include "pcp_server_discovery.h"
#include "pcp_socket.h"
#include "pcp_utils.h"

#define MIN(a, b) (a < b ? a : b)
#define MAX(a, b) (a > b ? a : b)

/* Shortest wait, in seconds, before resending after a short lifetime error:
 * the lifetime RFC 6887 recommends for one. A server that answers with a
 * shorter lifetime, or 0, would otherwise be asked again at once, over and
 * over. */
#ifndef PCP_MIN_ERROR_WAIT
#define PCP_MIN_ERROR_WAIT 30
#endif
/* Longest wait, in seconds, before resending after a short lifetime error.
 * RFC 6887 section 8.3 has the client limit an error's lifetime against
 * absurd values but names no number; 30 minutes is what section 7.4
 * recommends for long lifetime errors, and the most section 9 lets a client
 * wait after UNSUPP_VERSION. A short lifetime error describes a passing
 * condition, so a longer lifetime is not taken at its word. */
#ifndef PCP_MAX_ERROR_WAIT
#define PCP_MAX_ERROR_WAIT 1800
#endif
/* Longest mapping lifetime, in seconds, the client goes by: RFC 6887
 * section 15 has a client treat an absurdly long assigned lifetime as a
 * saner one, such as 24 hours, and renew accordingly, so a mapping is
 * still kept up if the server removes it early. */
#ifndef PCP_MAX_LIFETIME
#define PCP_MAX_LIFETIME 86400
#endif
/* NAT-PMP retransmission (RFC 6886 section 3.1): wait 250 ms after the
 * first attempt, double the wait after each one, and give up after waiting
 * out the ninth, 128 s in all. PCP's (RFC 6887 section 8.1.1) is
 * PCP_RETX_IRT, PCP_RETX_MRT and PCP_RETX_MRC.
 *
 * The context's response_timeout_ms bounds both a flow's attempts and the
 * pings of a server that has not answered yet:
 *   - not 0: give up at that time from the first attempt, or after
 *     NAT-PMP's ninth attempt if sooner.
 *   - 0: never give up, for either protocol. NAT-PMP's wait then stays at
 *     NATPMP_RETX_MRT, the wait before RFC 6886's last attempt, as PCP's
 *     stays at PCP_RETX_MRT. */
#define NATPMP_RETX_IRT 250
#define NATPMP_RETX_MRC 9
#define NATPMP_RETX_MRT (NATPMP_RETX_IRT << (NATPMP_RETX_MRC - 1))
#define PCP_RT(rtprev)                                                         \
    ((rtprev = rtprev << 1),                                                   \
     (((8192 + (1024 - (rand() & 2047))) *                                     \
       MIN(MAX(rtprev, PCP_RETX_IRT), PCP_RETX_MRT)) >>                        \
      13))

// how long a client with an announce listener may sleep between pcp_pulse()s
#define PCP_ANNOUNCE_POLL_S 1

static pcp_flow_event_e fhndl_send(pcp_flow_t *f, pcp_recv_msg_t *msg);
static pcp_flow_event_e fhndl_resend(pcp_flow_t *f, pcp_recv_msg_t *msg);
static pcp_flow_event_e fhndl_send_renew(pcp_flow_t *f, pcp_recv_msg_t *msg);
static pcp_flow_event_e fhndl_shortlifeerror(pcp_flow_t *f,
                                             pcp_recv_msg_t *msg);
static pcp_flow_event_e fhndl_received_success(pcp_flow_t *f,
                                               pcp_recv_msg_t *msg);
static pcp_flow_event_e fhndl_clear_timeouts(pcp_flow_t *f,
                                             pcp_recv_msg_t *msg);
static pcp_flow_event_e fhndl_failed(pcp_flow_t *f, pcp_recv_msg_t *msg);
static pcp_flow_event_e fhndl_waitresp(pcp_flow_t *f, pcp_recv_msg_t *msg);

static pcp_server_state_e handle_wait_io_receive_msg(pcp_server_t *s);
static pcp_server_state_e handle_server_ping(pcp_server_t *s);
static pcp_server_state_e handle_wait_ping_resp_timeout(pcp_server_t *s);
static pcp_server_state_e handle_wait_ping_resp_recv(pcp_server_t *s);
static pcp_server_state_e handle_version_negotiation(pcp_server_t *s);
static pcp_server_state_e handle_send_all_msgs(pcp_server_t *s);
static pcp_server_state_e handle_server_restart(pcp_server_t *s);
static pcp_server_state_e handle_wait_io_timeout(pcp_server_t *s);
static pcp_server_state_e handle_server_set_not_working(pcp_server_t *s);
static pcp_server_state_e handle_server_not_working(pcp_server_t *s);
static pcp_server_state_e handle_server_reping(pcp_server_t *s);
static pcp_server_state_e pcp_terminate_server(pcp_server_t *s);
static pcp_server_state_e log_unexepected_state_event(pcp_server_t *s);
static pcp_server_state_e ignore_events(pcp_server_t *s);

#if PCP_MAX_LOG_LEVEL >= PCP_LOGLVL_DEBUG

// LCOV_EXCL_START
static const char *dbg_get_func_name(void *f) {
    if (f == fhndl_send) {
        return "fhndl_send";
    } else if (f == fhndl_send_renew) {
        return "fhndl_send_renew";
    } else if (f == fhndl_resend) {
        return "fhndl_resend";
    } else if (f == fhndl_shortlifeerror) {
        return "fhndl_shortlifeerror";
    } else if (f == fhndl_received_success) {
        return "fhndl_received_success";
    } else if (f == fhndl_clear_timeouts) {
        return "fhndl_clear_timeouts";
    } else if (f == fhndl_failed) {
        return "fhndl_failed";
    } else if (f == fhndl_waitresp) {
        return "fhndl_waitresp";
    } else if (f == handle_wait_io_receive_msg) {
        return "handle_wait_io_receive_msg";
    } else if (f == handle_server_ping) {
        return "handle_server_ping";
    } else if (f == handle_wait_ping_resp_timeout) {
        return "handle_wait_ping_resp_timeout";
    } else if (f == handle_wait_ping_resp_recv) {
        return "handle_wait_ping_resp_recv";
    } else if (f == handle_version_negotiation) {
        return "handle_version_negotiation";
    } else if (f == handle_send_all_msgs) {
        return "handle_send_all_msgs";
    } else if (f == handle_server_restart) {
        return "handle_server_restart";
    } else if (f == handle_wait_io_timeout) {
        return "handle_wait_io_timeout";
    } else if (f == handle_server_set_not_working) {
        return "handle_server_set_not_working";
    } else if (f == handle_server_not_working) {
        return "handle_server_not_working";
    } else if (f == handle_server_reping) {
        return "handle_server_reping";
    } else if (f == pcp_terminate_server) {
        return "pcp_terminate_server";
    } else if (f == log_unexepected_state_event) {
        return "log_unexepected_state_event";
    } else if (f == ignore_events) {
        return "ignore_events";
    } else {
        return "unknown";
    }
}

static const char *dbg_get_event_name(pcp_flow_event_e ev) {
    static const char *event_names[] = {
        "fev_flow_timedout",
        "fev_server_initialized",
        "fev_send",
        "fev_msg_sent",
        "fev_failed",
        "fev_none",
        "fev_server_restarted",
        "fev_ignored",
        "fev_res_success",
        "fev_res_unsupp_version",
        "fev_res_not_authorized",
        "fev_res_malformed_request",
        "fev_res_unsupp_opcode",
        "fev_res_unsupp_option",
        "fev_res_malformed_option",
        "fev_res_network_failure",
        "fev_res_no_resources",
        "fev_res_unsupp_protocol",
        "fev_res_user_ex_quota",
        "fev_res_cant_provide_ext",
        "fev_res_address_mismatch",
        "fev_res_exc_remote_peers",
        "fev_res_unknown",
    };

    assert(((int)ev < sizeof(event_names) / sizeof(event_names[0])));

    return (int)ev >= 0 ? event_names[ev] : "";
}

static const char *dbg_get_state_name(pcp_flow_state_e s) {
    static const char *state_names[] = {"pfs_idle",
                                        "pfs_wait_for_server_init",
                                        "pfs_send",
                                        "pfs_wait_resp",
                                        "pfs_wait_after_short_life_error",
                                        "pfs_wait_for_lifetime_renew",
                                        "pfs_send_renew",
                                        "pfs_failed"};

    assert((int)s < (int)(sizeof(state_names) / sizeof(state_names[0])));

    return s >= 0 ? state_names[s] : "";
}

static const char *dbg_get_sevent_name(pcp_event_e ev) {
    static const char *sevent_names[] = {"pcpe_any", "pcpe_timeout",
                                         "pcpe_io_event", "pcpe_terminate"};

    assert((int)ev < sizeof(sevent_names) / sizeof(sevent_names[0]));

    return sevent_names[ev];
}

static const char *dbg_get_sstate_name(pcp_server_state_e s) {
    static const char *server_state_names[] = {
        "pss_unitialized",
        "pss_allocated",
        "pss_ping",
        "pss_wait_ping_resp",
        "pss_version_negotiation",
        "pss_send_all_msgs",
        "pss_wait_io",
        "pss_wait_io_calc_nearest_timeout",
        "pss_server_restart",
        "pss_server_reping",
        "pss_set_not_working",
        "pss_not_working"};

    assert((int)s <
           (int)(sizeof(server_state_names) / sizeof(server_state_names[0])));

    return (s >= 0) ? server_state_names[s] : "";
}

static const char *dbg_get_fstate_name(pcp_fstate_e s) {
    static const char *flow_state_names[] = {
        "pcp_state_processing", "pcp_state_succeeded",
        "pcp_state_partial_result", "pcp_state_short_lifetime_error",
        "pcp_state_failed"};

    assert((int)s <
           (int)sizeof(flow_state_names) / sizeof(flow_state_names[0]));

    return flow_state_names[s];
}
// LCOV_EXCL_STOP
#endif

////////////////////////////////////////////////////////////////////////////////
//                  Flow State Machine definition

typedef pcp_flow_event_e (*handle_flow_state_event)(pcp_flow_t *f,
                                                    pcp_recv_msg_t *msg);

typedef struct pcp_flow_state_trans {
    pcp_flow_state_e state_from;
    pcp_flow_state_e state_to;
    handle_flow_state_event handler;
} pcp_flow_state_trans_t;

pcp_flow_state_trans_t flow_transitions[] = {
    {pfs_any, pfs_wait_resp, fhndl_waitresp},
    {pfs_wait_resp, pfs_send, fhndl_resend},
    {pfs_any, pfs_send, fhndl_send},
    {pfs_any, pfs_wait_after_short_life_error, fhndl_shortlifeerror},
    {pfs_wait_resp, pfs_wait_for_lifetime_renew, fhndl_received_success},
    {pfs_any, pfs_send_renew, fhndl_send_renew},
    {pfs_wait_for_lifetime_renew, pfs_wait_for_lifetime_renew,
     fhndl_received_success},
    {pfs_any, pfs_wait_for_server_init, fhndl_clear_timeouts},
    {pfs_any, pfs_failed, fhndl_failed},
};

#define FLOW_TRANS_COUNT (sizeof(flow_transitions) / sizeof(*flow_transitions))

typedef struct pcp_flow_state_event {
    pcp_flow_state_e state;
    pcp_flow_event_e event;
    pcp_flow_state_e new_state;
} pcp_flow_state_events_t;

pcp_flow_state_events_t flow_events_sm[] = {
    {pfs_any, fev_send, pfs_send},
    {pfs_wait_for_server_init, fev_server_initialized, pfs_send},
    {pfs_wait_resp, fev_res_success, pfs_wait_for_lifetime_renew},
    {pfs_wait_resp, fev_res_unsupp_version, pfs_wait_for_server_init},
    {pfs_wait_resp, fev_res_network_failure, pfs_wait_after_short_life_error},
    {pfs_wait_resp, fev_res_no_resources, pfs_wait_after_short_life_error},
    {pfs_wait_resp, fev_res_exc_remote_peers, pfs_wait_after_short_life_error},
    {pfs_wait_resp, fev_res_user_ex_quota, pfs_wait_after_short_life_error},
    {pfs_wait_resp, fev_flow_timedout, pfs_send},
    {pfs_wait_resp, fev_server_initialized, pfs_send},
    {pfs_send, fev_server_initialized, pfs_send},
    {pfs_send, fev_msg_sent, pfs_wait_resp},
    {pfs_send, fev_flow_timedout, pfs_send},
    {pfs_wait_after_short_life_error, fev_flow_timedout, pfs_send},
    {pfs_wait_for_lifetime_renew, fev_flow_timedout, pfs_send_renew},
    {pfs_wait_for_lifetime_renew, fev_res_success, pfs_wait_for_lifetime_renew},
    {pfs_wait_for_lifetime_renew, fev_res_unsupp_version,
     pfs_wait_for_server_init},
    {pfs_wait_for_lifetime_renew, fev_res_network_failure,
     pfs_wait_after_short_life_error},
    {pfs_wait_for_lifetime_renew, fev_res_no_resources,
     pfs_wait_after_short_life_error},
    {pfs_wait_for_lifetime_renew, fev_res_exc_remote_peers,
     pfs_wait_after_short_life_error},
    {pfs_wait_for_lifetime_renew, fev_failed, pfs_send},
    {pfs_wait_for_lifetime_renew, fev_res_user_ex_quota,
     pfs_wait_after_short_life_error},
    {pfs_send_renew, fev_msg_sent, pfs_wait_for_lifetime_renew},
    {pfs_send_renew, fev_flow_timedout, pfs_send_renew},
    {pfs_send_renew, fev_failed, pfs_send},
    {pfs_send, fev_ignored, pfs_wait_for_lifetime_renew},
    //        { pfs_failed, fev_server_restarted, pfs_send},
    {pfs_any, fev_server_restarted, pfs_send},
    {pfs_any, fev_failed, pfs_failed},
    ///////////////////////////////////////////////////////////////////////////////
    //                  Long lifetime Error Responses from PCP server
    {pfs_wait_resp, fev_res_not_authorized, pfs_failed},
    {pfs_wait_resp, fev_res_malformed_request, pfs_failed},
    {pfs_wait_resp, fev_res_malformed_option, pfs_failed},
    {pfs_wait_resp, fev_res_unsupp_opcode, pfs_failed},
    {pfs_wait_resp, fev_res_unsupp_option, pfs_failed},
    {pfs_wait_resp, fev_res_unsupp_protocol, pfs_failed},
    {pfs_wait_resp, fev_res_cant_provide_ext, pfs_failed},
    {pfs_wait_resp, fev_res_address_mismatch, pfs_failed},
    // RFC 6887 section 8.3: any result code other than SUCCESS is a failure
    {pfs_wait_resp, fev_res_unknown, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_not_authorized, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_malformed_request, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_malformed_option, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_unsupp_opcode, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_unsupp_option, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_unsupp_protocol, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_cant_provide_ext, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_address_mismatch, pfs_failed},
    {pfs_wait_for_lifetime_renew, fev_res_unknown, pfs_failed},
};

#define FLOW_EVENTS_SM_COUNT (sizeof(flow_events_sm) / sizeof(*flow_events_sm))

static pcp_errno pcp_flow_send_msg(pcp_flow_t *flow, pcp_server_t *s) {
    ssize_t ret;
    size_t to_send_count;
    pcp_ctx_t *ctx = s->ctx;
    struct sockaddr_in6 src_saddr;

    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);

    if ((!flow->pcp_msg_buffer) || (flow->pcp_msg_len == 0)) {
        build_pcp_msg(flow);
        if (flow->pcp_msg_buffer == NULL) {
            PCP_LOG(PCP_LOGLVL_DEBUG, "Cannot build PCP MSG (flow bucket:%d)",
                    flow->key_bucket);
            PCP_LOG_END(PCP_LOGLVL_DEBUG);
            return PCP_ERR_SEND_FAILED;
        }
    }

    pcp_fill_sockaddr((struct sockaddr *)&src_saddr, &flow->kd.src_ip, 0, 1,
                      s->pcp_scope_id);
    to_send_count = flow->pcp_msg_len;

    while (to_send_count != 0) {
        ret = flow->pcp_msg_len - to_send_count;

        ret = pcp_socket_sendto(
            ctx, flow->pcp_msg_buffer + ret, flow->pcp_msg_len - ret,
            MSG_DONTWAIT, &src_saddr, (struct sockaddr *)&s->pcp_server_saddr,
            (socklen_t)SA_LEN((struct sockaddr *)&s->pcp_server_saddr));
        if (ret <= 0) {
            PCP_LOG(PCP_LOGLVL_WARN,
                    "Error occurred while sending packet to %s %s",
                    pcp_server_kind(s), s->pcp_server_paddr);
            PCP_LOG_END(PCP_LOGLVL_DEBUG);
            return PCP_ERR_SEND_FAILED;
        }
        to_send_count -= ret;
    }

    PCP_LOG(PCP_LOGLVL_INFO, "Sent MSG to %s %s (version %d, flow bucket:%d)",
            pcp_server_kind(s), s->pcp_server_paddr, s->pcp_version,
            flow->key_bucket);

    pcp_flow_clear_msg_buf(flow);

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return PCP_ERR_SUCCESS;
}

static pcp_errno read_msg(pcp_ctx_t *ctx, pcp_recv_msg_t *msg) {
    ssize_t ret;
    socklen_t src_len = (socklen_t)sizeof(msg->rcvd_from_addr);

    memset(msg, 0, sizeof(*msg));

    // the buffer has room past PCP_MAX_LEN, so validate_pcp_msg() sees a
    // datagram that is too long instead of its first PCP_MAX_LEN octets
    if ((ret = pcp_socket_recvfrom(ctx, msg->pcp_msg_buffer,
                                   sizeof(msg->pcp_msg_buffer), MSG_DONTWAIT,
                                   (struct sockaddr *)&msg->rcvd_from_addr,
                                   &src_len, &msg->rcvd_to_addr)) < 0) {
#ifdef PCP_ANNOUNCE_LISTENER
        size_t i;

        for (i = 0; ret < 0 && i < ctx->pcp_db.pcp_servers_length; i++) {
            pcp_server_t *s = ctx->pcp_db.pcp_servers + i;

            if (s->announce_listening) {
                src_len = (socklen_t)sizeof(msg->rcvd_from_addr);
                ret = pcp_socket_recvfrom_sock(
                    ctx, s->announce_socket, msg->pcp_msg_buffer,
                    sizeof(msg->pcp_msg_buffer), MSG_DONTWAIT,
                    (struct sockaddr *)&msg->rcvd_from_addr, &src_len,
                    &msg->rcvd_to_addr);
            }
        }
#endif
        if (ret < 0) {
            return ret;
        }
    }

    if (ret > INT32_MAX) {
        return PCP_ERR_RECV_FAILED;
    }
    msg->pcp_msg_len = (uint32_t)ret;

    return PCP_ERR_SUCCESS;
}

///////////////////////////////////////////////////////////////////////////////
//              Flow State Transitions Handlers

/*
 * Send pacing. A client with thousands of mappings (all created together, or
 * all re-sent after a server restart) would otherwise put every request on
 * the wire in one burst, which overflows the server's receive buffer; the
 * lost requests then come back as synchronized retransmissions. Two limits:
 *  - at most PCP_PACE_BURST requests per PCP_PACE_WINDOW_MS, and
 *  - at most PCP_PACE_INFLIGHT first transmissions waiting for an answer, so
 *    a slow server slows the client down instead of losing requests.
 * A flow over a limit keeps its place and tries again in the next window.
 * Retransmissions only count against the rate limit; holding them back for
 * the in-flight limit would stall flows that are waiting for each other.
 * RFC 6887 puts no limit on outstanding requests, so this is a courtesy to
 * the server. PCP_PACE_BURST 0 turns pacing off.
 */
#ifndef PCP_PACE_BURST
#define PCP_PACE_BURST 50
#endif
#ifndef PCP_PACE_WINDOW_MS
#define PCP_PACE_WINDOW_MS 10
#endif
#ifndef PCP_PACE_INFLIGHT
#define PCP_PACE_INFLIGHT 100
#endif

static int count_waiting_iter(pcp_flow_t *f, void *data) {
    if (f->state == pfs_wait_resp) {
        ++*(unsigned *)data;
    }
    return 0;
}

struct other_waiting {
    const pcp_flow_t *flow;
    uint32_t server_indx;
};

// stops at another flow to the same server that waits for a response; a
// retransmission pacing put off still waits for one
static int other_waiting_iter(pcp_flow_t *f, void *data) {
    const struct other_waiting *d = data;

    return f != d->flow && f->pcp_server_indx == d->server_indx &&
           (f->state == pfs_wait_resp ||
            (f->state == pfs_send && f->resend_deferred));
}

// returns 1 if the flow may not send now; its timeout is then set to the end
// of the current window
static int pace_defer(pcp_flow_t *f, int first_transmission) {
    pcp_server_t *server = get_pcp_server(f->ctx, f->pcp_server_indx);
    if (server && server->restart_pending) {
        f->timeout = server->restart_resend_at;
        return 1;
    }
    // RFC 6886 section 3.1: requests to a NAT-PMP gateway go one at a time,
    // the next once the gateway has answered the one before. A delete is not
    // held back: a client SHOULD send at least one, and pcp_terminate() sends
    // each closed flow's in a single pulse.
    if (server && server->pcp_version == 0 && first_transmission &&
        f->lifetime != 0) {
        struct other_waiting d = {f, f->pcp_server_indx};

        // the iteration stops, with success, at such a flow
        if (pcp_db_foreach_flow(f->ctx, other_waiting_iter, &d) ==
            PCP_ERR_SUCCESS) {
            pcp_gettime(&f->timeout);
            f->timeout.tv_usec += PCP_PACE_WINDOW_MS * 1000;
            timeval_align(&f->timeout);
            return 1;
        }
    }
#if PCP_PACE_BURST > 0
    pcp_ctx_t *ctx = f->ctx;
    struct timeval now;

    pcp_gettime(&now);
    if (timeval_comp(&ctx->pace_window_end, &now) <= 0) {
        ctx->pace_window_end = now;
        ctx->pace_window_end.tv_usec += PCP_PACE_WINDOW_MS * 1000;
        timeval_align(&ctx->pace_window_end);
        ctx->pace_sent = 0;
        ctx->pace_new = 0;
        ctx->pace_inflight = 0;
        pcp_db_foreach_flow(ctx, count_waiting_iter, &ctx->pace_inflight);
    }
    if (ctx->pace_sent >= PCP_PACE_BURST ||
        (first_transmission &&
         ctx->pace_inflight + ctx->pace_new >= PCP_PACE_INFLIGHT)) {
        f->timeout = ctx->pace_window_end;
        return 1;
    }
    ctx->pace_sent++;
    if (first_transmission) {
        ctx->pace_new++;
    }
    return 0;
#else
    (void)f;
    (void)first_transmission;
    return 0;
#endif
}

// Sets f->timeout `ms` from now, and with a time limit no later than it.
static void set_resend_timeout(pcp_flow_t *f, uint32_t ms) {
    pcp_gettime(&f->timeout);
    f->timeout.tv_sec += ms / 1000;
    f->timeout.tv_usec += (ms % 1000) * 1000;
    if (f->timeout.tv_usec >= 1000000) {
        f->timeout.tv_sec++;
        f->timeout.tv_usec -= 1000000;
    }
    if (f->ctx->response_timeout_ms > 0) {
        struct timeval limit = f->first_sent;
        uint32_t t = f->ctx->response_timeout_ms;

        limit.tv_sec += t / 1000;
        limit.tv_usec += (t % 1000) * 1000;
        if (limit.tv_usec >= 1000000) {
            limit.tv_sec++;
            limit.tv_usec -= 1000000;
        }
        if (timeval_comp(&limit, &f->timeout) < 0) {
            f->timeout = limit;
        }
    }
}

// Whether a server has had the protocol's attempts or its time; counts
// this attempt. Never with no time limit.
static int give_up_resending(pcp_flow_t *f, pcp_server_t *s) {
    uint32_t max_attempts =
        s->pcp_version == 0 ? NATPMP_RETX_MRC : PCP_RETX_MRC; // 0: no limit
    // a copy: timeval_subtract() may rewrite its third argument
    struct timeval now, elapsed, first = f->first_sent;
    int64_t ms;

    pcp_gettime(&now);
    timeval_subtract(&elapsed, &now, &first);
    ms = (int64_t)elapsed.tv_sec * 1000 + elapsed.tv_usec / 1000;
    ++f->retry_count;
    if (f->ctx->response_timeout_ms == 0 ||
        ((max_attempts == 0 || f->retry_count < max_attempts) &&
         ms < (int64_t)f->ctx->response_timeout_ms)) {
        return 0;
    }
    PCP_LOG(PCP_LOGLVL_WARN,
            "%s %s did not answer %u requests in %lld ms; "
            "giving up.",
            pcp_server_kind(s), s->pcp_server_paddr, f->retry_count,
            (long long)ms);
    return 1;
}

static pcp_flow_event_e fhndl_send(pcp_flow_t *f, pcp_recv_msg_t *msg) {
    pcp_server_t *s = get_pcp_server(f->ctx, f->pcp_server_indx);
    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);

    if (!s) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_failed;
    }

    /* the reply that showed the restart renewed this flow already, but
     * maybe without its FILTER options */
    if (s->restart_flow_msg == f && !pcp_flow_filters_pending(f)) {
        return fev_ignored;
    }

    if (f->resend_deferred) {
        // a retransmission that pacing put off: continue its backoff
        f->resend_deferred = 0;
        return fhndl_resend(f, msg);
    }

    if (pace_defer(f, 1)) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_none;
    }

    if (pcp_flow_send_msg(f, s) != PCP_ERR_SUCCESS) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_failed;
    }

    // a new request: its attempts and time limit count from here
    f->resend_timeout = s->pcp_version == 0 ? NATPMP_RETX_IRT : PCP_RETX_IRT;
    f->retry_count = 0;
    pcp_gettime(&f->first_sent);
    set_resend_timeout(f, f->resend_timeout);

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return fev_msg_sent;
}

static pcp_flow_event_e fhndl_resend(pcp_flow_t *f,
                                     UNUSED pcp_recv_msg_t *msg) {
    pcp_server_t *s = get_pcp_server(f->ctx, f->pcp_server_indx);
    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);

    if (!s) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_failed;
    }

    if (pace_defer(f, 0)) {
        f->resend_deferred = 1;
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_none;
    }

    if (give_up_resending(f, s)) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_failed;
    }

    if (pcp_flow_send_msg(f, s) != PCP_ERR_SUCCESS) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_failed;
    }

    if (s->pcp_version == 0) {
        f->resend_timeout = MIN(f->resend_timeout << 1, NATPMP_RETX_MRT);
    } else {
        f->resend_timeout = PCP_RT(f->resend_timeout);
    }

#if (PCP_RETX_MRD > 0)
    {
        int tdiff = (curtime - f->created_time) * 1000;
        if (tdiff > PCP_RETX_MRD) {
            return fev_failed;
        }
        if (tdiff > f->resend_timeout) {
            f->resend_timeout = tdiff;
        }
    }
#endif

    set_resend_timeout(f, f->resend_timeout);

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return fev_msg_sent;
}

static pcp_flow_event_e fhndl_shortlifeerror(pcp_flow_t *f,
                                             pcp_recv_msg_t *msg) {
    PCP_LOG(PCP_LOGLVL_DEBUG,
            "f->pcp_server_index=%d, f->state = %d, f->key_bucket=%d",
            f->pcp_server_indx, f->state, f->key_bucket);

    f->recv_result = msg->recv_result;

    pcp_gettime(&f->timeout);

    /* EXCESSIVE_REMOTE_PEERS: more FILTER options than the server accepts on
     * a mapping. The request changed nothing, so send at once one with one
     * filter fewer, until the server accepts (RFC 6887 section 13.3). The
     * error's wait is for sending the same request again */
    if (msg->recv_result == PCP_RES_EXCESSIVE_REMOTE_PEERS &&
        pcp_flow_filters_refused(f)) {
        PCP_LOG(PCP_LOGLVL_INFO,
                "server refused %u FILTER options on the mapping, trying %u",
                (unsigned)f->filter_last_total, (unsigned)f->filter_try_total);
        /* straight on to the next request: the app is told the outcome,
         * not each refusal */
        return fev_send;
    }

    f->timeout.tv_sec +=
        MIN(MAX(msg->recv_lifetime, PCP_MIN_ERROR_WAIT), PCP_MAX_ERROR_WAIT);

    /* the server's mapping ends before the next try: that request creates
     * it again, so it carries every filter */
    if (f->timeout.tv_sec >= f->recv_lifetime) {
        pcp_flow_filters_resend(f);
    }

    return fev_none;
}

// Supported platforms use signed 32-bit or 64-bit time_t.
typedef char pcp_time_t_must_be_signed_32_or_64_bits
    [((time_t)-1 < (time_t)0 &&
      (sizeof(time_t) == sizeof(int32_t) || sizeof(time_t) == sizeof(int64_t)))
         ? 1
         : -1];

// When a response's lifetime of `lifetime` seconds ends.
static time_t response_lifetime_end(const pcp_recv_msg_t *msg,
                                    uint32_t lifetime) {
    const int64_t time_max =
        sizeof(time_t) == sizeof(int32_t) ? INT32_MAX : INT64_MAX;

    if ((int64_t)msg->received_time > time_max - (int64_t)lifetime) {
        return (time_t)time_max;
    }
    return (time_t)((int64_t)msg->received_time + lifetime);
}

static pcp_flow_event_e fhndl_received_success(pcp_flow_t *f,
                                               pcp_recv_msg_t *msg) {
    struct timeval ctv;

    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);
    f->recv_lifetime = response_lifetime_end(
        msg, MIN(msg->recv_lifetime, (uint32_t)PCP_MAX_LIFETIME));
    if ((f->kd.operation == PCP_OPCODE_MAP) ||
        (f->kd.operation == PCP_OPCODE_PEER)) {
        f->map_peer.ext_ip = msg->assigned_ext_ip;
        f->map_peer.ext_port = msg->assigned_ext_port;
#ifdef PCP_SADSCP
    } else if (f->kd.operation == PCP_OPCODE_SADSCP) {
        f->sadscp.learned_dscp = msg->recv_dscp;
#endif
    }
    f->recv_result = msg->recv_result;

    /* the server has the FILTER options the response holds. Send the flow's
     * other ones now instead of with the renewal: more than fit in one
     * request, or ones only a newer request carried. Only when the response
     * held some, so a request with no room for any, or a server that leaves
     * them out of its responses, does not repeat forever */
    if (pcp_flow_filters_confirmed(f, msg) && msg->recv_lifetime != 0 &&
        pcp_flow_filters_pending(f)) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return fev_send;
    }

    pcp_gettime(&ctv);

    if (msg->recv_lifetime == 0) {
        f->timeout.tv_sec = 0;
        f->timeout.tv_usec = 0;
    } else {
        f->timeout = ctv;
        f->timeout.tv_sec += (long int)((f->recv_lifetime - ctv.tv_sec) >> 1);
    }

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return fev_none;
}

static pcp_flow_event_e fhndl_send_renew(pcp_flow_t *f,
                                         UNUSED pcp_recv_msg_t *msg) {
    pcp_server_t *s = get_pcp_server(f->ctx, f->pcp_server_indx);
    long timeout_add;

    if (!s) {
        return fev_failed;
    }

    if (pace_defer(f, 0)) {
        return fev_none;
    }

    if (pcp_flow_send_msg(f, s) != PCP_ERR_SUCCESS) {
        return fev_failed;
    }

    pcp_gettime(&f->timeout);
    timeout_add = (long)((f->recv_lifetime - f->timeout.tv_sec) >> 1);

    if (timeout_add == 0) {
        return fev_failed;
    } else {
        f->timeout.tv_sec += timeout_add;
    }

    return fev_msg_sent;
}

static pcp_flow_event_e fhndl_clear_timeouts(pcp_flow_t *f,
                                             pcp_recv_msg_t *msg) {
    if (msg) {
        f->recv_result = msg->recv_result;
    }
    pcp_flow_clear_msg_buf(f);
    f->timeout.tv_sec = 0;
    f->timeout.tv_usec = 0;

    return fev_none;
}

static pcp_flow_event_e fhndl_failed(pcp_flow_t *f, pcp_recv_msg_t *msg) {
    // an error response's lifetime is how long the server will keep refusing
    if (msg && msg->recv_result != PCP_RES_SUCCESS) {
        f->recv_lifetime = response_lifetime_end(msg, msg->recv_lifetime);
    }

    return fhndl_clear_timeouts(f, msg);
}

static pcp_flow_event_e fhndl_waitresp(pcp_flow_t *f,
                                       UNUSED pcp_recv_msg_t *msg) {
    struct timeval ctv;

    pcp_gettime(&ctv);
    if (timeval_comp(&f->timeout, &ctv) < 0) {
        return fev_failed;
    }

    return fev_none;
}

static void flow_change_notify(pcp_flow_t *flow, pcp_fstate_e state);

static pcp_flow_state_e handle_flow_event(pcp_flow_t *f, pcp_flow_event_e ev,
                                          pcp_recv_msg_t *r) {
    pcp_flow_state_e cur_state = f->state, next_state;
    pcp_flow_state_events_t *esm;
    pcp_flow_state_events_t *esm_end = flow_events_sm + FLOW_EVENTS_SM_COUNT;
    pcp_flow_state_trans_t *trans;
    pcp_flow_state_trans_t *trans_end = flow_transitions + FLOW_TRANS_COUNT;
    pcp_fstate_e before, after;
    struct in6_addr prev_ext_addr = f->map_peer.ext_ip;
    uint16_t prev_ext_port = f->map_peer.ext_port;

    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);
    pcp_eval_flow_state(f, &before);
    for (;;) {
        for (esm = flow_events_sm; esm < esm_end; ++esm) {
            if (((esm->state == cur_state) || (esm->state == pfs_any)) &&
                (esm->event == ev)) {
                break;
            }
        }

        if (esm == esm_end) {
            // TODO:log
            goto end;
        }

        next_state = esm->new_state;

        /* the server may have lost the mapping and its filters: it
         * restarted, the renewal failed, or the flow failed */
        if (ev == fev_server_restarted) {
            pcp_flow_filters_server_restarted(f);
        } else if (next_state == pfs_failed ||
                   (ev == fev_failed &&
                    (cur_state == pfs_wait_for_lifetime_renew ||
                     cur_state == pfs_send_renew))) {
            pcp_flow_filters_resend(f);
        }

        for (trans = flow_transitions; trans < trans_end; ++trans) {
            if (((trans->state_from == cur_state) ||
                 (trans->state_from == pfs_any)) &&
                (trans->state_to == next_state)) {

#if PCP_MAX_LOG_LEVEL >= PCP_LOGLVL_DEBUG
                pcp_flow_event_e prev_ev = ev;
#endif
                f->state = next_state;

                PCP_LOG_DEBUG(
                    "Executing event handler %s\n    flow \t: %d (server %d)\n"
                    "    states\t: %s => %s\n    event\t: %s",
                    dbg_get_func_name(trans->handler), f->key_bucket,
                    f->pcp_server_indx, dbg_get_state_name(cur_state),
                    dbg_get_state_name(next_state),
                    dbg_get_event_name(prev_ev));

                ev = trans->handler(f, r);

                PCP_LOG_DEBUG(
                    "Return from event handler's %s \n    result event: %s",
                    dbg_get_func_name(trans->handler), dbg_get_event_name(ev));

                cur_state = next_state;

                if (ev == fev_none) {
                    goto end;
                }
                break;
            }
        }

        // no transition handler
        if (trans == trans_end) {
            f->state = next_state;
            goto end;
        }
    }
end:
    pcp_eval_flow_state(f, &after);
    if ((before != after) ||
        (!IN6_ARE_ADDR_EQUAL(&prev_ext_addr, &f->map_peer.ext_ip)) ||
        (prev_ext_port != f->map_peer.ext_port)) {
        flow_change_notify(f, after);
    }

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return f->state;
}

///////////////////////////////////////////////////////////////////////////////
//            Helper functions for server state handlers

// RFC 6887 section 13.2: a success response to a MAP with PREFER_FAILURE
// must assign the suggested external address and port. One that does not
// is a mapping update for an earlier mapping sent before the server
// processed this request. Lookup by flow key has already matched the
// protocol and nonce. pcp_flow_set_prefer_failure_opt() refuses a flow
// without a suggested port, which section 13.2 makes MALFORMED_OPTION; a
// zero suggested address asks for no particular address.
static int breaks_prefer_failure(const pcp_flow_t *f,
                                 const pcp_recv_msg_t *msg) {
    if (msg->recv_version == 0 || msg->recv_result != PCP_RES_SUCCESS ||
        f->kd.operation != PCP_OPCODE_MAP || !f->pfailure_option_present) {
        return 0;
    }
    if (f->map_peer.ext_port != msg->assigned_ext_port) {
        return 1;
    }
    return !IPV6_IS_ADDR_ANY(&f->map_peer.ext_ip) &&
           !IN6_ARE_ADDR_EQUAL(&f->map_peer.ext_ip, &msg->assigned_ext_ip);
}

static pcp_flow_t *server_process_rcvd_pcp_msg(pcp_server_t *s,
                                               pcp_recv_msg_t *msg) {
    pcp_flow_t *f;
#ifndef PCP_DISABLE_NATPMP
    if (msg->recv_version == 0) {
        if (msg->kd.operation == NATPMP_OPCODE_ANNOUNCE) {
            if (msg->recv_result == PCP_RES_SUCCESS) {
                s->natpmp_ext_addr = S6_ADDR32(&msg->assigned_ext_ip)[3];
            }
            if ((s->pcp_version == 0) && (s->ping_flow_msg) &&
                (s->ping_flow_msg->kd.operation == PCP_OPCODE_ANNOUNCE)) {
                f = s->ping_flow_msg;
            } else {
                f = NULL;
            }
        } else {
            S6_ADDR32(&msg->assigned_ext_ip)[3] = s->natpmp_ext_addr;
            S6_ADDR32(&msg->assigned_ext_ip)[2] = htonl(0xFFFF);
            S6_ADDR32(&msg->assigned_ext_ip)[1] = 0;
            S6_ADDR32(&msg->assigned_ext_ip)[0] = 0;

            f = pcp_get_flow_for_response(msg, s);
        }
    } else {
        f = pcp_get_flow_for_response(msg, s);
    }
#else
    f = pcp_get_flow_for_response(msg, s);
#endif

    // an ANNOUNCE reply, to send_epoch_check() or a server's announcement,
    // belongs to no flow; its epoch is what counts
    if (!f && msg->kd.operation == PCP_OPCODE_ANNOUNCE) {
        PCP_LOG(PCP_LOGLVL_DEBUG,
                "ANNOUNCE reply from server %s: no flow, epoch only",
                s->pcp_server_paddr);
        return NULL;
    }

    if (!f) {
        char in6[INET6_ADDRSTRLEN];

        PCP_LOG(PCP_LOGLVL_INFO, "%s",
                "Couldn't find matching flow to received message.");
        PCP_LOG(PCP_LOGLVL_PERR, "  Operation   : %u", msg->kd.operation);
        if ((msg->kd.operation == PCP_OPCODE_MAP) ||
            (msg->kd.operation == PCP_OPCODE_PEER)) {
            PCP_LOG(PCP_LOGLVL_PERR, "  Protocol    : %u",
                    msg->kd.map_peer.protocol);
            PCP_LOG(PCP_LOGLVL_PERR, "  Source      : %s:%hu",
                    inet_ntop(s->af, &msg->kd.src_ip, in6, sizeof(in6)),
                    ntohs(msg->kd.map_peer.src_port));
            PCP_LOG(
                PCP_LOGLVL_PERR, "  Destination : %s:%hu",
                inet_ntop(s->af, &msg->kd.map_peer.dst_ip, in6, sizeof(in6)),
                ntohs(msg->kd.map_peer.dst_port));
        } else {
            // TODO: add print of SADSCP params
        }
        return NULL;
    }

    PCP_LOG(PCP_LOGLVL_INFO, "Found matching flow %d to received message.",
            f->key_bucket);

    if (breaks_prefer_failure(f, msg)) {
        PCP_LOG(PCP_LOGLVL_INFO, "%s",
                "Ignoring a success response that does not assign the "
                "external address and port PREFER_FAILURE asked for.");
        return NULL;
    }

    handle_flow_event(f,
                      msg->recv_result <= PCP_RES_EXCESSIVE_REMOTE_PEERS
                          ? (pcp_flow_event_e)(FEV_RES_BEGIN + msg->recv_result)
                          : fev_res_unknown,
                      msg);

    return f;
}

static int check_flow_timeout(pcp_flow_t *f, void *timeout) {
    struct timeval *tout = timeout;
    struct timeval ctv;
    pcp_server_t *server = get_pcp_server(f->ctx, f->pcp_server_indx);

    if (server && server->restart_pending) {
        struct timeval remaining;
        pcp_gettime(&ctv);
        timeval_subtract(&remaining, &server->restart_resend_at, &ctv);
        if ((tout->tv_sec == 0 && tout->tv_usec == 0) ||
            timeval_comp(&remaining, tout) < 0) {
            *tout = remaining;
        }
        return 0;
    }

    if ((f->timeout.tv_sec == 0) && (f->timeout.tv_usec == 0)) {
        return 0;
    }

    pcp_gettime(&ctv);
    if (timeval_comp(&f->timeout, &ctv) <= 0) {
        // timed out
        if (f->state == pfs_wait_resp) {
            PCP_LOG(PCP_LOGLVL_WARN,
                    "Recv of PCP response for flow %d timed out.",
                    f->key_bucket);
        }
        handle_flow_event(f, fev_flow_timedout, NULL);
    }

    if ((f->timeout.tv_sec == 0) && (f->timeout.tv_usec == 0)) {
        return 0;
    }

    timeval_subtract(&ctv, &f->timeout, &ctv);

    if ((tout->tv_sec == 0) && (tout->tv_usec == 0)) {
        *tout = ctv;
        return 0;
    }

    if (timeval_comp(&ctv, tout) < 0) {
        *tout = ctv;
    }

    return 0;
}

struct get_first_flow_iter_data {
    pcp_server_t *s;
    pcp_flow_t *msg;
};

static int get_first_flow_iter(pcp_flow_t *f, void *data) {
    struct get_first_flow_iter_data *d =
        (struct get_first_flow_iter_data *)data;

    if (f->pcp_server_indx != d->s->index) {
        return 0;
    }
    switch (f->state) {
    case pfs_idle:
    case pfs_wait_for_server_init:
    case pfs_send:
        d->msg = f;
        return 1;
    default:
        return 0;
    }
}

#ifndef PCP_DISABLE_NATPMP
static int has_natpmp_announce_probe(const pcp_server_t *s) {
    return s->pcp_version == 0 && s->ping_flow_msg &&
           s->ping_flow_msg->kd.operation == NATPMP_OPCODE_ANNOUNCE;
}

static inline pcp_flow_t *create_natpmp_ann_msg(pcp_server_t *s) {
    struct flow_key_data kd;

    memset(&kd, 0, sizeof(kd));
    memcpy(&kd.src_ip, s->src_ip, sizeof(kd.src_ip));
    memcpy(&kd.pcp_server_ip, s->pcp_ip, sizeof(kd.pcp_server_ip));
    memcpy(&kd.nonce, &s->nonce, sizeof(kd.nonce));
    kd.operation = NATPMP_OPCODE_ANNOUNCE;

    s->ping_flow_msg = pcp_create_flow(s, &kd);
    pcp_db_add_flow(s->ping_flow_msg);

    return s->ping_flow_msg;
}
#endif

static inline pcp_flow_t *get_ping_msg(pcp_server_t *s) {
    struct get_first_flow_iter_data find_data;

    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);
    if (!s)
        return NULL;

    find_data.s = s;
    find_data.msg = NULL;

    pcp_db_foreach_flow(s->ctx, get_first_flow_iter, &find_data);

    s->ping_flow_msg = find_data.msg;

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return find_data.msg;
}

struct flow_iterator_data {
    pcp_server_t *s;
    pcp_flow_event_e event;
};

static int flow_send_event_iter(pcp_flow_t *f, void *data) {
    struct flow_iterator_data *d = (struct flow_iterator_data *)data;

    if (f->pcp_server_indx == d->s->index) {
        handle_flow_event(f, d->event, NULL);
        check_flow_timeout(f, &d->s->next_timeout);
    }

    return 0;
}

struct flows_result_data {
    pcp_server_t *s;
    uint32_t result;
};

static int set_flow_result_iter(pcp_flow_t *f, void *data) {
    struct flows_result_data *d = (struct flows_result_data *)data;

    if (f->pcp_server_indx == d->s->index) {
        f->recv_result = d->result;
    }

    return 0;
}

// gives the flows of a server the result that stops it
static void set_flows_result(pcp_server_t *s, uint32_t result) {
    struct flows_result_data d = {s, result};

    pcp_db_foreach_flow(s->ctx, set_flow_result_iter, &d);
}

///////////////////////////////////////////////////////////////////////////////
//                 Server state machine event handlers

static pcp_server_state_e handle_server_ping(pcp_server_t *s) {
    pcp_flow_t *msg = NULL;
    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);

    while ((msg = get_ping_msg(s)) != NULL) {
#ifndef PCP_DISABLE_NATPMP
        if (s->pcp_version == 0 && !(msg = create_natpmp_ann_msg(s))) {
            pcp_gettime(&s->next_timeout);
            return pss_set_not_working;
        }
#endif
        msg->retry_count = 0;

        PCP_LOG(PCP_LOGLVL_INFO, "Pinging %s %s (version %d)",
                pcp_server_kind(s), s->pcp_server_paddr, s->pcp_version);

        if (handle_flow_event(msg, fev_send, NULL) != pfs_failed) {
            s->next_timeout = msg->timeout;

            PCP_LOG_END(PCP_LOGLVL_DEBUG);
            return pss_wait_ping_resp;
        }
#ifndef PCP_DISABLE_NATPMP
        if (has_natpmp_announce_probe(s)) {
            pcp_gettime(&s->next_timeout);
            return pss_set_not_working;
        }
#endif
    }
    s->next_timeout.tv_sec = 0;
    s->next_timeout.tv_usec = 0;
    return pss_ping;
}

static pcp_server_state_e handle_wait_ping_resp_timeout(pcp_server_t *s) {
#ifndef PCP_DISABLE_NATPMP
    if (has_natpmp_announce_probe(s)) {
        struct timeval now;

        // Adding a queued flow can wake the server before the probe is due.
        pcp_gettime(&now);
        if (timeval_comp(&now, &s->ping_flow_msg->timeout) < 0) {
            s->next_timeout = s->ping_flow_msg->timeout;
            return pss_wait_ping_resp;
        }
    }
#endif
    // the ping's own retransmission gives up, in give_up_resending()
    if (!s->ping_flow_msg) {
        pcp_gettime(&s->next_timeout);
        return pss_ping;
    }

    if (handle_flow_event(s->ping_flow_msg, fev_flow_timedout, NULL) ==
        pfs_failed) {
        pcp_gettime(&s->next_timeout);
        return pss_set_not_working;
    }

    if (s->ping_flow_msg) {
        s->next_timeout = s->ping_flow_msg->timeout;
    } else {
        s->next_timeout.tv_sec = 0;
        s->next_timeout.tv_usec = 0;
        return pss_ping;
    }
    return pss_wait_ping_resp;
}

static pcp_server_state_e handle_wait_ping_resp_recv(pcp_server_t *s) {
    pcp_server_state_e res;

#ifndef PCP_DISABLE_NATPMP
    if (has_natpmp_announce_probe(s)) {
        pcp_recv_msg_t *msg = &s->ctx->msg;
        pcp_flow_t *probe = s->ping_flow_msg;

        if (msg->recv_version != 0 ||
            msg->kd.operation != NATPMP_OPCODE_ANNOUNCE ||
            (msg->recv_result == PCP_RES_SUCCESS &&
             (msg->pcp_msg_len != sizeof(nat_pmp_announce_resp_t) ||
              S6_ADDR32(&msg->assigned_ext_ip)[3] == 0))) {
            return pss_wait_ping_resp;
        }
        server_process_rcvd_pcp_msg(s, msg);
        if (msg->recv_result == PCP_RES_NETWORK_FAILURE ||
            msg->recv_result == PCP_RES_NO_RESOURCES) {
            s->next_timeout = probe->timeout;
            return pss_wait_ping_resp;
        }
        pcp_gettime(&s->next_timeout);
        if (msg->recv_result != PCP_RES_SUCCESS) {
            set_flows_result(s, msg->recv_result);
            return pss_set_not_working;
        }
        s->epoch = msg->recv_epoch;
        s->cepoch = msg->received_time;
        pcp_delete_flow_intern(probe);
        return pss_send_all_msgs;
    }
#endif

    res = handle_wait_io_receive_msg(s);
    switch (res) {
    case pss_wait_io_calc_nearest_timeout:
        res = pss_send_all_msgs;
        break;
    case pss_wait_io:
        res = pss_wait_ping_resp;
        break;
    default:
        break;
    }
    return res;
}

// gives a flow of the server in `data` the server's nonce, under which
// PCP v1 and NAT-PMP answers, which carry none, are looked up
static int use_server_nonce_iter(pcp_flow_t *f, void *data) {
    pcp_server_t *s = (pcp_server_t *)data;

    if ((f->pcp_server_indx == s->index) &&
        (memcmp(&f->kd.nonce, &s->nonce, sizeof(s->nonce)) != 0)) {
        int was_filed = pcp_db_rem_flow(f) == PCP_ERR_SUCCESS;

        f->kd.nonce = s->nonce;
        if (was_filed) {
            pcp_db_add_flow(f);
        }
    }

    return 0;
}

static pcp_server_state_e handle_version_negotiation(pcp_server_t *s) {
    pcp_flow_t *ping_msg;

    if (s->next_version == s->pcp_version) {
        s->next_version--;
    }

    if (s->pcp_version == 0
#if PCP_MIN_SUPPORTED_VERSION > 0
        || (s->next_version < PCP_MIN_SUPPORTED_VERSION)
#endif
    ) {
        PCP_LOG(PCP_LOGLVL_WARN,
                "Version negotiation failed for server %s. "
                "Disabling sending messages to it.",
                s->pcp_server_paddr);
        set_flows_result(s, PCP_RES_UNSUPP_VERSION);

        return pss_set_not_working;
    }

    PCP_LOG(PCP_LOGLVL_INFO,
            "Version %d not supported by server %s. Trying version %d.",
            s->pcp_version, s->pcp_server_paddr, s->next_version);
    s->pcp_version = s->next_version;

    ping_msg = s->ping_flow_msg;

    if (s->pcp_version < 2) {
        pcp_db_foreach_flow(s->ctx, use_server_nonce_iter, s);
    }

#ifndef PCP_DISABLE_NATPMP
    if (s->pcp_version == 0) {
        if (ping_msg) {
            ping_msg->state = pfs_wait_for_server_init;
            ping_msg->timeout.tv_sec = 0;
            ping_msg->timeout.tv_usec = 0;
        }
        ping_msg = create_natpmp_ann_msg(s);
        if (!ping_msg) {
            pcp_gettime(&s->next_timeout);
            return pss_set_not_working;
        }
    }
#endif

    if (!ping_msg) {
        ping_msg = get_ping_msg(s);
        if (!ping_msg) {
            s->next_timeout.tv_sec = 0;
            s->next_timeout.tv_usec = 0;
            return pss_ping;
        }
    }

    ping_msg->retry_count = 0;
    ping_msg->resend_timeout = 0;

    handle_flow_event(ping_msg, fev_send, NULL);
    if (ping_msg->state == pfs_failed) {
        return pss_set_not_working;
    }

    s->next_timeout = ping_msg->timeout;

    return pss_wait_ping_resp;
}

/* The flow whose request was the ping has its reply, and a request it sent
 * on getting it is on its way: sending it again would only make a second
 * reply to the same request. */
static int send_all_iter(pcp_flow_t *f, void *data) {
    struct flow_iterator_data *d = (struct flow_iterator_data *)data;

    if (f == d->s->ping_flow_msg) {
        return 0;
    }
    return flow_send_event_iter(f, data);
}

static pcp_server_state_e handle_send_all_msgs(pcp_server_t *s) {
    struct flow_iterator_data d = {s, fev_server_initialized};

    pcp_db_foreach_flow(s->ctx, send_all_iter, &d);
    pcp_gettime(&s->next_timeout);

    return pss_wait_io_calc_nearest_timeout;
}

// Not for security: different clients of one server must not pick the same
// delay, and rand() is not seeded, so mix in what differs between processes.
static uint32_t random_below(const pcp_ctx_t *ctx, uint32_t bound) {
    struct timeval now;
    int local;
    uint64_t x;

    pcp_gettime(&now);
    x = (uint64_t)now.tv_sec * 1000003u + (uint64_t)now.tv_usec;
    x ^= (uint64_t)(uintptr_t)ctx << 17;
    x ^= (uint64_t)(uintptr_t)&local << 5;
    x ^= (uint64_t)rand() << 32;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (uint32_t)(x % bound);
}

static void resend_after_restart(pcp_server_t *s) {
    struct flow_iterator_data d = {s, fev_server_restarted};

    s->restart_pending = 0;
    pcp_db_foreach_flow(s->ctx, flow_send_event_iter, &d);
    s->restart_flow_msg = NULL;
}

/*
 * The server restarted. RFC 6887, 14.2.1: wait a random time between 0 and 5
 * seconds, so that the clients of one server do not all re-send at once, then
 * re-send every mapping made at that server. The wait ends in
 * handle_wait_io_timeout(). The flow whose reply showed the restart is not
 * sent again (see fhndl_send()), so keep restart_flow_msg until then.
 */
static pcp_server_state_e handle_server_restart(pcp_server_t *s) {
    uint32_t max_ms = MIN(s->ctx->restart_delay_max_ms, 5000u);
    struct timeval now;

    pcp_gettime(&now);
    if (s->restart_pending) {
        // already waiting; a second sign of the same restart changes nothing
        s->next_timeout = s->restart_resend_at;
        return pss_wait_io;
    }

    if (max_ms == 0) {
        resend_after_restart(s);
        s->next_timeout = now;
        return pss_wait_io_calc_nearest_timeout;
    }

    {
        uint32_t delay_ms = random_below(s->ctx, max_ms + 1);

        s->restart_resend_at = now;
        s->restart_resend_at.tv_sec += delay_ms / 1000;
        s->restart_resend_at.tv_usec += (delay_ms % 1000) * 1000;
        timeval_align(&s->restart_resend_at);
        s->restart_pending = 1;
        PCP_LOG(PCP_LOGLVL_INFO,
                "%s %s restarted, re-sending mappings in %u ms",
                pcp_server_kind(s), s->pcp_server_paddr, (unsigned)delay_ms);
    }
    s->next_timeout = s->restart_resend_at;
    return pss_wait_io;
}

static pcp_server_state_e handle_wait_io_receive_msg(pcp_server_t *s) {
    pcp_recv_msg_t *msg = &s->ctx->msg;
    pcp_flow_t *f;

    PCP_LOG(PCP_LOGLVL_INFO,
            "Received packet from %s %s (version %u), size %d, "
            "result_code %d, epoch %d",
            pcp_server_kind(s), s->pcp_server_paddr, msg->recv_version,
            msg->pcp_msg_len, msg->recv_result, msg->recv_epoch);

    switch (msg->recv_result) {
    case PCP_RES_UNSUPP_VERSION:
        PCP_LOG(PCP_LOGLVL_DEBUG,
                "PCP server %s returned "
                "result_code=Unsupported version",
                s->pcp_server_paddr);
        pcp_gettime(&s->next_timeout);
        s->next_version = msg->recv_version;
        return pss_version_negotiation;
    case PCP_RES_ADDRESS_MISMATCH:
        PCP_LOG(PCP_LOGLVL_WARN,
                "There is PCP-unaware NAT present "
                "between client and PCP server %s. "
                "Sending of PCP messages was disabled.",
                s->pcp_server_paddr);
        pcp_gettime(&s->next_timeout);
        return pss_set_not_working;
    }

    f = server_process_rcvd_pcp_msg(s, msg);

    if (compare_epochs(msg, s)) {
        pcp_gettime(&s->next_timeout);
        s->restart_flow_msg = f;

        return pss_server_restart;
    }

    pcp_gettime(&s->next_timeout);

    return pss_wait_io_calc_nearest_timeout;
}

struct earliest_timeout_data {
    pcp_server_t *s;
    struct timeval earliest; // 0: none of the server's flows has a timeout
};

static int earliest_timeout_iter(pcp_flow_t *f, void *data) {
    struct earliest_timeout_data *d = (struct earliest_timeout_data *)data;

    if (f->pcp_server_indx != d->s->index ||
        (f->timeout.tv_sec == 0 && f->timeout.tv_usec == 0)) {
        return 0;
    }
    if ((d->earliest.tv_sec == 0 && d->earliest.tv_usec == 0) ||
        timeval_comp(&f->timeout, &d->earliest) < 0) {
        d->earliest = f->timeout;
    }
    return 0;
}

// Asks the server for its epoch, which its answer carries: an ANNOUNCE, or
// for NAT-PMP the external address request. Its reply goes through the
// restart check like any other.
static void send_epoch_check(pcp_server_t *s) {
    struct flow_key_data kd;

    // the server's current source address, which may have changed
    memset(&kd, 0, sizeof(kd));
    memcpy(&kd.src_ip, s->src_ip, sizeof(kd.src_ip));
    memcpy(&kd.pcp_server_ip, s->pcp_ip, sizeof(kd.pcp_server_ip));
    memcpy(&kd.nonce, &s->nonce, sizeof(kd.nonce));
    kd.operation = PCP_OPCODE_ANNOUNCE;
    if (!s->epoch_check_msg) {
        // not in the flow database: it is the server's, not a mapping
        s->epoch_check_msg = pcp_create_flow(s, &kd);
        if (!s->epoch_check_msg) {
            return;
        }
    }
    s->epoch_check_msg->kd = kd;
    pcp_flow_clear_msg_buf(s->epoch_check_msg);
    PCP_LOG(PCP_LOGLVL_INFO, "Asking server %s for its epoch",
            s->pcp_server_paddr);
    pcp_flow_send_msg(s->epoch_check_msg, s);
}

// Plans an epoch check when nothing of the server's flows is due for more
// than PCP_EPOCH_CHECK_AFTER_S, and wakes for one already planned.
static void plan_epoch_check(pcp_server_t *s) {
    struct earliest_timeout_data d = {s, {0, 0}};
    struct timeval now;

    pcp_db_foreach_flow(s->ctx, earliest_timeout_iter, &d);
    if (d.earliest.tv_sec == 0 && d.earliest.tv_usec == 0) {
        // nothing kept with the server to lose in a restart
        s->epoch_check_at.tv_sec = 0;
        s->epoch_check_at.tv_usec = 0;
        return;
    }
    pcp_gettime(&now);
    if (s->epoch_check_at.tv_sec == 0 && s->epoch_check_at.tv_usec == 0) {
        uint32_t ms;

        if (d.earliest.tv_sec - now.tv_sec <= PCP_EPOCH_CHECK_AFTER_S) {
            return;
        }
        // PCP_EPOCH_CHECK_S, give or take 20 %
        ms = PCP_EPOCH_CHECK_S * 800 +
             random_below(s->ctx, PCP_EPOCH_CHECK_S * 400 + 1);
        s->epoch_check_at = now;
        s->epoch_check_at.tv_sec += ms / 1000;
        s->epoch_check_at.tv_usec += (ms % 1000) * 1000;
        timeval_align(&s->epoch_check_at);
    }
    if ((s->next_timeout.tv_sec == 0 && s->next_timeout.tv_usec == 0) ||
        timeval_comp(&s->epoch_check_at, &s->next_timeout) < 0) {
        s->next_timeout = s->epoch_check_at;
    }
}

static pcp_server_state_e handle_wait_io_timeout(pcp_server_t *s) {
    struct timeval ctv;

    pcp_gettime(&ctv);
    if (s->restart_pending && timeval_comp(&s->restart_resend_at, &ctv) <= 0) {
        resend_after_restart(s);
    }
    if ((s->epoch_check_at.tv_sec != 0 || s->epoch_check_at.tv_usec != 0) &&
        timeval_comp(&s->epoch_check_at, &ctv) <= 0) {
        s->epoch_check_at.tv_sec = 0;
        s->epoch_check_at.tv_usec = 0;
        send_epoch_check(s);
    }

    s->next_timeout.tv_sec = 0;
    s->next_timeout.tv_usec = 0;

    pcp_db_foreach_flow(s->ctx, check_flow_timeout, &s->next_timeout);

    if ((s->next_timeout.tv_sec != 0) || (s->next_timeout.tv_usec != 0)) {
        pcp_gettime(&ctv);
        s->next_timeout.tv_sec += ctv.tv_sec;
        s->next_timeout.tv_usec += ctv.tv_usec;
        timeval_align(&s->next_timeout);
    }

    // the wait before re-sending after a restart is also a wake-up time
    if (s->restart_pending &&
        ((s->next_timeout.tv_sec == 0 && s->next_timeout.tv_usec == 0) ||
         timeval_comp(&s->restart_resend_at, &s->next_timeout) < 0)) {
        s->next_timeout = s->restart_resend_at;
    }

    plan_epoch_check(s);

    return pss_wait_io;
}

static pcp_server_state_e handle_server_set_not_working(pcp_server_t *s) {
    struct flow_iterator_data d = {s, fev_failed};

    PCP_LOG(PCP_LOGLVL_DEBUG, "Entered function %s", __FUNCTION__);
    PCP_LOG(PCP_LOGLVL_WARN,
            "%s %s failed to respond. "
            "Disabling sending of messages to it for %d minutes.",
            pcp_server_kind(s), s->pcp_server_paddr,
            PCP_SERVER_DISCOVERY_RETRY_DELAY / 60);

    pcp_db_foreach_flow(s->ctx, flow_send_event_iter, &d);
    // a server found working again plans its own
    s->epoch_check_at.tv_sec = 0;
    s->epoch_check_at.tv_usec = 0;

    pcp_gettime(&s->next_timeout);
    s->next_timeout.tv_sec += PCP_SERVER_DISCOVERY_RETRY_DELAY;

    return pss_not_working;
}

static pcp_server_state_e handle_server_not_working(pcp_server_t *s) {
    struct timeval ctv;

    pcp_gettime(&ctv);
    if (timeval_comp(&ctv, &s->next_timeout) < 0) {
        pcp_recv_msg_t *msg = &s->ctx->msg;
        pcp_flow_t *f;

#ifndef PCP_DISABLE_NATPMP
        if (has_natpmp_announce_probe(s)) {
            return pss_not_working;
        }
#endif
        PCP_LOG(PCP_LOGLVL_INFO,
                "Received packet from %s %s (version %u), size %d, "
                "result_code %d, epoch %d",
                pcp_server_kind(s), s->pcp_server_paddr, msg->recv_version,
                msg->pcp_msg_len, msg->recv_result, msg->recv_epoch);

        switch (msg->recv_result) {
        case PCP_RES_UNSUPP_VERSION:
            return pss_not_working;
        case PCP_RES_ADDRESS_MISMATCH:
            return pss_not_working;
        }

        f = server_process_rcvd_pcp_msg(s, msg);

        s->epoch = msg->recv_epoch;
        s->cepoch = msg->received_time;
        pcp_gettime(&s->next_timeout);
        s->restart_flow_msg = f;

        return pss_server_restart;
    }

    s->next_timeout = ctv;

    return pss_server_reping;
}

static pcp_server_state_e handle_server_reping(pcp_server_t *s) {
    PCP_LOG(PCP_LOGLVL_INFO, "Trying to ping %s %s again. ", pcp_server_kind(s),
            s->pcp_server_paddr);

#ifndef PCP_DISABLE_NATPMP
    if (has_natpmp_announce_probe(s)) {
        pcp_delete_flow_intern(s->ping_flow_msg);
    }
#endif
    s->pcp_version = PCP_MAX_SUPPORTED_VERSION;
    pcp_gettime(&s->next_timeout);

    return pss_ping;
}

static pcp_server_state_e pcp_terminate_server(pcp_server_t *s) {
    s->next_timeout.tv_sec = 0;
    s->next_timeout.tv_usec = 0;

    PCP_LOG(PCP_LOGLVL_INFO, "%s %s terminated. ", pcp_server_kind(s),
            s->pcp_server_paddr);

    return pss_allocated;
}

static pcp_server_state_e ignore_events(pcp_server_t *s) {
    s->next_timeout.tv_sec = 0;
    s->next_timeout.tv_usec = 0;

    return s->server_state;
}

// LCOV_EXCL_START
static pcp_server_state_e log_unexepected_state_event(pcp_server_t *s) {
    PCP_LOG(PCP_LOGLVL_PERR,
            "Event happened in the state %d on PCP server %s"
            " and there is no event handler defined.",
            s->server_state, s->pcp_server_paddr);

    pcp_gettime(&s->next_timeout);
    return pss_set_not_working;
}
// LCOV_EXCL_STOP
////////////////////////////////////////////////////////////////////////////////
//                  Server State Machine definition

typedef pcp_server_state_e (*handle_server_state_event)(pcp_server_t *s);

typedef struct pcp_server_state_machine {
    pcp_server_state_e state;
    pcp_event_e event;
    handle_server_state_event handler;
} pcp_server_state_machine_t;

pcp_server_state_machine_t server_sm[] = {
    {pss_any, pcpe_terminate, pcp_terminate_server},
    // -> allocated
    {pss_ping, pcpe_any, handle_server_ping},
    // -> wait_ping_resp | set_not_working
    {pss_wait_ping_resp, pcpe_timeout, handle_wait_ping_resp_timeout},
    // -> wait_ping_resp | set_not_working
    {pss_wait_ping_resp, pcpe_io_event, handle_wait_ping_resp_recv},
    // -> wait ping_resp | pss_send_waiting_msgs | set_not_working | version_neg
    {pss_version_negotiation, pcpe_any, handle_version_negotiation},
    // -> wait ping_resp | set_not_working
    {pss_send_all_msgs, pcpe_any, handle_send_all_msgs},
    // -> wait_io
    {pss_wait_io, pcpe_io_event, handle_wait_io_receive_msg},
    // -> wait_io_calc_nearest_timeout | server_restart |version_negotiation |
    // set_not_working
    {pss_wait_io, pcpe_timeout, handle_wait_io_timeout},
    // -> wait_io | server_restart
    {pss_wait_io_calc_nearest_timeout, pcpe_any, handle_wait_io_timeout},
    // -> wait_io
    {pss_server_restart, pcpe_any, handle_server_restart},
    // -> wait_io
    {pss_server_reping, pcpe_any, handle_server_reping},
    // -> ping
    {pss_set_not_working, pcpe_any, handle_server_set_not_working},
    // -> not_working
    {pss_not_working, pcpe_any, handle_server_not_working},
    // -> reping
    {pss_allocated, pcpe_any, ignore_events},
    {pss_any, pcpe_any, log_unexepected_state_event}
    // -> last_state
};

#define SERVER_STATE_MACHINE_COUNT (sizeof(server_sm) / sizeof(*server_sm))

pcp_errno run_server_state_machine(pcp_server_t *s, pcp_event_e event) {
    unsigned i;

    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);
    if (!s) {
        return PCP_ERR_BAD_ARGS;
    }

    for (i = 0; i < SERVER_STATE_MACHINE_COUNT; ++i) {
        pcp_server_state_machine_t *state_def = server_sm + i;
        if ((state_def->state == s->server_state) ||
            (state_def->state == pss_any)) {
            if ((state_def->event == pcpe_any) || (state_def->event == event)) {
                PCP_LOG_DEBUG("Executing server state handler %s\n    server "
                              "\t: %s (index %d)\n"
                              "    state\t: %s\n"
                              "    event\t: %s",
                              dbg_get_func_name(state_def->handler),
                              s->pcp_server_paddr, s->index,
                              dbg_get_sstate_name(s->server_state),
                              dbg_get_sevent_name(event));

                s->server_state = state_def->handler(s);

                PCP_LOG_DEBUG("Return from server state handler's %s \n    "
                              "result state: %s",
                              dbg_get_func_name(state_def->handler),
                              dbg_get_sstate_name(s->server_state));

                break;
            }
        }
    }
    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return PCP_ERR_SUCCESS;
}

struct hserver_iter_data {
    struct timeval *res_timeout;
    pcp_event_e ev;
};

static int hserver_iter(pcp_server_t *s, void *data) {
    pcp_event_e ev = ((struct hserver_iter_data *)data)->ev;
    struct timeval *res_timeout =
        ((struct hserver_iter_data *)data)->res_timeout;
    struct timeval ctv;

    PCP_LOG_BEGIN(PCP_LOGLVL_DEBUG);
    if ((s == NULL) || (s->server_state == pss_unitialized) || (data == NULL)) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return 0;
    }

    if (ev != pcpe_timeout)
        run_server_state_machine(s, ev);

    while (1) {
        pcp_gettime(&ctv);
        if (((s->next_timeout.tv_sec == 0) && (s->next_timeout.tv_usec == 0)) ||
            (!timeval_subtract(&ctv, &s->next_timeout, &ctv))) {
            break;
        }
        run_server_state_machine(s, pcpe_timeout);
    }

    if ((!res_timeout) ||
        ((s->next_timeout.tv_sec == 0) && (s->next_timeout.tv_usec == 0))) {
        PCP_LOG_END(PCP_LOGLVL_DEBUG);
        return 0;
    }

    if ((res_timeout->tv_sec == 0) && (res_timeout->tv_usec == 0)) {

        *res_timeout = ctv;

    } else if (timeval_comp(&ctv, res_timeout) < 0) {

        *res_timeout = ctv;
    }

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return 0;
}

////////////////////////////////////////////////////////////////////////////////
//                       Exported functions

int pcp_pulse(pcp_ctx_t *ctx, struct timeval *next_timeout) {
    pcp_recv_msg_t *msg;
    struct timeval tmp_timeout = {0, 0};

    if (!ctx) {
        return PCP_ERR_BAD_ARGS;
    }

    msg = &ctx->msg;

    if (!next_timeout) {
        next_timeout = &tmp_timeout;
    }

    memset(msg, 1, sizeof(*msg));

    if (read_msg(ctx, msg) == PCP_ERR_SUCCESS) {
        struct in6_addr ip6;
        uint16_t port;
        uint32_t scope_id;
        pcp_server_t *s;
        struct hserver_iter_data param = {NULL, pcpe_io_event};
        struct timeval now;

        pcp_gettime(&now);
        msg->received_time = now.tv_sec;

        if (!validate_pcp_msg(msg)) {
            PCP_LOG(PCP_LOGLVL_PERR, "%s", "Invalid PCP msg");
            goto process_timeouts;
        }

        if ((parse_response(msg)) != PCP_ERR_SUCCESS) {
            PCP_LOG(PCP_LOGLVL_PERR, "%s", "Cannot parse PCP msg");
            goto process_timeouts;
        }

        pcp_fill_in6_addr(&ip6, &port, &scope_id,
                          (struct sockaddr *)&msg->rcvd_from_addr);
        PCP_LOG(PCP_LOGLVL_DEBUG, "SCOPE_ID: %u", scope_id);
        s = get_pcp_server_by_ip(ctx, &ip6, scope_id);
        if (!s) {
            char addr[INET6_ADDRSTRLEN];

            PCP_LOG(PCP_LOGLVL_WARN,
                    "Dropping a datagram from %s, which is no server's "
                    "address.",
                    inet_ntop(AF_INET6, &ip6, addr, sizeof(addr)));
        } else if (port != s->pcp_port) {
            // RFC 6887 section 8.3: the source port must be the server's too
            PCP_LOG(PCP_LOGLVL_WARN,
                    "Dropping a datagram from server %s's address but port "
                    "%hu.",
                    s->pcp_server_paddr, ntohs(port));
            s = NULL;
        }

        if (s) {
            PCP_LOG(PCP_LOGLVL_DEBUG, "Found server: %s", s->pcp_server_paddr);
            s->last_response = msg->received_time;
            msg->pcp_server_indx = s->index;
            memcpy(&msg->kd.pcp_server_ip, s->pcp_ip, sizeof(struct in6_addr));
            pcp_fill_in6_addr(&msg->kd.src_ip, NULL, &msg->kd.scope_id,
                              (struct sockaddr *)&msg->rcvd_to_addr);
            if (IPV6_IS_ADDR_ANY(&msg->kd.src_ip)) {
                memcpy(&msg->kd.src_ip, s->src_ip, sizeof(struct in6_addr));
                // a global source keeps no scope, as in its flow's key
                msg->kd.scope_id =
                    IN6_IS_ADDR_LINKLOCAL(&msg->kd.src_ip) ? scope_id : 0;
            }
            if (msg->recv_version < 2) {
                memcpy(&msg->kd.nonce, &s->nonce, sizeof(struct pcp_nonce));
            }

            // process pcpe_io_event for server
            hserver_iter(s, &param);
        }
    }

process_timeouts : {
    struct hserver_iter_data param = {next_timeout, pcpe_timeout};
    pcp_db_foreach_server(ctx, hserver_iter, &param);
}

#ifdef PCP_ANNOUNCE_LISTENER
    {
        // a caller selects on pcp_get_socket() only, which is not told of an
        // announcement to the server's own socket: have it come back for them
        size_t i;

        for (i = 0; i < ctx->pcp_db.pcp_servers_length; i++) {
            if (ctx->pcp_db.pcp_servers[i].announce_listening) {
                if (next_timeout->tv_sec >= PCP_ANNOUNCE_POLL_S ||
                    (next_timeout->tv_sec == 0 && next_timeout->tv_usec == 0)) {
                    next_timeout->tv_sec = PCP_ANNOUNCE_POLL_S;
                    next_timeout->tv_usec = 0;
                }
                break;
            }
        }
    }
#endif

    PCP_LOG_END(PCP_LOGLVL_DEBUG);
    return (next_timeout->tv_sec * 1000) + (next_timeout->tv_usec / 1000);
}

void pcp_flow_updated(pcp_flow_t *f) {
    struct timeval curtime;
    pcp_server_t *s;

    if (!f)
        return;

    pcp_gettime(&curtime);
    s = get_pcp_server(f->ctx, f->pcp_server_indx);
    if (s) {
        s->next_timeout = curtime;
    }
    pcp_flow_clear_msg_buf(f);
    f->timeout = curtime;
    if ((f->state != pfs_wait_for_server_init) && (f->state != pfs_idle) &&
        (f->state != pfs_failed)) {
        f->state = pfs_send;
    }
}

void pcp_set_flow_change_cb(pcp_ctx_t *ctx, pcp_flow_change_notify cb_fun,
                            void *cb_arg) {
    if (ctx) {
        ctx->flow_change_cb_fun = cb_fun;
        ctx->flow_change_cb_arg = cb_arg;
    }
}

static void flow_change_notify(pcp_flow_t *flow, pcp_fstate_e state) {
    struct sockaddr_storage src_addr, ext_addr;
    pcp_ctx_t *ctx = flow->ctx;

    if (flow->kd.operation == PCP_OPCODE_ANNOUNCE) {
        return;
    }

    PCP_LOG_DEBUG("Flow's %d state changed to: %s", flow->key_bucket,
                  dbg_get_fstate_name(state));

    if (ctx->flow_change_cb_fun) {
        pcp_fill_sockaddr((struct sockaddr *)&src_addr, &flow->kd.src_ip,
                          flow->kd.map_peer.src_port, 0, flow->kd.scope_id);
        if (state == pcp_state_succeeded) {
            pcp_fill_sockaddr((struct sockaddr *)&ext_addr,
                              &flow->map_peer.ext_ip, flow->map_peer.ext_port,
                              0, 0 /* scope_id */);
        } else {
            memset(&ext_addr, 0, sizeof(ext_addr));
            ext_addr.ss_family = AF_INET;
        }
        ctx->flow_change_cb_fun(flow, (struct sockaddr *)&src_addr,
                                (struct sockaddr *)&ext_addr, state,
                                ctx->flow_change_cb_arg);
    }
}

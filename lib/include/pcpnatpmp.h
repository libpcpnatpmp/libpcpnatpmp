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

#ifndef PCP_H
#define PCP_H

#ifdef WIN32
#include <winsock2.h>

#include <in6addr.h>

#include <ws2tcpip.h>

#include <time.h>
#if !defined ssize_t && defined _MSC_VER
typedef int ssize_t;
#endif
#else // WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#endif

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef PCP_SOCKET_IS_VOIDPTR
#define PCP_SOCKET void *
#else // PCP_SOCKET_IS_VOIDPTR
#ifdef WIN32
#define PCP_SOCKET SOCKET
#else // WIN32
#define PCP_SOCKET int
#endif // WIN32
#endif // PCP_SOCKET_IS_VOIDPTR

#ifdef PCP_EXPERIMENTAL
typedef struct pcp_userid_option *pcp_userid_option_p;
typedef struct pcp_deviceid_option *pcp_deviceid_option_p;
typedef struct pcp_location_option *pcp_location_option_p;
#endif // PCP_EXPERIMENTAL

typedef enum {
    PCP_ERR_SUCCESS = 0,
    PCP_ERR_MAX_SIZE = -1,
    PCP_ERR_OPT_ALREADY_PRESENT = -2,
    PCP_ERR_BAD_AFINET = -3,
    PCP_ERR_SEND_FAILED = -4,
    PCP_ERR_RECV_FAILED = -5,
    PCP_ERR_UNSUP_VERSION = -6,
    PCP_ERR_NO_MEM = -7,
    PCP_ERR_BAD_ARGS = -8,
    PCP_ERR_UNKNOWN = -9,
    PCP_ERR_SHORT_LIFETIME_ERR = -10,
    PCP_ERR_TIMEOUT = -11,
    PCP_ERR_NOT_FOUND = -12,
    PCP_ERR_WOULDBLOCK = -13,
    PCP_ERR_ADDRINUSE = -14
} pcp_errno;

/* DEBUG levels */
typedef enum {
    PCP_LOGLVL_NONE = 0,
    PCP_LOGLVL_ERR = 1,
    PCP_LOGLVL_WARN = 2,
    PCP_LOGLVL_INFO = 3,
    PCP_LOGLVL_PERR = 4,
    PCP_LOGLVL_DEBUG = 5
} pcp_loglvl_e;

typedef void (*external_logger)(pcp_loglvl_e, const char *);

void pcp_set_loggerfn(external_logger ext_log);

/*
 * Sets the clock the library reads for its timeouts, retransmissions and
 * lifetimes in place of gettimeofday(), so that a test can move time on
 * without waiting. Like the logger, it is one for the whole process. NULL,
 * the default, is the system clock.
 *
 * The times in pcp_flow_info_t (recv_lifetime_end, server_last_response)
 * are in this clock's time too. Log timestamps and the timeout of
 * pcp_wait(), which sleeps in real time, keep the system clock.
 */
typedef void (*pcp_clock_fn)(struct timeval *now);

void pcp_set_clock_fn(pcp_clock_fn clock_fn);

// runtime level of logging
extern pcp_loglvl_e pcp_log_level;

typedef struct pcp_flow_s pcp_flow_t;
typedef struct pcp_ctx_s pcp_ctx_t;

typedef struct pcp_socket_vt_s {
    PCP_SOCKET (*sock_create)(int domain, int type, int protocol);
    ssize_t (*sock_recvfrom)(PCP_SOCKET sockfd, void *buf, size_t len,
                             int flags, struct sockaddr *src_addr,
                             socklen_t *addrlen, struct sockaddr_in6 *dst_addr);
    ssize_t (*sock_sendto)(PCP_SOCKET sockfd, const void *buf, size_t len,
                           int flags, const struct sockaddr_in6 *src_addr,
                           struct sockaddr *dest_addr, socklen_t addrlen);
    int (*sock_close)(PCP_SOCKET sockfd);
} pcp_socket_vt_t;

/*
 * Initialize library, optionally initiate auto-discovery of PCP servers
 *    autodiscovery  - enable/disable auto-discovery of PCP servers
 *    socket_vt      - optional - virt. table to override default socket
 * functions. Pointer has to be valid until pcp_terminate is called. Pass NULL
 * to use default socket functions return value   - pcp context used in other
 * functions.
 */
#define ENABLE_AUTODISCOVERY 1
#define DISABLE_AUTODISCOVERY 0
pcp_ctx_t *pcp_init(uint8_t autodiscovery, pcp_socket_vt_t *socket_vt);

// returns internal pcp server ID, or a negative pcp_errno:
// PCP_ERR_UNSUP_VERSION for a version above PCP_MAX_SUPPORTED_VERSION, or
// for version 0 (NAT-PMP, IPv4 only) with an IPv6 address
int pcp_add_server(pcp_ctx_t *ctx, struct sockaddr *pcp_server,
                   uint8_t pcp_version);

/*
 * Sets the version of every server added so far, as pcp_add_server() sets
 * it for one: 0 is NAT-PMP, and leaves IPv6 servers as they are. pcp_init()
 * with ENABLE_AUTODISCOVERY adds the default gateways as
 * PCP_MAX_SUPPORTED_VERSION servers; call this after it, before creating flows,
 * to start them at another version. Returns PCP_ERR_SUCCESS, PCP_ERR_BAD_ARGS
 * for a NULL ctx, or PCP_ERR_UNSUP_VERSION above PCP_MAX_SUPPORTED_VERSION.
 */
pcp_errno pcp_set_server_version(pcp_ctx_t *ctx, uint8_t pcp_version);

/*
 * Close socket fds and clean up all settings, frees all library buffers
 *      close_flows - signal end of flows to PCP servers
 */
void pcp_terminate(pcp_ctx_t *ctx, int close_flows);

////////////////////////////////////////////////////////////////////////////////
//                          Flow API

/*
 * Creates new PCP message from parameters parsed to this function:
 *  src_addr    source IP/port
 *  dst_addr    destination IP/port - optional; makes the flow a PEER, which
 *              needs a non-zero protocol and source and destination ports
 *  ext_addr    sugg. ext. IP/port  - optional
 *  protocol    protocol associated with flow; 0 maps all protocols, and
 *              then needs source port 0 (all ports)
 *  lifetime    time in seconds how long should mapping last
 *  userdata    pointer to user data associated with a new flow
 *
 *  return value
 *  pcp_flow_t *used in other functions to reference this flow, or NULL on
 *  invalid arguments.
 */
pcp_flow_t *pcp_new_flow(pcp_ctx_t *ctx, struct sockaddr *src_addr,
                         struct sockaddr *dst_addr, struct sockaddr *ext_addr,
                         uint8_t protocol, uint32_t lifetime, void *userdata);

/**
 * Sets PCP nonce for all server-specific flow instances belonging to @flow.
 * Useful for renewing an existing mapping using a known nonce value.
 * Instances whose servers speak PCP version 1 or NAT-PMP, which have no nonce,
 * keep the server's nonce.
 *
 * @return 0 on success, 1 on failure.
 */
int pcp_flow_set_nonce(pcp_flow_t *flow, const uint32_t nonce_words_be[3]);

void pcp_flow_set_lifetime(pcp_flow_t *f, uint32_t lifetime);

/*
 * Store pointer to application's user data associated with a flow. Pointer can
 * be read by function pcp_flow_get_user_data. Arguments:
 *  f           flow - to which store application's user data.
 *  userdata    pointer to user data to be stored along a flow
 */
void pcp_flow_set_user_data(pcp_flow_t *f, void *userdata);

/*
 * Get a pointer to application's user data associated with the flow, previously
 * stored by pcp_flow_set_user_data, or pcp_new_flow. Arguments:
 *  f           flow - to which store application's user data.
 *
 *  return
 *  void *      pointer to user data to be stored along a flow
 */
void *pcp_flow_get_user_data(pcp_flow_t *f);

/*
 * Set 3rd party option to the existing message flow info. Valid only for a
 * MAP or PEER flow, with an AF_INET or AF_INET6 address other than the flow's
 * source address; otherwise returns PCP_ERR_BAD_ARGS and leaves the flow
 * unchanged. A flow a NAT-PMP gateway has mapped cannot carry it: the call
 * returns PCP_ERR_UNSUP_VERSION and leaves the flow unchanged.
 */
pcp_errno pcp_flow_set_3rd_party_opt(pcp_flow_t *f,
                                     struct sockaddr *thirdp_addr);

#ifdef PCP_FLOW_PRIORITY
/*
 * Set PCP's flow priority option to the flow, causing a router to start
 * altering IP packets' DSCP field to dscp_up in up direction and to dscp_down
 * for down direction.
 */
void pcp_flow_set_flowp(pcp_flow_t *f, uint8_t dscp_up, uint8_t dscp_down);
#endif

#ifdef PCP_EXPERIMENTAL
/*
 * Append metadata option to the existing flow f
 * if exists md with given id then replace with new value
 * if value is NULL then remove metadata with this id
 */
void pcp_flow_add_md(pcp_flow_t *f, uint32_t md_id, void *value,
                     size_t val_len);

int pcp_flow_set_userid(pcp_flow_t *f, pcp_userid_option_p userid);
int pcp_flow_set_deviceid(pcp_flow_t *f, pcp_deviceid_option_p dev);
int pcp_flow_set_location(pcp_flow_t *f, pcp_location_option_p loc);
#endif

/*
 * The default of the most FILTER options a flow keeps;
 * pcp_set_max_filter_opts() changes it at run time. A PCP message has room for
 * about 40 of them, so more go out in several requests (see
 * pcp_flow_set_filter_opt()).
 */
#define PCP_MAX_FILTER_OPTIONS 500

/*
 * Set the most FILTER options each flow of ctx keeps, 1 to 65535 (default
 * PCP_MAX_FILTER_OPTIONS). A flow that already has more keeps them, but
 * pcp_flow_set_filter_opt() adds no filter to it until it has fewer. Returns
 * PCP_ERR_SUCCESS, or PCP_ERR_BAD_ARGS for a NULL ctx or 0 (ctx unchanged).
 */
int pcp_set_max_filter_opts(pcp_ctx_t *ctx, uint16_t max);

/*
 * How pcp_flow_set_filter_opt() adds a FILTER option to a flow:
 * PCP_FILTER_MODE_MULTI (the default): each call adds a filter (up to
 *   pcp_set_max_filter_opts(); a filter already there is not added again), as
 *   RFC 6887 section 13.3 allows.
 * PCP_FILTER_MODE_ONE: a flow has one FILTER option, each call replaces it.
 *   Switching to it keeps the last filter in the list; a filter added again
 *   keeps its place.
 * A server adds the filters of each request to the ones it has. When a filter
 * is removed (replaced, dropped by a mode switch, or cleared), the next
 * requests start with a FILTER option with prefix length 0, which removes the
 * server's filters, until the server accepts one of them; the filters the
 * flow still has are sent again after it.
 */
typedef enum {
    PCP_FILTER_MODE_MULTI = 0,
    PCP_FILTER_MODE_ONE = 1
} pcp_filter_mode_e;

/*
 * Returns PCP_ERR_SUCCESS, or PCP_ERR_BAD_ARGS for a NULL flow or an invalid
 * mode (the flow is then unchanged).
 */
int pcp_flow_set_filter_mode(pcp_flow_t *f, pcp_filter_mode_e mode);

/*
 * Add a FILTER option to a MAP flow (see pcp_flow_set_filter_mode()): traffic
 * from filter_ip, filter_prefix bits significant, and the port of filter_ip
 * (0: every port). A mapping without a filter lets every peer in; each filter
 * restricts it to the peers it names, and filters add up.
 * filter_prefix 0 removes all filters like pcp_flow_clear_filter_opts(), for
 * any filter_ip, as RFC 6887 section 13.3 allows prefix 0 only for an IPv6
 * address. So no filter can permit every IPv6 peer; 2000::/3 covers every
 * global-unicast IPv6 peer without matching IPv4 ones.
 * For an IPv4 address (AF_INET, or AF_INET6 IPv4-mapped ::ffff:a.b.c.d) it is
 * 1 to 32, and is sent as 97 to 128; a value already in 96 to 128 is taken as
 * adjusted and sent unchanged, so 96 permits every IPv4 peer.
 * For any other IPv6 address it is 1 to 128.
 * Valid only for a MAP flow. Any other flow, an invalid prefix length, a NULL
 * filter_ip or an address family other than AF_INET/AF_INET6 is logged and
 * the call leaves the flow unchanged.
 * The filter is added to the flow and all its child flows (one per server), or
 * to none of them. Returns:
 *   PCP_ERR_SUCCESS  every flow has the filter (added, or already there), or
 *                    the filters were removed (prefix length 0)
 *   PCP_ERR_BAD_ARGS invalid flow (or not a MAP flow), address or prefix
 *                    length
 *   PCP_ERR_MAX_SIZE a flow already has the most filters it may keep (see
 *                    pcp_set_max_filter_opts())
 *   PCP_ERR_NO_MEM   no memory for the filter
 *   PCP_ERR_UNSUP_VERSION a NAT-PMP gateway has mapped the flow, which
 *                    cannot carry a filter
 * The server keeps the filters it accepted while the mapping lives, so a
 * request carries only the filters the server does not have yet, as many as
 * fit in a PCP message after the other options; the rest go out in the next
 * requests, one after the other. A renewal carries no FILTER option. All the
 * filters are sent again when the server restarts or the mapping is lost (the
 * renewal or the flow failed, or it expired while the client waited after an
 * error). A request that deletes the mapping (lifetime 0) carries no FILTER
 * option (RFC 6887 section 13.3).
 * A request that would leave the server without the flow's filters is not
 * sent, and the flow fails: when the other options leave no room for a FILTER
 * option. The option that removes the server's filters is written first, so
 * it always has room.
 * A server accepts a limited number of FILTER options per mapping (RFC 6887
 * section 13.3 counts each as a permitted "remote peer"), and answers a
 * request that would go over it with EXCESSIVE_REMOTE_PEERS; the flow then
 * sends one filter fewer, until the server accepts. The filters over that
 * limit are not sent; pcp_flow_get_info() reports the limit.
 */
pcp_errno pcp_flow_set_filter_opt(pcp_flow_t *f, struct sockaddr *filter_ip,
                                  uint8_t filter_prefix);

/*
 * Remove the filter options of the flow. If the server may have some, the
 * flow's next requests carry a FILTER option with prefix length 0, which
 * removes the filters on the server, until the server accepts one.
 */
void pcp_flow_clear_filter_opts(pcp_flow_t *f);

/*
 * Append prefer failure option. Valid only for a MAP flow with a suggested
 * external port; for any other flow, returns PCP_ERR_BAD_ARGS and leaves
 * the flow unchanged. A flow a NAT-PMP gateway has mapped cannot carry
 * it: the call returns PCP_ERR_UNSUP_VERSION and leaves the flow unchanged.
 */
pcp_errno pcp_flow_set_prefer_failure_opt(pcp_flow_t *f);

#ifdef PCP_SADSCP
/*
 * create new PCP message with SADSCP opcode. It's used to learn
 * correct DSCP values to get desired flow treatment by router.
 */
pcp_flow_t *pcp_learn_dscp(pcp_ctx_t *ctx, uint8_t delay_tol, uint8_t loss_tol,
                           uint8_t jitter_tol, char *app_name);
#endif

/*
 * Remove flow from PCP server. Sends a PCP message with lifetime set to 0
 * to PCP server.
 */
void pcp_close_flow(pcp_flow_t *f);

/*
 * Frees memory pointed to by f; Invalidates f.
 */
void pcp_delete_flow(pcp_flow_t *f);

typedef enum {
    pcp_state_processing,
    pcp_state_succeeded,
    pcp_state_partial_result,
    pcp_state_short_lifetime_error,
    pcp_state_failed
} pcp_fstate_e;

typedef struct pcp_flow_info {
    pcp_fstate_e result;
    struct in6_addr pcp_server_ip;
    struct in6_addr ext_ip;
    uint16_t ext_port; // network byte order
    // When the mapping's lifetime ends. For pcp_state_failed with a result
    // code: when the server stops refusing, by the error's lifetime.
    time_t recv_lifetime_end;
    time_t lifetime_renew_s;
    uint8_t pcp_result_code;
    struct in6_addr int_ip;
    uint16_t int_port; // network byte order
    uint32_t int_scope_id;
    struct in6_addr dst_ip;
    uint16_t dst_port; // network byte order
    uint8_t protocol;
    uint8_t learned_dscp; // relevant only for flow created by pcp_learn_dscp
    uint8_t pcp_version; // version spoken with this flow's server; 0 is NAT-PMP
    // when this flow's server last answered anything, by the client's clock
    // in seconds as time() gives; 0 if it has not. The client asks a server
    // whose mappings are far from renewal for its epoch about every 10
    // minutes, so a recent time shows the server is there.
    time_t server_last_response;
    // FILTER options (see pcp_flow_set_filter_opt()): the flow's filters,
    // how many of them this server has accepted, and the most FILTER options
    // it accepts on the mapping, learned from its EXCESSIVE_REMOTE_PEERS
    // answers (0: not known). Filters over that limit are not sent until the
    // server restarts or a filter is removed.
    uint16_t filter_count;
    uint16_t filter_accepted;
    uint16_t filter_server_limit;
} pcp_flow_info_t;

// Allocates info_buf by malloc, has to be freed by client when no longer
// needed.
pcp_flow_info_t *pcp_flow_get_info(pcp_flow_t *f, size_t *info_count);

// callback function type - called when flow state has changed
typedef void (*pcp_flow_change_notify)(pcp_flow_t *f, struct sockaddr *src_addr,
                                       struct sockaddr *ext_addr, pcp_fstate_e,
                                       void *cb_arg);

// set flow state change notify callback function
void pcp_set_flow_change_cb(pcp_ctx_t *ctx, pcp_flow_change_notify cb_fun,
                            void *cb_arg);

/* evaluate flow state
 * params:
 *   flow (in)    - handle of the flow
 *   fstate (out) - state of the flow
 *   return value - count of interfaces in exit_state (nonzero value means
 *                  there is some result from PCP server)
 */
int pcp_eval_flow_state(pcp_flow_t *flow, pcp_fstate_e *fstate);

////////////////////////////////////////////////////////////////////////////////
//                      Event handling functions

/*
 * pcp_pulse - handle socket and timeout events. It's intended to be
 * used in select loop.
 * params:
 *   pcp_ctx_t *ctx       - pcp context obtained by pcp_init
 *   next_timeout(in/out) - nearest time-out. if it is filled by nonzero
 *                          value it will return smaller one of provided and
 *                          inner calculated. to be used in select function
 */
int pcp_pulse(pcp_ctx_t *ctx, struct timeval *next_timeout);

/*
 * Get socket used to communicate with PCP server.
 */
PCP_SOCKET pcp_get_socket(pcp_ctx_t *ctx);

/*
 * After the library notices that a server restarted (an ANNOUNCE or any
 * reply whose epoch is outside the expected range), it waits a random time
 * before it re-sends the client's mappings, so that the clients of one
 * server do not all do it at once (RFC 6887, 14.2.1). The time is chosen
 * uniformly between 0 and max_ms; the default is 5000, the longest the RFC
 * allows. Larger values are limited to 5000 ms. 0 turns the wait off.
 */
void pcp_set_restart_delay(pcp_ctx_t *ctx, uint32_t max_ms);

/*
 * A server that does not answer is given up on ms milliseconds after the
 * first request; flows waiting on it then fail with pcp_state_failed and
 * result code 0. The default is 10000, within which PCP sends three
 * requests and NAT-PMP six. A NAT-PMP gateway is also given up on after
 * nine requests, 128 s, if that comes first (RFC 6886, 3.1).
 *
 * 0 sets no limit: both protocols resend until the server answers.
 *   - PCP (RFC 6887, 8.1.1) retries after about 3 s, doubling the wait up to
 *     1024 s.
 *   - NAT-PMP (RFC 6886, 3.1) retries after 250 ms, doubling the wait up to
 *     64 s.
 */
void pcp_set_response_timeout(pcp_ctx_t *ctx, uint32_t ms);

// example of pcp_pulse and pcp_get_socket use in select loop:
/*
 pcp_ctx_t *ctx=pcp_init(1, NULL);
 int sock=pcp_get_socket(ctx);
 pcp_flow_t f=pcp_new_flow(ctx,...);
 fd_set rfds;
 do {
   struct timeval tv={0, 0};
   FD_ZERO(&rfds);
   FD_SET(sock, &rfds);
   pcp_pulse(ctx, &tv);
   select(sock+1, &rfds, NULL, NULL, &tv);
 } while (1);
 */

////////////////////////////////////////////////////////////////////////////////
// Blocking wait for flow reaching one of exit states or time-out(ms)
// expiration.
/*   pcp_wait
 * params:
 *   flow    (in)             - pcp flow handle
 *   timeout (in)             - maximal time in ms to wait for result
 *   exit_on_partial_res (in) - do not wait for result of all interfaces or
 *                              possible PCP servers. Instead return immediately
 *                              after first received result.
 */
pcp_fstate_e pcp_wait(pcp_flow_t *flow, int timeout, int exit_on_partial_res);

// example of pcp_wait use:
/*
    pcp_flow_t f=pcp_new_flow(ctx, (struct sockaddr *)&src,
                    (struct sockaddr *)&dst, NULL, IPPROTO_TCP, 60, NULL);
    pcp_flow_set_flowp(f, 12, 16);
    pcp_wait(f, 500, 0);  // send PCP msg and wait for response for 500 ms
 */

#ifdef __cplusplus
}
#endif /* __cplusplus */

#endif /* PCP_H */

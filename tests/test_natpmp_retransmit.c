/*
 *------------------------------------------------------------------
 * test_natpmp_retransmit.c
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
#ifdef WIN32
#include <winsock2.h>

#include <windows.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "pcpnatpmp.h"

#include "pcp_client_db.h"
#include "pcp_socket.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "test_scripted_server_helper.h"
#include "unp.h"

// A NAT-PMP gateway that never answers, so the client retransmits.
#define MAX_REQUESTS 16
// RFC 6886 section 3.1: 250 ms, then doubling, for nine attempts
#define FIRST_WAIT_MS 250
#define CHECKED_WAITS 4
#define ATTEMPTS 9
// without a time limit the client resends past ATTEMPTS, its wait doubling
// up to the 64 s RFC 6886 waits before its last attempt
#define UNLIMITED_ATTEMPTS (3 * ATTEMPTS)
#define LAST_WAIT_MS (FIRST_WAIT_MS << (ATTEMPTS - 1))
// a time limit that cuts the attempts short: requests at 0, 250 and 750 ms
#define SHORT_LIMIT_MS 1000
#define ATTEMPTS_IN_SHORT_LIMIT 3
// PCP (RFC 6887 section 8.1.1) has no attempt limit: more than its old 3
#define PCP_ATTEMPTS_CHECKED 12
// PCP's requests at 0 and about 3 s, then the limit
#define PCP_LIMIT_MS 4000
#define PCP_ATTEMPTS_IN_LIMIT 2
// each wait is at least the expected one, less timer granularity, and at
// most twice it plus 500 ms, so a loaded machine still passes; PCP's first
// wait, about 3 s, is far outside the first NAT-PMP ones
#define EARLY_MS 20
#define LATE_MS(expected) (2 * (expected) + 500)
// the default time limit, PCP_RESPONSE_TIMEOUT_MS
#define DEFAULT_LIMIT_S 10

// the longest datagram the gateway reads
#define BUF_LEN 1100

static long ms_since(const struct timeval *start) {
    struct timeval now;

    gettimeofday(&now, NULL);
    return (long)(now.tv_sec - start->tv_sec) * 1000 +
           (long)(now.tv_usec - start->tv_usec) / 1000;
}

// A flow for 127.0.0.1:1234 over TCP, for 3600 s.
static pcp_flow_t *new_flow(pcp_ctx_t *ctx) {
    pcp_flow_t *flow = pcp_new_flow(ctx, Sock_pton("127.0.0.1:1234"), NULL,
                                    NULL, IPPROTO_TCP, 3600, NULL);

    TEST(flow != NULL);
    return flow;
}

// Waits up to 5 ms for a datagram at the gateway and reads it into `buf`,
// which holds BUF_LEN octets. Returns its length, or 0 if none came;
// `*from` gets its sender.
static int recv_datagram(PCP_SOCKET server, uint8_t *buf,
                         struct sockaddr_storage *from) {
    struct timeval tout = {0, 5000};
    socklen_t from_len = sizeof(*from);
    fd_set fds;
    int ready, got;

    FD_ZERO(&fds);
    FD_SET(server, &fds);
    ready = select((int)server + 1, &fds, NULL, NULL, &tout);
    TEST(ready >= 0);
    if (ready == 0) {
        return 0;
    }
    got = (int)recvfrom(server, (char *)buf, BUF_LEN, 0,
                        (struct sockaddr *)from, &from_len);
    TEST(got >= 0);
    return got;
}

// Whether the datagram of `got` octets at `buf` is a request of `version`.
static int is_request(const uint8_t *buf, int got, uint8_t version) {
    return got >= 2 && buf[0] == version;
}

// Pulses the client until `max` requests of `version` reach the gateway or
// `ms` pass. `arrived` gets when each came, in ms from the start; returns
// how many came.
static int record_requests(pcp_ctx_t *ctx, PCP_SOCKET server, uint8_t version,
                           long ms, long *arrived, int max) {
    uint8_t buf[BUF_LEN];
    struct sockaddr_storage from;
    struct timeval start;
    int requests = 0;

    gettimeofday(&start, NULL);
    while (ms_since(&start) < ms && requests < max) {
        int got;

        pcp_pulse(ctx, NULL);
        got = recv_datagram(server, buf, &from);
        if (is_request(buf, got, version)) {
            arrived[requests++] = ms_since(&start);
        }
    }
    return requests;
}

// Runs a flow to the silent gateway at `port`, a server of `version` with
// time limit `limit_ms`, until it fails or 3 times the limit passes.
// Returns when it failed, in ms, or -1; `*requests` gets the requests sent.
static long run_until_failed(int port, uint8_t version, uint32_t limit_ms,
                             PCP_SOCKET server, int *requests) {
    uint8_t buf[BUF_LEN];
    struct sockaddr_storage from;
    struct timeval start;
    long failed_at = -1;
    pcp_ctx_t *ctx = scripted_client(version, port);
    pcp_flow_t *flow;

    pcp_set_response_timeout(ctx, limit_ms);
    flow = new_flow(ctx);
    *requests = 0;
    gettimeofday(&start, NULL);
    while (ms_since(&start) < 3 * (long)limit_ms && failed_at < 0) {
        int got;

        pcp_pulse(ctx, NULL);
        got = recv_datagram(server, buf, &from);
        if (is_request(buf, got, version)) {
            (*requests)++;
        }
        if (scripted_flow_info(flow).result == pcp_state_failed) {
            failed_at = ms_since(&start);
        }
    }
    pcp_terminate(ctx, 0);
    return failed_at;
}

// Moves the flow's, the server's and its ping's timeouts to now, pulses
// once, and returns how many requests of `version` reached the gateway. A
// NAT-PMP gateway's ping is an ANNOUNCE of its own, not the flow.
static int pulse_now(pcp_ctx_t *ctx, pcp_flow_t *flow, PCP_SOCKET server,
                     uint8_t version) {
    uint8_t buf[BUF_LEN];
    struct sockaddr_storage from;
    pcp_server_t *s = get_pcp_server(ctx, 0);
    int requests = 0, got;

    gettimeofday(&flow->timeout, NULL);
    if (s) {
        s->next_timeout = flow->timeout;
        if (s->ping_flow_msg) {
            s->ping_flow_msg->timeout = flow->timeout;
        }
    }
    pcp_pulse(ctx, NULL);
    while ((got = recv_datagram(server, buf, &from)) > 0) {
        if (is_request(buf, got, version)) {
            requests++;
        }
    }
    return requests;
}

// set when the client logs a request sent as NAT-PMP or as PCP v2
static int logged_natpmp, logged_pcp;

static void check_sent_line(pcp_loglvl_e level, const char *msg) {
    (void)level;
    if (strstr(msg, "Sent MSG to NAT-PMP gateway") &&
        strstr(msg, "(version 0,")) {
        logged_natpmp = 1;
    }
    if (strstr(msg, "Sent MSG to PCP server") && strstr(msg, "(version 2,")) {
        logged_pcp = 1;
    }
}

// Pulses until the gateway gets the client's ANNOUNCE ping, and answers it,
// so the requests of the client's flows follow.
static void answer_ping(pcp_ctx_t *ctx, PCP_SOCKET server) {
    uint8_t buf[BUF_LEN];
    struct sockaddr_storage from;
    int i;

    for (i = 0; i < 100; i++) {
        pcp_pulse(ctx, NULL);
        if (recv_datagram(server, buf, &from) == 2 && buf[0] == 0 &&
            buf[1] == NATPMP_OPCODE_ANNOUNCE) {
            scripted_answer_announce(server, &from, 0, 9, 1000);
            return;
        }
    }
    // no ANNOUNCE ping arrived
    TEST(0);
}

int main(void) {
    uint8_t buf[BUF_LEN];
    struct sockaddr_storage from;
    long arrived[MAX_REQUESTS];
    int server_port, requests, i;
    PCP_SOCKET server;
    pcp_ctx_t *ctx;
    pcp_flow_t *flow, *ping;

    pcp_log_level = PCP_LOGLVL_NONE;
    pcp_set_loggerfn(check_sent_line);
    PD_SOCKET_STARTUP();
    server = scripted_server_open(&server_port);
    ctx = scripted_client(0, server_port);
    // after pcp_init(), which takes PCP_LOG_LEVEL from the environment
    pcp_log_level = PCP_LOGLVL_INFO;
    new_flow(ctx);

    // long enough for the first five attempts: 250 + 500 + 1000 + 2000 ms
    requests = record_requests(ctx, server, 0, 4500, arrived, MAX_REQUESTS);
    for (i = 0; i < requests; i++) {
        printf("NAT-PMP request %d at %ld ms\n", i + 1, arrived[i]);
    }
    TEST(requests >= CHECKED_WAITS + 1);
    for (i = 0; i < CHECKED_WAITS; i++) {
        long wait = arrived[i + 1] - arrived[i];
        long expected = (long)FIRST_WAIT_MS << i;

        if (wait < expected - EARLY_MS || wait > LATE_MS(expected)) {
            printf("wait %d: %ld ms, expected %ld ms\n", i + 1, wait, expected);
            TEST(0);
        }
    }

    TEST(logged_natpmp && !logged_pcp);
    pcp_terminate(ctx, 0);

    // A PCP server keeps PCP's schedule: the first retry after PCP_RETX_IRT
    ctx = scripted_client(2, server_port);
    pcp_log_level = PCP_LOGLVL_INFO;
    new_flow(ctx);
    requests = record_requests(ctx, server, 2, PCP_RETX_IRT + 500, arrived, 2);
    TEST(requests == 2);
    printf("PCP retry after %ld ms\n", arrived[1] - arrived[0]);
    TEST(arrived[1] - arrived[0] >= PCP_RETX_IRT - EARLY_MS);
    TEST(logged_pcp);
    pcp_terminate(ctx, 0);
    pcp_log_level = PCP_LOGLVL_NONE;

    // Without a time limit, the client keeps resending past the ninth
    // attempt and the flow does not fail. Waiting the attempts out takes
    // many minutes, so each wait is cut short: the flow's and the server's
    // timeouts are moved to now before every pulse.
    ctx = scripted_client(0, server_port);
    pcp_set_response_timeout(ctx, 0);
    flow = new_flow(ctx);
    // drop what the earlier parts' clients left at the gateway
    while (recv_datagram(server, buf, &from) > 0) {
    }
    requests = 0;
    for (i = 0; i < UNLIMITED_ATTEMPTS; i++) {
        requests += pulse_now(ctx, flow, server, 0);
    }
    printf("%d NAT-PMP requests without a time limit\n", requests);
    TEST(requests > ATTEMPTS);
    TEST(scripted_flow_info(flow).result != pcp_state_failed);
    {
        pcp_server_t *s = get_pcp_server(ctx, 0);
        struct timeval now, due;
        long wait_ms;

        // the requests are the gateway's ANNOUNCE ping; the flow waits for it
        TEST(s != NULL && s->ping_flow_msg != NULL);
        due = s->ping_flow_msg->timeout;
        // the last request's wait stopped doubling at LAST_WAIT_MS
        gettimeofday(&now, NULL);
        wait_ms = (long)(due.tv_sec - now.tv_sec) * 1000 +
                  (long)(due.tv_usec - now.tv_usec) / 1000;
        printf("NAT-PMP waits %ld ms after its last request\n", wait_ms);
        TEST(wait_ms > LAST_WAIT_MS - 1000 && wait_ms <= LAST_WAIT_MS);
    }

    pcp_terminate(ctx, 0);

    // With a time limit, the client gives up when it passes, here before the
    // fourth attempt.
    {
        long failed_at =
            run_until_failed(server_port, 0, SHORT_LIMIT_MS, server, &requests);

        printf("%d NAT-PMP requests, failed after %ld ms\n", requests,
               failed_at);
        TEST(requests == ATTEMPTS_IN_SHORT_LIMIT);
        TEST(failed_at >= SHORT_LIMIT_MS - EARLY_MS);
        TEST(failed_at <= LATE_MS(SHORT_LIMIT_MS));
    }

    // The default limit gives up 10 s after the first request. Instead of
    // waiting, the first request is moved back in time: 9 s back the next
    // attempt is sent, waited for no later than the limit; 10 s back the
    // flow is given up on.
    ctx = scripted_client(0, server_port);
    flow = new_flow(ctx);
    // the request resent is the gateway's ANNOUNCE ping; the flow waits for it
    ping = NULL;
    for (i = 0; i < 100 && (!ping || ping->first_sent.tv_sec == 0); i++) {
        struct timeval tout = {0, 5000};
        pcp_server_t *s;

        pcp_pulse(ctx, NULL);
        select(0, NULL, NULL, NULL, &tout);
        s = get_pcp_server(ctx, 0);
        ping = s ? s->ping_flow_msg : NULL;
    }
    TEST(ping != NULL && ping->first_sent.tv_sec != 0);
    for (i = 0; i < 2; i++) {
        pcp_server_t *s = get_pcp_server(ctx, 0);
        pcp_fstate_e state;

        ping->first_sent.tv_sec -= i == 0 ? DEFAULT_LIMIT_S - 1 : 1;
        gettimeofday(&ping->timeout, NULL);
        if (s) {
            s->next_timeout = ping->timeout;
        }
        pcp_pulse(ctx, NULL);
        state = scripted_flow_info(flow).result;
        if (i == 0) {
            TEST(state != pcp_state_failed);
            TEST(ping->timeout.tv_sec <=
                 ping->first_sent.tv_sec + DEFAULT_LIMIT_S + 1);
        } else {
            TEST(state == pcp_state_failed);
        }
    }
    pcp_terminate(ctx, 0);

    // PCP without a time limit keeps retrying: each wait is cut short as
    // above, and the flow has not failed after PCP_ATTEMPTS_CHECKED requests.
    ctx = scripted_client(2, server_port);
    pcp_set_response_timeout(ctx, 0);
    flow = new_flow(ctx);
    requests = 0;
    for (i = 0; i < 4 * PCP_ATTEMPTS_CHECKED; i++) {
        requests += pulse_now(ctx, flow, server, 2);
    }
    printf("%d PCP requests without a time limit\n", requests);
    TEST(requests >= PCP_ATTEMPTS_CHECKED);
    TEST(scripted_flow_info(flow).result != pcp_state_failed);
    pcp_terminate(ctx, 0);

    // PCP with a time limit gives up when it passes
    {
        long failed_at =
            run_until_failed(server_port, 2, PCP_LIMIT_MS, server, &requests);

        printf("%d PCP requests, failed after %ld ms\n", requests, failed_at);
        TEST(requests == PCP_ATTEMPTS_IN_LIMIT);
        TEST(failed_at >= PCP_LIMIT_MS - EARLY_MS);
        TEST(failed_at <= LATE_MS(PCP_LIMIT_MS));
    }

    // A new request starts a new count: after five unanswered attempts, a
    // changed lifetime sends the flow again, and that request gets all
    // ATTEMPTS. The gateway answers only the ANNOUNCE ping, so the flow's
    // own requests are counted. The time limit is far off, so only the count
    // can end it.
    ctx = scripted_client(0, server_port);
    pcp_set_response_timeout(ctx, 3600000);
    flow = new_flow(ctx);
    answer_ping(ctx, server);
    requests = 0;
    while (requests < 5) {
        requests += pulse_now(ctx, flow, server, 0);
    }
    pcp_flow_set_lifetime(flow, 3600);
    requests = 0;
    for (i = 0; i < 2 * ATTEMPTS &&
                scripted_flow_info(flow).result != pcp_state_failed;
         i++) {
        requests += pulse_now(ctx, flow, server, 0);
    }
    printf("%d NAT-PMP requests after the flow was sent again\n", requests);
    TEST(scripted_flow_info(flow).result == pcp_state_failed);
    TEST(requests == ATTEMPTS);
    pcp_terminate(ctx, 0);

    CLOSE(server);
    PD_SOCKET_CLEANUP();
    return 0;
}

/*
 *------------------------------------------------------------------
 * test_no_resources_hold.c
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

#include "pcp_client_db.h"
#include "pcp_socket.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "test_scripted_server_helper.h"
#include "unp.h"

// The test plays the PCP server itself. After a NO_RESOURCES answer the
// client must hold back requests for new mappings to that server, and every
// request if the answer was to a deletion, for the error's lifetime (RFC 6887
// sections 11.4, 12.4). A NAT-PMP gateway's Out of resources means the same.
#define HEADER_LEN 24
#define MAP_LEN 36
#define NO_RESOURCES 8
// NAT-PMP (RFC 6886 section 3.5)
#define NATPMP_MAP_LEN 12
#define NATPMP_OUT_OF_RESOURCES 4
#define PORTS 4
// the shortest hold: the client waits at least PCP_MIN_ERROR_WAIT, 30 s
#define MIN_HOLD_MS 30000

// how the server treats a request, per internal port 1234 + index;
// REFUSE_RETRY ignores the first request and refuses the retransmission
enum treatment { SUCCEED, REFUSE, NO_ANSWER, HOLD_BACK, REFUSE_RETRY };

static PCP_SOCKET server;
static struct sockaddr_storage client;
static enum treatment on_create[PORTS], on_delete[PORTS];
static int seen_create[PORTS], seen_delete[PORTS];
// each port's last request, to answer later
static uint8_t last_req[PORTS][HEADER_LEN + MAP_LEN];
// the server's epoch when start() ran; answers add the seconds since, as
// a server's clock would, so the client sees no restart a fixed epoch would
// show once 3 s have passed (RFC 6887 section 8.5)
static uint32_t epoch = 1000;
static time_t epoch_start;
// the protocol the server speaks: 2 for PCP, 0 for NAT-PMP
static uint8_t version = 2;
// the NAT-PMP gateway's answer to the external address request
static uint16_t announce_result;

static int server_port;

// the server's epoch now, which grows with time as a server's clock does
static uint32_t epoch_now(void) {
    return epoch + (uint32_t)(time(NULL) - epoch_start);
}

// Answers the NAT-PMP MAP request `req` with `result`; a MAP refused has
// lifetime 0, so the hold is the shortest one.
static void answer_natpmp(const uint8_t *req, uint16_t result) {
    uint8_t resp[16];
    uint32_t e = htonl(epoch_now());
    uint16_t code = htons(result);

    memset(resp, 0, sizeof(resp));
    resp[1] = (uint8_t)(0x80 | req[1]);
    memcpy(resp + 2, &code, 2);
    memcpy(resp + 4, &e, 4);
    memcpy(resp + 8, req + 4, 2); // internal port
    if (result == 0) {
        memcpy(resp + 10, req + 4, 2); // the same external port
        memcpy(resp + 12, req + 8, 4); // the lifetime asked for
    }
    scripted_server_send(server, resp, sizeof(resp), &client);
}

// Answers the MAP request `req` with `result`; an error has lifetime 0, so
// the hold is the shortest one.
static void answer(const uint8_t *req, uint8_t result) {
    uint8_t resp[SCRIPTED_HEADER_LEN + SCRIPTED_MAX_BODY_LEN];
    uint32_t lifetime;
    size_t len;

    if (version == 0) {
        answer_natpmp(req, result);
        return;
    }
    memcpy(&lifetime, req + 4, 4);
    len = scripted_response(resp, req, result,
                            result != 0 ? 0 : ntohl(lifetime), epoch_now());
    scripted_server_send(server, resp, len, &client);
}

// Counts the request `req` and treats it as its port says.
static int on_request(PCP_SOCKET s, const uint8_t *req, int got,
                      const struct sockaddr_storage *from) {
    uint16_t port;
    uint32_t lifetime;
    enum treatment how;
    int i;

    (void)s;
    client = *from;
    if (version == 0 && got >= 2 && req[0] == 0 && req[1] == 0) {
        // the gateway's external address, 9.9.9.9
        scripted_answer_announce(server, &client, announce_result, 9,
                                 epoch_now());
        return 0;
    }
    if (version == 0 && got >= NATPMP_MAP_LEN && req[0] == 0 && req[1] == 2) {
        memcpy(&port, req + 4, 2);
        memcpy(&lifetime, req + 8, 4);
    } else if (version == 2 && got >= HEADER_LEN + MAP_LEN && req[0] == 2 &&
               req[1] == 1) {
        memcpy(&port, req + HEADER_LEN + 16, 2);
        memcpy(&lifetime, req + 4, 4);
    } else {
        return 0;
    }
    i = ntohs(port) - 1234;
    if (i < 0 || i >= PORTS) {
        return 0;
    }
    if (lifetime != 0) {
        seen_create[i]++;
        how = on_create[i];
    } else {
        seen_delete[i]++;
        how = on_delete[i];
    }
    if (how == REFUSE_RETRY) {
        how = (lifetime != 0 ? seen_create[i] : seen_delete[i]) == 1 ? NO_ANSWER
                                                                     : REFUSE;
    }
    memcpy(last_req[i], req, sizeof(last_req[i]));
    if (how == SUCCEED || how == REFUSE) {
        answer(req, how == SUCCEED ? 0
                    : version == 0 ? NATPMP_OUT_OF_RESOURCES
                                   : NO_RESOURCES);
    }
    return 0;
}

// Runs the client for `ms` milliseconds, answering requests.
static void pump(pcp_ctx_t *ctx, int ms) {
    scripted_server_run(ctx, server, ms, on_request);
}

static pcp_flow_t *map(pcp_ctx_t *ctx, int i) {
    char addr[32];
    pcp_flow_t *flow;

    TEST(snprintf(addr, sizeof(addr), "127.0.0.1:%d", 1234 + i) <
         (int)sizeof(addr));
    flow =
        pcp_new_flow(ctx, Sock_pton(addr), NULL, NULL, IPPROTO_TCP, 3600, NULL);
    TEST(flow != NULL);
    return flow;
}

static pcp_ctx_t *start(void) {
    pcp_ctx_t *ctx = scripted_client(version, server_port);
    int i;

    pcp_set_restart_delay(ctx, 0);
    epoch = 1000;
    epoch_start = time(NULL);
    for (i = 0; i < PORTS; i++) {
        on_create[i] = on_delete[i] = SUCCEED;
        seen_create[i] = seen_delete[i] = 0;
    }
    return ctx;
}

static void expect(const char *what, int got, int expected) {
    if (got != expected) {
        printf("%s: %d, expected %d\n", what, got, expected);
        TEST(0);
    }
}

// A refused creation holds back new mappings, but not a deletion.
static void new_mappings_held(void) {
    pcp_ctx_t *ctx = start();
    pcp_flow_t *kept;

    kept = map(ctx, 3);
    pump(ctx, 300);
    on_create[0] = REFUSE;
    map(ctx, 0);
    pump(ctx, 300);
    map(ctx, 1);
    pump(ctx, 1000);
    expect("new mapping requests during the hold", seen_create[1], 0);
    pcp_close_flow(kept);
    pump(ctx, 500);
    expect("deletions during the hold", seen_delete[3], 1);
    pcp_terminate(ctx, 0);
}

// A NAT-PMP gateway's Out of resources to the external address request
// holds back new mappings only: that request deletes no mapping.
static void announce_refused(void) {
    pcp_ctx_t *ctx = start();
    pcp_server_t *s = get_pcp_server(ctx, 0);

    TEST(s != NULL);
    announce_result = NATPMP_OUT_OF_RESOURCES;
    map(ctx, 0);
    pump(ctx, 300);
    TEST(s->no_resources_until.tv_sec != 0 && !s->no_resources_all);
    announce_result = 0;
    pcp_terminate(ctx, 0);
}

// A request for a new mapping sent before the hold is not retransmitted
// during it. When the hold ends it goes out as a new request, so the hold
// does not count against the server's time to answer.
static void retransmission_held(void) {
    pcp_ctx_t *ctx = start();
    pcp_server_t *s = get_pcp_server(ctx, 0);
    pcp_flow_t *waiting;
    pcp_fstate_e state;
    struct timeval end;

    TEST(s != NULL);
    // shorter than the time from the first request to the hold's end
    pcp_set_response_timeout(ctx, 4000);
    map(ctx, 3);
    pump(ctx, 300);
    on_create[2] = NO_ANSWER;
    waiting = map(ctx, 2);
    pump(ctx, 300);
    on_create[0] = REFUSE;
    map(ctx, 0);
    // the retransmission is due about 3 s after the first request
    pump(ctx, 3700);
    expect("retransmissions during the hold", seen_create[2], 1);

    on_create[2] = SUCCEED;
    gettimeofday(&end, NULL);
    end.tv_sec += 1;
    s->no_resources_until = end;
    waiting->timeout = end;
    s->next_timeout = end;
    pump(ctx, 2000);
    expect("requests after the hold", seen_create[2], 2);
    pcp_eval_flow_state(waiting, &state);
    TEST(state == pcp_state_succeeded);
    pcp_terminate(ctx, 0);
}

// A refused deletion holds back every request, here a retransmission due
// about 3 s after the first request; a refused creation answered afterwards
// does not narrow that hold.
static void everything_held(int narrowed) {
    pcp_ctx_t *ctx = start();
    pcp_flow_t *a;

    on_create[1] = narrowed ? HOLD_BACK : NO_ANSWER;
    on_create[2] = NO_ANSWER;
    on_delete[0] = REFUSE;
    a = map(ctx, 0);
    pump(ctx, 300);
    map(ctx, 1);
    map(ctx, 2);
    pump(ctx, 300);
    expect("first requests", seen_create[2], 1);
    pcp_close_flow(a);
    pump(ctx, 300);
    if (narrowed) {
        answer(last_req[1], NO_RESOURCES);
    }
    pump(ctx, 4200);
    expect("requests during the hold", seen_create[2], 1);
    pcp_terminate(ctx, 0);
}

// A server restart ends the hold: it described the server before.
static void restart_ends_hold(void) {
    pcp_ctx_t *ctx = start();

    map(ctx, 3);
    pump(ctx, 300);
    on_create[0] = REFUSE;
    map(ctx, 0);
    pump(ctx, 300);
    map(ctx, 1);
    pump(ctx, 500);
    expect("new mapping requests during the hold", seen_create[1], 0);
    // the kept mapping's answer again, with an epoch far behind: the server
    // has restarted
    epoch = 0;
    answer(last_req[3], 0);
    pump(ctx, 1000);
    expect("new mapping requests after the restart", seen_create[1], 1);
    pcp_terminate(ctx, 0);
}

// Held requests go out when the hold ends: a new mapping after a refused
// creation, a deletion after a refused deletion. The held flow and the
// server's next wake-up are both at the hold's end, at least MIN_HOLD_MS
// away; the test then brings all three forward by the same amount, so it
// does not wait the 30 s out.
static void hold_ends(int deletion) {
    pcp_ctx_t *ctx = start();
    pcp_server_t *s = get_pcp_server(ctx, 0);
    pcp_flow_t *refused, *held;
    int *seen;
    struct timeval now, end;

    TEST(s != NULL);
    refused = map(ctx, 0);
    if (deletion) {
        held = map(ctx, 3);
        pump(ctx, 300);
        on_delete[0] = REFUSE;
        pcp_close_flow(refused);
    }
    on_create[0] = REFUSE;
    gettimeofday(&now, NULL);
    pump(ctx, 300);
    if (deletion) {
        pcp_close_flow(held);
        seen = &seen_delete[3];
    } else {
        held = map(ctx, 1);
        seen = &seen_create[1];
    }
    pump(ctx, 1000);
    expect("held requests during the hold", *seen, 0);
    TEST(s->no_resources_all == deletion);
    TEST(s->no_resources_until.tv_sec >= now.tv_sec + MIN_HOLD_MS / 1000);
    TEST(timeval_comp(&held->timeout, &s->no_resources_until) == 0);
    TEST(s->next_timeout.tv_sec >= s->no_resources_until.tv_sec - 1 &&
         s->next_timeout.tv_sec <= s->no_resources_until.tv_sec + 1);

    gettimeofday(&end, NULL);
    end.tv_sec += 1;
    s->no_resources_until = end;
    held->timeout = end;
    s->next_timeout = end;
    pump(ctx, 700);
    expect("held requests just before the hold ends", *seen, 0);
    pump(ctx, 1000);
    expect("held requests after the hold", *seen, 1);
    pcp_terminate(ctx, 0);
}

// A refused deletion widens a running hold on new mappings to every request,
// also when the refusal answers the deletion's retransmission.
static void deletion_widens_hold(void) {
    pcp_ctx_t *ctx = start();
    pcp_server_t *s = get_pcp_server(ctx, 0);
    pcp_flow_t *kept;

    TEST(s != NULL);
    kept = map(ctx, 3);
    pump(ctx, 300);
    // deleted at 0 s: ignored, then retransmitted at about 3 s and refused
    on_delete[3] = REFUSE_RETRY;
    pcp_close_flow(kept);
    pump(ctx, 300);
    // refused at 0.3 s: a hold on new mappings only
    on_create[0] = REFUSE;
    map(ctx, 0);
    pump(ctx, 300);
    TEST(s->no_resources_until.tv_sec != 0 && !s->no_resources_all);
    pump(ctx, 3300);
    expect("deletion requests", seen_delete[3], 2);
    TEST(s->no_resources_all);
    pcp_terminate(ctx, 0);
}

int main(void) {
    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();
    server = scripted_server_open(&server_port);

    new_mappings_held();
    version = 0;
    new_mappings_held();
    announce_refused();
    version = 2;
    retransmission_held();
    everything_held(0);
    everything_held(1);
    restart_ends_hold();
    hold_ends(0);
    hold_ends(1);
    deletion_widens_hold();

    CLOSE(server);
    PD_SOCKET_CLEANUP();
    return 0;
}

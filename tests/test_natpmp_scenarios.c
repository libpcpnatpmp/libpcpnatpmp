/*
 *------------------------------------------------------------------
 * test_natpmp_scenarios.c
 *
 * December 5, 2026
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
#ifdef WIN32
#include <winsock2.h>

#include <windows.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "pcpnatpmp.h"

#include "pcp_msg_structs.h"
#include "pcp_socket.h"
#include "test_macro.h"
#include "test_scripted_server_helper.h"
#include "unp.h"

// Scenarios against a NAT-PMP-only gateway (RFC 6886) that keeps a table
// of the mappings it installed. Each scenario is a row of steps: client
// calls, gateway faults and checks. Each row runs with the client set to
// NAT-PMP (version 0) and to PCP (version 2), which falls back to NAT-PMP.
#if PCP_MIN_SUPPORTED_VERSION == 0
#define GW_MAX_MAPPINGS 16
#define MAX_FLOWS 4
#define MAX_STEPS 16
// RFC 6886 section 3.5
#define NATPMP_UNSUPP_VERSION 1

typedef struct {
    uint8_t opcode; // NATPMP_OPCODE_MAP_UDP or NATPMP_OPCODE_MAP_TCP
    uint16_t internal_port;
    uint16_t external_port;
} gw_mapping_t;

// how the gateway spoils its MAP replies
typedef enum { MANGLE_NONE, MANGLE_OPCODE, MANGLE_PORT } mangle_e;

typedef struct {
    PCP_SOCKET sock;
    int port;
    // The epoch sent is epoch_base plus the seconds since start (RFC 6886
    // section 3.6), as a fixed epoch looks like a restart to the client
    // after about 3 s.
    uint32_t epoch_base;
    time_t start;
    uint16_t map_result;    // NAT-PMP result code for a MAP; 0 maps
    uint32_t max_lifetime;  // 0: grant the lifetime asked for
    int drop_replies;       // MAP replies to withhold after acting; -1: all
    uint16_t port_offset;   // a new mapping's external port is internal + this
    uint16_t delete_result; // NAT-PMP result code for a delete; 0 deletes
    mangle_e mangle;
    gw_mapping_t map[GW_MAX_MAPPINGS];
    int n_map;
    int pcp_requests, map_requests, deletes;
    uint16_t last_suggested; // external port the last mapping asked for
} gateway_t;

// The clock the client reads, set with pcp_set_clock_fn(). It moves only
// when fake_run() moves it, so seconds of protocol time pass at once.
static time_t fake_base; // the real time at start, so lifetimes look real
static long long fake_ms;

static void fake_clock(struct timeval *now) {
    now->tv_sec = fake_base + (time_t)(fake_ms / 1000);
    now->tv_usec = (long)(fake_ms % 1000) * 1000;
}

static time_t fake_time(void) { return fake_base + (time_t)(fake_ms / 1000); }

static uint32_t gw_epoch(const gateway_t *gw) {
    return gw->epoch_base + (uint32_t)(fake_time() - gw->start);
}

static int gw_find(const gateway_t *gw, uint8_t opcode, uint16_t port) {
    int i;

    for (i = 0; i < gw->n_map; i++) {
        if (gw->map[i].opcode == opcode && gw->map[i].internal_port == port) {
            return i;
        }
    }
    return -1;
}

// Acts on a MAP request and returns the response. Internal port 0, "all
// mappings" in a delete (RFC 6886 section 3.4), is not handled: no row
// sends it.
static nat_pmp_map_resp_t gw_map(gateway_t *gw, const nat_pmp_map_req_t *req) {
    nat_pmp_map_resp_t resp;
    uint32_t lifetime = ntohl(req->lifetime);
    uint16_t port = ntohs(req->int_port);
    int i = gw_find(gw, req->opcode, port);

    memset(&resp, 0, sizeof(resp));
    resp.opcode = (uint8_t)(0x80 | req->opcode);
    resp.epoch = htonl(gw_epoch(gw));
    resp.int_port = req->int_port;
    gw->map_requests++;
    if (lifetime == 0) {
        gw->deletes++;
        if (gw->delete_result != 0) {
            resp.result = htons(gw->delete_result);
            if (i >= 0) {
                resp.ext_port = htons(gw->map[i].external_port);
            }
        } else if (i >= 0) {
            gw->map[i] = gw->map[--gw->n_map];
        }
        return resp;
    }
    gw->last_suggested = ntohs(req->ext_port);
    if (gw->map_result != 0) {
        resp.result = htons(gw->map_result);
    } else {
        if (gw->max_lifetime != 0 && lifetime > gw->max_lifetime) {
            lifetime = gw->max_lifetime;
        }
        // a mapping keeps its external port (RFC 6886 section 3.3)
        if (i < 0) {
            TEST(gw->n_map < GW_MAX_MAPPINGS);
            i = gw->n_map++;
            gw->map[i].opcode = req->opcode;
            gw->map[i].internal_port = port;
            gw->map[i].external_port = (uint16_t)(port + gw->port_offset);
        }
        resp.ext_port = htons(gw->map[i].external_port);
        resp.lifetime = htonl(lifetime);
    }
    return resp;
}

static void gw_answer(gateway_t *gw, const uint8_t *req, int len,
                      const struct sockaddr_storage *from) {
    PCP_SOCKET server = gw->sock;

    // RFC 6886 section 3.5: Unsupported Version to any other version
    if (req[0] != 0) {
        nat_pmp_inv_version_resp_t resp;

        gw->pcp_requests++;
        memset(&resp, 0, sizeof(resp));
        resp.opcode = (uint8_t)(0x80 | req[1]);
        resp.result = htons(NATPMP_UNSUPP_VERSION);
        resp.epoch = htonl(gw_epoch(gw));
        scripted_server_send(server, (uint8_t *)&resp, sizeof(resp), from);
    } else if (req[1] == NATPMP_OPCODE_ANNOUNCE) { // RFC 6886 section 3.2
        nat_pmp_announce_resp_t resp;

        memset(&resp, 0, sizeof(resp));
        resp.opcode = 0x80 | NATPMP_OPCODE_ANNOUNCE;
        resp.epoch = htonl(gw_epoch(gw));
        resp.ext_ip = htonl(0x07070707); // 7.7.7.7, any public address
        scripted_server_send(server, (uint8_t *)&resp, sizeof(resp), from);
    } else {
        nat_pmp_map_req_t map_req;
        nat_pmp_map_resp_t resp;

        TEST(req[1] == NATPMP_OPCODE_MAP_UDP ||
             req[1] == NATPMP_OPCODE_MAP_TCP);
        TEST(len == sizeof(map_req));
        memcpy(&map_req, req, sizeof(map_req));
        resp = gw_map(gw, &map_req);
        if (gw->mangle == MANGLE_OPCODE) {
            resp.opcode ^= NATPMP_OPCODE_MAP_UDP ^ NATPMP_OPCODE_MAP_TCP;
        } else if (gw->mangle == MANGLE_PORT) {
            resp.int_port = htons((uint16_t)(ntohs(resp.int_port) + 1));
        }
        if (gw->drop_replies == 0) {
            scripted_server_send(server, (uint8_t *)&resp, sizeof(resp), from);
        } else if (gw->drop_replies > 0) {
            gw->drop_replies--;
        }
    }
}

// Waits up to 2 ms of real time for a datagram to the gateway or to the
// client, as one crosses loopback in real time, and answers one to the
// gateway. Returns 1 when one came.
static int gw_wait(pcp_ctx_t *ctx, gateway_t *gw) {
    struct timeval tout = {0, 2000};
    PCP_SOCKET client = ctx ? pcp_get_socket(ctx) : PCP_INVALID_SOCKET;
    int max = (int)gw->sock;
    fd_set fds;
    int n;

    FD_ZERO(&fds);
    FD_SET(gw->sock, &fds);
    if (client != PCP_INVALID_SOCKET) {
        FD_SET(client, &fds);
        max = (int)client > max ? (int)client : max;
    }
    n = select(max + 1, &fds, NULL, NULL, &tout);
    TEST(n >= 0);
    if (n == 0) {
        return 0;
    }
    if (FD_ISSET(gw->sock, &fds)) {
        uint8_t req[PCP_MAX_LEN];
        struct sockaddr_storage from;
        socklen_t from_len = sizeof(from);
        int got = (int)recvfrom(gw->sock, (char *)req, sizeof(req), 0,
                                (struct sockaddr *)&from, &from_len);

        // Windows reports an ICMP port unreachable from a closed client
        // (after S_TERMINATE) as an error on the next recvfrom()
        if (got >= 2) {
            gw_answer(gw, req, got, &from);
        }
    }
    return 1;
}

// Runs the client and the gateway for `ms` milliseconds of the fake clock,
// moving it on to the client's next timeout whenever nothing is in flight.
static void fake_run(pcp_ctx_t *ctx, gateway_t *gw, long ms) {
    long long end = fake_ms + ms;

    while (fake_ms < end) {
        // without a client, after S_TERMINATE, only the gateway runs
        long long next = ctx ? pcp_pulse(ctx, NULL) : end - fake_ms;

        if (!gw_wait(ctx, gw)) {
            if (next < 1) {
                next = 1;
            }
            fake_ms += next < end - fake_ms ? next : end - fake_ms;
        }
    }
}

typedef enum {
    S_END, // 0, so the steps after a row's last one end it
    // client; the flow is in slot `slot`
    S_MAP,      // new MAP of protocol a, from 127.0.0.1:b, for c s
    S_LIFETIME, // pcp_flow_set_lifetime(c)
    S_CLOSE,
    S_TERMINATE, // pcp_terminate(ctx, 1); later runs are gateway only
    // gateway
    S_GW_DROP,          // drop_replies = a
    S_GW_RESULT,        // map_result = a
    S_GW_MAX_LIFETIME,  // max_lifetime = a
    S_GW_REBOOT,        // lose all mappings; the epoch starts again at 0
    S_GW_PORT_OFFSET,   // port_offset = a
    S_GW_DELETE_RESULT, // delete_result = a
    S_GW_MANGLE,        // mangle = a
    S_RESTART_DELAY,    // pcp_set_restart_delay(a ms)
    // runs the client and the gateway for a ms
    S_RUN,
    // checks
    S_EXPECT_STATE,    // the flow's state is a, its result code b
    S_EXPECT_LIFETIME, // the flow's mapping ends in a s, 2 s either way
    S_EXPECT_TABLE,    // the gateway holds a mappings
    S_EXPECT_DELETES,
    S_EXPECT_MAP_REQUESTS,
    S_EXPECT_EXT_PORT,  // the flow's external port is a
    S_EXPECT_SUGGESTED, // the last mapping request suggested port a
} step_op_e;

typedef struct {
    step_op_e op;
    long a, b, c;
    int slot;
} step_t;

typedef struct {
    const char *name;
    step_t steps[MAX_STEPS];
} scenario_t;

// A 300 ms run is many loopback round trips; when no reply is dropped,
// the client sends each request once. Longer runs say why.
static const scenario_t scenarios[] = {
    // RFC 6886 section 3.4: close deletes the mapping
    {"MAP then close",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0},
      {S_EXPECT_TABLE, 1},
      {S_CLOSE, 0, 0, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_TABLE, 0},
      {S_EXPECT_DELETES, 1}}},
    // RFC 6886 section 3.3: the gateway MAY reduce the lifetime
    {"shorter lifetime granted",
     {{S_GW_MAX_LIFETIME, 120},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0},
      {S_EXPECT_LIFETIME, 120, 0, 0, 0}}},
    // RFC 6886 section 3.1: the retransmit comes 250 ms after the first
    // request
    {"reply lost once",
     {{S_GW_DROP, 1},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 1500},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0},
      {S_EXPECT_TABLE, 1},
      {S_EXPECT_MAP_REQUESTS, 2}}},
    // RFC 6886 section 3.6: compare_epochs() takes 3 s of client time, in
    // whole seconds, against no epoch change as a restart; the 3.5 s run
    // puts the next reply past that
    {"epoch advances",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_RUN, 3500},
      {S_MAP, IPPROTO_TCP, 1235, 3600, 1},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 1},
      {S_EXPECT_MAP_REQUESTS, 2}}},
    // RFC 6886 section 3.3: TCP-only and UDP-only mappings
    {"UDP and TCP on one port, close TCP",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_MAP, IPPROTO_UDP, 1234, 3600, 1},
      {S_RUN, 300},
      {S_EXPECT_TABLE, 2},
      {S_CLOSE, 0, 0, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_TABLE, 1},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 1}}},
    // RFC 6886 section 3.1: a client SHOULD send at least one delete
    {"terminate with three flows",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_MAP, IPPROTO_TCP, 1235, 3600, 1},
      {S_MAP, IPPROTO_TCP, 1236, 3600, 2},
      {S_RUN, 300},
      {S_EXPECT_TABLE, 3},
      {S_TERMINATE},
      {S_RUN, 300},
      {S_EXPECT_TABLE, 0}}},
    // RFC 6886 section 3.4: a delete of a mapping that does not exist
    // succeeds
    {"delete of an unknown mapping",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_LIFETIME, 0, 0, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_MAP_REQUESTS, 1},
      {S_EXPECT_TABLE, 0},
      {S_EXPECT_DELETES, 1}}},
    // RFC 6886 section 3.5: Not Authorized/Refused
    {"refused",
     {{S_GW_RESULT, 2},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_failed, 2, 0, 0},
      {S_EXPECT_TABLE, 0}}},
    // The 4 s flow renews after about 2 s, inside the 3 s run, sees the
    // epoch start again and maps every flow again (RFC 6886 section 3.6).
    {"gateway reboot",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_MAP, IPPROTO_TCP, 1235, 4, 1},
      {S_RUN, 300},
      {S_EXPECT_TABLE, 2},
      {S_GW_REBOOT},
      {S_RUN, 3000},
      {S_EXPECT_TABLE, 2},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0}}},
    // RFC 6886 section 3.1: the client gives up, here after 10 s
    // (PCP_RESPONSE_TIMEOUT_MS), inside the 11 s run, and cannot know the
    // gateway mapped it.
    {"every MAP reply withheld",
     {{S_GW_DROP, -1},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 11000},
      {S_EXPECT_STATE, pcp_state_failed, 0, 0, 0},
      {S_EXPECT_TABLE, 1}}},
    // RFC 6886 section 3.3: the client takes the port it got, and a
    // renewal, at half the 4 s lifetime, suggests that port
    {"different external port",
     {{S_GW_PORT_OFFSET, 1000},
      {S_MAP, IPPROTO_TCP, 1234, 4, 0},
      {S_RUN, 300},
      {S_EXPECT_EXT_PORT, 2234, 0, 0, 0},
      {S_RUN, 3000},
      {S_EXPECT_MAP_REQUESTS, 2},
      {S_EXPECT_SUGGESTED, 2234},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0}}},
    // RFC 6886 section 3.7: after a reboot the client waits up to 5 s
    // before it maps again; the 4 s flow sees the reboot at about 2 s
    {"reboot with the RFC restart delay",
     {{S_RESTART_DELAY, 5000},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_MAP, IPPROTO_TCP, 1235, 4, 1},
      {S_RUN, 300},
      {S_GW_REBOOT},
      {S_RUN, 8500},
      {S_EXPECT_TABLE, 2}}},
    // RFC 6886 sections 3.1 and 3.4: a delete whose reply is lost is sent
    // again, and the gateway answers the second as if it succeeded
    {"delete reply lost",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_GW_DROP, 1},
      {S_CLOSE, 0, 0, 0, 0},
      {S_RUN, 1500},
      {S_EXPECT_TABLE, 0},
      {S_EXPECT_DELETES, 2}}},
    // RFC 6886 section 3.4: a mapping set up by hand cannot be deleted; the
    // client sends the delete once and leaves it
    {"delete refused",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_GW_DELETE_RESULT, 2},
      {S_CLOSE, 0, 0, 0, 0},
      {S_RUN, 1500},
      {S_EXPECT_TABLE, 1},
      {S_EXPECT_DELETES, 1}}},
    // RFC 6886 section 3.3: the opcode and the internal port of a reply
    // name the request; a reply for another one does not complete it
    {"replies for another request",
     {{S_GW_MANGLE, MANGLE_OPCODE},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_processing, 0, 0, 0},
      {S_GW_MANGLE, MANGLE_PORT},
      {S_RUN, 600},
      {S_EXPECT_STATE, pcp_state_processing, 0, 0, 0},
      {S_GW_MANGLE, MANGLE_NONE},
      {S_RUN, 1500},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0}}},
};

static const scenario_t *cur;
static uint8_t cur_version;
static int cur_step;

static void expect(const char *what, long got, long expected) {
    if (got != expected) {
        printf("%s, version %u, step %d: %s %ld, expected %ld\n", cur->name,
               cur_version, cur_step, what, got, expected);
        exit(1);
    }
}

static pcp_flow_t *flow_at(pcp_flow_t **flows, int slot) {
    expect("flow in slot", slot >= 0 && slot < MAX_FLOWS && flows[slot], 1);
    return flows[slot];
}

static void run_scenario(const scenario_t *sc, uint8_t version) {
    gateway_t gw;
    pcp_ctx_t *ctx;
    pcp_flow_t *flows[MAX_FLOWS] = {NULL};
    const step_t *s;

    memset(&gw, 0, sizeof(gw));
    gw.sock = scripted_server_open(&gw.port);
    // as if up for a while, so a reboot sets the epoch back
    gw.epoch_base = 1000;
    gw.start = fake_time();
    ctx = scripted_client(version, gw.port);
    // a restart is answered at once, within the row's next run
    pcp_set_restart_delay(ctx, 0);
    cur = sc;
    cur_version = version;
    for (cur_step = 0, s = sc->steps; cur_step < MAX_STEPS && s->op != S_END;
         cur_step++, s++) {
        pcp_flow_info_t info;
        char addr[32];

        switch (s->op) {
        case S_MAP:
            expect("client", ctx != NULL, 1);
            expect("free slot",
                   s->slot >= 0 && s->slot < MAX_FLOWS && !flows[s->slot], 1);
            TEST(snprintf(addr, sizeof(addr), "127.0.0.1:%ld", s->b) <
                 (int)sizeof(addr));
            flows[s->slot] = pcp_new_flow(ctx, Sock_pton(addr), NULL, NULL,
                                          (uint8_t)s->a, (uint32_t)s->c, NULL);
            TEST(flows[s->slot] != NULL);
            break;
        case S_LIFETIME:
            pcp_flow_set_lifetime(flow_at(flows, s->slot), (uint32_t)s->c);
            break;
        case S_CLOSE:
            pcp_close_flow(flow_at(flows, s->slot));
            flows[s->slot] = NULL;
            break;
        case S_TERMINATE:
            expect("client", ctx != NULL, 1);
            pcp_terminate(ctx, 1);
            ctx = NULL;
            memset(flows, 0, sizeof(flows));
            break;
        case S_GW_DROP:
            gw.drop_replies = (int)s->a;
            break;
        case S_GW_RESULT:
            gw.map_result = (uint16_t)s->a;
            break;
        case S_GW_MAX_LIFETIME:
            gw.max_lifetime = (uint32_t)s->a;
            break;
        case S_GW_PORT_OFFSET:
            gw.port_offset = (uint16_t)s->a;
            break;
        case S_GW_DELETE_RESULT:
            gw.delete_result = (uint16_t)s->a;
            break;
        case S_GW_MANGLE:
            gw.mangle = (mangle_e)s->a;
            break;
        case S_RESTART_DELAY:
            expect("client", ctx != NULL, 1);
            pcp_set_restart_delay(ctx, (uint32_t)s->a);
            break;
        case S_GW_REBOOT:
            gw.n_map = 0;
            gw.epoch_base = 0;
            gw.start = fake_time();
            break;
        case S_RUN:
            fake_run(ctx, &gw, s->a);
            break;
        case S_EXPECT_STATE:
            info = scripted_flow_info(flow_at(flows, s->slot));
            expect("state", info.result, s->a);
            expect("result code", info.pcp_result_code, s->b);
            break;
        case S_EXPECT_LIFETIME:
            info = scripted_flow_info(flow_at(flows, s->slot));
            if (labs((long)(info.recv_lifetime_end - fake_time()) - s->a) > 2) {
                expect("lifetime", (long)(info.recv_lifetime_end - fake_time()),
                       s->a);
            }
            break;
        case S_EXPECT_TABLE:
            expect("gateway mappings", gw.n_map, s->a);
            break;
        case S_EXPECT_DELETES:
            expect("deletes", gw.deletes, s->a);
            break;
        case S_EXPECT_MAP_REQUESTS:
            expect("MAP requests", gw.map_requests, s->a);
            break;
        case S_EXPECT_EXT_PORT:
            info = scripted_flow_info(flow_at(flows, s->slot));
            expect("external port", ntohs(info.ext_port), s->a);
            break;
        case S_EXPECT_SUGGESTED:
            expect("suggested port", gw.last_suggested, s->a);
            break;
        case S_END:
            break;
        }
    }
    // a version-2 client must have asked in PCP first, and fallen back
    expect("PCP requests", gw.pcp_requests > 0, version == 2);
    if (ctx) {
        pcp_terminate(ctx, 0);
    }
    CLOSE(gw.sock);
}
#endif

int main(void) {
    pcp_log_level = PCP_LOGLVL_NONE;
    PD_SOCKET_STARTUP();
    fake_base = time(NULL);
    pcp_set_clock_fn(fake_clock);

#if PCP_MIN_SUPPORTED_VERSION > 0
    printf("NAT-PMP support is disabled; nothing to test.\n");
#else
    {
        // ROW=<name> runs one row
        const char *row = getenv("ROW");
        size_t i;
        uint8_t version;

        for (i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
            if (row && strcmp(row, scenarios[i].name)) {
                continue;
            }
            for (version = 0; version <= 2; version += 2) {
                run_scenario(&scenarios[i], version);
            }
        }
    }
#endif

    PD_SOCKET_CLEANUP();
    return 0;
}

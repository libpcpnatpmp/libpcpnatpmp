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

#include <setjmp.h>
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

// where the gateway sends its MAP replies from
typedef enum { FROM_GATEWAY, FROM_OTHER_ADDRESS } reply_from_e;

typedef struct {
    PCP_SOCKET sock;
    int port;
    // The epoch sent is epoch_base plus the seconds since start (RFC 6886
    // section 3.6), as a fixed epoch looks like a restart to the client
    // after about 3 s.
    uint32_t epoch_base;
    time_t start;
    uint32_t epoch_speed;   // epoch seconds per 32 s of time; 0: 32
    uint16_t map_result;    // NAT-PMP result code for a MAP; 0 maps
    uint32_t max_lifetime;  // 0: grant the lifetime asked for
    int drop_replies;       // MAP replies to withhold after acting; -1: all
    uint16_t port_offset;   // a new mapping's external port is internal + this
    uint16_t delete_result; // NAT-PMP result code for a delete; 0 deletes
    mangle_e mangle;
    uint16_t announce_result; // NAT-PMP result code for an ANNOUNCE
    int no_natpmp;            // answer version 0 with Unsupported Version
    PCP_SOCKET other;         // MAP replies go out from it when valid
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
    uint32_t speed = gw->epoch_speed ? gw->epoch_speed : 32;

    return gw->epoch_base + (uint32_t)(fake_time() - gw->start) * speed / 32;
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
    if (req[0] != 0 || gw->no_natpmp) {
        nat_pmp_inv_version_resp_t resp;

        gw->pcp_requests += req[0] != 0;
        memset(&resp, 0, sizeof(resp));
        resp.opcode = (uint8_t)(0x80 | req[1]);
        resp.result = htons(NATPMP_UNSUPP_VERSION);
        resp.epoch = htonl(gw_epoch(gw));
        scripted_server_send(server, (uint8_t *)&resp, sizeof(resp), from);
    } else if (req[1] == NATPMP_OPCODE_ANNOUNCE) { // RFC 6886 section 3.2
        nat_pmp_announce_resp_t resp;

        memset(&resp, 0, sizeof(resp));
        resp.opcode = 0x80 | NATPMP_OPCODE_ANNOUNCE;
        resp.result = htons(gw->announce_result);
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
            scripted_server_send(gw->other != PCP_INVALID_SOCKET ? gw->other
                                                                 : server,
                                 (uint8_t *)&resp, sizeof(resp), from);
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
    int max = -1;
    fd_set fds;
    int n;

    FD_ZERO(&fds);
    if (gw->sock != PCP_INVALID_SOCKET) {
        FD_SET(gw->sock, &fds);
        max = (int)gw->sock;
    }
    if (client != PCP_INVALID_SOCKET) {
        FD_SET(client, &fds);
        max = (int)client > max ? (int)client : max;
    }
    n = select(max + 1, &fds, NULL, NULL, &tout);
    TEST(n >= 0);
    if (n == 0) {
        return 0;
    }
    if (gw->sock != PCP_INVALID_SOCKET && FD_ISSET(gw->sock, &fds)) {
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
    S_MAP_EXT,  // as S_MAP, suggesting external port b
    S_PEER,     // as S_MAP, a PEER to 8.8.8.8:9
    S_LIFETIME, // pcp_flow_set_lifetime(c)
    // option setters; b is the return expected, -1 not checked
    S_FILTER,         // only 10.0.0.0/8 may send
    S_PREFER_FAILURE, // needs S_MAP_EXT
    S_THIRD_PARTY,    // for 10.0.0.5
    S_CLOSE,
    S_TERMINATE, // pcp_terminate(ctx, 1); later runs are gateway only
    // gateway
    S_GW_DROP,            // drop_replies = a
    S_GW_RESULT,          // map_result = a
    S_GW_MAX_LIFETIME,    // max_lifetime = a
    S_GW_REBOOT,          // lose all mappings; the epoch starts again at 0
    S_GW_PORT_OFFSET,     // port_offset = a
    S_GW_DELETE_RESULT,   // delete_result = a
    S_GW_MANGLE,          // mangle = a
    S_GW_EPOCH_SPEED,     // epoch_speed = a
    S_GW_ANNOUNCE_RESULT, // announce_result = a
    S_GW_NO_NATPMP,       // no_natpmp = 1
    S_GW_REPLY_FROM,      // MAP replies from a, a reply_from_e
    S_GW_CLOSE,           // stop listening; requests get ICMP Port Unreachable
    S_RESTART_DELAY,      // pcp_set_restart_delay(a ms)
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
    S_EXPECT_EXT_ADDR,  // the flow's external IPv4 address is a
} step_op_e;

typedef struct {
    step_op_e op;
    long a, b, c;
    int slot;
} step_t;

typedef struct {
    const char *name;
    step_t steps[MAX_STEPS];
    // A row for a bug not fixed yet says what it is. A failed check then
    // ends the row and is reported, and a pass fails the test, so that
    // the fix removes the mark.
    const char *known_bug;
} scenario_t;

// A gateway whose epoch grows by `speed` s in 32 s maps one flow and,
// 35 s later, a second one; it gets `requests` MAP requests, 2 when the
// client sees no reboot.
#define EPOCH_SPEED_STEPS(speed, requests)                                     \
    {                                                                          \
        {S_GW_EPOCH_SPEED, (speed)}, {S_MAP, IPPROTO_TCP, 1234, 3600, 0},      \
            {S_RUN, 300}, {S_RUN, 35000}, {S_MAP, IPPROTO_TCP, 1235, 3600, 1}, \
            {S_RUN, 300}, {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 1},      \
            {S_EXPECT_MAP_REQUESTS, (requests)},                               \
    }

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
    // RFC 6886 section 3.6: an epoch that grows at 27/32 of the client's
    // time is no reboot, as it stays above 7/8 of it less 2 s for up to
    // 64 s; PCP's rule (RFC 6887 section 8.5), 15/16 less 2 s, takes it
    // for a reboot after 22 s
    {"epoch slower than real time", EPOCH_SPEED_STEPS(27, 2)},
    // RFC 6886 section 3.6: at 24/32, below 7/8, the epoch is 26 s after
    // 35 s, more than 2 s below the 30 s expected: a reboot, seen in the
    // reply to the second flow, and the client maps the first flow again
    {"epoch much slower than real time", EPOCH_SPEED_STEPS(24, 3)},
    // RFC 6886 section 3.6: at 40/32 the epoch is 43 s after 35 s; an
    // epoch above the expected one is no reboot
    {"epoch faster than real time", EPOCH_SPEED_STEPS(40, 2)},
    // RFC 6886 section 3.1: requests go one at a time; while the first
    // flow waits for a reply, it alone is sent, and sent again after
    // 250 ms
    {"three flows sent one at a time",
     {{S_GW_DROP, -1},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_MAP, IPPROTO_TCP, 1235, 3600, 1},
      {S_MAP, IPPROTO_TCP, 1236, 3600, 2},
      {S_RUN, 300},
      {S_EXPECT_MAP_REQUESTS, 2}}},
    // RFC 6886 section 3.3: a reply from an address other than the
    // gateway's is dropped
    {"replies from another address",
     {{S_GW_REPLY_FROM, FROM_OTHER_ADDRESS},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_processing, 0, 0, 0},
      {S_GW_REPLY_FROM, FROM_GATEWAY},
      {S_RUN, 1500},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0}}},
    // RFC 6886 section 3.2: the address in a reply with a non-zero result
    // is not defined, and is ignored; 3 is Network Failure. A NAT-PMP error
    // has no lifetime, so the probe waits PCP_MIN_ERROR_WAIT, 30 s, before
    // it asks again.
    {"external address with a non-zero result",
     {{S_GW_ANNOUNCE_RESULT, 3},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_EXT_ADDR, 0},
      {S_GW_ANNOUNCE_RESULT, 0},
      {S_RUN, 30000},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0},
      {S_EXPECT_EXT_ADDR, 0x07070707}}},
    // RFC 6886 section 3.5: a gateway that answers even version 0 with
    // Unsupported Version speaks neither PCP nor NAT-PMP
    {"Unsupported Version to NAT-PMP",
     {{S_GW_NO_NATPMP},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_failed, PCP_RES_UNSUPP_VERSION, 0, 0}}},
    // RFC 6886 sections 3.1 and 3.8: an ICMP Port Unreachable means no
    // NAT-PMP here, and the client stops at once, not after its timeout
    {"no gateway listening",
     {{S_GW_CLOSE},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 1000},
      {S_EXPECT_STATE, pcp_state_failed, 0, 0, 0}},
#if defined(__linux__) || defined(WIN32)
     NULL},
#else
     "the client ignores ICMP Port Unreachable and waits for its timeout"},
#endif
    // RFC 6886 section 3.3: a NAT-PMP request maps only UDP or TCP and
    // has no options. A request it cannot carry fails at once, with the
    // code a PCP server would give (RFC 6887 section 7.4), and sends nothing.
    {"PEER",
     {{S_PEER, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_failed, PCP_RES_UNSUPP_OPCODE, 0, 0},
      {S_EXPECT_MAP_REQUESTS, 0}}},
    {"protocol other than TCP or UDP",
     {{S_MAP, 47, 1234, 3600, 0}, // GRE
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_failed, PCP_RES_UNSUPP_PROTOCOL, 0, 0},
      {S_EXPECT_MAP_REQUESTS, 0}}},
    {"PREFER_FAILURE",
     {{S_MAP_EXT, IPPROTO_TCP, 1234, 3600, 0},
      {S_PREFER_FAILURE, 0, PCP_ERR_SUCCESS, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_failed, PCP_RES_UNSUPP_OPTION, 0, 0},
      {S_EXPECT_MAP_REQUESTS, 0}}},
    {"FILTER",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_FILTER, 0, PCP_ERR_SUCCESS, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_failed, PCP_RES_UNSUPP_OPTION, 0, 0},
      {S_EXPECT_MAP_REQUESTS, 0}}},
    {"THIRD_PARTY",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_THIRD_PARTY, 0, PCP_ERR_SUCCESS, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_failed, PCP_RES_UNSUPP_OPTION, 0, 0},
      {S_EXPECT_MAP_REQUESTS, 0}}},
    // RFC 6886 section 3.4: no option applies to a delete, so it goes out
    {"FILTER on a delete",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_FILTER, 0, PCP_ERR_SUCCESS, 0, 0},
      {S_LIFETIME, 0, 0, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_MAP_REQUESTS, 1},
      {S_EXPECT_DELETES, 1}}},
    // refused on a mapped flow, which then stays mapped and is deleted on
    // close (RFC 6886 section 3.4)
    {"FILTER on a mapped flow",
     {{S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 300},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0},
      {S_FILTER, 0, PCP_ERR_UNSUP_VERSION, 0, 0},
      {S_EXPECT_STATE, pcp_state_succeeded, 0, 0, 0},
      {S_CLOSE, 0, 0, 0, 0},
      {S_RUN, 300},
      {S_EXPECT_DELETES, 1},
      {S_EXPECT_TABLE, 0}}},
    // as above, but the reply to the MAP is lost: the gateway may hold the
    // mapping all the same
    {"FILTER on a sent, unanswered MAP",
     {{S_GW_DROP, -1},
      {S_MAP, IPPROTO_TCP, 1234, 3600, 0},
      {S_RUN, 100},
      {S_EXPECT_TABLE, 1},
      {S_FILTER, 0, PCP_ERR_UNSUP_VERSION, 0, 0},
      {S_GW_DROP, 0},
      {S_CLOSE, 0, 0, 0, 0},
      {S_RUN, 500},
      {S_EXPECT_DELETES, 1},
      {S_EXPECT_TABLE, 0}}},
};

static const scenario_t *cur;
static uint8_t cur_version;
static int cur_step;
static jmp_buf row_end; // a known bug or a skip ends the row here

static void expect(const char *what, long got, long expected) {
    if (got != expected) {
        printf("%s, version %u, step %d: %s %ld, expected %ld\n", cur->name,
               cur_version, cur_step, what, got, expected);
        if (!cur->known_bug) {
            exit(1);
        }
        printf("  known bug: %s\n", cur->known_bug);
        longjmp(row_end, 1);
    }
}

static pcp_flow_t *flow_at(pcp_flow_t **flows, int slot) {
    expect("flow in slot", slot >= 0 && slot < MAX_FLOWS && flows[slot], 1);
    return flows[slot];
}

static void run_scenario(const scenario_t *sc, uint8_t version) {
    // static, as the steps change them and longjmp() comes back here
    static gateway_t gw;
    static pcp_ctx_t *ctx;
    static pcp_flow_t *flows[MAX_FLOWS];
    const step_t *s;
    struct sockaddr_storage internal, ext, peer, other;

    TEST(sock_pton("8.8.8.8:9", (struct sockaddr *)&peer) == 0);
    TEST(sock_pton("10.0.0.5", (struct sockaddr *)&other) == 0);
    memset(&gw, 0, sizeof(gw));
    memset(flows, 0, sizeof(flows));
    gw.other = PCP_INVALID_SOCKET;
    gw.sock = scripted_server_open(&gw.port);
    // as if up for a while, so a reboot sets the epoch back
    gw.epoch_base = 1000;
    gw.start = fake_time();
    ctx = scripted_client(version, gw.port);
    // a restart is answered at once, within the row's next run
    pcp_set_restart_delay(ctx, 0);
    cur = sc;
    cur_version = version;
    if (setjmp(row_end)) {
        goto done;
    }
    for (cur_step = 0, s = sc->steps; cur_step < MAX_STEPS && s->op != S_END;
         cur_step++, s++) {
        pcp_flow_info_t info;
        char addr[32];
        pcp_errno ret = PCP_ERR_SUCCESS;

        switch (s->op) {
        case S_MAP:
        case S_MAP_EXT:
        case S_PEER:
            expect("client", ctx != NULL, 1);
            expect("free slot",
                   s->slot >= 0 && s->slot < MAX_FLOWS && !flows[s->slot], 1);
            TEST(snprintf(addr, sizeof(addr), "127.0.0.1:%ld", s->b) <
                 (int)sizeof(addr));
            TEST(sock_pton(addr, (struct sockaddr *)&internal) == 0);
            TEST(snprintf(addr, sizeof(addr), "0.0.0.0:%ld", s->b) <
                 (int)sizeof(addr));
            TEST(sock_pton(addr, (struct sockaddr *)&ext) == 0);
            flows[s->slot] = pcp_new_flow(
                ctx, (struct sockaddr *)&internal,
                s->op == S_PEER ? (struct sockaddr *)&peer : NULL,
                s->op == S_MAP_EXT ? (struct sockaddr *)&ext : NULL,
                (uint8_t)s->a, (uint32_t)s->c, NULL);
            TEST(flows[s->slot] != NULL);
            break;
        case S_FILTER:
            ret = pcp_flow_set_filter_opt(flow_at(flows, s->slot),
                                          (struct sockaddr *)&other, 8);
            break;
        case S_PREFER_FAILURE:
            ret = pcp_flow_set_prefer_failure_opt(flow_at(flows, s->slot));
            break;
        case S_THIRD_PARTY:
            ret = pcp_flow_set_3rd_party_opt(flow_at(flows, s->slot),
                                             (struct sockaddr *)&other);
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
        case S_GW_EPOCH_SPEED:
            gw.epoch_speed = (uint32_t)s->a;
            break;
        case S_GW_ANNOUNCE_RESULT:
            gw.announce_result = (uint16_t)s->a;
            break;
        case S_GW_NO_NATPMP:
            gw.no_natpmp = 1;
            break;
        case S_GW_CLOSE:
            CLOSE(gw.sock);
            gw.sock = PCP_INVALID_SOCKET;
            break;
        case S_GW_REPLY_FROM:
            if (gw.other != PCP_INVALID_SOCKET) {
                CLOSE(gw.other);
                gw.other = PCP_INVALID_SOCKET;
            }
            if (s->a == FROM_OTHER_ADDRESS) {
                int port = gw.port; // only the address differs

                gw.other = scripted_server_try_open("127.0.0.2", &port);
                // macOS has only 127.0.0.1 on loopback
                if (gw.other == PCP_INVALID_SOCKET) {
                    printf("%s: 127.0.0.2 cannot be bound here; skipped\n",
                           sc->name);
                    goto done;
                }
            }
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
        case S_EXPECT_EXT_ADDR: {
            uint32_t ip;

            info = scripted_flow_info(flow_at(flows, s->slot));
            // an IPv4 address is IPv4-mapped, in the last 4 octets
            memcpy(&ip, &info.ext_ip.s6_addr[12], sizeof(ip));
            expect("external address", (long)ntohl(ip), s->a);
            break;
        }
        case S_END:
            break;
        }
        if ((s->op == S_FILTER || s->op == S_PREFER_FAILURE ||
             s->op == S_THIRD_PARTY) &&
            s->b != -1) {
            expect("setter return", ret, s->b);
        }
    }
    // a version-2 client must have asked in PCP first, and fallen back,
    // unless no gateway listened
    if (gw.sock != PCP_INVALID_SOCKET) {
        expect("PCP requests", gw.pcp_requests > 0, version == 2);
    }
    if (sc->known_bug) {
        printf("%s, version %u: passes; remove its known bug mark\n", sc->name,
               version);
        exit(1);
    }
done:
    if (ctx) {
        pcp_terminate(ctx, 0);
    }
    if (gw.other != PCP_INVALID_SOCKET) {
        CLOSE(gw.other);
    }
    if (gw.sock != PCP_INVALID_SOCKET) {
        CLOSE(gw.sock);
    }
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

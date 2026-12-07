/*
 *------------------------------------------------------------------
 * test_servers_info.c
 *
 * pcp_get_servers_info() and pcp_probe_servers()
 *
 *------------------------------------------------------------------
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#else
#include "default_config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef WIN32
#include "pcp_win_defines.h"
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#endif

#include "pcpnatpmp.h"

#include "pcp_client_db.h"
#include "pcp_socket.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "test_pcp_server_helper.h"
#include "unp.h"

static size_t count_probing(pcp_ctx_t *ctx) {
    size_t count, i, probing = 0;
    pcp_server_info_t *info = pcp_get_servers_info(ctx, &count);

    for (i = 0; i < count; i++) {
        if (info[i].status == pcp_server_probing) {
            probing++;
        }
    }
    free(info);
    return probing;
}

static int count_probe_iter(pcp_flow_t *f, void *data) {
    if (f->kd.operation == PCP_OPCODE_ANNOUNCE) {
        ++*(size_t *)data;
    }
    return 0;
}

// The probes in the flow database: an answered probe leaves it, so that
// the library sends no ANNOUNCE the caller did not ask for.
static size_t count_probes(pcp_ctx_t *ctx) {
    size_t probes = 0;

    pcp_db_foreach_flow(ctx, count_probe_iter, &probes);
    return probes;
}

// runs the library and the test servers until no server is probing, or
// timeout_ms ran out
static void pulse_until_answered(pcp_ctx_t *ctx,
                                 test_pcp_server_sequence_t *sequences,
                                 size_t sequence_count, int timeout_ms) {
    struct timeval end;

    TEST(gettimeofday(&end, NULL) == 0);
    end.tv_sec += timeout_ms / 1000;
    end.tv_usec += (timeout_ms % 1000) * 1000;
    timeval_align(&end);

    for (;;) {
        struct timeval now;
        struct timeval tv = {0, 0};
        struct timeval slice = {0, 20000};
        fd_set read_fds;
        PCP_SOCKET sock = pcp_get_socket(ctx);
        size_t i;

        for (i = 0; i < sequence_count; i++) {
            test_pcp_server_sequence_pulse(&sequences[i], 0);
        }
        pcp_pulse(ctx, &tv);
        for (i = 0; i < sequence_count; i++) {
            test_pcp_server_sequence_pulse(&sequences[i], 0);
        }

        TEST(gettimeofday(&now, NULL) == 0);
        if (((count_probing(ctx) == 0) && (count_probes(ctx) == 0)) ||
            (timeval_comp(&now, &end) >= 0)) {
            return;
        }

        FD_ZERO(&read_fds);
        FD_SET(sock, &read_fds);
        TEST(select((int)sock + 1, &read_fds, NULL, NULL, &slice) >= 0);
    }
}

static void test_no_servers(void) {
    pcp_ctx_t *ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    size_t count = 7;

    TEST(pcp_get_servers_info(NULL, &count) == NULL);
    TEST(count == 0);
    TEST(pcp_get_servers_info(ctx, NULL) == NULL);
    count = 7;
    TEST(pcp_get_servers_info(ctx, &count) == NULL);
    TEST(count == 0);
    TEST(pcp_probe_servers(NULL) == 0);
    TEST(pcp_probe_servers(ctx) == 0);

    pcp_terminate(ctx, 0);
}

#ifdef PCP_USE_IPV6_SOCKET
static const pcp_server_info_t *find_server(const pcp_server_info_t *info,
                                            size_t count, uint16_t port) {
    size_t i;

    for (i = 0; i < count; i++) {
        if (ntohs(info[i].port) == port) {
            return &info[i];
        }
    }
    return NULL;
}

// a PCP v1 and a PCP v2 server; the client starts at version 2
static void test_probe_two_versions(void) {
    test_pcp_server_config_t configs[2];
    test_pcp_server_sequence_t sequences[2];
    pcp_ctx_t *ctx;
    pcp_server_info_t *info;
    const pcp_server_info_t *v1, *v2;
    size_t count;
    char port[2][8];
    char addr[2][40];

    TEST(test_free_udp_port("0.0.0.0", port[0], sizeof(port[0])) == 0);
    TEST(test_free_udp_port("::1", port[1], sizeof(port[1])) == 0);
    (void)snprintf(addr[0], sizeof(addr[0]), "127.0.0.1:%s", port[0]);
    (void)snprintf(addr[1], sizeof(addr[1]), "[::1]:%s", port[1]);
    test_pcp_server_config_init(&configs[0]);
    configs[0].server_port = port[0];
    configs[0].server_address = "127.0.0.1";
    configs[0].server_info.server_version = 1;
    test_pcp_server_config_init(&configs[1]);
    configs[1].server_port = port[1];
    configs[1].server_address = "::1";
    configs[1].server_info.server_version = 2;
    test_pcp_server_sequence_init(&sequences[0], &configs[0], 1);
    test_pcp_server_sequence_init(&sequences[1], &configs[1], 1);
    test_sleep_ms(100);

    ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    TEST(pcp_add_server(ctx, Sock_pton(addr[0]), 2) >= 0);
    TEST(pcp_add_server(ctx, Sock_pton(addr[1]), 2) >= 0);

    // nothing sent yet
    info = pcp_get_servers_info(ctx, &count);
    TEST(info != NULL);
    TEST(count == 2);
    TEST(info[0].status == pcp_server_probing);
    TEST(info[0].epoch_known == 0);
    TEST(info[1].status == pcp_server_probing);
    free(info);

    TEST(pcp_probe_servers(ctx) == 2);
    // the requests are queued; probing again adds none
    TEST(pcp_probe_servers(ctx) == 0);
    pulse_until_answered(ctx, sequences, 2, 3000);
    TEST(count_probes(ctx) == 0);

    info = pcp_get_servers_info(ctx, &count);
    TEST(count == 2);
    v1 = find_server(info, count, (uint16_t)atoi(port[0]));
    v2 = find_server(info, count, (uint16_t)atoi(port[1]));
    TEST(v1 != NULL);
    TEST(v2 != NULL);
    TEST(IN6_IS_ADDR_V4MAPPED(&v1->ip));
    TEST(v1->status == pcp_server_working);
    TEST(v1->pcp_version == 1);
    TEST(v1->epoch_known);
    TEST(IN6_IS_ADDR_LOOPBACK(&v2->ip));
    TEST(v2->status == pcp_server_working);
    TEST(v2->pcp_version == 2);
    TEST(v2->epoch_known);
    free(info);

    // a server that answered is not probed again
    TEST(pcp_probe_servers(ctx) == 0);

    pcp_terminate(ctx, 0);
    test_pcp_server_sequence_stop(&sequences[0]);
    test_pcp_server_sequence_stop(&sequences[1]);
}
#endif

// Probes a port on which no server listens: nothing binds it again.
static pcp_ctx_t *probe_absent_server(char *port, size_t port_size) {
    pcp_ctx_t *ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    char addr[32];

    TEST(test_free_udp_port("127.0.0.1", port, port_size) == 0);
    (void)snprintf(addr, sizeof(addr), "127.0.0.1:%s", port);
    TEST(pcp_add_server(ctx, Sock_pton(addr), 2) >= 0);
    TEST(pcp_probe_servers(ctx) == 1);
    return ctx;
}

// A flow made before the probe is still unsent, so the server is probed;
// the flow and the probe are sent, and the probe gets its answer, also
// when the flow, not the probe, is the server's ping.
static void test_probe_with_unsent_flow(void) {
    test_pcp_server_config_t config;
    test_pcp_server_sequence_t sequence;
    pcp_ctx_t *ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    pcp_server_info_t *info;
    size_t count;
    char port[8];
    char addr[32];

    TEST(test_free_udp_port("0.0.0.0", port, sizeof(port)) == 0);
    (void)snprintf(addr, sizeof(addr), "127.0.0.1:%s", port);
    test_pcp_server_config_init(&config);
    config.server_port = port;
    config.server_address = "127.0.0.1";
    test_pcp_server_sequence_init(&sequence, &config, 1);
    test_sleep_ms(100);

    TEST(pcp_add_server(ctx, Sock_pton(addr), 2) >= 0);
    TEST(pcp_new_flow(ctx, Sock_pton("127.0.0.1:1234"), NULL, NULL, IPPROTO_TCP,
                      100, NULL) != NULL);
    TEST(pcp_probe_servers(ctx) == 1);
    pulse_until_answered(ctx, &sequence, 1, 3000);
    TEST(count_probes(ctx) == 0);

    info = pcp_get_servers_info(ctx, &count);
    TEST(count == 1);
    TEST(info[0].status == pcp_server_working);
    TEST(info[0].epoch_known);
    free(info);
    TEST(pcp_probe_servers(ctx) == 0);

    pcp_terminate(ctx, 0);
    test_pcp_server_sequence_stop(&sequence);
}

// no server listens: it stays probing until the library gives up on it
static void test_probe_no_answer(void) {
    char port[8];
    pcp_ctx_t *ctx = probe_absent_server(port, sizeof(port));
    pcp_server_info_t *info;
    size_t count;

    pulse_until_answered(ctx, NULL, 0, 500);

    info = pcp_get_servers_info(ctx, &count);
    TEST(count == 1);
    TEST(info[0].status == pcp_server_probing);
    TEST(info[0].epoch_known == 0);
    TEST(ntohs(info[0].port) == (uint16_t)atoi(port));
    free(info);

    pcp_terminate(ctx, 0);
}

// A scripted server on a port the system picks, for answers pcp-server
// cannot give: NAT-PMP, or an ANNOUNCE in place of the probe's answer.
static PCP_SOCKET open_scripted_server(char *addr, size_t addr_len) {
    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    PCP_SOCKET sock = socket(AF_INET, SOCK_DGRAM, 0);

    TEST(sock != PCP_INVALID_SOCKET);
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    TEST(inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr) == 1);
    TEST(bind(sock, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    TEST(getsockname(sock, (struct sockaddr *)&sin, &len) == 0);
    (void)snprintf(addr, addr_len, "127.0.0.1:%d", ntohs(sin.sin_port));
    return sock;
}

typedef struct scripted_requests {
    int pcp;         // requests of version 1 or 2
    int natpmp_addr; // NAT-PMP external address requests (opcode 0)
} scripted_requests_t;

// what the scripted server sends back to one request
typedef void (*scripted_answer_fn)(PCP_SOCKET sock, const uint8_t *req,
                                   int req_len,
                                   const struct sockaddr_storage *from);

// Runs the client for `ms` milliseconds of wall-clock time (select() may
// sleep longer than asked, by a whole timer tick on Windows); the scripted
// server counts each request and answers it with `answer`.
static void pump_scripted(pcp_ctx_t *ctx, PCP_SOCKET sock, int ms,
                          scripted_answer_fn answer,
                          scripted_requests_t *seen) {
    struct timeval end, now;

    TEST(gettimeofday(&end, NULL) == 0);
    end.tv_sec += ms / 1000;
    end.tv_usec += (ms % 1000) * 1000;
    timeval_align(&end);

    for (;;) {
        struct timeval tout = {0, 10000};
        fd_set fds;

        TEST(gettimeofday(&now, NULL) == 0);
        if (timeval_comp(&now, &end) >= 0) {
            break;
        }
        pcp_pulse(ctx, NULL);
        FD_ZERO(&fds);
        FD_SET(sock, &fds);
        int ready = select((int)sock + 1, &fds, NULL, NULL, &tout);

        TEST(ready >= 0);
        if (ready > 0) {
            uint8_t req[PCP_MAX_LEN];
            struct sockaddr_storage from;
            socklen_t from_len = sizeof(from);
            int got = (int)recvfrom(sock, (char *)req, sizeof(req), 0,
                                    (struct sockaddr *)&from, &from_len);

            TEST(got >= 2);
            if (req[0] != 0) {
                seen->pcp++;
            } else if (req[1] == 0) {
                seen->natpmp_addr++;
            }
            answer(sock, req, got, &from);
        }
    }
}

static void send_to(PCP_SOCKET sock, const uint8_t *msg, size_t len,
                    const struct sockaddr_storage *to) {
    TEST(sendto(sock, (const char *)msg, (int)len, 0,
                (const struct sockaddr *)to,
                (int)SA_LEN((struct sockaddr *)to)) == (int)len);
}

#if PCP_MIN_SUPPORTED_VERSION == 0
// RFC 6886: a NAT-PMP gateway answers any other version with Unsupported
// Version, and an external address request with its address
static void answer_as_natpmp(PCP_SOCKET sock, const uint8_t *req, int req_len,
                             const struct sockaddr_storage *from) {
    uint8_t resp[12] = {0}; // RFC 6886 section 3.2: address response
    uint32_t epoch = htonl(500);
    uint16_t result = htons(req[0] != 0 ? 1 : 0);

    (void)req_len;
    resp[1] = 0x80 | req[1];
    memcpy(resp + 2, &result, 2);
    memcpy(resp + 4, &epoch, 4);
    if (req[0] != 0) {
        send_to(sock, resp, 8, from);
        return;
    }
    TEST(inet_pton(AF_INET, "203.0.113.7", resp + 8) == 1);
    send_to(sock, resp, 12, from);
}
#endif

// A PCP v2 server that leaves the probe unanswered and sends an ANNOUNCE
// (RFC 6887, 14.1.3) instead, as after a restart.
static void answer_with_announce(PCP_SOCKET sock, const uint8_t *req,
                                 int req_len,
                                 const struct sockaddr_storage *from) {
    uint8_t announce[24] = {0}; // RFC 6887 section 7.2: response header
    uint32_t epoch = htonl(77);

    (void)req;
    (void)req_len;
    announce[0] = 2;
    announce[1] = 0x80; // ANNOUNCE response
    memcpy(announce + 8, &epoch, 4);
    send_to(sock, announce, sizeof(announce), from);
}

// A server that speaks no version the client does: it answers every
// request, NAT-PMP's too, with Unsupported Version.
static void answer_unsupported_version(PCP_SOCKET sock, const uint8_t *req,
                                       int req_len,
                                       const struct sockaddr_storage *from) {
    uint8_t resp[8] = {0}; // RFC 6886 section 3.5: header and epoch
    uint32_t epoch = htonl(500);
    uint16_t result = htons(1);

    (void)req_len;
    resp[1] = 0x80 | req[1];
    memcpy(resp + 2, &result, 2);
    memcpy(resp + 4, &epoch, 4);
    send_to(sock, resp, sizeof(resp), from);
}

static pcp_server_info_t only_server(pcp_ctx_t *ctx) {
    size_t count;
    pcp_server_info_t *info = pcp_get_servers_info(ctx, &count);
    pcp_server_info_t first;

    TEST(info != NULL && count == 1);
    first = info[0];
    free(info);
    return first;
}

// Opens a scripted server, adds it with the PCP version given and probes
// it; the caller pumps its answers.
static pcp_ctx_t *probe_scripted_server(PCP_SOCKET *sock, uint8_t version) {
    char addr[32];
    pcp_ctx_t *ctx;

    *sock = open_scripted_server(addr, sizeof(addr));
    ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);
    TEST(pcp_add_server(ctx, Sock_pton(addr), version) >= 0);
    TEST(pcp_probe_servers(ctx) == 1);
    return ctx;
}

#if PCP_MIN_SUPPORTED_VERSION == 0
// The probe falls back to NAT-PMP, where its ANNOUNCE is already the
// external address request: that request goes out once.
static void test_probe_natpmp(void) {
    PCP_SOCKET sock;
    pcp_ctx_t *ctx = probe_scripted_server(&sock, 2);
    scripted_requests_t seen = {0, 0};
    pcp_server_info_t info;
    time_t started;

    started = time(NULL);
    pump_scripted(ctx, sock, 600, answer_as_natpmp, &seen);

    info = only_server(ctx);
    TEST(info.status == pcp_server_working);
    TEST(info.pcp_version == 0);
    TEST(info.epoch_known);
    // the epoch the server sent, plus the whole seconds since it arrived
    TEST(info.epoch >= 500 &&
         info.epoch <= 500 + (uint32_t)(time(NULL) - started));
    TEST(seen.pcp == 1);
    TEST(seen.natpmp_addr == 1);

    pcp_terminate(ctx, 0);
    CLOSE(sock);
}

// A server added as a NAT-PMP gateway (version 0): the probe is its one
// external address request.
static void test_probe_natpmp_gateway(void) {
    PCP_SOCKET sock;
    pcp_ctx_t *ctx = probe_scripted_server(&sock, 0);
    scripted_requests_t seen = {0, 0};
    pcp_server_info_t info;

    pump_scripted(ctx, sock, 600, answer_as_natpmp, &seen);

    info = only_server(ctx);
    TEST(info.status == pcp_server_working);
    TEST(info.pcp_version == 0);
    TEST(seen.pcp == 0);
    TEST(seen.natpmp_addr == 1);

    pcp_terminate(ctx, 0);
    CLOSE(sock);
}
#endif

static struct timeval fake_now;

static void fake_clock(struct timeval *now) { *now = fake_now; }

// A server the library gave up on is probed again when the library is
// ready to ping it again. The clock is faked: that is an hour later.
static void test_probe_again_after_failure(void) {
    pcp_ctx_t *ctx;
    char port[8];
    int i;

    TEST(gettimeofday(&fake_now, NULL) == 0);
    pcp_set_clock_fn(fake_clock);
    ctx = probe_absent_server(port, sizeof(port));

    // PCP_RESPONSE_TIMEOUT_MS is 10 s; 100 s is more than enough
    for (i = 0; i < 100; i++) {
        pcp_pulse(ctx, NULL);
        if (only_server(ctx).status == pcp_server_not_working) {
            break;
        }
        fake_now.tv_sec++;
    }
    TEST(only_server(ctx).status == pcp_server_not_working);
    TEST(pcp_probe_servers(ctx) == 0);

    fake_now.tv_sec += PCP_SERVER_DISCOVERY_RETRY_DELAY + 1;
    pcp_pulse(ctx, NULL);
    TEST(only_server(ctx).status == pcp_server_probing);
    TEST(pcp_probe_servers(ctx) == 1);

    pcp_terminate(ctx, 0);
    pcp_set_clock_fn(NULL);
}

// Version negotiation runs down to the lowest version built in and fails
// there: the server is given up on, not left probing.
static void test_probe_no_common_version(void) {
    PCP_SOCKET sock;
    pcp_ctx_t *ctx = probe_scripted_server(&sock, 2);
    scripted_requests_t seen = {0, 0};
    pcp_server_info_t info;

    pump_scripted(ctx, sock, 600, answer_unsupported_version, &seen);

    info = only_server(ctx);
    TEST(info.status == pcp_server_not_working);
    TEST(seen.pcp >= 1);
    TEST(seen.natpmp_addr == (PCP_MIN_SUPPORTED_VERSION == 0));
    // a server given up on is not probed again
    TEST(pcp_probe_servers(ctx) == 0);

    pcp_terminate(ctx, 0);
    CLOSE(sock);
}

// An ANNOUNCE response and an unsolicited ANNOUNCE are the same message:
// either gives the epoch the probe asks for, so either answers it, and the
// probe is not sent again when its first retransmission is due (3 s).
static void test_probe_answered_by_announce(void) {
    PCP_SOCKET sock;
    pcp_ctx_t *ctx = probe_scripted_server(&sock, 2);
    scripted_requests_t seen = {0, 0};
    pcp_server_info_t info;
    time_t started;

    started = time(NULL);
    pump_scripted(ctx, sock, 3600, answer_with_announce, &seen);

    info = only_server(ctx);
    TEST(info.status == pcp_server_working);
    TEST(info.pcp_version == 2);
    TEST(info.epoch_known);
    // the epoch the server sent, plus the whole seconds since it arrived
    TEST(info.epoch >= 77 &&
         info.epoch <= 77 + (uint32_t)(time(NULL) - started));
    TEST(seen.pcp == 1);
    TEST(count_probes(ctx) == 0);

    pcp_terminate(ctx, 0);
    CLOSE(sock);
}

int main(void) {
    int i;

    PD_SOCKET_STARTUP();
    pcp_log_level = PCP_LOGLVL_NONE;

    test_no_servers();
#ifdef PCP_USE_IPV6_SOCKET
    test_probe_two_versions();
#endif
    // Which of the two flows pings the server follows their random
    // nonces. Six runs make a run with the MAP as the ping all but sure.
    for (i = 0; i < 6; i++) {
        test_probe_with_unsent_flow();
    }
    test_probe_no_answer();
#if PCP_MIN_SUPPORTED_VERSION == 0
    test_probe_natpmp();
    test_probe_natpmp_gateway();
#endif
    test_probe_again_after_failure();
    test_probe_no_common_version();
    test_probe_answered_by_announce();

    PD_SOCKET_CLEANUP();
    return 0;
}

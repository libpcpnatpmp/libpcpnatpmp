/*
 *------------------------------------------------------------------
 * test_port_unreachable.c
 *
 * An ICMP Port Unreachable for a request (RFC 6886 section 3.1) stops the
 * server it came from at once, and only a server that has not answered
 * yet. The requests to other servers, and later requests, still go out.
 *
 * Linux and Windows only: see IP_RECVERR and WSAECONNRESET in pcp_socket.c.
 *------------------------------------------------------------------
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#else
#include "default_config.h"
#endif

#include <stdint.h>
#include <stdio.h>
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
#ifdef __linux__
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <netinet/udp.h>
#endif

#include "pcpnatpmp.h"

#include "pcp_client_db.h"
#include "pcp_event_handler.h"
#include "pcp_socket.h"
#include "pcp_utils.h"
#include "test_macro.h"
#include "unp.h"

/* A UDP socket on a free port of `address`; `sa` gets its address. */
static PCP_SOCKET bound_socket(const char *address,
                               struct sockaddr_storage *sa) {
    socklen_t len;
    PCP_SOCKET fd;

    TEST(sock_pton(address, (struct sockaddr *)sa) == 0);
    len = SA_LEN((struct sockaddr *)sa);
    fd = socket(sa->ss_family, SOCK_DGRAM, 0);
    TEST(fd != PCP_INVALID_SOCKET);
    TEST(bind(fd, (struct sockaddr *)sa, len) == 0);
    TEST(getsockname(fd, (struct sockaddr *)sa, &len) == 0);
    return fd;
}

/* A datagram waits on `sock`. */
static int readable(PCP_SOCKET sock) {
    struct timeval tout = {0, 0};
    fd_set fds;
    int n;

    FD_ZERO(&fds);
    FD_SET(sock, &fds);
    n = select((int)sock + 1, &fds, NULL, NULL, &tout);
    TEST(n >= 0);
    return n > 0;
}

static double now_s(void) {
    struct timeval tv;

    TEST(gettimeofday(&tv, NULL) == 0);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

/* Runs the client for `seconds`, as an application does: a pulse, then
 * select() on the client's socket. Returns the number of pulses; `*got`
 * gets the number of datagrams that came to `idle` in that time. */
static int run_client(pcp_ctx_t *ctx, double seconds, PCP_SOCKET idle,
                      int *got) {
    double end = now_s() + seconds;
    int pulses = 0;
    char buf[PCP_MAX_LEN];

    *got = 0;
    while (now_s() < end) {
        struct timeval tout = {0, 0};
        fd_set fds;

        pcp_pulse(ctx, &tout);
        pulses++;
        /* at most 50 ms, to see the end of the run */
        if (tout.tv_sec > 0 || tout.tv_usec > 50000 ||
            (tout.tv_sec == 0 && tout.tv_usec == 0)) {
            tout.tv_sec = 0;
            tout.tv_usec = 50000;
        }
        FD_ZERO(&fds);
        FD_SET(pcp_get_socket(ctx), &fds);
        TEST(select((int)pcp_get_socket(ctx) + 1, &fds, NULL, NULL, &tout) >=
             0);
        while (idle != PCP_INVALID_SOCKET && readable(idle)) {
            TEST(recv(idle, buf, sizeof(buf), 0) > 0);
            (*got)++;
        }
    }
    return pulses;
}

/* A client of two servers: the first has no socket on its port, the second
 * has the socket `*idle`, which never answers. `*flow` is one MAP, sent to
 * both. */
static pcp_ctx_t *two_servers(pcp_flow_t **flow, PCP_SOCKET *idle) {
    struct sockaddr_storage closed, open, src;
    pcp_ctx_t *ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);

    TEST(ctx != NULL);
    TEST(CLOSE(bound_socket("127.0.0.1", &closed)) == 0);
    *idle = bound_socket("127.0.0.2", &open);
    TEST(pcp_add_server(ctx, (struct sockaddr *)&closed, 2) == 0);
    TEST(pcp_add_server(ctx, (struct sockaddr *)&open, 2) == 1);
    TEST(sock_pton("0.0.0.0:4000", (struct sockaddr *)&src) == 0);
    *flow = pcp_new_flow(ctx, (struct sockaddr *)&src, NULL, NULL, IPPROTO_UDP,
                         600, NULL);
    TEST(*flow != NULL);
    return ctx;
}

/* The refused server stops; the request to the other server goes out, and
 * the error does not keep the client's socket readable. */
static void refused_server_leaves_the_other(void) {
    pcp_flow_t *flow;
    PCP_SOCKET idle;
    int got, pulses;
    pcp_ctx_t *ctx = two_servers(&flow, &idle);

    pulses = run_client(ctx, 0.5, idle, &got);
    TEST(got >= 1);
    TEST(get_pcp_server(ctx, 0)->server_state == pss_not_working);
    TEST(get_pcp_server(ctx, 1)->server_state != pss_not_working);
    /* 10 pulses come from the 50 ms steps alone; a readable socket that
     * is never read gives thousands */
    TEST(pulses < 100);

    pcp_terminate(ctx, 0);
    TEST(CLOSE(idle) == 0);
}

/* pcp_wait() goes on for the server that can still answer. */
static void wait_goes_on_for_the_other(void) {
    pcp_flow_t *flow;
    PCP_SOCKET idle;
    pcp_ctx_t *ctx = two_servers(&flow, &idle);
    double start = now_s();

    TEST(pcp_wait(flow, 300, 0) == pcp_state_processing);
    TEST(now_s() - start >= 0.25);

    pcp_terminate(ctx, 0);
    TEST(CLOSE(idle) == 0);
}

#ifdef PCP_USE_IPV6_SOCKET
/* The same for a server on IPv6: ICMPv6 Port Unreachable (RFC 4443
 * section 3.1, code 4). */
static void refused_ipv6_server(void) {
    struct sockaddr_storage closed, src;
    pcp_flow_t *flow;
    int got;
    pcp_ctx_t *ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);

    TEST(ctx != NULL);
    TEST(CLOSE(bound_socket("[::1]:0", &closed)) == 0);
    TEST(pcp_add_server(ctx, (struct sockaddr *)&closed, 2) == 0);
    TEST(sock_pton("[::1]:4000", (struct sockaddr *)&src) == 0);
    flow = pcp_new_flow(ctx, (struct sockaddr *)&src, NULL, NULL, IPPROTO_UDP,
                        600, NULL);
    TEST(flow != NULL);

    (void)run_client(ctx, 0.5, PCP_INVALID_SOCKET, &got);
    TEST(get_pcp_server(ctx, 0)->server_state == pss_not_working);

    pcp_terminate(ctx, 0);
}
#endif /* PCP_USE_IPV6_SOCKET */

static pcp_fstate_e state_of(pcp_flow_t *flow) {
    pcp_fstate_e state;

    pcp_eval_flow_state(flow, &state);
    return state;
}

static pcp_flow_t *new_map(pcp_ctx_t *ctx, const char *internal) {
    struct sockaddr_storage src;
    pcp_flow_t *flow;

    TEST(sock_pton(internal, (struct sockaddr *)&src) == 0);
    flow = pcp_new_flow(ctx, (struct sockaddr *)&src, NULL, NULL, IPPROTO_TCP,
                        600, NULL);
    TEST(flow != NULL);
    return flow;
}

/* A client whose server, on the socket `*server`, has sent an answer with
 * `version` and `result` to its first MAP, `*flow`. The client has not read
 * it yet. */
static pcp_ctx_t *answered_client(PCP_SOCKET *server, pcp_flow_t **flow,
                                  uint8_t version, uint8_t result) {
    struct sockaddr_storage sa;
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    unsigned char buf[PCP_MAX_LEN];
    int got;
    pcp_ctx_t *ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL);

    TEST(ctx != NULL);
    *server = bound_socket("127.0.0.1", &sa);
    TEST(pcp_add_server(ctx, (struct sockaddr *)&sa, 2) == 0);
    *flow = new_map(ctx, "127.0.0.1:4000");
    (void)run_client(ctx, 0.1, PCP_INVALID_SOCKET, &got);
    /* a version 2 MAP request, RFC 6887 section 11.1 */
    TEST(readable(*server));
    TEST(recvfrom(*server, (char *)buf, sizeof(buf), 0,
                  (struct sockaddr *)&peer, &peer_len) == 60);
    buf[0] = version;
    buf[1] |= 0x80; /* response */
    buf[3] = result;
    memset(buf + 8, 0, 16); /* epoch 0, then reserved */
    TEST(sendto(*server, (char *)buf, 60, 0, (struct sockaddr *)&peer,
                peer_len) == 60);
    return ctx;
}

/* A server that answered and then closed its port, as in a restart, is not
 * stopped: its mapping stays, and two new requests, sent in one pulse, wait
 * for their timeout. */
static void answered_server_keeps_its_timeout(void) {
    pcp_flow_t *mapped, *second, *third;
    PCP_SOCKET server;
    int got;
    pcp_ctx_t *ctx = answered_client(&server, &mapped, 2, PCP_RES_SUCCESS);

    (void)run_client(ctx, 0.1, PCP_INVALID_SOCKET, &got);
    TEST(state_of(mapped) == pcp_state_succeeded);

    TEST(CLOSE(server) == 0);
    second = new_map(ctx, "127.0.0.1:4001");
    third = new_map(ctx, "127.0.0.1:4002");
    (void)run_client(ctx, 0.3, PCP_INVALID_SOCKET, &got);
    TEST(get_pcp_server(ctx, 0)->server_state != pss_not_working);
    TEST(state_of(mapped) == pcp_state_succeeded);
    TEST(state_of(second) == pcp_state_processing);
    TEST(state_of(third) == pcp_state_processing);

    pcp_terminate(ctx, 0);
}

/* The same for a server that answered UNSUPP_VERSION and closed its port:
 * the request in the lower version is refused. */
static void renegotiating_server_keeps_its_timeout(void) {
    pcp_flow_t *flow;
    PCP_SOCKET server;
    int got;
    pcp_ctx_t *ctx = answered_client(&server, &flow, 1, PCP_RES_UNSUPP_VERSION);

    TEST(CLOSE(server) == 0);
    (void)run_client(ctx, 0.3, PCP_INVALID_SOCKET, &got);
    TEST(get_pcp_server(ctx, 0)->pcp_version == 1);
    TEST(get_pcp_server(ctx, 0)->server_state != pss_not_working);
    TEST(state_of(flow) == pcp_state_processing);

    pcp_terminate(ctx, 0);
}

#ifdef __linux__
/* RFC 1071 checksum */
static uint16_t inet_checksum(const void *data, size_t len) {
    const uint16_t *word = data;
    uint32_t sum = 0;

    for (; len > 1; len -= 2) {
        sum += *word++;
    }
    sum = (sum >> 16) + (sum & 0xffff);
    sum += sum >> 16;
    return (uint16_t)~sum;
}

/* Sends `count` ICMP Host Unreachable errors for a request of the client to
 * its server on the socket `server`. Returns 0 when the process may not
 * open a raw socket. */
static int send_host_unreachable(pcp_ctx_t *ctx, PCP_SOCKET server, int count) {
    struct {
        struct icmphdr icmp;
        struct iphdr ip; /* the refused request: RFC 792 */
        struct udphdr udp;
    } pkt;
    struct sockaddr_in6 client;
    struct sockaddr_in to, dst;
    socklen_t len = sizeof(client);
    int raw = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);

    if (raw < 0) {
        return 0;
    }
    TEST(getsockname(pcp_get_socket(ctx), (struct sockaddr *)&client, &len) ==
         0);
    len = sizeof(dst);
    TEST(getsockname(server, (struct sockaddr *)&dst, &len) == 0);

    memset(&pkt, 0, sizeof(pkt));
    pkt.icmp.type = ICMP_DEST_UNREACH;
    pkt.icmp.code = ICMP_HOST_UNREACH;
    pkt.ip.version = 4;
    pkt.ip.ihl = 5;
    pkt.ip.ttl = 64;
    pkt.ip.protocol = IPPROTO_UDP;
    pkt.ip.tot_len = htons(sizeof(pkt.ip) + sizeof(pkt.udp));
    pkt.ip.saddr = htonl(INADDR_LOOPBACK);
    pkt.ip.daddr = dst.sin_addr.s_addr;
    pkt.udp.source = client.sin6_port;
    pkt.udp.dest = dst.sin_port;
    pkt.udp.len = htons(sizeof(pkt.udp));
    pkt.icmp.checksum = inet_checksum(&pkt, sizeof(pkt));

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    while (count-- > 0) {
        TEST(sendto(raw, &pkt, sizeof(pkt), 0, (struct sockaddr *)&to,
                    sizeof(to)) == sizeof(pkt));
    }
    TEST(close(raw) == 0);
    return 1;
}

/* An ICMP error that is not Port Unreachable stops no server, and does not
 * fail a later request. Two errors wait: the pulse that sends the request
 * reads the first, and the second is then the socket's error. */
static void other_icmp_error_leaves_later_sends(void) {
    unsigned char buf[PCP_MAX_LEN];
    pcp_flow_t *mapped, *second;
    PCP_SOCKET server;
    int got;
    pcp_ctx_t *ctx = answered_client(&server, &mapped, 2, PCP_RES_SUCCESS);

    (void)run_client(ctx, 0.1, PCP_INVALID_SOCKET, &got);
    if (!send_host_unreachable(ctx, server, 2)) {
        printf("SKIP: no raw socket for an ICMP Host Unreachable\n");
    } else {
        second = new_map(ctx, "127.0.0.1:4001");
        (void)run_client(ctx, 0.1, PCP_INVALID_SOCKET, &got);
        TEST(recv(server, buf, sizeof(buf), MSG_DONTWAIT) == 60);
        TEST(state_of(second) == pcp_state_processing);
        TEST(state_of(mapped) == pcp_state_succeeded);
        TEST(get_pcp_server(ctx, 0)->server_state != pss_not_working);
    }

    pcp_terminate(ctx, 0);
    TEST(CLOSE(server) == 0);
}
#endif /* __linux__ */

int main(void) {
#if !defined(__linux__) && !defined(WIN32)
    printf("SKIP: ICMP Port Unreachable is only read on Linux and Windows\n");
    return 0;
#endif
    PD_SOCKET_STARTUP();
    pcp_log_level = PCP_LOGLVL_NONE;
    refused_server_leaves_the_other();
    wait_goes_on_for_the_other();
#ifdef PCP_USE_IPV6_SOCKET
    refused_ipv6_server();
#endif
    answered_server_keeps_its_timeout();
    renegotiating_server_keeps_its_timeout();
#ifdef __linux__
    other_icmp_error_leaves_later_sends();
#endif
    printf("test_port_unreachable: OK\n");
    return 0;
}

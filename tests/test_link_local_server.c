/*
 *------------------------------------------------------------------
 * test_link_local_server.c
 *
 * December 6, 2026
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

#if defined(PCP_USE_IPV6_SOCKET) && !defined(WIN32)
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "pcpnatpmp.h"

#include "test_pcp_server_helper.h"

#include "findsaddr.h"
#include "pcp_client_db.h"
#include "test_macro.h"
#include "unp.h"

// A tentative address (in DAD) takes no packets and cannot be bound to; give
// DAD up to 2 s.
static int address_ready(const struct sockaddr_in6 *addr) {
    struct sockaddr_in6 local = *addr;
    int tries;

    local.sin6_port = 0;
    for (tries = 0; tries < 20; ++tries) {
        PCP_SOCKET s = socket(AF_INET6, SOCK_DGRAM, 0);
        int bound;

        TEST(s != PCP_INVALID_SOCKET);
        bound = bind(s, (struct sockaddr *)&local, sizeof(local)) == 0;
        TEST(CLOSE(s) == 0);
        if (bound) {
            return 1;
        }
        test_sleep_ms(100);
    }
    return 0;
}

// A MAP with no internal address to a server at each link-local address of
// the host. The flow takes a global source of that interface when the
// kernel's route to a global destination uses it, else the link-local one,
// and either way the reply matches it.
int main(void) {
    struct sockaddr_in6 *global =
        (struct sockaddr_in6 *)Sock_pton("[2001:db8::1]:1");
    struct in6_addr pick;
    unsigned pick_index = 0;
    struct ifaddrs *list, *a;
    char port[8];
    test_pcp_server_sequence_t server_sequence;
    test_pcp_server_config_t server_config;

    pcp_log_level = PCP_LOGLVL_INFO;

    TEST(global != NULL);
    if (findsaddr6(global, &pick, NULL) == NULL) {
        pick_index = interface_index_of(&pick);
    }

    TEST(test_free_udp_port("[::]:0", port, sizeof(port)) == 0);
    test_pcp_server_config_init(&server_config);
    server_config.server_port = port;
    server_config.server_address = "::";
    test_pcp_server_sequence_init(&server_sequence, &server_config, 1);
    test_sleep_ms(100);

    TEST(getifaddrs(&list) == 0);
    for (a = list; a != NULL; a = a->ifa_next) {
        struct sockaddr_in6 server, any;
        const struct in6_addr *src;
        pcp_ctx_t *ctx;
        pcp_flow_t *flow;

        // a point-to-point link (macOS utun) sends a packet to its own
        // address into the tunnel, not to the server on this host
        if (a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET6 ||
            !(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_POINTOPOINT) ||
            !IN6_IS_ADDR_LINKLOCAL(
                &((struct sockaddr_in6 *)a->ifa_addr)->sin6_addr)) {
            continue;
        }
        memcpy(&server, a->ifa_addr, sizeof(server));
        // BSDs keep the scope in bytes 2-3 of a link-local address
        server.sin6_addr.s6_addr[2] = server.sin6_addr.s6_addr[3] = 0;
        server.sin6_scope_id = if_nametoindex(a->ifa_name);
        TEST(server.sin6_scope_id != 0);
        server.sin6_port = htons((uint16_t)atoi(port));
        if (!address_ready(&server)) {
            continue;
        }

        TEST((ctx = pcp_init(DISABLE_AUTODISCOVERY, NULL)) != NULL);
        TEST(pcp_add_server(ctx, (struct sockaddr *)&server, 2) == 0);
        memset(&any, 0, sizeof(any));
        any.sin6_family = AF_INET6;
        any.sin6_port = htons(1234);
        TEST((flow = pcp_new_flow(ctx, (struct sockaddr *)&any, NULL, NULL,
                                  IPPROTO_TCP, 100, NULL)) != NULL);
        src = &flow->kd.src_ip;
        printf("%s: %s source\n", a->ifa_name,
               IN6_IS_ADDR_LINKLOCAL(src) ? "link-local" : "global");
        if (pick_index == server.sin6_scope_id) {
            TEST(!IN6_IS_ADDR_LINKLOCAL(src));
            TEST(interface_index_of(src) == server.sin6_scope_id);
        } else {
            TEST(IN6_IS_ADDR_LINKLOCAL(src));
        }
        TEST(test_pcp_wait_with_servers(flow, 3000, &server_sequence) ==
             pcp_state_succeeded);
        pcp_terminate(ctx, 1);
    }
    freeifaddrs(list);
    test_pcp_server_sequence_stop(&server_sequence);
    printf("Tests succeeded.\n");
    return 0;
}
#else
int main(void) {
    printf("Skipped: needs IPv6 and getifaddrs().\n");
    return 0;
}
#endif

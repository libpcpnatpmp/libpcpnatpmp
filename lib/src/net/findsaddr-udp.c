/*-
 * Copyright (c) 2010 Bjoern A. Zeeb <bz@FreeBSD.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * $FreeBSD$
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#else
#include "default_config.h"
#endif

#include <string.h>
#ifndef WIN32
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h> /*sockaddr, addrinfo etc.*/

#include <stdint.h>
#endif /*WIN32*/

#include "findsaddr.h"
#include "pcpnatpmp.h"
#include "unp.h"

/*
 * Return the source address for the given destination address.
 *
 * This makes use of proper source address selection in the FreeBSD kernel
 * even taking jails into account (sys/netinet/in_pcb.c:in_pcbladdr()).
 * We open a UDP socket, and connect to the destination, letting the kernel
 * do the bind and then read the source IPv4 address using getsockname(2).
 * This has multiple advantages: no need to do PF_ROUTE operations possibly
 * needing special privileges, jails properly taken into account and most
 * important - getting the result the kernel would give us rather than
 * best-guessing ourselves.
 */

const char *findsaddr(register const struct sockaddr_in *to,
                      struct in6_addr *from) {
    const char *errstr;
    struct sockaddr_in cto, cfrom;
    PCP_SOCKET s;
    socklen_t len;

    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == PCP_INVALID_SOCKET)
        return ("failed to open DGRAM socket for src addr selection.");
    errstr = NULL;
    len = sizeof(struct sockaddr_in);
    memcpy(&cto, to, len);
    cto.sin_port = htons(65535); /* Dummy port for connect(2). */
    if (connect(s, (struct sockaddr *)&cto, len) == -1) {
        errstr = "failed to connect to peer for src addr selection.";
        goto err;
    }

    if (getsockname(s, (struct sockaddr *)&cfrom, &len) == -1) {
        errstr = "failed to get socket name for src addr selection.";
        goto err;
    }

    if (len != sizeof(struct sockaddr_in) || cfrom.sin_family != AF_INET) {
        errstr = "unexpected address family in src addr selection.";
        goto err;
    }

    ((uint32_t *)from)[0] = 0;
    ((uint32_t *)from)[1] = 0;
    ((uint32_t *)from)[2] = htonl(0xffff);
    ((uint32_t *)from)[3] = cfrom.sin_addr.s_addr;

err:
    (void)CLOSE(s);

    /* No error (string) to return. */
    return (errstr);
}

const char *findsaddr6(register const struct sockaddr_in6 *to,
                       register struct in6_addr *from,
                       uint32_t *from_scope_id) {
    const char *errstr;
    struct sockaddr_in6 cto, cfrom;
    PCP_SOCKET s;
    socklen_t len;
    uint32_t sock_flg = 0;

    if (IN6_IS_ADDR_LOOPBACK(&to->sin6_addr)) {
        memcpy(from, &to->sin6_addr, sizeof(struct in6_addr));
        return NULL;
    }

    s = socket(AF_INET6, SOCK_DGRAM, 0);
    if (s == PCP_INVALID_SOCKET)
        return ("failed to open DGRAM socket for src addr selection.");

    errstr = NULL;

    // Enable Dual-stack socket for Vista and higher
    if (setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (char *)&sock_flg,
                   sizeof(sock_flg)) == -1) {
        errstr = "setsockopt failed to set dual stack mode.";
        goto err;
    }

    len = sizeof(struct sockaddr_in6);
    memcpy(&cto, to, len);
    cto.sin6_port = htons(65535); /* Dummy port for connect(2). */
    if (connect(s, (struct sockaddr *)&cto, len) == -1) {
        errstr = "failed to connect to peer for src addr selection.";
        goto err;
    }

    if (getsockname(s, (struct sockaddr *)&cfrom, &len) == -1) {
        errstr = "failed to get socket name for src addr selection.";
        goto err;
    }

    if (len != sizeof(struct sockaddr_in6) || cfrom.sin6_family != AF_INET6) {
        errstr = "unexpected address family in src addr selection.";
        goto err;
    }

    memcpy(from->s6_addr, cfrom.sin6_addr.s6_addr, sizeof(struct in6_addr));
    if (from_scope_id) {
        *from_scope_id = cfrom.sin6_scope_id;
    }

err:
    (void)CLOSE(s);

    /* No error (string) to return. */
    return (errstr);
}

// Replace a link-local `from` with a global address of the same interface,
// if it has one. A mapping of a link-local address cannot be reached from
// outside the link (RFC 4291, section 2.5.6). Of several, take the one the
// kernel picks toward a global destination, which follows RFC 6724 and the
// host's temporary address policy. Windows keeps `from`.
void findsaddr6_prefer_global(struct in6_addr *from, uint32_t scope_id) {
#ifndef WIN32
    struct sockaddr_in6 probe;
    struct in6_addr kernel_pick;
    const struct in6_addr *pick = NULL;
    struct ifaddrs *list, *a;
    int have_kernel_pick;

    if (!IN6_IS_ADDR_LINKLOCAL(from)) {
        return;
    }
    // 2001:db8::1 (RFC 3849): findsaddr6() only connects, nothing is sent
    memset(&probe, 0, sizeof(probe));
    probe.sin6_family = AF_INET6;
    probe.sin6_addr.s6_addr[0] = 0x20;
    probe.sin6_addr.s6_addr[1] = 0x01;
    probe.sin6_addr.s6_addr[2] = 0x0d;
    probe.sin6_addr.s6_addr[3] = 0xb8;
    probe.sin6_addr.s6_addr[15] = 1;
    have_kernel_pick = findsaddr6(&probe, &kernel_pick, NULL) == NULL;

    if (getifaddrs(&list) != 0) {
        return;
    }
    for (a = list; a != NULL; a = a->ifa_next) {
        const struct in6_addr *ip;

        if (a->ifa_addr == NULL || a->ifa_addr->sa_family != AF_INET6) {
            continue;
        }
        ip = &((struct sockaddr_in6 *)a->ifa_addr)->sin6_addr;
        if (IN6_IS_ADDR_LINKLOCAL(ip) || IN6_IS_ADDR_LOOPBACK(ip) ||
            if_nametoindex(a->ifa_name) != scope_id) {
            continue;
        }
        if (pick == NULL) {
            pick = ip;
        }
        if (have_kernel_pick && IN6_ARE_ADDR_EQUAL(ip, &kernel_pick)) {
            pick = ip;
            break;
        }
    }
    if (pick != NULL) {
        *from = *pick;
    }
    freeifaddrs(list);
#else
    (void)from;
    (void)scope_id;
#endif
}

/* end */

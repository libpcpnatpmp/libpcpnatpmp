# Changelog

All notable changes to this project will be documented in this file.

The format is inspired by Keep a Changelog and this project follows Semantic Versioning.

## [Unreleased]

### Added

- `pcp_flow_info_t.pcp_version`: the protocol version spoken with the flow's
  server, so a client can tell a PCP mapping from a NAT-PMP one (version 0).
- `pcp_set_server_version()`: the version of every server added so far, such as the gateways `pcp_init()` found; 0 starts them as NAT-PMP gateways.
- `pcp_set_restart_delay()`: the longest random wait before re-sending after a server restart (default 5000 ms, 0 turns it off).
- `pcp_set_response_timeout()`: how long a server that does not answer is given from the first request before its flows fail (default 10000 ms; 0 resends until the server answers, for NAT-PMP and PCP alike).
- Log lines name a NAT-PMP gateway as such and show the server's protocol version.
- `pcpnatpmpc` warns about a `-v` after the last `-s`: it has no effect.
- `pcpnatpmpc -v` with no `-s` applies to the gateways auto-discovery finds.
- `pcpnatpmpc -v 0` with an IPv6 `-s` server exits with an error: NAT-PMP needs an IPv4 server.
- `pcp_set_clock_fn()`: the clock the library reads for its timers instead of `gettimeofday()`, so a test can move time on without waiting (default: the system clock).
- `pcpnatpmpc` says why a flow failed: the result code the server refused it with, or that there was none because the server did not answer or the request could not be sent.
- `pcpnatpmpc` sends one mapping per `-i` when `-i` is given several times, up to 64 per run, and exits with the worst of their results.
- `pcpnatpmpc -i address:first-last` maps every port in the range, such as `-i :27015-27030`.
- `pcpnatpmpc -t -u` maps each port for both TCP and UDP, one mapping per protocol.
- `PCP_ERR_CONN_REFUSED`: what the receive function of the socket table returns for an ICMP Port Unreachable, with the address the refused request went to (Linux; Windows when it gives the address).

### Fixed

- On Linux and Windows, a server with nothing on its port fails its flows at once, on the ICMP Port Unreachable for the first request, and not after the response timeout (RFC 6886 section 3.1). `pcpnatpmpc` then exits with a failure and does not wait for `-T`. A server that has answered before keeps the timeout.
- `pcp_wait()` returned at once with `pcp_state_processing` when one server of a flow failed and the others had not answered yet. It now waits for them.
- `pcpnatpmpc -f` with several servers took the exit status from the first server in its list that had finished, so a failed server could give 4 while another server succeeded. Now any server that succeeded gives 0.
- `pcp_add_server()` refuses version 0 for an IPv6 address with `PCP_ERR_UNSUP_VERSION`: NAT-PMP runs over IPv4 only (RFC 6886).
- A flow from a global IPv6 address through a link-local server (the usual
  default router) got no matching replies, since its key kept the source's
  scope while each reply's key has none. Only a link-local source now keeps a
  scope, and it must still be the server's.
- Replies to a flow whose nonce was set with `pcp_flow_set_nonce()` never
  matched it: the flow stayed filed under its old nonce. It is now filed again
  under the new one.
- The test server, listening on all addresses, answered IPv6 requests from
  whatever address routing picked rather than the one asked, so a client that
  asked its link-local address dropped every answer. It now answers from the
  address each request was sent to.
- A NAT-PMP reply, which carries no nonce, never matched a flow whose nonce
  was set with `pcp_flow_set_nonce()`: it is looked up under the server's
  nonce. A flow to a server that speaks NAT-PMP now keeps the server's nonce.
- PCP version 1 replies also carry no nonce. Flows now keep the server's nonce
  when negotiating down to version 1, and `pcp_flow_set_nonce()` leaves those
  flows unchanged, including builds without NAT-PMP support.
- A flow failed by a long lifetime error, such as NOT_AUTHORIZED, dropped
  the error's lifetime, which says how long the server will keep refusing.
  `pcp_flow_get_info()` now reports it as `recv_lifetime_end`. Expiry
  calculations use the range of `time_t`, avoiding premature truncation at
  2038 on Windows.
- A short lifetime error, such as NO_RESOURCES, answered with lifetime 0 was
  resent at once, over and over. The flow now waits at least
  `PCP_MIN_ERROR_WAIT` seconds (30 by default, the lifetime RFC 6887
  recommends for a short lifetime error) before resending, including renewal
  errors. The existing mapping address, port, and expiry are retained while
  waiting.
- Restart announcements an IPv4 PCP server sends to 224.0.0.1 port 5350 never reached the client on Linux: its IPv6 socket had not joined the group. The library now joins 224.0.0.1 and ff02::1 on the interface of each server's source address, also for servers found by autodiscovery, when it made the socket itself, and logs a warning when it cannot.
- A client that could not have port 5350, because another client on the host had it, never received restart announcements, which servers send to 5350 only. It now listens on 5350 on a socket of its own, bound to the group address and shared with other programs.
- Requests went out from port 5350, the announcement port, or the next free port, so a second client on the host sent from 5351, the server port. They now go out from a port the system picks, as RFC 6887 section 8.1 asks; builds without the separate announcement listener (Windows, or a socket the application supplies) keep 5350.
- After a server restart every client of it re-sent its mappings at once. A client now waits a random time of up to 5 seconds first (RFC 6887, 14.2.1).
- NAT-PMP requests were retried on PCP's schedule, first after 3 s and only three times. They now follow RFC 6886, 3.1: first after 250 ms, doubling, up to nine requests.
- PCP requests and pings gave up after three tries, about 23 s. They now follow RFC 6887, 8.1.1, with no limit on tries and waits growing to 1024 s, bounded by the response timeout.
- A PEER, or a MAP for a protocol other than TCP or UDP, sent to a NAT-PMP server built an empty request and waited until the timeout. It now fails at once with UNSUPP_OPCODE or UNSUPP_PROTOCOL, as a PCP server would answer.
- A MAP with PREFER_FAILURE, FILTER or THIRD_PARTY sent to a NAT-PMP server went out without the option and succeeded, giving a mapping on another port, open to every peer, or for the client itself. It now fails at once with UNSUPP_OPTION.

## [1.0.0] - 2026-05-14

### Added
- First official public release of `libpcpnatpmp` under the current project name.
- CMake and autotools build support with cross-platform CI coverage (Linux, macOS, Windows).

### Changed
- Unified versioning baseline for a SemVer-based release process.

### Notes
- This is the first tagged release. Older historical development was not maintained as versioned release notes.

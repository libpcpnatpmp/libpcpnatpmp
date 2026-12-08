#ifndef TEST_SCRIPTED_SERVER_HELPER_H_
#define TEST_SCRIPTED_SERVER_HELPER_H_

// For tests that play the PCP or NAT-PMP server themselves, on a UDP
// socket of their own, to send responses a real server would not.

#include <stddef.h>
#include <stdint.h>
#ifdef WIN32
#include <winsock2.h>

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

#include "pcp_socket.h"

// Binds a UDP socket to `ip`:`*port`, or to a port the system chooses if
// `*port` is 0; `*port` gets the bound port. Returns PCP_INVALID_SOCKET if
// `ip` cannot be bound.
PCP_SOCKET scripted_server_try_open(const char *ip, int *port);

// Opens the server socket on 127.0.0.1, at a port the system chooses so
// tests running at the same time do not collide; `*port` gets the port.
PCP_SOCKET scripted_server_open(int *port);

// A client, without autodiscovery, of the PCP server of `version` at
// 127.0.0.1:`port`.
pcp_ctx_t *scripted_client(uint8_t version, int port);

// A MAP for 127.0.0.1:(1234 + `i`) over TCP, for 3600 s.
pcp_flow_t *scripted_new_flow(pcp_ctx_t *ctx, int i);

// A MAP for 127.0.0.1:1234 over TCP, for 3600 s. Its first request is
// read into `req`, and `*from` gets the client's address.
pcp_flow_t *scripted_map(pcp_ctx_t *ctx, PCP_SOCKET server, uint8_t *req,
                         size_t req_len, struct sockaddr_storage *from);

// Runs the client once, then waits up to 10 ms for a datagram on `server`.
// Returns 1 when one is waiting.
int scripted_server_wait(pcp_ctx_t *ctx, PCP_SOCKET server);

// Runs the client for `ms` milliseconds by the clock, as select() may sleep
// longer than asked. Returns the length of the first datagram the server
// socket receives in that time, at least a PCP MAP request, or 0.
int scripted_server_pump(pcp_ctx_t *ctx, PCP_SOCKET server, int ms,
                         uint8_t *buf, size_t buf_len,
                         struct sockaddr_storage *from);

// Answers the datagram `req` of `len` octets, from `from`, on `server`.
typedef int (*scripted_answer_fn)(PCP_SOCKET server, const uint8_t *req,
                                  int len, const struct sockaddr_storage *from);

// Runs the client for `ms` milliseconds by the clock, and passes each datagram
// of at least 2 octets the server socket receives to `answer`. Returns the
// sum of what `answer` returned.
int scripted_server_run(pcp_ctx_t *ctx, PCP_SOCKET server, int ms,
                        scripted_answer_fn answer);

// the PCP header (RFC 6887 section 7.2)
#define SCRIPTED_HEADER_LEN 24
// the longest MAP or PEER body: PEER, version 2
#define SCRIPTED_MAX_BODY_LEN 56

// Writes to `resp` a response to the MAP or PEER request `req`, in the
// request's version: `result`, `lifetime` and `epoch`, and the request's
// body (nonce in version 2, protocol, ports and addresses). Returns its
// length; options go after it. `resp` holds at least SCRIPTED_HEADER_LEN +
// SCRIPTED_MAX_BODY_LEN octets.
size_t scripted_response(uint8_t *resp, const uint8_t *req, uint8_t result,
                         uint32_t lifetime, uint32_t epoch);

// Sends the `len` octets at `resp` from `server` to `to`.
void scripted_server_send(PCP_SOCKET server, const uint8_t *resp, size_t len,
                          const struct sockaddr_storage *to);

// Sends `to` a NAT-PMP ANNOUNCE response (RFC 6886 section 3.2) with
// `result`, external address `external_ip_octet` in all four octets and
// `epoch`.
void scripted_answer_announce(PCP_SOCKET server,
                              const struct sockaddr_storage *to,
                              uint16_t result, uint8_t external_ip_octet,
                              uint32_t epoch);
// The state of `flow`, which has one server.
pcp_flow_info_t scripted_flow_info(pcp_flow_t *flow);

#endif /* TEST_SCRIPTED_SERVER_HELPER_H_ */

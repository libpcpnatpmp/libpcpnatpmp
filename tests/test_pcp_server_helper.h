#ifndef TEST_PCP_SERVER_HELPER_H_
#define TEST_PCP_SERVER_HELPER_H_

#include "pcp-server.h"
#include "pcpnatpmp.h"

typedef struct test_pcp_server_config {
    const char *server_port;
    const char *server_address;
    int start_delay_ms;
    server_info_t server_info;
} test_pcp_server_config_t;

typedef struct test_pcp_server_sequence {
    const test_pcp_server_config_t *configs;
    size_t config_count;
    size_t next_config;
    pcp_test_server_t current_server;
    struct timeval next_start_time;
    int active;
} test_pcp_server_sequence_t;

void test_pcp_server_info_init(server_info_t *server_info);
void test_pcp_server_config_init(test_pcp_server_config_t *config);
void test_pcp_server_sequence_init(test_pcp_server_sequence_t *sequence,
                                   const test_pcp_server_config_t *configs,
                                   size_t config_count);
int test_pcp_server_sequence_pulse(test_pcp_server_sequence_t *sequence,
                                   int timeout_ms);
void test_pcp_server_sequence_stop(test_pcp_server_sequence_t *sequence);
int test_pcp_server_sequence_is_active(
    const test_pcp_server_sequence_t *sequence);
pcp_fstate_e test_pcp_wait_with_servers(pcp_flow_t *flow, int timeout_ms,
                                        test_pcp_server_sequence_t *sequence);
// Starts the bundled server of `config` in `sequence`, and a client of it at
// 127.0.0.1 without autodiscovery.
pcp_ctx_t *test_pcp_start_client(test_pcp_server_sequence_t *sequence,
                                 const test_pcp_server_config_t *config);

// A flow from `source` to `destination` (MAP if its address is 0.0.0.0,
// else PEER) succeeds within 3 s of the servers in `sequence`; the flow is
// then closed and deleted.
int test_pcp_flow_succeeds(pcp_ctx_t *ctx, struct sockaddr *source,
                           struct sockaddr *destination, struct sockaddr *ext,
                           uint8_t protocol, uint32_t lifetime,
                           test_pcp_server_sequence_t *sequence);

void test_sleep_ms(int timeout_ms);

// Binds a UDP socket to a free port on the numeric address and writes the
// port to port as a decimal string. The socket holds the port and reads
// nothing: a server that never answers. Returns PCP_INVALID_SOCKET on
// failure.
PCP_SOCKET test_bind_udp_port(const char *address, char *port,
                              size_t port_size);

// Writes a UDP port that is free on the numeric address to port as a
// decimal string, for a server the test starts on it. The port is released
// before returning, so another process can take it before the server binds;
// a fixed port collides with every other run of the test on the host.
// Returns 0 on success, -1 on failure.
int test_free_udp_port(const char *address, char *port, size_t port_size);

#endif /* TEST_PCP_SERVER_HELPER_H_ */

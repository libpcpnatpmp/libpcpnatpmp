ACLOCAL_AMFLAGS = -I m4
if BUILD_CLI_CLIENT
  APP_DIR = cli-client
endif

if BUILD_SERVER
  SERVER_DIR = test-server
endif

PCP_CPPFLAGS = -I$(top_srcdir)/lib/include -I$(top_srcdir)/lib/src/net -I$(top_srcdir)/lib/src
PCP_CFLAGS = -Wall -Werror -Wno-error=strict-aliasing
GCOVLIB =

if GCOV
PCP_CFLAGS +=  -ggdb3 -O0 --coverage --no-inline
GCOVLIB += -lgcov
endif

if PROF
PCP_CFLAGS +=  -ggdb3 -O0 -pg
endif

if DEBUG
PCP_CFLAGS += -ggdb3 -O0
PCP_CPPFLAGS += -DDEBUG -DPCP_MAX_LOG_LEVEL=5
else
PCP_CPPFLAGS += -DNDEBUG
endif

export GCOVLIB
export PCP_CFLAGS
export PCP_CPPFLAGS

SUBDIRS = lib \
          tests \
          $(APP_DIR) \
          $(SERVER_DIR)


EXTRA_DIST = tests/test_get_dscp.sh \
             autogen.sh \
             tests/test_flow_md.sh \
             INSTALL.md \
             README.md \
             CHANGELOG.md \
             CONTRIBUTING.md \
             cli-client/README.md \
             test-server/README.md \
             scapy/README.md \
             COPYING

if PCP_USE_IPV6_SOCKET
DPCP_USE_IPV6_SOCKET=1
endif

TESTS_ENVIRONMENT = PATH=cli-client/:test-server/:lib/:tests/:$(PATH)\
                    PCP_USE_IPV6_SOCKET=$(DPCP_USE_IPV6_SOCKET)

if PCP_EXPERIMENTAL
PCP_EXPERIMENTAL_TESTS = tests/test_flow_md.sh
else
PCP_EXPERIMENTAL_TESTS =
endif

if PCP_SADSCP
PCP_SADSCP_TESTS = tests/test_get_dscp.sh
else
PCP_SADSCP_TESTS =
endif

TESTS = tests/test_flow_notify \
        tests/test_version_negotiation \
        tests/test_pcp_client_map_opcode \
        tests/test_pcp_client_peer_opcode \
        tests/test_server_restart \
        tests/test_lifetime_renewal \
        tests/test_event_handler \
        tests/test_gw \
        tests/test_ping_gws \
        tests/test_pcp_client_db \
        tests/test_pcp_api \
        tests/test_natpmp_retransmit \
        tests/test_natpmp_scenarios \
        tests/test_pcp_cli_client \
        tests/test_pcp_cli_nonce \
        tests/test_pcp_server \
        tests/test_sock_ntop \
        tests/test_pcp_logger \
        tests/test_link_local_server \
        tests/test_pcp_msg \
        tests/test_server_reping \
        tests/test_error_lifetime \
        tests/test_lifetime_cap \
        tests/test_no_resources_hold \
        tests/test_short_error_wait \
        tests/test_result_codes \
        tests/test_natpmp_result_codes \
        tests/test_multicast_announce \
        tests/test_epoch_check \
        tests/test_response_validation \
        tests/test_filter_close \
        tests/test_prefer_failure_response \
        tests/test_third_party_response \
        tests/test_natpmp_one_at_a_time \
        $(PCP_SADSCP_TESTS) \
        $(PCP_EXPERIMENTAL_TESTS)

AM_CPPFLAGS = -I$(top_srcdir)/lib/include -I$(top_srcdir)/lib/src/net -I$(top_srcdir)/lib/src -I$(top_srcdir)/test-server
AM_CPPFLAGS += $(PCP_CPPFLAGS)
AM_CFLAGS = $(PCP_CFLAGS)

check_PROGRAMS = test_server_restart \
                 test_version_negotiation \
                 test_pcp_client_map_opcode \
                 test_pcp_client_peer_opcode \
                 test_flow_notify \
                 test_pcp_cli_client \
                 test_ping_gws \
                 test_pcp_server \
                 test_gw \
                 test_event_handler \
                 test_epoch_check \
                 test_lifetime_renewal \
                 test_pcp_client_db \
                 test_pcp_api \
                 test_response_validation \
                 test_natpmp_result_codes \
                 test_result_codes \
                 test_prefer_failure_response \
                 test_third_party_response \
                 test_natpmp_retransmit \
                 test_natpmp_scenarios \
                 test_natpmp_one_at_a_time \
                 test_no_resources_hold \
                 test_pcp_cli_nonce \
                 test_sock_ntop \
                 test_pcp_logger \
                 test_link_local_server \
                 test_pcp_msg \
                 test_server_reping \
                 test_error_lifetime \
                 test_lifetime_cap \
                 test_short_error_wait \
                 test_multicast_announce \
                 test_filter_close

noinst_HEADERS = test_macro.h test_pcp_server_helper.h test_process_helper.h \
                 test_scripted_server_helper.h

TEST_PCP_SERVER_HELPER_SOURCES = test_pcp_server_helper.c ../test-server/pcp-server.c ../test-server/pcp-server.h
TEST_PROCESS_HELPER_SOURCES = test_process_helper.c test_process_helper.h
TEST_SCRIPTED_SERVER_HELPER_SOURCES = test_scripted_server_helper.c test_scripted_server_helper.h

test_flow_notify_SOURCES = test_flow_notify.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_flow_notify_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_flow_notify_LDFLAGS = -static

test_gw_SOURCES = test_gateway.c
#src/net/gateway.c src/pcp_logger.c src/net/sock_ntop.c
test_gw_LDADD = $(top_builddir)/lib/$(top_builddir)/lib/libpcpnatpmp.la
test_gw_LDFLAGS = -static
#test_gw_CFLAGS = $(AM_CFLAGS)
#test_gw_LDADD = $(GCOVLIB)

test_ping_gws_SOURCES = test_server_discovery.c
test_ping_gws_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_ping_gws_LDFLAGS = -static

test_pcp_server_SOURCES = test_pcp_server.c $(TEST_PROCESS_HELPER_SOURCES) $(TEST_PCP_SERVER_HELPER_SOURCES)
test_pcp_server_CPPFLAGS = $(AM_CPPFLAGS) -DPCP_TEST_SERVER_EXE=\"$(abs_top_builddir)/test-server/pcp-server$(EXEEXT)\"
test_pcp_server_DEPENDENCIES = $(top_builddir)/test-server/pcp-server$(EXEEXT)
test_pcp_server_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_server_LDFLAGS = -static

test_multicast_announce_SOURCES = test_multicast_announce.c
test_multicast_announce_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_multicast_announce_LDFLAGS = -static

test_filter_close_SOURCES = test_filter_close.c
test_filter_close_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_filter_close_LDFLAGS = -static

test_server_restart_SOURCES = test_server_restart.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_server_restart_LDADD = $(top_builddir)/lib/libpcpnatpmp.la -lpthread
test_server_restart_LDFLAGS = -static

test_version_negotiation_SOURCES = test_version_negotiation.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_version_negotiation_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_version_negotiation_LDFLAGS = -static

test_link_local_server_SOURCES = test_link_local_server.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_link_local_server_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_link_local_server_LDFLAGS = -static

test_pcp_client_map_opcode_SOURCES = test_pcp_client_map_opcode.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_pcp_client_map_opcode_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_client_map_opcode_LDFLAGS = -static

test_pcp_client_peer_opcode_SOURCES = test_pcp_client_peer_opcode.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_pcp_client_peer_opcode_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_client_peer_opcode_LDFLAGS = -static

test_event_handler_SOURCES = test_event_handler.c
test_event_handler_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_event_handler_LDFLAGS = -static

test_epoch_check_SOURCES = test_epoch_check.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_epoch_check_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_epoch_check_LDFLAGS = -static

test_lifetime_renewal_SOURCES = test_lifetime_renewal.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_lifetime_renewal_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_lifetime_renewal_LDFLAGS = -static

test_pcp_client_db_SOURCES = test_pcp_client_db.c
test_pcp_client_db_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_client_db_LDFLAGS = -static

test_pcp_api_SOURCES = test_pcp_api.c
test_pcp_api_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_api_LDFLAGS = -static

test_response_validation_SOURCES = test_response_validation.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_response_validation_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_response_validation_LDFLAGS = -static

test_natpmp_result_codes_SOURCES = test_natpmp_result_codes.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_natpmp_result_codes_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_natpmp_result_codes_LDFLAGS = -static

test_result_codes_SOURCES = test_result_codes.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_result_codes_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_result_codes_LDFLAGS = -static

test_prefer_failure_response_SOURCES = test_prefer_failure_response.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_prefer_failure_response_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_prefer_failure_response_LDFLAGS = -static

test_third_party_response_SOURCES = test_third_party_response.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_third_party_response_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_third_party_response_LDFLAGS = -static
test_natpmp_retransmit_SOURCES = test_natpmp_retransmit.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_natpmp_retransmit_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_natpmp_retransmit_LDFLAGS = -static
test_natpmp_scenarios_SOURCES = test_natpmp_scenarios.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_natpmp_scenarios_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_natpmp_scenarios_LDFLAGS = -static

test_natpmp_one_at_a_time_SOURCES = test_natpmp_one_at_a_time.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_natpmp_one_at_a_time_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_natpmp_one_at_a_time_LDFLAGS = -static

test_no_resources_hold_SOURCES = test_no_resources_hold.c $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_no_resources_hold_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_no_resources_hold_LDFLAGS = -static

test_pcp_cli_client_SOURCES = test_pcp_cli_client.c $(TEST_PROCESS_HELPER_SOURCES) $(TEST_PCP_SERVER_HELPER_SOURCES)
test_pcp_cli_client_CPPFLAGS = $(AM_CPPFLAGS) -DPCP_CLI_CLIENT_EXE=\"$(abs_top_builddir)/cli-client/pcpnatpmpc$(EXEEXT)\" -DPCP_TEST_SERVER_EXE=\"$(abs_top_builddir)/test-server/pcp-server$(EXEEXT)\"
test_pcp_cli_client_DEPENDENCIES = $(top_builddir)/cli-client/pcpnatpmpc$(EXEEXT)
test_pcp_cli_client_DEPENDENCIES += $(top_builddir)/test-server/pcp-server$(EXEEXT)
test_pcp_cli_client_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_cli_client_LDFLAGS = -static

test_pcp_cli_nonce_SOURCES = test_pcp_cli_nonce.c $(TEST_PROCESS_HELPER_SOURCES) ../cli-client/pcp_cli_nonce.c ../cli-client/pcp_cli_nonce.h
test_pcp_cli_nonce_CPPFLAGS = $(AM_CPPFLAGS) -DPCP_CLI_CLIENT_EXE=\"$(abs_top_builddir)/cli-client/pcpnatpmpc$(EXEEXT)\"
test_pcp_cli_nonce_DEPENDENCIES = $(top_builddir)/cli-client/pcpnatpmpc$(EXEEXT)
test_pcp_cli_nonce_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_cli_nonce_LDFLAGS = -static

test_sock_ntop_SOURCES = test_sock_ntop.c
test_sock_ntop_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_sock_ntop_LDFLAGS = -static

test_pcp_logger_SOURCES = test_pcp_logger.c
test_pcp_logger_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_logger_LDFLAGS = -static

test_pcp_msg_SOURCES = test_pcp_msg.c
test_pcp_msg_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_pcp_msg_LDFLAGS = -static

test_server_reping_SOURCES = test_server_reping.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_server_reping_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_server_reping_LDFLAGS = -static

test_error_lifetime_SOURCES = test_error_lifetime.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_error_lifetime_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_error_lifetime_LDFLAGS = -static

test_lifetime_cap_SOURCES = test_lifetime_cap.c $(TEST_PCP_SERVER_HELPER_SOURCES) $(TEST_SCRIPTED_SERVER_HELPER_SOURCES)
test_lifetime_cap_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_lifetime_cap_LDFLAGS = -static

test_short_error_wait_SOURCES = test_short_error_wait.c $(TEST_PCP_SERVER_HELPER_SOURCES)
test_short_error_wait_LDADD = $(top_builddir)/lib/libpcpnatpmp.la
test_short_error_wait_LDFLAGS = -static

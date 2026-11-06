# Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

project(test_with_fake_sockets LANGUAGES CXX)

# Configure necessary files into the build directory.
set(configuration_files
    multiple_client_one_process.json
    multiple_client_one_process_uds.json
    ecu_one.json
    ecu_two.json
    ecu_two_queue_limited.json
    guest.json
    switch_client_id.json
)
configure_files("${configuration_files}")

add_library(fake_socket_helpers OBJECT
    helpers/app.cpp
    helpers/app_connection.cpp
    helpers/base_fake_socket_fixture.cpp
    helpers/command_message.cpp
    helpers/command_record.cpp
    helpers/data_pipe.cpp
    helpers/command_gate.cpp
    helpers/ecu_config.cpp
    helpers/ecu_setup.cpp
    helpers/someip_gate.cpp
    helpers/service_state.cpp
    helpers/socket_manager.cpp
    helpers/sockets/fake_tcp_socket_handle.cpp
    helpers/sockets/fake_udp_socket_handle.cpp
    helpers/someip_message.cpp
    helpers/to_string.cpp
    main.cpp
)

target_compile_definitions(fake_socket_helpers PRIVATE FAKE_SOCKET_CONFIG_DIR="${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(fake_socket_helpers
    ${VSOMEIP_NAME}-test
    ${Boost_LIBRARIES}
    ${DL_LIBRARY}
    ${TEST_LINK_LIBRARIES}
    ${DLT_LIBRARIES}
    vsomeip_utilities
)

set(TEST_SUITES
    stress_routing_info_server_reconnects
    stress_routing_info_server_reoffers
    stress_request_credentials_consistency
    test_boardnet
    test_connection_control
    test_connection_restoration
    test_client_lifecycle
    test_climate
    test_debounce
    test_event_subscription_callback
    test_framework
    test_hybrid_mode
    test_infrastructure
    test_queue_limit
    test_interface_manipulation_recreate
    test_multiversion_support
    test_multiversion_aggregate_offering_events
    test_multiversion_major_version_events
    test_multiversion_major_version_ports
    test_multicast_eventgroup
    test_send_offer_check
    test_pending_offers_and_requests
    test_protocol_messages
    test_registration_ordering
    test_request_credentials
    test_remote_host_restart
    test_remote_offer_endpoint_change
    test_sd_protocol
    test_sd_acceptance
    test_someip_protocol
    test_someip_tp
    test_uds_communication
    test_security_policy_distribution
    test_vlan_toggle_registration
    test_api
    test_api_footguns
    test_api_routing_manager
    test_api_availability_callbacks
    test_router_lifecycle
)

foreach(TEST_SUITE ${TEST_SUITES})
    set(TEST_SUITE_NAME ${TEST_SUITE}_with_fake_sockets)
    add_executable(${TEST_SUITE_NAME} ${TEST_SUITE}.cpp)
    target_link_libraries(${TEST_SUITE_NAME} fake_socket_helpers)
    targets_add_default_dependencies("${TEST_SUITE_NAME}")

    if(WITH_TEST_DISCOVERY)
        include(GoogleTest)
        gtest_add_tests(TARGET ${TEST_SUITE_NAME} TEST_LIST tests TEST_PREFIX fake_socket_tests.)
    else()
        add_custom_test(NAME ${TEST_SUITE_NAME} COMMAND ${CMAKE_CURRENT_BINARY_DIR}/${TEST_SUITE_NAME})
    endif()
endforeach()

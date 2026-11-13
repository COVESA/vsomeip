// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <cstdlib>
#include <iostream>

#include <gtest/gtest.h>

#include <common/utility.hpp>
#include "common/test_main.hpp"

#include <vsomeip/constants.hpp>
#include <vsomeip/plugins/application_plugin.hpp>
#include <vsomeip/internal/logger.hpp>
#include <vsomeip/internal/plugin_manager.hpp>
#include "../implementation/configuration/include/configuration.hpp"

#include "../../implementation/configuration/include/configuration_impl.hpp"
#include "../../implementation/configuration/include/configuration_plugin_impl.hpp"
#include "../../implementation/protocol/include/protocol.hpp"
#include "../../implementation/security/include/policy_manager_impl.hpp"

#if __GNUC__ > 11
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif

namespace vsomeip = vsomeip_v3;

#define CONFIGURATION_FILE "configuration_test.json"

#define EXPECTED_UNICAST_ADDRESS "10.0.2.15"

#define EXPECTED_HAS_CONSOLE true
#define EXPECTED_HAS_FILE true
#define EXPECTED_HAS_DLT false
#define EXPECTED_LOGLEVEL "debug"
#define EXPECTED_LOGFILE "/home/someip/another-file.log"

#define EXPECTED_ROUTING_MANAGER_HOST "my_application"

// Logging
#define EXPECTED_VERSION_LOGGING_INTERVAL 15

// Request debounce time
#define EXPECTED_GLOBAL_REQUEST_DEBOUNCE_TIME 33

// Application
#define EXPECTED_APPLICATION_MAX_DISPATCHERS 25
#define EXPECTED_APPLICATION_MAX_DISPATCH_TIME 1234
#define EXPECTED_APPLICATION_THREADS 12
#define EXPECTED_APPLICATION_REQUEST_DEBOUNCE_TIME 5000

// Services
#define EXPECTED_UNICAST_ADDRESS_1234_0022 EXPECTED_UNICAST_ADDRESS
#define EXPECTED_RELIABLE_PORT_1234_0022 30506
#define EXPECTED_UNRELIABLE_PORT_1234_0022 31000

#define EXPECTED_UNICAST_ADDRESS_1234_0023 EXPECTED_UNICAST_ADDRESS
#define EXPECTED_RELIABLE_PORT_1234_0023 30503
#define EXPECTED_UNRELIABLE_PORT_1234_0023 vsomeip::ILLEGAL_PORT

#define EXPECTED_UNICAST_ADDRESS_2277_0022 EXPECTED_UNICAST_ADDRESS
#define EXPECTED_RELIABLE_PORT_2277_0022 30505
#define EXPECTED_UNRELIABLE_PORT_2277_0022 31001

#define EXPECTED_UNICAST_ADDRESS_2266_0022 EXPECTED_UNICAST_ADDRESS
#define EXPECTED_RELIABLE_PORT_2266_0022 30505
#define EXPECTED_UNRELIABLE_PORT_2266_0022 30507

#define EXPECTED_UNICAST_ADDRESS_4466_0321 "10.0.2.23"
#define EXPECTED_RELIABLE_PORT_4466_0321 30506
#define EXPECTED_UNRELIABLE_PORT_4466_0321 30444

// Service Discovery
#define EXPECTED_SD_ENABLED true
#define EXPECTED_SD_PROTOCOL "udp"
#define EXPECTED_SD_MULTICAST "224.212.244.223"
#define EXPECTED_SD_PORT 30666

#define EXPECTED_INITIAL_DELAY_MIN 1234
#define EXPECTED_INITIAL_DELAY_MAX 2345
#define EXPECTED_REPETITIONS_BASE_DELAY 4242
#define EXPECTED_REPETITIONS_MAX 4
#define EXPECTED_TTL 13
#define EXPECTED_CYCLIC_OFFER_DELAY 2132
#define EXPECTED_WAIT_ROUTE_NETLINK_NOTFICATION true

template<class T>
::testing::AssertionResult check(const T& _is, const T& _expected, const std::string& _test) {
    if (_is == _expected) {
        return ::testing::AssertionSuccess() << "Test \"" << _test << "\" succeeded.";
    } else {
        return ::testing::AssertionFailure() << "Test \"" << _test << "\" failed! (" << _is << " != " << _expected << ")";
    }
}

std::string loglevel_to_string(vsomeip::logger::level_e& _level) {
    switch (_level) {
    case vsomeip::logger::level_e::LL_FATAL:
        return "fatal";
    case vsomeip::logger::level_e::LL_ERROR:
        return "error";
    case vsomeip::logger::level_e::LL_WARNING:
        return "warning";
    case vsomeip::logger::level_e::LL_INFO:
        return "info";
    case vsomeip::logger::level_e::LL_DEBUG:
        return "debug";
    case vsomeip::logger::level_e::LL_VERBOSE:
        return "verbose";
    default:
        return "unknown";
    }
}

void write_config(std::string config_file, std::string content) {
    std::ofstream conf(config_file);
    conf << content;
    conf.close();
}

std::shared_ptr<vsomeip::configuration> load_config(std::string key, std::string config_file) {
#if defined(__linux__) || defined(__QNX__)
    setenv("VSOMEIP_CONFIGURATION", config_file.c_str(), 1);
#else
    _putenv_s("VSOMEIP_CONFIGURATION", config_file.c_str());
#endif

    // `configuration_plugin_impl` does caching based on `key`, so each test needs to pass a
    // different value
    std::shared_ptr<vsomeip::configuration> conf = vsomeip_v3::configuration_plugin_impl::get().get_configuration(key, "");

    return conf;
}

void check_file(const std::string& _config_file, const std::string& _expected_unicast_address, bool _expected_has_console,
                bool _expected_has_file, bool _expected_has_dlt, uint32_t _expected_version_logging_interval,
                size_t _expected_global_request_debounce_time, uint32_t _expected_application_max_dispatcher,
                uint32_t _expected_application_max_dispatch_time, uint32_t _expected_application_threads,
                uint32_t _expected_application_request_debounce_time, const std::string& _expected_logfile,
                const std::string& _expected_loglevel, const std::string& _expected_unicast_address_1234_0022,
                uint16_t _expected_reliable_port_1234_0022, uint16_t _expected_unreliable_port_1234_0022,
                const std::string& _expected_unicast_address_1234_0023, uint16_t _expected_reliable_port_1234_0023,
                uint16_t _expected_unreliable_port_1234_0023, const std::string& _expected_unicast_address_2277_0022,
                uint16_t _expected_reliable_port_2277_0022, uint16_t _expected_unreliable_port_2277_0022,
                const std::string& _expected_unicast_address_2266_0022, uint16_t _expected_reliable_port_2266_0022,
                uint16_t _expected_unreliable_port_2266_0022, const std::string& _expected_unicast_address_4466_0321,
                uint16_t _expected_reliable_port_4466_0321, uint16_t _expected_unreliable_port_4466_0321, bool _expected_enabled,
                const std::string& _expected_protocol, const std::string& _expected_multicast, uint16_t _expected_port,
                uint32_t _expected_initial_delay_min, uint32_t _expected_initial_delay_max, int32_t _expected_repetitions_base_delay,
                uint8_t _expected_repetitions_max, vsomeip::ttl_t _expected_ttl, vsomeip::ttl_t _expected_cyclic_offer_delay,
                bool _expected_wait_route_netlink_notification) {

    // 0. Set environment variable to config file and load it
#if defined(__linux__) || defined(__QNX__)
    setenv("VSOMEIP_CONFIGURATION", _config_file.c_str(), 1);
#else
    _putenv_s("VSOMEIP_CONFIGURATION", _config_file.c_str());
#endif

    // 1. Create configuration object
    std::shared_ptr<vsomeip::configuration> its_configuration =
            vsomeip_v3::configuration_plugin_impl::get().get_configuration(EXPECTED_ROUTING_MANAGER_HOST, "");

    // 2. Did we get a configuration object?
    if (0 == its_configuration) {
        ADD_FAILURE() << "No configuration object. "
                         "Either memory overflow or loading error detected!";
        return;
    }

    // Check "suppress_missing_event_logs"
    EXPECT_TRUE(its_configuration->check_suppress_events(0x0023, 0x0001, 0x8002)); // Multiple values
    EXPECT_TRUE(its_configuration->check_suppress_events(0x0023, 0x0001, 0x8015)); // Range
    EXPECT_FALSE(its_configuration->check_suppress_events(0x0023, 0x0001, 0x8016)); // Range
    EXPECT_TRUE(its_configuration->check_suppress_events(0x0023, 0x0001, 0x8020)); // Single

    EXPECT_TRUE(its_configuration->check_suppress_events(0x0023, 0x0002, 0x8005)); // Single
    EXPECT_FALSE(its_configuration->check_suppress_events(0x0023, 0x0002, 0x8006)); // Single

    EXPECT_TRUE(its_configuration->check_suppress_events(0x1111, 0x00f2,
                                                         0x8001)); // "ANY" Service/Event
    EXPECT_TRUE(its_configuration->check_suppress_events(0x0102, 0x0010, 0x8005)); // "ANY" Instance
    EXPECT_FALSE(its_configuration->check_suppress_events(0x0102, 0x0010, 0x8007)); // "ANY" Instance

    EXPECT_TRUE(its_configuration->check_suppress_events(0x0024, 0x5555, 0x8011)); // "ANY" INSTANCE
    EXPECT_FALSE(its_configuration->check_suppress_events(0x0024, 0x5555, 0x8016)); // "ANY" INSTANCE

    // 3. Check host address
    boost::asio::ip::address its_host_unicast_address = its_configuration->get_unicast_address();
    EXPECT_TRUE(check<std::string>(its_host_unicast_address.to_string(), _expected_unicast_address, "UNICAST ADDRESS"));
    EXPECT_TRUE(its_configuration->is_v4());
    EXPECT_FALSE(its_configuration->is_v6());

    // check diagnosis prefix
    EXPECT_NE(0x54, its_configuration->get_diagnosis_address());
    EXPECT_EQ(0x55, its_configuration->get_diagnosis_address());
    EXPECT_NE(0x56, its_configuration->get_diagnosis_address());

    // 4. Check logging
    bool has_console = its_configuration->has_console_log();
    bool has_file = its_configuration->has_file_log();
    bool has_dlt = its_configuration->has_dlt_log();
    std::string logfile = its_configuration->get_logfile();
    vsomeip::logger::level_e loglevel = its_configuration->get_loglevel();
    uint32_t version_logging_interval = its_configuration->get_version_log_interval(EXPECTED_ROUTING_MANAGER_HOST, true);

    EXPECT_TRUE(check<bool>(has_console, _expected_has_console, "HAS CONSOLE"));
    EXPECT_TRUE(check<bool>(has_file, _expected_has_file, "HAS FILE"));
    EXPECT_TRUE(check<bool>(has_dlt, _expected_has_dlt, "HAS DLT"));
    EXPECT_TRUE(check<std::string>(logfile, _expected_logfile, "LOGFILE"));
    EXPECT_TRUE(check<std::string>(loglevel_to_string(loglevel), _expected_loglevel, "LOGLEVEL"));
    EXPECT_TRUE(check<uint32_t>(version_logging_interval, _expected_version_logging_interval, "VERSION LOGGING INTERVAL"));

    // file permissions
    EXPECT_EQ(0222u, its_configuration->get_permissions_uds());

    // tracing
    std::shared_ptr<vsomeip::cfg::trace> its_trace = its_configuration->get_trace();
    EXPECT_TRUE(its_trace->is_enabled_);
    EXPECT_TRUE(its_trace->is_sd_enabled_);
    EXPECT_EQ(1024u, its_trace->full_logging_threshold_);
    EXPECT_EQ(5u, its_trace->channels_.size());
    EXPECT_EQ(5u, its_trace->filters_.size());
    for (const auto& c : its_trace->channels_) {
        EXPECT_TRUE(c->name_ == std::string("testname") || c->name_ == std::string("testname2") || c->name_ == std::string("testname3")
                    || c->name_ == std::string("testname4") || c->name_ == std::string("testname5"));
        if (c->name_ == std::string("testname")) {
            EXPECT_EQ(std::string("testid"), c->id_);
        } else if (c->name_ == std::string("testname2")) {
            EXPECT_EQ(std::string("testid2"), c->id_);
        } else if (c->name_ == std::string("testname3")) {
            EXPECT_EQ(std::string("testid3"), c->id_);
        } else if (c->name_ == std::string("testname4")) {
            EXPECT_EQ(std::string("testid4"), c->id_);
        } else if (c->name_ == std::string("testname5")) {
            EXPECT_EQ(std::string("testid5"), c->id_);
        }
    }
    for (const auto& f : its_trace->filters_) {
        auto its_channel_name = f->channels_.front();
        auto its_matches = f->matches_;
        EXPECT_TRUE(its_channel_name == std::string("testname") || its_channel_name == std::string("testname2")
                    || its_channel_name == std::string("testname3") || its_channel_name == std::string("testname4")
                    || its_channel_name == std::string("testname5"));
        if (its_channel_name == std::string("testname")) {
            EXPECT_EQ(2u, its_matches.size());

            for (const vsomeip::trace::match_t& m : its_matches) {
                EXPECT_TRUE(std::get<0>(m) == vsomeip::service_t(0x1111) || std::get<0>(m) == vsomeip::service_t(2222));
                EXPECT_TRUE(std::get<1>(m) == vsomeip::instance_t(0xffff));
                EXPECT_TRUE(std::get<2>(m) == vsomeip::method_t(0xffff));
                EXPECT_EQ(f->ftype_, vsomeip_v3::trace::filter_type_e::POSITIVE);
                EXPECT_FALSE(f->is_range_);
            }
        } else if (its_channel_name == std::string("testname2")) {
            EXPECT_EQ(2u, its_matches.size());

            for (const vsomeip::trace::match_t& m : its_matches) {
                EXPECT_TRUE(std::get<0>(m) == vsomeip::service_t(0x3333) || std::get<0>(m) == vsomeip::service_t(4444));
                EXPECT_TRUE(std::get<1>(m) == vsomeip::instance_t(0xffff));
                EXPECT_TRUE(std::get<2>(m) == vsomeip::method_t(0xffff));
                EXPECT_NE(f->ftype_, vsomeip_v3::trace::filter_type_e::POSITIVE);
                EXPECT_FALSE(f->is_range_);
            }
        } else if (its_channel_name == std::string("testname3")) {
            EXPECT_EQ(2u, its_matches.size());

            for (const vsomeip::trace::match_t& m : its_matches) {
                EXPECT_TRUE(std::get<0>(m) == vsomeip::service_t(0x1111) || std::get<0>(m) == vsomeip::service_t(0x3333));
                EXPECT_TRUE(std::get<1>(m) == vsomeip::instance_t(0xffff));
                EXPECT_TRUE(std::get<2>(m) == vsomeip::method_t(0xffff) || std::get<2>(m) == vsomeip::method_t(0x8888));
                EXPECT_NE(f->ftype_, vsomeip_v3::trace::filter_type_e::POSITIVE);
                EXPECT_FALSE(f->is_range_);
            }
        } else if (its_channel_name == std::string("testname4")) {
            EXPECT_EQ(2u, its_matches.size());

            for (const vsomeip::trace::match_t& m : its_matches) {
                EXPECT_TRUE(std::get<0>(m) == vsomeip::service_t(0x1111) || std::get<0>(m) == vsomeip::service_t(0x3333));
                EXPECT_TRUE(std::get<1>(m) == vsomeip::instance_t(0x0001));
                EXPECT_TRUE(std::get<2>(m) == vsomeip::method_t(0xffff) || std::get<2>(m) == vsomeip::method_t(0x8888));
                EXPECT_NE(f->ftype_, vsomeip_v3::trace::filter_type_e::POSITIVE);
                EXPECT_TRUE(f->is_range_);
            }
        } else if (its_channel_name == std::string("testname5")) {
            EXPECT_EQ(2u, its_matches.size());

            for (const vsomeip::trace::match_t& m : its_matches) {
                EXPECT_TRUE(std::get<0>(m) == vsomeip::service_t(0x5555) || std::get<0>(m) == vsomeip::service_t(6666));
                EXPECT_TRUE(std::get<1>(m) == vsomeip::instance_t(0xffff));
                EXPECT_TRUE(std::get<2>(m) == vsomeip::method_t(0xffff));
                EXPECT_EQ(f->ftype_, vsomeip_v3::trace::filter_type_e::FULL_PAYLOAD);
                EXPECT_FALSE(f->is_range_);
            }
        }
    }

    // Request debounce time (global)
    size_t its_global_request_debounce_time = its_configuration->get_request_debounce_time("AN UNKNOWN APPLICATION");
    EXPECT_TRUE(check<size_t>(its_global_request_debounce_time, _expected_global_request_debounce_time, "GLOBAL REQUEST DEBOUNCE TIME"));

    // Applications
    size_t max_dispatchers = its_configuration->get_max_dispatchers(EXPECTED_ROUTING_MANAGER_HOST);
    size_t max_dispatch_time = its_configuration->get_max_dispatch_time(EXPECTED_ROUTING_MANAGER_HOST);
    size_t io_threads = its_configuration->get_io_thread_count(EXPECTED_ROUTING_MANAGER_HOST);
    size_t request_time = its_configuration->get_request_debounce_time(EXPECTED_ROUTING_MANAGER_HOST);

    EXPECT_TRUE(check<size_t>(max_dispatchers, _expected_application_max_dispatcher, "MAX DISPATCHERS"));
    EXPECT_TRUE(check<size_t>(max_dispatch_time, _expected_application_max_dispatch_time, "MAX DISPATCH TIME"));
    EXPECT_TRUE(check<size_t>(io_threads, _expected_application_threads, "IO THREADS"));
    EXPECT_TRUE(check<size_t>(request_time, _expected_application_request_debounce_time, "REQUEST DEBOUNCE TIME"));

    EXPECT_EQ(0x5533, its_configuration->get_id("other_application"));
    EXPECT_EQ(0x5534, its_configuration->get_id("another_application"));

    // Out-of-range application settings are clamped
    EXPECT_EQ(1u, its_configuration->get_io_thread_count("other_application"));
    EXPECT_EQ(255u, its_configuration->get_io_thread_count("another_application"));
    EXPECT_EQ(10000u, its_configuration->get_request_debounce_time("other_application"));

    std::map<vsomeip::plugin_type_e, std::set<std::string>> its_plugins = its_configuration->get_plugins(EXPECTED_ROUTING_MANAGER_HOST);
    EXPECT_EQ(1u, its_plugins.size());
    for (const auto& plugin : its_plugins) {
        EXPECT_EQ(vsomeip::plugin_type_e::APPLICATION_PLUGIN, plugin.first);
        for (const auto& its_library : plugin.second) {
            EXPECT_EQ(std::string("libtestlibraryname.so." + std::to_string(VSOMEIP_APPLICATION_PLUGIN_VERSION)), its_library);
        }
    }
    // 5. Services
    std::string its_unicast_address = its_configuration->get_unicast_address(0x1234, 0x0022);
    uint16_t its_reliable_port = its_configuration->get_reliable_port(0x1234, 0x0022, vsomeip::DEFAULT_MAJOR);
    uint16_t its_unreliable_port = its_configuration->get_unreliable_port(0x1234, 0x0022, vsomeip::DEFAULT_MAJOR);

    EXPECT_TRUE(check<std::string>(its_unicast_address, _expected_unicast_address_1234_0022, "UNICAST_ADDRESS_1234_0022"));
    EXPECT_TRUE(check<uint16_t>(its_reliable_port, _expected_reliable_port_1234_0022, "RELIABLE_PORT_1234_0022"));
    EXPECT_TRUE(check<uint16_t>(its_unreliable_port, _expected_unreliable_port_1234_0022, "UNRELIABLE_PORT_1234_0022"));

    its_unicast_address = its_configuration->get_unicast_address(0x1234, 0x0023);
    its_reliable_port = its_configuration->get_reliable_port(0x1234, 0x0023, vsomeip::DEFAULT_MAJOR);
    its_unreliable_port = its_configuration->get_unreliable_port(0x1234, 0x0023, vsomeip::DEFAULT_MAJOR);

    EXPECT_TRUE(check<std::string>(its_unicast_address, _expected_unicast_address_1234_0023, "UNICAST_ADDRESS_1234_0023"));
    EXPECT_TRUE(check<uint16_t>(its_reliable_port, _expected_reliable_port_1234_0023, "RELIABLE_PORT_1234_0023"));
    EXPECT_TRUE(check<uint16_t>(its_unreliable_port, _expected_unreliable_port_1234_0023, "UNRELIABLE_PORT_1234_0023"));

    its_unicast_address = its_configuration->get_unicast_address(0x2277, 0x0022);
    its_reliable_port = its_configuration->get_reliable_port(0x2277, 0x0022, vsomeip::DEFAULT_MAJOR);
    its_unreliable_port = its_configuration->get_unreliable_port(0x2277, 0x0022, vsomeip::DEFAULT_MAJOR);

    EXPECT_TRUE(check<std::string>(its_unicast_address, _expected_unicast_address_2277_0022, "UNICAST_ADDRESS_2277_0022"));
    EXPECT_TRUE(check<uint16_t>(its_reliable_port, _expected_reliable_port_2277_0022, "RELIABLE_PORT_2277_0022"));
    EXPECT_TRUE(check<uint16_t>(its_unreliable_port, _expected_unreliable_port_2277_0022, "UNRELIABLE_PORT_2277_0022"));

    its_unicast_address = its_configuration->get_unicast_address(0x2266, 0x0022);
    its_reliable_port = its_configuration->get_reliable_port(0x2266, 0x0022, vsomeip::DEFAULT_MAJOR);
    its_unreliable_port = its_configuration->get_unreliable_port(0x2266, 0x0022, vsomeip::DEFAULT_MAJOR);

    EXPECT_TRUE(check<std::string>(its_unicast_address, _expected_unicast_address_2266_0022, "UNICAST_ADDRESS_2266_0022"));
    EXPECT_TRUE(check<uint16_t>(its_reliable_port, _expected_reliable_port_2266_0022, "RELIABLE_PORT_2266_0022"));
    EXPECT_TRUE(check<uint16_t>(its_unreliable_port, _expected_unreliable_port_2266_0022, "UNRELIABLE_PORT_2266_0022"));

    its_unicast_address = its_configuration->get_unicast_address(0x4466, 0x0321);
    its_reliable_port = its_configuration->get_reliable_port(0x4466, 0x0321, vsomeip::DEFAULT_MAJOR);
    its_unreliable_port = its_configuration->get_unreliable_port(0x4466, 0x0321, vsomeip::DEFAULT_MAJOR);

    EXPECT_TRUE(check<std::string>(its_unicast_address, _expected_unicast_address_4466_0321, "UNICAST_ADDRESS_4466_0321"));
    EXPECT_TRUE(check<uint16_t>(its_reliable_port, _expected_reliable_port_4466_0321, "RELIABLE_PORT_4466_0321"));
    EXPECT_TRUE(check<uint16_t>(its_unreliable_port, _expected_unreliable_port_4466_0321, "UNRELIABLE_PORT_4466_0321"));

    EXPECT_EQ(8u, its_configuration->get_threshold({0x7809, 0x1, vsomeip::DEFAULT_MAJOR}, 0x1111));

    EXPECT_TRUE(its_configuration->is_offered_remote({0x1234, 0x0022, vsomeip::ANY_MAJOR}));
    EXPECT_FALSE(its_configuration->is_offered_remote({0x3333, 0x1, vsomeip::ANY_MAJOR}));

    EXPECT_TRUE(its_configuration->has_enabled_magic_cookies("10.0.2.15", 30506));
    EXPECT_FALSE(its_configuration->has_enabled_magic_cookies("10.0.2.15", 30503));

    std::set<std::pair<vsomeip::service_t, vsomeip::instance_t>> its_remote_services = its_configuration->get_remote_services();
    EXPECT_EQ(1u, its_remote_services.size());
    for (const auto& p : its_remote_services) {
        EXPECT_EQ(0x4466, p.first);
        EXPECT_EQ(0x321, p.second);
    }

    EXPECT_TRUE(its_configuration->is_someip(0x3333, 0x1));
    EXPECT_FALSE(its_configuration->is_someip(0x3555, 0x1));

    // Internal services
    EXPECT_TRUE(its_configuration->is_local_service(0x1234, 0x0022));
    EXPECT_TRUE(its_configuration->is_local_service(0x3333, 0x1));
    // defined range, service level only
    EXPECT_FALSE(its_configuration->is_local_service(0xF0FF, 0x1));
    EXPECT_TRUE(its_configuration->is_local_service(0xF100, 0x1));
    EXPECT_TRUE(its_configuration->is_local_service(0xF101, 0x23));
    EXPECT_TRUE(its_configuration->is_local_service(0xF109, 0xFFFF));
    EXPECT_FALSE(its_configuration->is_local_service(0xF10a, 0x1));
    // defined range, service and instance level
    EXPECT_FALSE(its_configuration->is_local_service(0xF2FF, 0xFFFF));
    EXPECT_TRUE(its_configuration->is_local_service(0xF300, 0x1));
    EXPECT_TRUE(its_configuration->is_local_service(0xF300, 0x5));
    EXPECT_TRUE(its_configuration->is_local_service(0xF300, 0x10));
    EXPECT_FALSE(its_configuration->is_local_service(0xF300, 0x11));
    EXPECT_FALSE(its_configuration->is_local_service(0xF301, 0x11));

    // clients
    std::map<bool, std::set<uint16_t>> used_ports;
    used_ports[true].insert(0x11);
    used_ports[false].insert(0x10);
    uint16_t port_to_use(0x0);
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x1, vsomeip::ILLEGAL_PORT, true, used_ports, port_to_use));
    EXPECT_EQ(0x10, port_to_use);
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x1, vsomeip::ILLEGAL_PORT, false, used_ports, port_to_use));
    EXPECT_EQ(0x11, port_to_use);

    used_ports[true].insert(0x10);
    used_ports[false].insert(0x11);
    EXPECT_FALSE(its_configuration->get_client_port(0x8888, 0x1, vsomeip::ILLEGAL_PORT, true, used_ports, port_to_use));
    EXPECT_EQ(vsomeip::ILLEGAL_PORT, port_to_use);
    EXPECT_FALSE(its_configuration->get_client_port(0x8888, 0x1, vsomeip::ILLEGAL_PORT, false, used_ports, port_to_use));
    EXPECT_EQ(vsomeip::ILLEGAL_PORT, port_to_use);

    // check for correct client port assignment if service / instance was not configured but a
    // remote port range
    used_ports.clear();
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x12, 0x7725, true, used_ports, port_to_use));
    EXPECT_EQ(0x771B, port_to_use);
    used_ports[true].insert(0x771B);
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x12, 0x7725, true, used_ports, port_to_use));
    EXPECT_EQ(0x771C, port_to_use);
    used_ports[true].insert(0x771C);
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x12, 0x7B0D, true, used_ports, port_to_use));
    EXPECT_EQ(0x7B03, port_to_use);
    used_ports[true].insert(0x7B03);
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x12, 0x7B0D, true, used_ports, port_to_use));
    EXPECT_EQ(0x7B04, port_to_use);
    used_ports[true].insert(0x7B04);
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x12, 0x7EF4, true, used_ports, port_to_use));
    EXPECT_EQ(0x7EEB, port_to_use);
    used_ports[true].insert(0x7EEB);
    EXPECT_TRUE(its_configuration->get_client_port(0x8888, 0x12, 0x7EF4, true, used_ports, port_to_use));
    EXPECT_EQ(0x7EEC, port_to_use);
    used_ports[true].insert(0x7EEC);
    used_ports.clear();

    // payload sizes
    // use 17000 instead of 1500 as configured max-local-payload size will be
    // increased to bigger max-reliable-payload-size
    uint32_t max_local_message_size(17000u + 16u + vsomeip::protocol::SEND_COMMAND_HEADER_SIZE);
    EXPECT_EQ(max_local_message_size, its_configuration->get_max_message_size_local());
    EXPECT_EQ(11u, its_configuration->get_buffer_shrink_threshold());
    EXPECT_EQ(14999u + 16u, its_configuration->get_max_message_size_reliable("10.10.10.10", 7777));
    EXPECT_EQ(17000u + 16, its_configuration->get_max_message_size_reliable("11.11.11.11", 4711));
    EXPECT_EQ(15001u + 16, its_configuration->get_max_message_size_reliable("10.10.10.11", 7778));

    // security
#if !defined(__QNX__)
    vsomeip_sec_client_t its_x123_x456 = utility::create_uds_client(0x123, 0x456, 0);

    EXPECT_TRUE(its_configuration->check_routing_credentials(0x5588, its_x123_x456));

    // GID does not match
    vsomeip_sec_client_t its_x123_x222 = utility::create_uds_client(0x123, 0x222, 0);
    EXPECT_FALSE(its_configuration->check_routing_credentials(0x5588, its_x123_x222));

    // UID does not match
    vsomeip_sec_client_t its_x333_x456 = utility::create_uds_client(0x333, 0x456, 0);
    EXPECT_FALSE(its_configuration->check_routing_credentials(0x5588, its_x333_x456));

    // client is not the routing manager
    vsomeip_sec_client_t its_x888_x999 = utility::create_uds_client(0x888, 0x999, 0);
    EXPECT_TRUE(its_configuration->check_routing_credentials(0x7777, its_x888_x999));

    EXPECT_TRUE(its_configuration->is_security_enabled());
    vsomeip_sec_client_t its_1000_1000 = utility::create_uds_client(1000, 1000, 0);
    vsomeip_sec_client_t its_1001_1001 = utility::create_uds_client(1001, 1001, 0);
    vsomeip_sec_client_t its_2000_2000 = utility::create_uds_client(2000, 2000, 0);
    vsomeip_sec_client_t its_2001_2001 = utility::create_uds_client(2001, 2001, 0);
    vsomeip_sec_client_t its_4000_4000 = utility::create_uds_client(4000, 4000, 0);
    vsomeip_sec_client_t its_4001_4001 = utility::create_uds_client(4001, 4001, 0);
    vsomeip_sec_client_t its_5000_5000 = utility::create_uds_client(5000, 5000, 0);
    vsomeip_sec_client_t its_6000_6000 = utility::create_uds_client(6000, 6000, 0);
    vsomeip_sec_client_t its_7000_7000 = utility::create_uds_client(7000, 7000, 0);
    vsomeip_sec_client_t its_8000_8000 = utility::create_uds_client(8000, 8000, 0);
    vsomeip_sec_client_t its_9000_9000 = utility::create_uds_client(9000, 9000, 0);

    auto its_pm = std::make_shared<vsomeip_v3::policy_manager_impl>();
    its_configuration->load_security_policies(*its_pm);
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_1000_1000, 0x1234, 0x5678));
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_1000_1000, 0x1235, 0x5678));
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_1000_1000, 0x1236, 0x5678));
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_1000_1000, 0x1236, 0x5676));

    EXPECT_FALSE(its_pm->is_offer_allowed(&its_1000_1000, 0x1236, 0x5679));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_1000_1000, 0x1234, 0x5679));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_1000_1000, 0x1233, 0x5679));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_1001_1001, 0x1233, 0x5679));
    // explicitly denied offers
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_4000_4000, 0x1234, 0x5678));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_4000_4000, 0x1235, 0x5678));
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_4000_4000, 0x1234, 0x5679));
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_4000_4000, 0x1300, 0x1));
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_4000_4000, 0x1300, 0x2));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_4000_4000, 0x1236, 0x5678));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_4000_4000, 0x1236, 0x5675));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_4000_4000, 0x1236, 0x5676));
    EXPECT_FALSE(its_pm->is_offer_allowed(&its_4000_4000, 0x1236, 0x5677));
    EXPECT_TRUE(its_pm->is_offer_allowed(&its_4000_4000, 0x1236, 0x5679));

    // explicitly allowed requests of methods / events
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5678, 0x0001));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5678, 0x8002));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5688, 0x8002));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5699, 0x8006));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5699, 0x8001));

    EXPECT_FALSE(its_pm->is_client_allowed(&its_2001_2001, 0x1234, 0x5678, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2001_2001, 0x1234, 0x5678, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5677, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5700, 0x0001));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5699, 0x8007));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2000_2000, 0x1234, 0x5700, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2000_2000, 0x1230, 0x5678, 0x0001));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2000_2000, 0x1230, 0x5678, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_4000_4000, 0x1234, 0x5678, 0x0002));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_4000_4000, 0x1234, 0x5678, 0xFFFF));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_4000_4000, 0x1234, 0x5679, 0x0003));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_4000_4000, 0x1234, 0x5679, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_4000_4000, 0x1234, 0x5699, 0x9001));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_4000_4000, 0x1234, 0x5699, 0x9006));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_4001_4001, 0x1234, 0x5678, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_4001_4001, 0x1234, 0x5678, 0xFFFF));

    // check that any method ID is allowed
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1237, 0x5678, 0x0001));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1237, 0x5678, 0xFFFF));

    // check that any instance ID is allowed but only one method ID
    EXPECT_TRUE(its_pm->is_client_allowed(&its_2000_2000, 0x1238, 0x0004, 0x0001));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_2000_2000, 0x1238, 0x0004, 0x0002));

    // DENY NOTHING policy
    // check that ANY_METHOD is allowed in a "deny nothing" policy
    EXPECT_TRUE(its_pm->is_client_allowed(&its_5000_5000, 0x1234, 0x5678, 0xFFFF));
    // check that specific method ID is allowed in a "deny nothing" policy
    EXPECT_TRUE(its_pm->is_client_allowed(&its_5000_5000, 0x1234, 0x5678, 0x0001));

    // ALLOW NOTHING policy
    // check that ANY_METHOD is denied in a "allow nothing" policy
    EXPECT_FALSE(its_pm->is_client_allowed(&its_6000_6000, 0x1234, 0x5678, 0xFFFF));
    // check that specific method ID is denied in a "allow nothing" policy
    EXPECT_FALSE(its_pm->is_client_allowed(&its_6000_6000, 0x1234, 0x5678, 0x0001));

    // DENY only one service instance and ANY_METHOD (0x01 - 0xFFFF) policy
    EXPECT_FALSE(its_pm->is_client_allowed(&its_7000_7000, 0x1234, 0x5678, 0xFFFF));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_7000_7000, 0x1234, 0x5678, 0x0001));

    // allow only one service instance and ANY_METHOD policy
    EXPECT_TRUE(its_pm->is_client_allowed(&its_8000_8000, 0x1234, 0x5678, 0xFFFF));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_8000_8000, 0x1234, 0x5678, 0x0001));

    // check request service
    EXPECT_TRUE(its_pm->is_client_allowed(&its_5000_5000, 0x1234, 0x5678, 0x00, true));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_6000_6000, 0x1234, 0x5678, 0x00, true));
    EXPECT_FALSE(its_pm->is_client_allowed(&its_7000_7000, 0x1234, 0x5678, 0x00, true));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_7000_7000, 0x2222, 0x5678, 0x00, true));
    EXPECT_TRUE(its_pm->is_client_allowed(&its_8000_8000, 0x1234, 0x5678, 0x00, true));

    EXPECT_TRUE(its_pm->check_credentials(0x1277, &its_1000_1000));
    EXPECT_FALSE(its_pm->check_credentials(0x1277, &its_1001_1001));
    EXPECT_TRUE(its_pm->check_credentials(0x1278, &its_1000_1000));
    EXPECT_TRUE(its_pm->check_credentials(0x1278, &its_9000_9000));

    // Security update / removal whitelist
    EXPECT_TRUE(its_pm->is_policy_removal_allowed(1000));
    EXPECT_TRUE(its_pm->is_policy_removal_allowed(1001));
    EXPECT_TRUE(its_pm->is_policy_removal_allowed(1008));
    EXPECT_TRUE(its_pm->is_policy_removal_allowed(2000));
    EXPECT_TRUE(its_pm->is_policy_removal_allowed(3000));

    EXPECT_FALSE(its_pm->is_policy_removal_allowed(2001));
    EXPECT_FALSE(its_pm->is_policy_removal_allowed(3001));

    // create a valid policy object that is on whitelist and test is_policy_update_allowed method
    std::shared_ptr<vsomeip::policy> _policy(std::make_shared<vsomeip::policy>());
    uint32_t its_uid = 1000;
    uint32_t its_gid = 1000;

    // policy elements
    boost::icl::discrete_interval<uid_t> its_uids(its_uid, its_uid);
    boost::icl::interval_set<gid_t> its_gids;
    its_gids.insert(boost::icl::interval<gid_t>::closed(its_gid, its_gid));

    _policy->credentials_ += std::make_pair(its_uids, its_gids);
    _policy->allow_who_ = true;
    _policy->allow_what_ = true;

    vsomeip::service_t its_service(0x1234);

    boost::icl::discrete_interval<vsomeip::instance_t> its_instances(0x1, 0x2);
    boost::icl::interval_set<vsomeip::method_t> its_methods;
    its_methods.insert(boost::icl::interval<vsomeip::method_t>::closed(0x01, 0x2));
    boost::icl::interval_map<vsomeip::instance_t, boost::icl::interval_set<vsomeip::method_t>> its_instances_methods;
    its_instances_methods += std::make_pair(its_instances, its_methods);

    _policy->requests_ += std::make_pair(
            boost::icl::discrete_interval<vsomeip::service_t>(its_service, its_service, boost::icl::interval_bounds::closed()),
            its_instances_methods);
    EXPECT_TRUE(its_pm->is_policy_update_allowed(1000, _policy));

    // test valid policy that holds a single service id which is whitelisted
    vsomeip::service_t its_second_service(0x7800);
    _policy->requests_ += std::make_pair(boost::icl::discrete_interval<vsomeip::service_t>(its_second_service, its_second_service,
                                                                                           boost::icl::interval_bounds::closed()),
                                         its_instances_methods);
    EXPECT_TRUE(its_pm->is_policy_update_allowed(1000, _policy));

    // test invalid UID which is not whitelisted
    EXPECT_FALSE(its_pm->is_policy_update_allowed(2002, _policy));

    // test invalid policy that additionally holds a service id which is not whitelisted
    vsomeip::service_t its_third_service(0x8888);
    _policy->requests_ += std::make_pair(
            boost::icl::discrete_interval<vsomeip::service_t>(its_third_service, its_third_service, boost::icl::interval_bounds::closed()),
            its_instances_methods);
    EXPECT_FALSE(its_pm->is_policy_update_allowed(1000, _policy));
#endif // !__QNX__

    // TCP connection setting:
    // max TCP connect time / max allowed number of aborted TCP endpoint restarts until forced
    // restart
    EXPECT_EQ(its_configuration->get_max_tcp_connect_time(), 10000u);
    EXPECT_EQ(its_configuration->get_max_tcp_restart_aborts(), 15u);

    // 6. Service discovery
    bool enabled = its_configuration->is_sd_enabled();
    std::string protocol = its_configuration->get_sd_protocol();
    uint16_t port = its_configuration->get_sd_port();
    std::string multicast = its_configuration->get_sd_multicast();

    uint32_t initial_delay_min = its_configuration->get_sd_initial_delay_min();
    uint32_t initial_delay_max = its_configuration->get_sd_initial_delay_max();
    int32_t repetitions_base_delay = its_configuration->get_sd_repetitions_base_delay();
    uint8_t repetitions_max = its_configuration->get_sd_repetitions_max();
    vsomeip::ttl_t ttl = its_configuration->get_sd_ttl();
    int32_t cyclic_offer_delay = its_configuration->get_sd_cyclic_offer_delay();
    bool wait_route_netlink_notification = its_configuration->get_sd_wait_route_netlink_notification();

    EXPECT_TRUE(check<bool>(enabled, _expected_enabled, "SD ENABLED"));
    EXPECT_TRUE(check<std::string>(protocol, _expected_protocol, "SD PROTOCOL"));
    EXPECT_TRUE(check<std::string>(multicast, _expected_multicast, "SD MULTICAST"));
    EXPECT_TRUE(check<uint16_t>(port, _expected_port, "SD PORT"));

    EXPECT_TRUE(check<uint32_t>(initial_delay_min, _expected_initial_delay_min, "SD INITIAL DELAY MIN"));
    EXPECT_TRUE(check<uint32_t>(initial_delay_max, _expected_initial_delay_max, "SD INITIAL DELAY MAX"));
    EXPECT_TRUE(check<int32_t>(repetitions_base_delay, _expected_repetitions_base_delay, "SD REPETITION BASE DELAY"));
    EXPECT_TRUE(check<uint8_t>(repetitions_max, _expected_repetitions_max, "SD REPETITION MAX"));
    EXPECT_TRUE(check<vsomeip::ttl_t>(ttl, _expected_ttl, "SD TTL"));
    EXPECT_TRUE(check<int32_t>(cyclic_offer_delay, static_cast<int32_t>(_expected_cyclic_offer_delay), "SD CYCLIC OFFER DELAY"));
    EXPECT_TRUE(
            check<bool>(wait_route_netlink_notification, _expected_wait_route_netlink_notification, "SD WAIT ROUTE NETLINK NOTIFICATION"));
    EXPECT_EQ(10u, its_configuration->get_sd_debounce_time());
}

TEST(configuration_test, check_config_file) {
    // Check current configuration file format
    check_file(CONFIGURATION_FILE, EXPECTED_UNICAST_ADDRESS, EXPECTED_HAS_CONSOLE, EXPECTED_HAS_FILE, EXPECTED_HAS_DLT,
               EXPECTED_VERSION_LOGGING_INTERVAL, EXPECTED_GLOBAL_REQUEST_DEBOUNCE_TIME, EXPECTED_APPLICATION_MAX_DISPATCHERS,
               EXPECTED_APPLICATION_MAX_DISPATCH_TIME, EXPECTED_APPLICATION_THREADS, EXPECTED_APPLICATION_REQUEST_DEBOUNCE_TIME,
               EXPECTED_LOGFILE, EXPECTED_LOGLEVEL, EXPECTED_UNICAST_ADDRESS_1234_0022, EXPECTED_RELIABLE_PORT_1234_0022,
               EXPECTED_UNRELIABLE_PORT_1234_0022, EXPECTED_UNICAST_ADDRESS_1234_0023, EXPECTED_RELIABLE_PORT_1234_0023,
               EXPECTED_UNRELIABLE_PORT_1234_0023, EXPECTED_UNICAST_ADDRESS_2277_0022, EXPECTED_RELIABLE_PORT_2277_0022,
               EXPECTED_UNRELIABLE_PORT_2277_0022, EXPECTED_UNICAST_ADDRESS_2266_0022, EXPECTED_RELIABLE_PORT_2266_0022,
               EXPECTED_UNRELIABLE_PORT_2266_0022, EXPECTED_UNICAST_ADDRESS_4466_0321, EXPECTED_RELIABLE_PORT_4466_0321,
               EXPECTED_UNRELIABLE_PORT_4466_0321, EXPECTED_SD_ENABLED, EXPECTED_SD_PROTOCOL, EXPECTED_SD_MULTICAST, EXPECTED_SD_PORT,
               EXPECTED_INITIAL_DELAY_MIN, EXPECTED_INITIAL_DELAY_MAX, EXPECTED_REPETITIONS_BASE_DELAY, EXPECTED_REPETITIONS_MAX,
               EXPECTED_TTL, EXPECTED_CYCLIC_OFFER_DELAY, EXPECTED_WAIT_ROUTE_NETLINK_NOTFICATION);
}

TEST(configuration_test, default_values) {
    /// check loading of a default configuration
    // e.g., no file at all

    std::string path = "";
    std::shared_ptr<vsomeip::configuration> conf = load_config("default_values", path);
    ASSERT_TRUE(conf);

    // check a few default values
    EXPECT_EQ(conf->get_diagnosis_address(), VSOMEIP_DIAGNOSIS_ADDRESS);
    EXPECT_EQ(conf->get_network_state_log_interval(), VSOMEIP_DEFAULT_LOG_NETWORK);

    EXPECT_EQ(conf->get_local_tcp_user_timeout(), VSOMEIP_DEFAULT_TCP_USER_TIMEOUT);
    EXPECT_EQ(conf->get_local_tcp_keepidle(), VSOMEIP_DEFAULT_TCP_KEEPIDLE);
    EXPECT_EQ(conf->get_local_tcp_keepintvl(), VSOMEIP_DEFAULT_TCP_KEEPINTVL);
    EXPECT_EQ(conf->get_local_tcp_keepcnt(), VSOMEIP_DEFAULT_TCP_KEEPCNT);

    EXPECT_EQ(conf->get_external_tcp_user_timeout(), VSOMEIP_DEFAULT_TCP_USER_TIMEOUT);
    EXPECT_EQ(conf->get_external_tcp_keepidle(), VSOMEIP_DEFAULT_TCP_KEEPIDLE);
    EXPECT_EQ(conf->get_external_tcp_keepintvl(), VSOMEIP_DEFAULT_TCP_KEEPINTVL);
    EXPECT_EQ(conf->get_external_tcp_keepcnt(), VSOMEIP_DEFAULT_TCP_KEEPCNT);

    std::shared_ptr<vsomeip::cfg::trace> its_trace = conf->get_trace();
    ASSERT_TRUE(its_trace);
    EXPECT_EQ(VSOMEIP_TC_DEFAULT_FULL_LOGGING_THRESHOLD, its_trace->full_logging_threshold_);
}

TEST(configuration_test, bad_env) {
    /// check that pointing to a broken file still loads default configuration

    std::shared_ptr<vsomeip::configuration> conf = load_config("bad_env", "does_not_exist.json");
    ASSERT_TRUE(conf);

    EXPECT_EQ(conf->get_diagnosis_address(), VSOMEIP_DIAGNOSIS_ADDRESS);
}

TEST(configuration_test, diagnostic_address) {
    /// check that using a custom diagnostic address works

    write_config("diag.json", R"(
{
    "diagnosis": "0x63"
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("diagnostic_address", "diag.json");
    ASSERT_TRUE(conf);

    EXPECT_EQ(conf->get_diagnosis_address(), 0x63);
    EXPECT_NE(conf->get_diagnosis_address(), VSOMEIP_DIAGNOSIS_ADDRESS);
}

TEST(configuration_test, network_options) {
    /// check that using a custom network options works

    // nonsense values obviously, does not matter
    write_config("network_options.json", R"(
{
    "network-options": {
        "local-tcp-user-timeout": 1,
        "local-tcp-keepidle": 2,
        "local-tcp-keepintvl": 3,
        "local-tcp-keepcnt": 4,
        "external-tcp-user-timeout": 5,
        "external-tcp-keepidle": 6,
        "external-tcp-keepintvl": 7,
        "external-tcp-keepcnt": 8
    }
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("network_options", "network_options.json");
    ASSERT_TRUE(conf);

    EXPECT_EQ(conf->get_local_tcp_user_timeout(), 1);
    EXPECT_EQ(conf->get_local_tcp_keepidle(), 2);
    EXPECT_EQ(conf->get_local_tcp_keepintvl(), 3);
    EXPECT_EQ(conf->get_local_tcp_keepcnt(), 4);

    EXPECT_EQ(conf->get_external_tcp_user_timeout(), 5);
    EXPECT_EQ(conf->get_external_tcp_keepidle(), 6);
    EXPECT_EQ(conf->get_external_tcp_keepintvl(), 7);
    EXPECT_EQ(conf->get_external_tcp_keepcnt(), 8);
}

TEST(configuration_test, version_and_status) {
    /// check behavior of "version_log_interval" and "status_log_interval"
    /// these are somewhat special:
    /// 1) there is an older, "general" config that only affects router, in seconds
    /// 2) and a per-application config that will override the former, in milliseconds

    write_config("version_and_status.json", R"(
{
    "logging":
    {
        "status_log_interval": "10"
    },
    "applications":
    [
        {
            "name": "router",
            "version_log_interval": 15000
        },
        {
            "name": "app1",
            "status_log_interval": 20000,
            "version_log_interval": 25000
        },
        {
            "name": "app2"
        }
    ]
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("version_and_status", "version_and_status.json");
    ASSERT_TRUE(conf);

    // default for router
    EXPECT_EQ(conf->get_status_log_interval("", true), 10'000);
    EXPECT_EQ(conf->get_version_log_interval("", true), VSOMEIP_DEFAULT_LOG_NETWORK_HOST);
    // default for an application
    EXPECT_EQ(conf->get_status_log_interval("", false), VSOMEIP_DEFAULT_LOG_STATUS);
    EXPECT_EQ(conf->get_version_log_interval("", false), VSOMEIP_DEFAULT_LOG_NETWORK);

    // configured host
    EXPECT_EQ(conf->get_status_log_interval("router", true), 10'000);
    EXPECT_EQ(conf->get_version_log_interval("router", true), 15'000);
    // configured application
    EXPECT_EQ(conf->get_status_log_interval("app1", false), 20'000);
    EXPECT_EQ(conf->get_version_log_interval("app1", false), 25'000);
    // configured application with default values
    EXPECT_EQ(conf->get_status_log_interval("app2", false), VSOMEIP_DEFAULT_LOG_STATUS);
    EXPECT_EQ(conf->get_version_log_interval("app2", false), VSOMEIP_DEFAULT_LOG_NETWORK);
}

TEST(configuration_test, network_state_log_interval) {
    /// check behavior of "network_state_log_interval": unlike "version_log_interval" and
    /// "status_log_interval", it only ever applies to the routing manager (the host), so it has
    /// no per-application override and no host/non-host distinction.

    write_config("network_state_log_interval.json", R"(
{
    "logging":
    {
        "network_state_log_interval": "12"
    }
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("network_state_log_interval", "network_state_log_interval.json");
    ASSERT_TRUE(conf);

    EXPECT_EQ(conf->get_network_state_log_interval(), 12'000);
}

TEST(configuration_test, major_versions) {
    /// check that each major version of a service instance can have a "services" entry of its own.
    /// An entry without "major" is used for every major version without an entry of its own, and for
    /// ANY_MAJOR. Without such an entry, ANY_MAJOR uses the lowest configured major version.
    /// Entries are ignored if they repeat a major version or lack a valid one.

    write_config("major_versions.json", R"(
{
    "unicast": "10.0.2.15",
    "services":
    [
        {
            "service": "0x1234",
            "instance": "0x0001",
            "unreliable": "30501",
            "debounce-times": { "requests": { "0x0001": { "debounce-time": "5", "maximum-retention-time": "10" } } }
        },
        {
            "service": "0x1234",
            "instance": "0x0001",
            "major": "2",
            "reliable": { "port": "30510", "enable-magic-cookies": "true" }
        },
        {
            "service": "0x1234",
            "instance": "0x0001",
            "major": "0x3",
            "unreliable": "30503",
            "debounce-times": { "requests": { "0x0001": { "debounce-time": "7", "maximum-retention-time": "14" } } }
        },
        { "service": "0x1234", "instance": "0x0001", "major": "2", "unreliable": "30590" },
        { "service": "0x9abc", "instance": "0x0001", "major": "0xff", "unreliable": "30591" },
        { "service": "0x9abd", "instance": "0x0001", "major": "abc", "unreliable": "30592" },
        { "service": "0x5678", "instance": "0x0001", "major": "2", "unreliable": "30602" },
        { "service": "0x5678", "instance": "0x0001", "major": "1", "unreliable": "30601" }
    ]
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("major_versions", "major_versions.json");
    ASSERT_TRUE(conf);

    // own transports, with the major version given in decimal and in hex: major 2 is reliable only,
    // although the entry without "major" is unreliable
    EXPECT_EQ(conf->get_reliable_port(0x1234, 0x0001, 2), 30510);
    EXPECT_EQ(conf->get_unreliable_port(0x1234, 0x0001, 2), vsomeip::ILLEGAL_PORT);
    EXPECT_EQ(conf->get_reliable_port(0x1234, 0x0001, 3), vsomeip::ILLEGAL_PORT);
    EXPECT_EQ(conf->get_unreliable_port(0x1234, 0x0001, 3), 30503);
    EXPECT_TRUE(conf->has_enabled_magic_cookies("10.0.2.15", 30510));

    // a major version without an entry of its own, DEFAULT_MAJOR and ANY_MAJOR use the entry without "major"
    for (vsomeip::major_version_t its_major : {vsomeip::major_version_t(1), vsomeip::DEFAULT_MAJOR, vsomeip::ANY_MAJOR}) {
        EXPECT_EQ(conf->get_reliable_port(0x1234, 0x0001, its_major), vsomeip::ILLEGAL_PORT) << "major " << static_cast<int>(its_major);
        EXPECT_EQ(conf->get_unreliable_port(0x1234, 0x0001, its_major), 30501) << "major " << static_cast<int>(its_major);
    }

    // the n-PDU timings of each major version are found through its own port
    std::chrono::nanoseconds its_debounce(0), its_retention(0);
    conf->get_configured_timing_requests(0x1234, "0.0.0.0", 30501, 1, 0x0001, &its_debounce, &its_retention);
    EXPECT_EQ(its_debounce, std::chrono::milliseconds(5));
    EXPECT_EQ(its_retention, std::chrono::milliseconds(10));
    conf->get_configured_timing_requests(0x1234, "0.0.0.0", 30503, 3, 0x0001, &its_debounce, &its_retention);
    EXPECT_EQ(its_debounce, std::chrono::milliseconds(7));
    EXPECT_EQ(its_retention, std::chrono::milliseconds(14));

    // ignored entries: a repeated major version, ANY_MAJOR and a major version that is no number
    EXPECT_EQ(conf->get_unreliable_port(0x1234, 0x0001, 2), vsomeip::ILLEGAL_PORT);
    EXPECT_FALSE(conf->is_offered_remote({0x9abc, 0x0001, vsomeip::ANY_MAJOR}));
    EXPECT_FALSE(conf->is_offered_remote({0x9abd, 0x0001, vsomeip::ANY_MAJOR}));
}

TEST(configuration_test, major_versions_events_and_eventgroups) {
    /// check that the events and eventgroups of a major version come from its own entry, else from the
    /// entry without "major" (also for ANY_MAJOR). Without such an entry, neither ANY_MAJOR nor a major
    /// version without an entry has a configuration.

    write_config("major_versions_events.json", R"(
{
    "unicast": "10.0.2.15",
    "services":
    [
        {
            "service": "0x1234",
            "instance": "0x0001",
            "unreliable": "30501",
            "events": [ { "event": "0x8001", "is_reliable": "false", "cycle": "100" } ],
            "eventgroups":
            [
                {
                    "eventgroup": "0x0001",
                    "events": [ "0x8001" ],
                    "multicast": { "address": "224.225.226.233", "port": "32344" },
                    "threshold": "2"
                }
            ]
        },
        {
            "service": "0x1234",
            "instance": "0x0001",
            "major": "2",
            "reliable": { "port": "30510" },
            "events": [ { "event": "0x8001", "is_reliable": "true", "cycle": "200" } ],
            "eventgroups": [ { "eventgroup": "0x0001", "events": [ "0x8001" ] } ]
        },
        { "service": "0x5678", "instance": "0x0001", "major": "2", "unreliable": "30602",
          "events": [ { "event": "0x8001", "is_reliable": "false" } ] },
        { "service": "0x5678", "instance": "0x0001", "major": "1", "reliable": { "port": "30601" },
          "events": [ { "event": "0x8001", "is_reliable": "true" } ] }
    ]
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("major_versions_events", "major_versions_events.json");
    ASSERT_TRUE(conf);

    // events: major 2 has its own reliability and cycle, all other major versions use the entry without "major"
    std::chrono::milliseconds its_cycle(0);
    bool its_change_resets_cycle(false), its_update_on_change(true);
    EXPECT_EQ(conf->get_event_reliability({0x1234, 0x0001, 2}, 0x8001), vsomeip::reliability_type_e::RT_RELIABLE);
    conf->get_event_update_properties({0x1234, 0x0001, 2}, 0x8001, its_cycle, its_change_resets_cycle, its_update_on_change);
    EXPECT_EQ(its_cycle, std::chrono::milliseconds(200));
    for (vsomeip::major_version_t its_major : {vsomeip::major_version_t(1), vsomeip::DEFAULT_MAJOR, vsomeip::ANY_MAJOR}) {
        EXPECT_EQ(conf->get_event_reliability({0x1234, 0x0001, its_major}, 0x8001), vsomeip::reliability_type_e::RT_UNRELIABLE)
                << "major " << static_cast<int>(its_major);
        conf->get_event_update_properties({0x1234, 0x0001, its_major}, 0x8001, its_cycle, its_change_resets_cycle, its_update_on_change);
        EXPECT_EQ(its_cycle, std::chrono::milliseconds(100)) << "major " << static_cast<int>(its_major);
    }

    // the reliability of events without a configuration follows the ports of the major version: major 2 has TCP only
    EXPECT_EQ(conf->get_service_reliability({0x1234, 0x0001, 2}), vsomeip::reliability_type_e::RT_RELIABLE);
    EXPECT_EQ(conf->get_service_reliability({0x1234, 0x0001, 1}), vsomeip::reliability_type_e::RT_UNRELIABLE);

    // eventgroups: only the entry without "major" delivers eventgroup 1 by multicast
    std::string its_address;
    uint16_t its_port(0);
    EXPECT_TRUE(conf->get_multicast({0x1234, 0x0001, 1}, 0x0001, its_address, its_port));
    EXPECT_EQ(its_address, "224.225.226.233");
    EXPECT_EQ(its_port, 32344);
    EXPECT_EQ(conf->get_threshold({0x1234, 0x0001, 1}, 0x0001), 2u);
    EXPECT_FALSE(conf->get_multicast({0x1234, 0x0001, 2}, 0x0001, its_address, its_port));
    EXPECT_EQ(conf->get_threshold({0x1234, 0x0001, 2}, 0x0001), 0u);

    // without an entry without "major": each configured major version has its own, ANY_MAJOR and an unconfigured one have nothing
    EXPECT_EQ(conf->get_event_reliability({0x5678, 0x0001, 2}, 0x8001), vsomeip::reliability_type_e::RT_UNRELIABLE);
    EXPECT_EQ(conf->get_event_reliability({0x5678, 0x0001, 1}, 0x8001), vsomeip::reliability_type_e::RT_RELIABLE);
    EXPECT_EQ(conf->get_event_reliability({0x5678, 0x0001, vsomeip::ANY_MAJOR}, 0x8001), vsomeip::reliability_type_e::RT_UNKNOWN);
    EXPECT_EQ(conf->get_event_reliability({0x5678, 0x0001, 3}, 0x8001), vsomeip::reliability_type_e::RT_UNKNOWN);
    EXPECT_EQ(conf->get_service_reliability({0x5678, 0x0001, 3}), vsomeip::reliability_type_e::RT_UNKNOWN);

    // so only the configured major versions are offered remotely
    EXPECT_TRUE(conf->is_offered_remote({0x5678, 0x0001, 1}));
    EXPECT_TRUE(conf->is_offered_remote({0x5678, 0x0001, 2}));
    EXPECT_FALSE(conf->is_offered_remote({0x5678, 0x0001, 3}));
    EXPECT_FALSE(conf->is_offered_remote({0x5678, 0x0001, vsomeip::ANY_MAJOR}));
}

TEST(configuration_test, major_versions_debounce_times) {
    /// check that the n-PDU timings of a major version come from its own entry on the port, else from the
    /// entry without "major" on the port (also for ANY_MAJOR). Without such an entry, a major version
    /// without an entry of its own (also ANY_MAJOR) gets the defaults.

    write_config("major_versions_debounce_times.json", R"(
{
    "unicast": "10.0.2.15",
    "services":
    [
        {
            "service": "0x1234",
            "instance": "0x0001",
            "unreliable": "30501",
            "debounce-times":
            {
                "requests": { "0x0001": { "debounce-time": "5", "maximum-retention-time": "10" } },
                "responses": { "0x0001": { "debounce-time": "6", "maximum-retention-time": "12" } }
            }
        },
        {
            "service": "0x1234",
            "instance": "0x0001",
            "major": "2",
            "unreliable": "30501",
            "debounce-times":
            {
                "requests": { "0x0001": { "debounce-time": "7", "maximum-retention-time": "14" } },
                "responses": { "0x0001": { "debounce-time": "8", "maximum-retention-time": "16" } }
            }
        },
        { "service": "0x5678", "instance": "0x0001", "major": "1", "unreliable": "30601",
          "debounce-times": { "requests": { "0x0001": { "debounce-time": "3", "maximum-retention-time": "6" } } } },
        { "service": "0x5678", "instance": "0x0001", "major": "2", "unreliable": "30601",
          "debounce-times": { "requests": { "0x0001": { "debounce-time": "4", "maximum-retention-time": "8" } } } }
    ]
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("major_versions_debounce_times", "major_versions_debounce_times.json");
    ASSERT_TRUE(conf);

    // on the port it shares with the entry without "major", major 2 uses its own timings
    std::chrono::nanoseconds its_debounce(0), its_retention(0);
    conf->get_configured_timing_requests(0x1234, "0.0.0.0", 30501, 2, 0x0001, &its_debounce, &its_retention);
    EXPECT_EQ(its_debounce, std::chrono::milliseconds(7));
    EXPECT_EQ(its_retention, std::chrono::milliseconds(14));
    conf->get_configured_timing_responses(0x1234, "0.0.0.0", 30501, 2, 0x0001, &its_debounce, &its_retention);
    EXPECT_EQ(its_debounce, std::chrono::milliseconds(8));
    EXPECT_EQ(its_retention, std::chrono::milliseconds(16));

    // all other major versions use the timings of the entry without "major", although it was loaded first
    for (vsomeip::major_version_t its_major : {vsomeip::major_version_t(1), vsomeip::DEFAULT_MAJOR, vsomeip::ANY_MAJOR}) {
        conf->get_configured_timing_requests(0x1234, "0.0.0.0", 30501, its_major, 0x0001, &its_debounce, &its_retention);
        EXPECT_EQ(its_debounce, std::chrono::milliseconds(5)) << "major " << static_cast<int>(its_major);
        EXPECT_EQ(its_retention, std::chrono::milliseconds(10)) << "major " << static_cast<int>(its_major);
        conf->get_configured_timing_responses(0x1234, "0.0.0.0", 30501, its_major, 0x0001, &its_debounce, &its_retention);
        EXPECT_EQ(its_debounce, std::chrono::milliseconds(6)) << "major " << static_cast<int>(its_major);
        EXPECT_EQ(its_retention, std::chrono::milliseconds(12)) << "major " << static_cast<int>(its_major);
    }

    // without an entry without "major": each major version uses its own timings
    conf->get_configured_timing_requests(0x5678, "0.0.0.0", 30601, 1, 0x0001, &its_debounce, &its_retention);
    EXPECT_EQ(its_debounce, std::chrono::milliseconds(3));
    EXPECT_EQ(its_retention, std::chrono::milliseconds(6));
    conf->get_configured_timing_requests(0x5678, "0.0.0.0", 30601, 2, 0x0001, &its_debounce, &its_retention);
    EXPECT_EQ(its_debounce, std::chrono::milliseconds(4));
    EXPECT_EQ(its_retention, std::chrono::milliseconds(8));

    // a major version without an entry on the port gets the default timings, ANY_MAJOR included, as it is
    // not a version a message can be sent with
    for (vsomeip::major_version_t its_major : {vsomeip::major_version_t(3), vsomeip::ANY_MAJOR}) {
        conf->get_configured_timing_requests(0x5678, "0.0.0.0", 30601, its_major, 0x0001, &its_debounce, &its_retention);
        EXPECT_EQ(its_debounce, std::chrono::nanoseconds(VSOMEIP_DEFAULT_NPDU_DEBOUNCING_NANO)) << "major " << static_cast<int>(its_major);
        EXPECT_EQ(its_retention, std::chrono::nanoseconds(VSOMEIP_DEFAULT_NPDU_MAXIMUM_RETENTION_NANO))
                << "major " << static_cast<int>(its_major);
    }
}

TEST(configuration_test, major_versions_debounce) {
    /// check that the debounce filters of a major version come from its own entry, else from the entry without "major".

    write_config("major_versions_debounce.json", R"(
{
    "unicast": "10.0.2.15",
    "debounce":
    [
        { "service": "0x1234", "instance": "0x0001",
          "events": [ { "event": "0x8001", "interval": "100" }, { "event": "0x8002", "interval": "150" } ] },
        { "service": "0x1234", "instance": "0x0001", "major": "2", "events": [ { "event": "0x8001", "interval": "200" } ] },
        { "service": "0x1234", "instance": "0x0001", "major": "2", "events": [ { "event": "0x8001", "interval": "300" } ] },
        { "service": "0x5678", "instance": "0x0001", "major": "1", "events": [ { "event": "0x8001", "interval": "400" } ] },
        { "service": "0x5678", "instance": "0x0001", "major": "255", "events": [ { "event": "0x8001", "interval": "500" } ] }
    ]
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("major_versions_debounce", "major_versions_debounce.json");
    ASSERT_TRUE(conf);

    // major 2 uses the first entry of its own, all other major versions the entry without "major"
    auto its_debounce = conf->get_default_debounce({0x1234, 0x0001, 2}, 0x8001);
    ASSERT_TRUE(its_debounce);
    EXPECT_EQ(its_debounce->interval_, 200);
    for (vsomeip::major_version_t its_major : {vsomeip::major_version_t(1), vsomeip::DEFAULT_MAJOR, vsomeip::ANY_MAJOR}) {
        its_debounce = conf->get_default_debounce({0x1234, 0x0001, its_major}, 0x8001);
        ASSERT_TRUE(its_debounce) << "major " << static_cast<int>(its_major);
        EXPECT_EQ(its_debounce->interval_, 100) << "major " << static_cast<int>(its_major);
    }

    // the entry of major 2 applies as a whole: it does not debounce the event that only the entry without "major" lists
    EXPECT_FALSE(conf->get_default_debounce({0x1234, 0x0001, 2}, 0x8002));
    its_debounce = conf->get_default_debounce({0x1234, 0x0001, 1}, 0x8002);
    ASSERT_TRUE(its_debounce);
    EXPECT_EQ(its_debounce->interval_, 150);

    // without an entry without "major": a major version without an entry of its own is not debounced
    its_debounce = conf->get_default_debounce({0x5678, 0x0001, 1}, 0x8001);
    ASSERT_TRUE(its_debounce);
    EXPECT_EQ(its_debounce->interval_, 400);
    EXPECT_FALSE(conf->get_default_debounce({0x5678, 0x0001, 2}, 0x8001));
    EXPECT_FALSE(conf->get_default_debounce({0x5678, 0x0001, vsomeip::ANY_MAJOR}, 0x8001));
}

TEST(configuration_test, major_versions_application_debounce) {
    /// check that the debounce filters an application configures for a major version come from its own entry, else from
    /// the entry without "major", as the ones of the routing manager do.

    write_config("major_versions_application_debounce.json", R"(
{
    "unicast": "10.0.2.15",
    "applications":
    [
        {
            "name": "debounce_app",
            "id": "0x1001",
            "debounce":
            [
                { "service": "0x1234", "instance": "0x0001",
                  "events": [ { "event": "0x8001", "interval": "100" }, { "event": "0x8002", "interval": "150" } ] },
                { "service": "0x1234", "instance": "0x0001", "major": "2", "events": [ { "event": "0x8001", "interval": "200" } ] },
                { "service": "0x1234", "instance": "0x0001", "major": "2", "events": [ { "event": "0x8001", "interval": "300" } ] },
                { "service": "0x5678", "instance": "0x0001", "major": "1", "events": [ { "event": "0x8001", "interval": "400" } ] },
                { "service": "0x5678", "instance": "0x0001", "major": "255", "events": [ { "event": "0x8001", "interval": "500" } ] }
            ]
        }
    ]
}
    )");

    std::shared_ptr<vsomeip::configuration> conf =
            load_config("major_versions_application_debounce", "major_versions_application_debounce.json");
    ASSERT_TRUE(conf);

    // major 2 uses the first entry of its own, all other major versions the entry without "major"
    auto its_debounce = conf->get_debounce("debounce_app", {0x1234, 0x0001, 2}, 0x8001);
    ASSERT_TRUE(its_debounce);
    EXPECT_EQ(its_debounce->interval_, 200);
    for (vsomeip::major_version_t its_major : {vsomeip::major_version_t(1), vsomeip::DEFAULT_MAJOR, vsomeip::ANY_MAJOR}) {
        its_debounce = conf->get_debounce("debounce_app", {0x1234, 0x0001, its_major}, 0x8001);
        ASSERT_TRUE(its_debounce) << "major " << static_cast<int>(its_major);
        EXPECT_EQ(its_debounce->interval_, 100) << "major " << static_cast<int>(its_major);
    }

    // the entry of major 2 applies as a whole: it does not debounce the event that only the entry without "major" lists
    EXPECT_FALSE(conf->get_debounce("debounce_app", {0x1234, 0x0001, 2}, 0x8002));
    its_debounce = conf->get_debounce("debounce_app", {0x1234, 0x0001, 1}, 0x8002);
    ASSERT_TRUE(its_debounce);
    EXPECT_EQ(its_debounce->interval_, 150);

    // without an entry without "major": a major version without an entry of its own is not debounced
    its_debounce = conf->get_debounce("debounce_app", {0x5678, 0x0001, 1}, 0x8001);
    ASSERT_TRUE(its_debounce);
    EXPECT_EQ(its_debounce->interval_, 400);
    EXPECT_FALSE(conf->get_debounce("debounce_app", {0x5678, 0x0001, 2}, 0x8001));
    EXPECT_FALSE(conf->get_debounce("debounce_app", {0x5678, 0x0001, vsomeip::ANY_MAJOR}, 0x8001));
}

TEST(configuration_test, eventgroup_multiple_events) {
    /// Regression test for a shared std::stringstream being left in EOF/fail
    /// state while parsing an eventgroup's "events" array, which silently
    /// dropped every event but the first (regression from commit 61f9a7a60).
    ///
    /// The events below are only declared via the eventgroup (no service-level
    /// "events" array), so they are created on the fly with RT_UNRELIABLE.
    /// A dropped event is never created and get_event_reliability() returns
    /// RT_UNKNOWN for it.

    write_config("eventgroup_multiple_events.json", R"(
{
    "services":
    [
        {
            "service": "0x1234",
            "instance": "0x0001",
            "unreliable": "40000",
            "eventgroups":
            [
                {
                    "eventgroup": "0x0001",
                    "events": [ "0x8001", "0x8002", "0x8003" ]
                }
            ]
        }
    ]
}
    )");

    std::shared_ptr<vsomeip::configuration> conf = load_config("eventgroup_multiple_events", "eventgroup_multiple_events.json");
    ASSERT_TRUE(conf);

    // All three events of the eventgroup must have been parsed and registered.
    EXPECT_EQ(conf->get_event_reliability({0x1234, 0x0001, vsomeip::DEFAULT_MAJOR}, 0x8001), vsomeip::reliability_type_e::RT_UNRELIABLE);
    EXPECT_EQ(conf->get_event_reliability({0x1234, 0x0001, vsomeip::DEFAULT_MAJOR}, 0x8002), vsomeip::reliability_type_e::RT_UNRELIABLE);
    EXPECT_EQ(conf->get_event_reliability({0x1234, 0x0001, vsomeip::DEFAULT_MAJOR}, 0x8003), vsomeip::reliability_type_e::RT_UNRELIABLE);
}

TEST(configuration_test, sd_debounce_deprecated_keys) {
    /// Offers and finds share one debounce: service_discovery.debounce_time replaces offer_debounce_time and find_debounce_time,
    /// initial_debounce_reps/time replace find_initial_debounce_reps/time. The deprecated keys are still accepted.

    // Both deprecated debounce times, differing: the larger one is the debounce time.
    write_config("sd_debounce_deprecated_both.json", R"(
{
    "unicast": "10.0.2.15",
    "service-discovery": {
        "enable": "true",
        "offer_debounce_time": "10",
        "find_debounce_time": "30"
    }
}
    )");
    std::shared_ptr<vsomeip::configuration> conf = load_config("sd_debounce_deprecated_both", "sd_debounce_deprecated_both.json");
    ASSERT_TRUE(conf);
    EXPECT_EQ(30u, conf->get_sd_debounce_time());
    // The larger one wins regardless of the order.
    write_config("sd_debounce_deprecated_both_reversed.json", R"(
{
    "unicast": "10.0.2.15",
    "service-discovery": {
        "enable": "true",
        "find_debounce_time": "10",
        "offer_debounce_time": "30"
    }
}
    )");
    conf = load_config("sd_debounce_deprecated_both_reversed", "sd_debounce_deprecated_both_reversed.json");
    ASSERT_TRUE(conf);
    EXPECT_EQ(30u, conf->get_sd_debounce_time());

    // A single deprecated key sets the debounce time.
    write_config("sd_debounce_deprecated_find.json", R"(
{
    "unicast": "10.0.2.15",
    "service-discovery": {
        "enable": "true",
        "find_debounce_time": "40"
    }
}
    )");
    conf = load_config("sd_debounce_deprecated_find", "sd_debounce_deprecated_find.json");
    ASSERT_TRUE(conf);
    EXPECT_EQ(40u, conf->get_sd_debounce_time());

    // debounce_time set: the deprecated keys are ignored, whether they come before or after it.
    write_config("sd_debounce_new_wins.json", R"(
{
    "unicast": "10.0.2.15",
    "service-discovery": {
        "enable": "true",
        "offer_debounce_time": "50",
        "debounce_time": "15",
        "find_debounce_time": "60"
    }
}
    )");
    conf = load_config("sd_debounce_new_wins", "sd_debounce_new_wins.json");
    ASSERT_TRUE(conf);
    EXPECT_EQ(15u, conf->get_sd_debounce_time());

    // Nothing set: the defaults.
    write_config("sd_debounce_defaults.json", R"(
{
    "unicast": "10.0.2.15",
    "service-discovery": { "enable": "true" }
}
    )");
    conf = load_config("sd_debounce_defaults", "sd_debounce_defaults.json");
    ASSERT_TRUE(conf);
    EXPECT_EQ(20u, conf->get_sd_debounce_time());
}

int main(int argc, char** argv) {
    return test_main(argc, argv);
}

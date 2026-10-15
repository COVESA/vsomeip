// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "helpers/app.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/ecu_setup.hpp"
#include "helpers/command_message.hpp"

#include <vsomeip/vsomeip.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace vsomeip_v3::testing {
namespace {
std::string const routingmanager_name_{"routingmanagerd"};
std::string const provider_name_{"provider"};
std::string const requester_name_{"requester"};
constexpr client_t routingmanager_id_{0x0100};
constexpr client_t provider_id_{0x3489};
constexpr client_t requester_id_{0x3490};

constexpr service_instance service_instance_{0x3344, 0x0001};

constexpr vsomeip_sec_client_t uds_identity(uid_t _uid) {
    return {.user = _uid, .group = _uid, .host = 0, .port = VSOMEIP_SEC_PORT_UNUSED};
}

/// Audit mode: is_security_enabled() holds, so credentials are distributed, but nothing is denied.
ecu_config audit_config() {
    ecu_config its_config;
    its_config.apps_ = {{routingmanager_name_, routingmanager_id_, 4}, {provider_name_, provider_id_}, {requester_name_, requester_id_}};
    its_config.routing_config_ = routingmanager_name_;
    its_config.sd_ = false;
    its_config.security_ = security_config{.check_credentials_ = false, .allowed_ = {}};
    return its_config;
}

/// Every ROUTING_INFO adding the service must be preceded by one UPDATE_SECURITY_CREDENTIALS.
class credentials_checker {
public:
    void on_command(command_message const& _msg) {
        std::scoped_lock its_lock{mutex_};
        if (_msg.id_ == protocol::id_e::UPDATE_SECURITY_CREDENTIALS_ID) {
            if (has_credentials_) {
                ++unused_credentials_;
            }
            has_credentials_ = true;
        } else if (adds_service(_msg)) {
            if (!has_credentials_) {
                ++routes_without_credentials_;
            }
            has_credentials_ = false;
        }
    }

    size_t routes_without_credentials_{0};
    size_t unused_credentials_{0};
    std::mutex mutex_;

private:
    static bool adds_service(command_message const& _msg) {
        auto const* its_entries = _msg.payload_.get_if<std::vector<protocol::routing_info_entry_data>>();
        if (_msg.id_ != protocol::id_e::ROUTING_INFO_ID || !its_entries) {
            return false;
        }
        for (auto const& e : *its_entries) {
            for (auto const& s : e.services_) {
                if (e.type_ == protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE && s.key_.service == service_instance_.service_
                    && s.key_.instance == service_instance_.instance_) {
                    return true;
                }
            }
        }
        return false;
    }

    bool has_credentials_{false};
};
}

struct stress_request_credentials_consistency : public base_fake_socket_fixture {
    stress_request_credentials_consistency() {
        set_custom_command_handler(
                requester_name_, routingmanager_name_,
                [this](command_message const& _msg) {
                    checker_.on_command(_msg);
                    return false;
                },
                socket_role::server);
    }

    // Declared before ecu_: the apps' io threads call into it until they are stopped.
    credentials_checker checker_;

    ecu_setup ecu_{"request_credentials", audit_config(), *socket_manager_};
};

// The host picked the credentials and the routing info of a service request in two
// separate critical sections, so an offer or stop-offer in between made them disagree.
TEST_F(stress_request_credentials_consistency, routing_info_follows_credentials) {
    socket_manager_->set_peer_identity(provider_name_, uds_identity(1001));
    socket_manager_->set_peer_identity(requester_name_, uds_identity(1003));
    ecu_.prepare();
    ecu_.start_router();
    ASSERT_NE(ecu_.router_, nullptr);
    auto* its_provider = ecu_.start_one(provider_name_);
    auto* its_requester = ecu_.start_one(requester_name_);
    for (auto* its_app : {its_provider, its_requester}) {
        ASSERT_NE(its_app, nullptr);
        ASSERT_TRUE(its_app->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    }

    std::atomic<bool> is_offering{true};
    std::thread its_offerer{[&] {
        for (int i = 0; i < 2000; ++i) {
            its_provider->offer(service_instance_);
            its_provider->stop_offer(service_instance_);
        }
        is_offering = false;
    }};
    while (is_offering) {
        its_requester->request_service(service_instance_);
        its_requester->release_service(service_instance_);
    }
    its_offerer.join();

    std::scoped_lock its_lock{checker_.mutex_};
    EXPECT_EQ(checker_.routes_without_credentials_, 0u);
    EXPECT_EQ(checker_.unused_credentials_, 0u);
}
}

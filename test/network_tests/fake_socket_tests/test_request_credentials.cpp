// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "helpers/app.hpp"
#include "helpers/attribute_recorder.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/ecu_setup.hpp"
#include "helpers/message_checker.hpp"

#include "../../../implementation/runtime/include/application_impl.hpp"
#include "../../../implementation/security/include/security.hpp"

#include <vsomeip/vsomeip.hpp>
#include <gtest/gtest.h>

#include <unistd.h>

#include <string>
#include <vector>

namespace vsomeip_v3::testing {
namespace {
std::string const routingmanager_name_{"routingmanagerd"};
std::string const server_name_{"server"};
std::string const client_name_{"client"};
constexpr client_t routingmanager_id_{0x0100};
constexpr client_t server_id_{0x3489};
constexpr client_t client_id_{0x3490};

constexpr service_instance service_instance_{0x3344, 0x0001};
constexpr vsomeip::method_t method_{0x1111};

constexpr uid_t server_uid_{1001};
constexpr uid_t client_uid_{1003};

constexpr vsomeip_sec_client_t uds_identity(uid_t _uid) {
    return {.user = _uid, .group = _uid, .host = 0, .port = VSOMEIP_SEC_PORT_UNUSED};
}

/// UDS routing with security in enforcing mode. The routing manager is seen with the zeroed identity of
/// the fake socket, and every application checks its own, real credentials when it registers.
ecu_config enforcing_config(std::vector<application_config> _apps, std::vector<security_credentials> _allowed) {
    _allowed.push_back({0, 0, {service_instance_}, {service_instance_}});
    _allowed.push_back({getuid(), getgid(), {}, {service_instance_}});
    ecu_config its_config;
    its_config.apps_ = std::move(_apps);
    its_config.routing_config_ = routingmanager_name_;
    its_config.sd_ = false;
    its_config.security_ = security_config{.check_credentials_ = true, .allowed_ = std::move(_allowed)};
    return its_config;
}
}

struct test_request_credentials : public base_fake_socket_fixture {
    ecu_setup ecu_{
            "request_credentials",
            enforcing_config({{routingmanager_name_, routingmanager_id_}, {server_name_, server_id_}},
                             {{server_uid_, server_uid_, {service_instance_}, {}}, {client_uid_, client_uid_, {}, {service_instance_}}}),
            *socket_manager_};
};

// The client's own policy does not know the server, as with an external security library deciding
// the offer check: only the credentials distributed by the routing manager let it accept the server.
TEST_F(test_request_credentials, request_reaches_server_with_distributed_credentials) {
    ecu_.add_app({client_name_, client_id_},
                 enforcing_config({{routingmanager_name_, routingmanager_id_}, {client_name_, client_id_}}, {}));
    ecu_.prepare();
    socket_manager_->set_peer_identity(server_name_, uds_identity(server_uid_));
    socket_manager_->set_peer_identity(client_name_, uds_identity(client_uid_));
    ecu_.start_router();
    ASSERT_NE(ecu_.router_, nullptr);

    request const its_request{service_instance_, method_, vsomeip::message_type_e::MT_REQUEST, {}};
    auto* its_server = ecu_.start_one(server_name_);
    ASSERT_NE(its_server, nullptr);
    ASSERT_TRUE(its_server->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    its_server->answer_request(its_request, [] { return std::vector<unsigned char>{0x02, 0x03}; });
    its_server->offer(service_instance_);

    auto* its_client = ecu_.start_one(client_name_);
    ASSERT_NE(its_client, nullptr);
    ASSERT_TRUE(its_client->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    auto its_app = std::dynamic_pointer_cast<application_impl>(its_client->get_application());
    ASSERT_NE(its_app, nullptr);
    its_app->get_security()->is_client_allowed_to_offer = [](vsomeip_sec_client_t const*, vsomeip_sec_service_id_t,
                                                             vsomeip_sec_instance_id_t) { return VSOMEIP_SEC_OK; };
    its_client->request_service(service_instance_);
    ASSERT_TRUE(its_client->availability_record_.wait_for_last(service_availability::available(service_instance_)));

    its_client->send_request(its_request);

    message_checker const its_checker{std::nullopt, service_instance_, method_, vsomeip::message_type_e::MT_REQUEST, std::nullopt};
    EXPECT_TRUE(its_server->message_record_.wait_for(its_checker)) << "request did not reach the server";
}
}

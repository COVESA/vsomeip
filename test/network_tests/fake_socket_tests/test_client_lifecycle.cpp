// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "helpers/app.hpp"
#include "helpers/attribute_recorder.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/command_gate.hpp"
#include "helpers/command_record.hpp"
#include "helpers/ecu_setup.hpp"
#include "helpers/fake_socket_factory.hpp"
#include "helpers/message_checker.hpp"
#include "helpers/sockets/fake_tcp_socket_handle.hpp"
#include "helpers/service_state.hpp"
#include "helpers/availability_checker.hpp"
#include "common/timeout_scale.hpp" // common::scaled_timeout

#include "../../../implementation/utility/include/utility.hpp"
#include "../../../implementation/protocol/include/command_types.hpp"
#include "../../../implementation/protocol/include/serialize.hpp"

#include "sample_interfaces.hpp"

#include <boost/asio/error.hpp>
#include <vsomeip/vsomeip.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <future>
#include <memory>
#include <set>

namespace vsomeip_v3::testing {
static std::string const routingmanager_name_{"routingmanagerd"};
static std::string const server_name_{"server"};
static std::string const server_name_two_{"server_two"}; // without a fixed-id in config
static std::string const client_name_{"client"};
static std::string const client_name_two_{"client_two"}; // without a fixed-id in config

struct test_client_lifecycle : public base_fake_socket_fixture {
    test_client_lifecycle() {
        use_configuration("multiple_client_one_process.json");
        create_app(routingmanager_name_);
        create_app(server_name_);
        create_app(client_name_);
    }
    void start_router() {
        routingmanagerd_ = start_client(routingmanager_name_);
        ASSERT_NE(routingmanagerd_, nullptr);
        ASSERT_TRUE(await_connectable(routingmanager_name_));
    }

    // _before_offer runs after the registration, but still before the offer goes out.
    void start_server(std::function<void()> const& _before_offer = {}) {
        server_ = start_client(server_name_);
        ASSERT_NE(server_, nullptr);
        ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        server_->offer_event(offered_event_.si_, offered_event_.to_event_spec());
        server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
        if (_before_offer) {
            _before_offer();
        }
        server_->offer(service_instance_);
    }

    void start_client_app() {
        client_ = start_client(client_name_);
        ASSERT_NE(client_, nullptr);
        ASSERT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    }

    void start_apps(std::function<void()> const& _before_offer = {}) {
        start_router();
        start_server(_before_offer);
        start_client_app();
    }

    void request_service() { client_->request_service(service_instance_); }
    [[nodiscard]] bool await_service() {
        return client_->availability_record_.wait_for_last(service_availability::available(service_instance_));
    }
    [[nodiscard]] bool subscribe_to_event() {
        request_service();
        client_->subscribe_event(offered_event_);
        return client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_));
    }
    [[nodiscard]] bool subscribe_to_field() {
        request_service();
        client_->subscribe_field(offered_field_);
        return client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_));
    }
    void send_first_message() { server_->send_event(offered_event_, {}); }
    void send_field_message() { server_->send_event(offered_field_, field_payload_); }
    void answer_requests_with(std::vector<unsigned char> _payload) {
        server_->answer_request(request_, [payload = _payload] { return payload; });
        expected_reply_.payload_ = _payload;
    }

    void stop_offer() { server_->stop_offer(service_instance_); }

    [[nodiscard]] bool wait_for_last_available(app* _app, service_instance const& _si) {
        return _app->availability_record_.wait_for_last(service_availability::available(_si));
    }

    service_instance service_instance_{.service_ = 0x3344, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    service_instance service_instance_two_{.service_ = 0x3345, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    event_ids offered_event_{service_instance_, 0x8002, 0x1};
    message first_expected_message_{
            client_session{0, 1}, service_instance_, offered_event_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, {}};
    event_ids offered_field_{service_instance_, 0x8003, 0x6};
    std::vector<unsigned char> field_payload_{0x42, 0x13};
    message first_expected_field_message_{client_session{0, 1}, service_instance_, offered_field_.event_id_,
                                          vsomeip::message_type_e::MT_NOTIFICATION, field_payload_};
    message_checker const field_checker_{std::nullopt, service_instance_, offered_field_.event_id_,
                                         vsomeip::message_type_e::MT_NOTIFICATION, field_payload_};
    message_checker const event_checker_{std::nullopt, service_instance_, offered_event_.event_id_,
                                         vsomeip::message_type_e::MT_NOTIFICATION, std::vector<unsigned char>{}};

    vsomeip_v3::method_t method_{0x1111};
    request request_{service_instance_, method_, vsomeip::message_type_e::MT_REQUEST, {}};
    message expected_request_{client_session{0x3490 /*client id*/, 1}, service_instance_, method_, vsomeip::message_type_e::MT_REQUEST, {}};
    message expected_reply_{client_session{0x3490 /*client id*/, 1}, service_instance_, method_, vsomeip::message_type_e::MT_RESPONSE, {}};

    std::vector<service_instance> service_instances{{0x3344, 0x1}, {0x3345, 0x1}, {0x3346, 0x1}, {0x3347, 0x1},
                                                    {0x3348, 0x1}, {0x3349, 0x1}, {0x334A, 0x1}, {0x334B, 0x1},
                                                    {0x334C, 0x1}, {0x334D, 0x1}, {0x334E, 0x1}};

    app* routingmanagerd_{};
    app* client_{};
    app* server_{};
};

struct test_restart_clients : test_client_lifecycle {

    bool subscribe(app* client) {
        client->request_service(service_instance_);
        client->subscribe_field(offered_field_);
        return client->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_));
    }

    std::string const client_one_{"client-one"};
    std::string const client_two_{"client-two"};
};

/**
 * Test fixture for concurrent registration scenario.
 * Two application instances with the same ID start/stop simultaneously.
 * The scenario tests that the deregister command from the first instance is still
 * in the routing manager's queue when the register command from a newer instance arrives.
 */
struct test_concurrent_registration : base_fake_socket_fixture {
    test_concurrent_registration() {
        use_configuration("multiple_client_one_process.json");
        create_app(routingmanager_name_);
    }

    void start_router() {
        routingmanagerd_ = start_client(routingmanager_name_);
        ASSERT_NE(routingmanagerd_, nullptr);
        ASSERT_TRUE(await_connectable(routingmanager_name_));
    }

    // Both instances use the same application name to simulate concurrent registration
    std::string const routingmanager_name_{"routingmanagerd"};
    std::string const app_name_{"concurrent_app"};

    service_instance service_{.service_ = 0x1387, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    vsomeip_v3::method_t method_{0x1221};
    request req_{service_, method_, vsomeip::message_type_e::MT_REQUEST, {}};

    app* routingmanagerd_{};
};

TEST_F(test_client_lifecycle, start_stop_start_with_one_application) {
    /// check that we can start-stop-start an application

    start_router();

    client_ = start_client(client_name_);
    ASSERT_NE(client_, nullptr);
    ASSERT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    client_->stop();
    client_->app_state_record_.clear();
    ASSERT_TRUE(client_->start());

    ASSERT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
}

TEST_F(test_client_lifecycle, start_stop_start_with_two_applications) {
    /// check that we can start-stop-start an application

    start_router();

    client_ = start_client(client_name_);
    server_ = start_client(server_name_);
    ASSERT_NE(client_, nullptr);
    ASSERT_NE(server_, nullptr);
    ASSERT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    client_->stop();
    server_->stop();
    client_->app_state_record_.clear();
    server_->app_state_record_.clear();
    ASSERT_TRUE(client_->start());
    ASSERT_TRUE(server_->start());

    ASSERT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
}

TEST_F(test_client_lifecycle, router_consumes_field_before_service_tries_to_offer_field_is_updated_before_registration) {

    start_router();
    routingmanagerd_->request_service(service_instance_);
    routingmanagerd_->subscribe_field(offered_field_);

    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->offer(service_instance_);
    send_field_message();

    ASSERT_TRUE(routingmanagerd_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));
    EXPECT_TRUE(routingmanagerd_->message_record_.wait_for(field_checker_));
}
TEST_F(test_client_lifecycle, router_consumes_field_before_service_tries_to_offer_field_is_updated_after_registration) {

    start_router();
    routingmanagerd_->request_service(service_instance_);
    routingmanagerd_->subscribe_field(offered_field_);

    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->offer(service_instance_);
    ASSERT_TRUE(routingmanagerd_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));
    send_field_message();
    EXPECT_TRUE(routingmanagerd_->message_record_.wait_for(field_checker_));
}
TEST_F(test_client_lifecycle, router_consumes_field_after_service_tries_to_offer_before_registration) {

    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->offer(service_instance_);
    send_field_message();

    start_router();

    routingmanagerd_->request_service(service_instance_);
    routingmanagerd_->subscribe_field(offered_field_);
    ASSERT_TRUE(routingmanagerd_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));
    EXPECT_TRUE(routingmanagerd_->message_record_.wait_for(field_checker_));
}

TEST_F(test_client_lifecycle, router_consumes_field_after_service_tries_to_offer_after_registration) {

    start_apps();
    send_field_message();

    // ensure that everything is fully set up...
    ASSERT_TRUE(subscribe_to_field());
    ASSERT_TRUE(client_->message_record_.wait_for(field_checker_));

    // ... before subscribing from the router itself
    routingmanagerd_->request_service(service_instance_);
    routingmanagerd_->subscribe_field(offered_field_);
    ASSERT_TRUE(routingmanagerd_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));
    EXPECT_TRUE(routingmanagerd_->message_record_.wait_for(field_checker_));
}

TEST_F(test_client_lifecycle, mutual_offerings_and_consumptions_with_router) {
    // helper structs
    auto beef_payload = std::vector<unsigned char>{0xf, 0xe, 0xe, 0xd};
    auto beef_checker = message_checker{std::nullopt, interfaces::beef.instance_, interfaces::beef.fields_[0].event_id_,
                                        vsomeip::message_type_e::MT_NOTIFICATION, beef_payload};

    auto cafe_payload = std::vector<unsigned char>{0xf, 0xa, 0xd, 0xe};
    auto cafe_checker = message_checker{std::nullopt, interfaces::cafe.instance_, interfaces::cafe.fields_[0].event_id_,
                                        vsomeip::message_type_e::MT_NOTIFICATION, cafe_payload};

    // offering setup
    start_router();
    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // only offer now, otherwise the routing_manager will encounter
    // data race in the sec_client usage :/
    routingmanagerd_->offer(interfaces::beef);
    routingmanagerd_->send_event({interfaces::beef.instance_, interfaces::beef.fields_[0]}, beef_payload);
    server_->offer(interfaces::cafe);
    server_->send_event({interfaces::cafe.instance_, interfaces::cafe.fields_[0]}, cafe_payload);

    // ensure setup is fully operational
    client_ = start_client(client_name_);
    ASSERT_NE(client_, nullptr);
    ASSERT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    client_->subscribe(interfaces::cafe);
    client_->subscribe(interfaces::beef);
    ASSERT_TRUE(client_->message_record_.wait_for(cafe_checker));
    ASSERT_TRUE(client_->message_record_.wait_for(beef_checker));

    // do the actual subscription and ensure subscription is working
    routingmanagerd_->subscribe(interfaces::cafe);
    server_->subscribe(interfaces::beef);
    EXPECT_TRUE(routingmanagerd_->message_record_.wait_for(cafe_checker));
    EXPECT_TRUE(server_->message_record_.wait_for(beef_checker));
}
TEST_F(test_client_lifecycle, cached_field) {
    start_apps();

    // offering
    service_instance other_service = service_instance_;
    other_service.service_ += 2;
    event_ids field_one{other_service, 0x8010, 0x2};
    event_ids field_two{other_service, 0x8011, 0x2};
    server_->offer_event(field_one.si_, field_one.to_event_spec());
    server_->offer_field(field_two.si_, field_two.to_event_spec());
    server_->offer(other_service);

    // subscribing on the server side for both fields,
    // but only handling the first
    client_->request_service(other_service);
    client_->subscribe_field(field_one);
    ASSERT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(field_one)));

    std::vector<unsigned char> p1 = {0x1, 0x2};
    std::vector<unsigned char> p2 = {0x2, 0x3};
    std::vector<unsigned char> p3 = {0x2, 0x7};

    server_->send_event(field_two, p2);
    server_->send_event(field_two, p3);
    server_->send_event(field_one, p1);

    message_checker const field_checker1{std::nullopt, other_service, field_one.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, p1};
    message_checker const field_checker3{std::nullopt, other_service, field_two.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, p3};

    ASSERT_TRUE(client_->message_record_.wait_for(field_checker1)) << client_->message_record_;
    client_->subscribe_field(field_two);

    EXPECT_TRUE(client_->message_record_.wait_for(field_checker3)) << client_->message_record_;
}

TEST_F(test_client_lifecycle, ensure_unavail_after_stop_offer) {
    start_apps();
    request_service();
    ASSERT_TRUE(await_service());
    client_->availability_record_.clear();

    stop_offer();
    EXPECT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)));
}

TEST_F(test_client_lifecycle, ensure_unavail_after_stop_app) {
    start_apps();
    request_service();
    ASSERT_TRUE(await_service());
    client_->availability_record_.clear();
    stop_client(server_name_);

    EXPECT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)));
}

TEST_F(test_client_lifecycle, field_subscription) {
    start_apps();

    send_field_message();
    ASSERT_TRUE(subscribe_to_field());

    EXPECT_TRUE(client_->message_record_.wait_for_last(first_expected_field_message_));
}
TEST_F(test_client_lifecycle, field_subscription_before_field_offering) {
    start_router();
    start_client_app();
    request_service();
    client_->subscribe_field(offered_field_);

    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    server_->offer_event(offered_event_.si_, offered_event_.to_event_spec());
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->offer(service_instance_);
    ASSERT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));

    send_field_message();

    EXPECT_TRUE(client_->message_record_.wait_for(field_checker_)) << client_->message_record_;
}

TEST_F(test_client_lifecycle, field_subscription_between_service_and_field_offering) {
    start_router();
    start_client_app();
    request_service();
    client_->subscribe_field(offered_field_);

    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    server_->offer(service_instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));

    server_->offer_event(offered_event_.si_, offered_event_.to_event_spec());
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    ASSERT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));

    send_field_message();

    EXPECT_TRUE(client_->message_record_.wait_for(field_checker_)) << client_->message_record_;
}

TEST_F(test_client_lifecycle, early_group_subscriptions_to_a_single_service_are_supported) {
    // It is a pain, but for now we should support this use case...?
    start_router();
    start_client_app();
    client_->request_service(service_instance_); // eventgroup-level (wire ANY_EVENT) subscriptions to two distinct eventgroups
    client_->subscribe_eventgroup_field(offered_field_); // eventgroup 0x6
    client_->subscribe_eventgroup_event(offered_event_); // eventgroup 0x1
    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    server_->offer(service_instance_); // both eventgroup subscriptions must reach the provider (creating/accumulating the placeholder)
                                       // before the events are offered — this is the window in which the clobber used to happen
    ASSERT_TRUE(client_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(offered_field_)));
    ASSERT_TRUE(client_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(offered_event_)));
    // // offering the real events triggers adoption of the placeholder's subscribers
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->offer_event(offered_event_.si_, offered_event_.to_event_spec());
    send_field_message();
    send_first_message();
    EXPECT_TRUE(client_->message_record_.wait_for(field_checker_)) << client_->message_record_;
    EXPECT_TRUE(client_->message_record_.wait_for(event_checker_)) << client_->message_record_;
}

TEST_F(test_client_lifecycle, router_offers_field) {
    start_router();
    start_client_app();
    routingmanagerd_->offer_event(offered_event_.si_, offered_event_.to_event_spec());
    routingmanagerd_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    routingmanagerd_->offer(service_instance_);
    routingmanagerd_->send_event(offered_field_, field_payload_);

    ASSERT_TRUE(subscribe_to_field());
    EXPECT_TRUE(client_->message_record_.wait_for_last(first_expected_field_message_));
}

TEST_F(test_client_lifecycle, request_reply_no_sub) {
    start_apps([this] { answer_requests_with({0x2, 0x3}); });

    client_->request_service(service_instance_);

    // wait for availability, before sending the request
    // otherwise no guarantee that it is sent out
    EXPECT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    client_->send_request(request_);

    ASSERT_TRUE(server_->message_record_.wait_for_last(expected_request_));
    EXPECT_TRUE(client_->message_record_.wait_for_last(expected_reply_));
}

TEST_F(test_client_lifecycle, request_reply_with_sub) {
    start_apps([this] { answer_requests_with({0x2, 0x3}); });

    // NOTE: subscription acknowledge happens after service availability, which is why this works!
    ASSERT_TRUE(subscribe_to_event());

    client_->send_request(request_);

    ASSERT_TRUE(server_->message_record_.wait_for_last(expected_request_));
    EXPECT_TRUE(client_->message_record_.wait_for_last(expected_reply_));
}

TEST_F(test_client_lifecycle, request_reply_routingd) {
    /// another boring request-reply, but this time the server is routingd

    start_router();
    start_client_app();
    // no server! router will be server

    // routingd answers requests..
    std::vector<uint8_t> payload{0x2, 0x3};
    routingmanagerd_->answer_request(request_, [payload] { return payload; });
    expected_reply_.payload_ = payload;
    // ..and offers the service
    routingmanagerd_->offer(service_instance_);

    client_->request_service(service_instance_);

    EXPECT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    client_->send_request(request_);

    ASSERT_TRUE(routingmanagerd_->message_record_.wait_for_last(expected_request_));
    EXPECT_TRUE(client_->message_record_.wait_for_last(expected_reply_));
}

TEST_F(test_client_lifecycle, restarted_client_uses_new_session_ids_for_requests_pending_on_the_server) {
    /// 1) the client sends a request, but the server is slow to answer
    /// 2) the client restarts (same client id) and sends the same request again
    /// 3) the server answers both
    /// the client must be able to tell the stale response from the fresh one, which requires that the
    /// two incarnations do not use the same session id.
    ///
    /// Note: requests go directly from the client to the server, so it is the router handing out a
    /// new starting session on re-registration (and not it observing the traffic) that is exercised.

    struct gate {
        std::promise<void> release_;
        std::shared_future<void> released_{release_.get_future().share()};
        std::atomic<int> calls_{0};
    };
    auto const slow_server = std::make_shared<gate>();

    start_apps([this, slow_server] {
        server_->answer_request(request_, [slow_server]() -> std::vector<unsigned char> {
            if (slow_server->calls_++ == 0) {
                // Bounded, so an early assertion failure in the test cannot leave this dispatcher blocked forever.
                slow_server->released_.wait_for(common::scaled_timeout(std::chrono::seconds(5)));
                return {0x1};
            }
            return {0x2};
        });
    });
    client_->request_service(service_instance_);
    ASSERT_TRUE(await_service());

    TEST_LOG << "[step] first incarnation sends a request the server does not answer yet";
    client_->send_request(request_);
    ASSERT_TRUE(server_->message_record_.wait_for_any(message_checker{client_session{0x3490, 1}, service_instance_, method_,
                                                                      vsomeip::message_type_e::MT_REQUEST, std::vector<unsigned char>{}}));

    TEST_LOG << "[step] restarting the client";
    stop_client(client_name_);
    create_app(client_name_);
    start_client_app();
    client_->request_service(service_instance_);
    ASSERT_TRUE(await_service());

    TEST_LOG << "[step] second incarnation sends the same request";
    client_->send_request(request_);
    ASSERT_TRUE(await_connection(client_name_, server_name_));
    ASSERT_TRUE(wait_for_command(client_name_, server_name_, protocol::id_e::SEND_ID, socket_role::server));

    TEST_LOG << "[step] server answers both requests";
    slow_server->release_.set_value();

    // Sessions of the messages of the given type, which were exchanged with the restarted client.
    auto const sessions_of = [this](std::vector<message> const& _messages, vsomeip::message_type_e _type) {
        std::set<vsomeip::session_t> sessions;
        for (auto const& m : _messages) {
            if (m.client_session_.client_ == 0x3490 && m.service_instance_ == service_instance_ && m.method_ == method_
                && m.message_type_ == _type) {
                sessions.insert(m.client_session_.session_);
            }
        }
        return sessions;
    };

    EXPECT_TRUE(server_->message_record_.wait_for_any([&](std::vector<message> const& _m) {
        return sessions_of(_m, vsomeip::message_type_e::MT_REQUEST).size() == 2;
    })) << "both incarnations used the same session id for their request";
    EXPECT_TRUE(client_->message_record_.wait_for_any([&](std::vector<message> const& _m) {
        return sessions_of(_m, vsomeip::message_type_e::MT_RESPONSE).size() == 2;
    })) << "the client cannot tell the stale response from the fresh one";
}

TEST_F(test_client_lifecycle, the_server_sends_subscribe_ack_when_the_routing_info_is_late) {
    start_apps();
    send_field_message();

    // ensure that the routing info is not received by the server before the subscription
    ASSERT_TRUE(delay_message_processing(server_name_, routingmanager_name_, true));
    client_->request_service(service_instance_);
    client_->subscribe_field(offered_field_);

    // TODO what could we await here?
    std::this_thread::sleep_for(std::chrono::seconds(1));
    ASSERT_TRUE(delay_message_processing(server_name_, routingmanager_name_, false));

    ASSERT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));

    EXPECT_TRUE(client_->message_record_.wait_for_last(first_expected_field_message_));
}

TEST_F(test_client_lifecycle, switch_client_id) {

    // This test ensures that when a service is offered by an app that
    // switched its client id, the applications subscribed to it
    // are able to receive notifications for it after the client id switch
    // 1. Service is offered
    // 2. Client requests service
    // 3. Service is stopped
    // 4. A new application is started claiming the former client id of service app
    // 5. The previous service is started again with a new client id
    // 6. Ensure that the client is still able to receive notifications

    // Use specific configuration where apps don't have fixed client id
    use_configuration("switch_client_id.json");

    // 1.
    start_apps();
    auto old_server_client_id = server_->get_client();

    // 2.
    ASSERT_TRUE(subscribe_to_event());
    send_first_message();
    ASSERT_TRUE(client_->message_record_.wait_for_last(first_expected_message_));

    // 3.
    stop_client(server_name_);
    client_->subscription_record_.clear();
    while (utility::get_used_client_ids("vsomeip").size() > 2) {
        std::this_thread::sleep_for(std::chrono::microseconds(10));
    } // only continue after old server client id is free

    // 4.
    auto new_app_name = "new_application";
    create_app(new_app_name);
    auto new_app = start_client(new_app_name);
    ASSERT_NE(new_app, nullptr);
    ASSERT_TRUE(new_app->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // 5.
    create_app(server_name_);
    start_server();
    auto new_server_client_id = server_->get_client();
    // Verify that server client id has switched
    ASSERT_NE(old_server_client_id, new_server_client_id);

    // 6.
    ASSERT_TRUE(subscribe_to_event());
    send_first_message();
    ASSERT_TRUE(client_->message_record_.wait_for_last(first_expected_message_));
}

TEST_F(test_client_lifecycle, server_suback_after_sub_insert) {
    /// check whether server sends SUBSCRIPTION ACK after it has inserted the subscription
    /// by forcing the server to send a notification after client receives SUBSCRIPTION ACK
    /// (this of course only makes for an event; a field has an initial notification)


    start_apps();

    // wait for client to receive SUBSCRIPTION_ACK
    ASSERT_TRUE(subscribe_to_event());

    // server sends notification
    send_first_message();

    // ... check that client has received it
    ASSERT_TRUE(client_->message_record_.wait_for_last(first_expected_message_));
}

TEST_F(test_client_lifecycle, missing_initial_events) {
    /**
     * Regression test for the following scenario:
     * 0. router starts
     * 1. server starts
     * 2. server can not bind to port to connect to router
     * 3. server offers field
     * 4. server sets initial value
     * 5. client connects to router
     * 6. client requests the service
     * 7. client subscribes
     * 8. server can connect to router
     * 9. server receives subscription
     * 10. client receives confirmation
     * 11. sometimes the initial field is missing
     **/
    start_router();
    // 2.
    fail_on_bind(server_name_, true);
    // 1.
    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    // ASSERT_TRUE(await_connectable(server_name_)); wouldn't work as the server is only started after client received a client_id
    // TODO at this point in time application::start() is called on a background thread and the server has tried to claim some port.
    // But it can happen that this port is not free, while we continue with the "sending" of the field.
    // Only after some port is claimed will the unguarded sec_client be set for the "send" preparation,
    // while the send preparation already requires the sec_client. This is a race condition
    // within the vsomeip application (to not protect against such a send preparation while not being set up properly yet),
    // but not the focuse of this tests
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // 3.
    server_->offer_event(offered_event_.si_, offered_event_.to_event_spec());
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->offer(service_instance_);
    // 4.
    send_field_message();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // 5.
    client_ = start_client(client_name_);
    ASSERT_NE(client_, nullptr);
    ASSERT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    // 6. + 7.
    client_->request_service(service_instance_);
    client_->subscribe_field(offered_field_);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    // 8.
    fail_on_bind(server_name_, false);
    ASSERT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));

    EXPECT_TRUE(client_->message_record_.wait_for_last(first_expected_field_message_));
}

TEST_F(test_client_lifecycle, service_is_unavailable_after_clean_up_race) {
    /**
     * Regression test for the following scenario:
     * 0. router, server and client are started, client is only interested in the availability of the service
     * 1. the server is terminated
     * 2. the client handles the connection breakdown first
     *    2.a the client receives unavailable due to server's broken connection
     *    2.b the client sent a request for the service to the router
     * 3. the router receives the request of the client (2.b)
     * 4. the client receives the former routing info
     * 5. the client receives on_available
     * 6. the client can not connect to the server
     * 5. the router works on the deregistration of the server
     * 6. the server is restarted
     * 7. the router distributes the new routing_info
     * 8. the client receives on_available
     *
     * The problem is that the 8. "on_available" never reaches the application.
     * While this does not matter as subscriptions etc. are managed, it does
     * matter for requests.
     * Because at the moment the only signal a client application would receive,
     * would be an remote_error when the common api layer decides that the
     * request took too long.
     **/
    start_apps();
    request_service();
    ASSERT_TRUE(await_service());

    TEST_LOG << "[step] Stop Server";
    stop_client(server_name_);
    client_->availability_record_.clear();

    TEST_LOG << "[step] Restarting the Server";
    create_app(server_name_);
    start_server();
    EXPECT_TRUE(await_service());
}

/**
 * Ensures a service provider responds with a NACK when a subscription is sent by an already connected client
 * to a service it does not offer.
 */
TEST_F(test_client_lifecycle, test_subscription_for_ghost_service) {
    start_apps();
    ASSERT_TRUE(subscribe_to_event());
    auto subscription_payload = construct_basic_raw_command(protocol::id_e::SUBSCRIBE_ID, // command
                                                            static_cast<uint16_t>(0), // version
                                                            static_cast<client_t>(0x3490), // client id
                                                            static_cast<uint32_t>(11), // size
                                                            static_cast<service_t>(0xAAAA), // service
                                                            static_cast<instance_t>(0x00), // instance
                                                            static_cast<eventgroup_t>(0x00), // event group
                                                            static_cast<major_version_t>(0x00), // major
                                                            static_cast<event_t>(0x00), // event
                                                            static_cast<uint16_t>(0) // pending id
    );
    inject_command_tcp(client_name_, server_name_, subscription_payload);
    ASSERT_TRUE(wait_for_command(client_name_, server_name_, protocol::id_e::SUBSCRIBE_NACK_ID, socket_role::client));
}

TEST_F(test_client_lifecycle, test_partial_read_leads_to_connection_drop) {
    start_apps();
    ASSERT_TRUE(subscribe_to_event());

    // Watch before injecting: the consumer reconnects within ~1ms of the drop, so a level-based
    // check can miss it. The watch latches the drop regardless of reconnect timing.
    auto drop_watch = watch_connection_drop(client_name_, server_name_);

    auto subscription_payload = construct_basic_raw_command(protocol::id_e::SUBSCRIBE_ID, // command
                                                            static_cast<uint16_t>(0), // version
                                                            static_cast<client_t>(0x3490), // client id
                                                            static_cast<uint32_t>(20), // size
                                                            static_cast<service_t>(0xAAAA), // service
                                                            static_cast<instance_t>(0x00)
                                                            // to not finish the message
    );
    inject_command_tcp(client_name_, server_name_, subscription_payload);
    EXPECT_TRUE(drop_watch.wait()) << "connection drop was not detected";
}

TEST_F(test_client_lifecycle, availability_callback_is_only_called_once_on_stop) {
    /**
     * Regression test for the following scenario:
     * 0. router, server and client are started
     * 1. client subscribes the service
     * 2. stop the server
     * 3. verify that the client only received 1 ON_AVAILABLE and 1 ON_UNAVAILABLE
     **/

    std::vector<service_availability> expected_availabilities = {service_availability::available(service_instance_),
                                                                 service_availability::unavailable(service_instance_)};

    std::vector<service_availability> unexpected_availabilities = {service_availability::available(service_instance_),
                                                                   service_availability::unavailable(service_instance_),
                                                                   service_availability::available(service_instance_)};

    start_apps();
    ASSERT_TRUE(subscribe_to_field());

    stop_client(server_name_);

    // Wait for some time to ensure that the availabilities are not checked too early
    ASSERT_FALSE(client_->availability_record_.wait_for(
            [&unexpected_availabilities](const auto& record) { return record == unexpected_availabilities; },
            std::chrono::milliseconds(300)))
            << client_->availability_record_;

    ASSERT_TRUE(client_->availability_record_.wait_for([&expected_availabilities](const auto& record) {
        return record == expected_availabilities;
    })) << client_->availability_record_;
}

TEST_F(test_client_lifecycle, bool_availability_handler_reports_available_and_unavailable) {
    /**
     * Covers the bool availability_handler_t overload (and its enum->bool adapter):
     * AS_AVAILABLE maps to true, everything else to false.
     **/
    start_apps();
    client_->register_availability_bool_handler(service_instance_);
    request_service();

    EXPECT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{service_instance_, true}))
            << client_->bool_availability_record_;

    stop_offer();
    EXPECT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{service_instance_, false}))
            << client_->bool_availability_record_;
}

TEST_F(test_client_lifecycle, both_availability_handlers_fire_consistently) {
    /**
     * The bool handler (specific service) and the default enum handler (ANY/ANY) coexist:
     * both fire and stay in sync across an available/unavailable cycle.
     **/
    start_apps();
    client_->register_availability_bool_handler(service_instance_);
    request_service();

    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << client_->availability_record_;
    ASSERT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{service_instance_, true}))
            << client_->bool_availability_record_;

    stop_offer();

    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)))
            << client_->availability_record_;
    ASSERT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{service_instance_, false}))
            << client_->bool_availability_record_;
}

TEST_F(test_client_lifecycle, release_then_offer_blocks_request_available) {
    /*
     * Client requests an unoffered service, and releases it at the same time that it is being offered
     * The client should not receive an AVAILABLE for the released service
     */
    start_router();
    start_client_app();
    request_service();
    auto _server = start_client(server_name_);
    ASSERT_TRUE(_server->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, true, socket_role::client));

    client_->release_service(service_instance_);

    ASSERT_TRUE(wait_for_command(client_name_, routingmanager_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));
    _server->offer(service_instance_);

    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, false, socket_role::client));

    // Verify client did not receive ROUTING_INFO (with RIE_ADD_SERVICE_INSTANCE) for released service
    ASSERT_FALSE(wait_for_command(client_name_, routingmanager_name_, protocol::id_e::ROUTING_INFO_ID, socket_role::client,
                                  std::chrono::milliseconds(200)))
            << "Should not receive ROUTING_INFO for released service";

    // The availability record stays empty: the released service never became available to the client.
    EXPECT_TRUE(client_->availability_record_.equals({})) << client_->availability_record_;
}

TEST_F(test_client_lifecycle, reoffer_after_stop_fires_available) {
    /**
     * Dedup guard test: full offer → stop_offer → re-offer cycle.
     * The shadow transitions AS_UNKNOWN → AS_AVAILABLE → AS_UNAVAILABLE → AS_AVAILABLE.
     * Each step satisfies shadow != state so each handler fires exactly once.
     * Expected sequence: [AVAILABLE, UNAVAILABLE, AVAILABLE] — no entry omitted, no duplicates.
     **/
    std::vector<service_availability> expected_availabilities = {
            service_availability::available(service_instance_),
            service_availability::unavailable(service_instance_),
            service_availability::available(service_instance_),
    };

    start_apps();
    request_service();
    ASSERT_TRUE(await_service());

    stop_offer();
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)));

    server_->offer(service_instance_);

    ASSERT_TRUE(client_->availability_record_.wait_for([&expected_availabilities](const auto& record) {
        return record == expected_availabilities;
    })) << client_->availability_record_;
}

TEST_F(test_client_lifecycle, reoffer_after_stop_offer_with_mismatched_minor_is_accepted) {
    /**
     * 1. offer service with specified minor 5
     * 2. stop_offer service with DEFAULT_MINOR (stop_offer_service() defaults to), ie. != 5.
     *    This *must not* result in a stale entry in the router
     * 3. re-offer service with minor 5 is accepted and triggers an availability callback
     * A handler registered for minor 5 must see every transition, too (it is only called for
     * routing info carrying a minor >= 5).
     **/
    service_instance const offered{.service_ = 0x3346, .instance_ = 0x1, .major_ = 1, .minor_ = 5};
    service_instance const mismatched_minor{.service_ = 0x3346, .instance_ = 0x1, .major_ = 1, .minor_ = vsomeip::DEFAULT_MINOR};
    std::vector<service_availability> const expected_availabilities = {
            service_availability::available(offered),
            service_availability::unavailable(offered),
            service_availability::available(offered),
            service_availability::unavailable(offered),
    };

    start_apps();
    client_->register_availability_bool_handler(offered);
    client_->request_service(offered);
    server_->offer(offered);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(offered))) << client_->availability_record_;
    ASSERT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{offered, true})) << client_->bool_availability_record_;

    server_->stop_offer(mismatched_minor);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(offered))) << client_->availability_record_;
    ASSERT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{offered, false})) << client_->bool_availability_record_;

    server_->offer(offered);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(offered))) << client_->availability_record_;
    ASSERT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{offered, true})) << client_->bool_availability_record_;

    server_->stop_offer(offered);
    EXPECT_TRUE(client_->availability_record_.wait_for([&expected_availabilities](const auto& record) {
        return record == expected_availabilities;
    })) << client_->availability_record_;
    EXPECT_TRUE(client_->bool_availability_record_.wait_for_last(service_state{offered, false})) << client_->bool_availability_record_;
}

TEST_F(test_client_lifecycle, service_re_request_does_not_block_new_request) {
    /**
     * 0. router, server and client are started
     * 1. start a new server that will offer a different service
     * 2. delay message processing on one of the servers to simulate it being offline
     * 3. client re-requests original service and requests new service
     * 4. verify that the client received the availability only for the new requested service
     **/

    start_apps();
    request_service();
    ASSERT_TRUE(await_service());

    create_app(server_name_two_);
    auto* another_server = start_client(server_name_two_);
    another_server->offer(service_instance_two_);

    // Delay processing of messages from daemon->server to simulate a situation where one of the servers is offline
    ASSERT_TRUE(delay_message_processing(server_name_, routingmanager_name_, true, socket_role::server));

    client_->request_service(service_instance_);
    client_->request_service(service_instance_two_);

    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)));

    ASSERT_TRUE(delay_message_processing(server_name_, routingmanager_name_, false, socket_role::server));
}

TEST_F(test_client_lifecycle, subscribe_before_event_offering) {
    /**
     * 0. start router and client
     * 1. client requests service and subscribes to field and event
     * 2. start server and offer service
     * 3. ensure server received the subscription and sent initial event
     * 4. only after, offer and send field
     * 5. ensure client receives field message
     */

    start_router();
    start_client_app();

    // first subscribe to the field that will be offered late
    client_->request_service(service_instance_);
    client_->subscribe_field(offered_field_);
    client_->subscribe_field(offered_event_);

    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    server_->offer(service_instance_);
    // ensure server received the subscription of the first event
    ASSERT_TRUE(client_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(offered_field_)));
    // and tried to send the initial event out already
    ASSERT_TRUE(client_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(offered_event_)));

    // only now offer the field
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    send_field_message();
    EXPECT_TRUE(client_->message_record_.wait_for(field_checker_)) << client_->message_record_;
}

TEST_F(test_client_lifecycle, self_subscribe) {
    /**
     * 0. start router and server
     * 1. server offers and requests service and subscribes to field and event
     * 2. ensure server received the subscription and sent initial event
     */

    start_router();
    start_server();

    server_->request_service(service_instance_);
    server_->subscribe_field(offered_field_);
    server_->subscribe_field(offered_event_);

    ASSERT_TRUE(server_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(offered_field_)));
    ASSERT_TRUE(server_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(offered_event_)));

    send_field_message();
    send_first_message();
    EXPECT_TRUE(server_->message_record_.wait_for(field_checker_)) << server_->message_record_;
    EXPECT_TRUE(server_->message_record_.wait_for(event_checker_)) << server_->message_record_;
}

TEST_F(test_client_lifecycle, late_self_subscribe) {
    start_router();
    start_server();

    send_field_message();

    server_->request_service(service_instance_);
    server_->subscribe_field(offered_field_);

    ASSERT_TRUE(server_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(offered_field_)));
    EXPECT_TRUE(server_->message_record_.wait_for(field_checker_)) << server_->message_record_;
}

TEST_F(test_client_lifecycle, empty_field_is_received) {
    start_apps();

    ASSERT_TRUE(subscribe_to_field());

    message_checker checker{std::nullopt, service_instance_, offered_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                            std::vector<unsigned char>{}};
    ASSERT_FALSE(client_->message_record_.wait_for(checker, std::chrono::milliseconds(200))) << client_->message_record_;
    // Send empty field, should be received even if the value is the same as before (default payload) as event is still not set.
    server_->send_event(offered_field_, {});
    EXPECT_TRUE(client_->message_record_.wait_for(checker)) << client_->message_record_;
    client_->message_record_.clear();
    // Try to resend empty field, should fail due to caching, as the value is the same as before and event is already set.
    server_->send_event(offered_field_, {});
    EXPECT_FALSE(client_->message_record_.wait_for(checker, std::chrono::milliseconds(200))) << client_->message_record_;
}

TEST_F(test_client_lifecycle, request_release_request_forwards_available) {
    start_apps();
    client_->request_service(service_instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    ASSERT_TRUE(client_->availability_record_.equals({service_availability::available(service_instance_)}));
    client_->release_service(service_instance_);
    ASSERT_TRUE(client_->availability_record_.equals({service_availability::available(service_instance_)}));
    client_->request_service(service_instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_count(service_availability::available(service_instance_), 2));
    EXPECT_TRUE(client_->availability_record_.equals(
            {service_availability::available(service_instance_), service_availability::available(service_instance_)}));
}

TEST_F(test_client_lifecycle, release_before_rie_add_still_ends_available) {
    start_apps();

    // Hold back messages FROM router TO client so that release_service() runs while available_services_ is still empty.
    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, true, socket_role::client));

    // Rapid sequence: request → release → re-request
    request_service();
    client_->release_service(service_instance_);
    client_->request_service(service_instance_);

    // While messages are held, nothing has reached the client yet.
    ASSERT_TRUE(client_->availability_record_.equals({})) << client_->availability_record_;

    // Release the held messages
    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, false, socket_role::client));

    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    EXPECT_TRUE(client_->availability_record_.equals({service_availability::available(service_instance_)}))
            << client_->availability_record_;
}

TEST_F(test_client_lifecycle, release_and_rerequest_one_service_among_many_ends_all_available) {
    /**
     * Multi-service analogue of release_before_rie_add_still_ends_available:
     * three services are requested by the same client while router->client
     * messages are held. Only the middle one is released then
     * re-requested; the other two are steady bystanders.
     */
    service_instance const service_instance_three_{.service_ = 0x3346, .instance_ = 0x1, .major_ = 1, .minor_ = 0};

    start_apps();
    server_->offer(service_instance_two_);
    server_->offer(service_instance_three_);

    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, true, socket_role::client));

    client_->request_service(service_instance_);
    client_->request_service(service_instance_two_);
    client_->request_service(service_instance_three_);
    client_->release_service(service_instance_two_);
    client_->request_service(service_instance_two_);

    ASSERT_TRUE(client_->availability_record_.equals({})) << client_->availability_record_;

    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, false, socket_role::client));

    // Every requested service ends AVAILABLE...
    ASSERT_TRUE(client_->availability_record_.wait_for_count(service_availability::available(service_instance_), 1));
    ASSERT_TRUE(client_->availability_record_.wait_for_count(service_availability::available(service_instance_two_), 1));
    ASSERT_TRUE(client_->availability_record_.wait_for_count(service_availability::available(service_instance_three_), 1));
    // ...each exactly once: the stale RIE_ADD from the released request of service_instance_two_ must
    // not produce a duplicate AVAILABLE(service_instance_two_).
    EXPECT_FALSE(client_->availability_record_.wait_for_count(service_availability::available(service_instance_two_), 2,
                                                              std::chrono::milliseconds(200)))
            << client_->availability_record_;
}

TEST_F(test_client_lifecycle, release_one_service_blocks_only_its_availability) {
    /**
     * Multi-service analogue of release_then_offer_blocks_request_available:
     * the client requests two services and releases one of them before the
     * server offers, ensuring the release reaches the router first so no
     * RIE_ADD is ever generated for it.
     */

    start_router();
    start_client_app();

    server_ = start_client(server_name_);
    ASSERT_NE(server_, nullptr);
    ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    client_->request_service(service_instance_);
    client_->request_service(service_instance_two_);

    // Release A and make sure the router processed the release before A is offered.
    client_->release_service(service_instance_);
    ASSERT_TRUE(wait_for_command(client_name_, routingmanager_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));

    server_->offer(service_instance_);
    server_->offer(service_instance_two_);

    // The still-requested sibling becomes available...
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)));
    // ...and the released service never does.
    EXPECT_FALSE(client_->availability_record_.wait_for_any(service_availability::available(service_instance_),
                                                            common::scaled_timeout(std::chrono::milliseconds(300))))
            << client_->availability_record_;
    EXPECT_TRUE(client_->availability_record_.equals({service_availability::available(service_instance_two_)}))
            << client_->availability_record_;
}

TEST_F(test_client_lifecycle, rerequest_one_service_does_not_disturb_sibling) {
    /**
     * request_release_request_forwards_available, but with a sibling service:
     * two services are available to the same client, only one is released then re-requested
     */

    start_apps();
    server_->offer(service_instance_two_);

    client_->request_service(service_instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    client_->request_service(service_instance_two_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)));

    client_->availability_record_.clear();

    client_->release_service(service_instance_);
    client_->request_service(service_instance_);

    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));

    // We expect to only see service_instance_ available because the availability_record_ was cleared before
    EXPECT_TRUE(client_->availability_record_.equals({service_availability::available(service_instance_)}))
            << client_->availability_record_;
}

TEST_F(test_client_lifecycle, release_of_concrete_instance_does_not_block_wildcard_watcher) {
    /**
     * This mirrors the CommonAPI "managed interfaces" pattern, where a
     * ProxyManager requests a service with ANY_INSTANCE to track every matching instance while
     * a separately built proxy concretely requests one specific instance and is released once
     * it's no longer needed - independently of the ProxyManager's ongoing interest.
     **/
    start_apps();

    service_instance const wildcard_instance{service_instance_.service_, vsomeip::ANY_INSTANCE};
    client_->request_service(wildcard_instance);
    client_->request_service(service_instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    ASSERT_TRUE(client_->availability_record_.equals({service_availability::available(service_instance_)}))
            << client_->availability_record_;

    client_->release_service(service_instance_);
    server_->stop_offer(service_instance_);

    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)));
    EXPECT_TRUE(client_->availability_record_.equals(
            {service_availability::available(service_instance_), service_availability::unavailable(service_instance_)}))
            << client_->availability_record_;
}

TEST_F(test_restart_clients, test_assignment_timeout_recover) {
    start_router();

    // avoid processing any message from the router to the client (via either connection)
    ASSERT_FALSE(delay_message_processing(client_name_, routingmanager_name_, true, socket_role::server));

    client_ = start_client(client_name_);
    ASSERT_NE(client_, nullptr);

    // At this point in time, the client should not be able to register due to assignment timeout
    ASSERT_FALSE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED, std::chrono::seconds(4)));

    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, false, socket_role::server));
    EXPECT_TRUE(client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
}

TEST_F(test_restart_clients, test_restart_client_one_and_two_in_reverse_order) {
    start_router();
    start_server();
    {
        create_app(client_one_);
        create_app(client_two_);

        auto* one = start_client(client_one_);
        ASSERT_TRUE(one->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        ASSERT_TRUE(subscribe(one));
        auto* two = start_client(client_two_);
        ASSERT_TRUE(two->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    }

    // Hold back the routing info update from client_one for the server (including the remove_client
    // command)
    ASSERT_TRUE(delay_message_processing(server_name_, routingmanager_name_, true, socket_role::server));
    TEST_LOG << "[step] stopping the apps";
    stop_client(client_one_);
    stop_client(client_two_);
    TEST_LOG << "[step] restarting the apps";
    {
        create_app(client_one_);
        create_app(client_two_);

        auto* two = start_client(client_two_);
        ASSERT_TRUE(two->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        auto* one = start_client(client_one_);
        ASSERT_TRUE(one->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        one->request_service(service_instance_);
        one->subscribe_field(offered_field_);
        ASSERT_TRUE(await_connection(client_one_, server_name_));
        ASSERT_TRUE(wait_for_command(client_one_, server_name_, protocol::id_e::SUBSCRIBE_ID, socket_role::server));

        TEST_LOG << "[step] forward routing info";
        // ensure server receives updated routing info
        ASSERT_TRUE(delay_message_processing(server_name_, routingmanager_name_, false, socket_role::server));
        // now the new event should be send
        EXPECT_TRUE(one->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));
    }
}

TEST_F(test_restart_clients, test_restart_client_in_loop) {
    /// sanity test
    /// keep registering and unregistering the same client, over-and-over-and-over-again
    /// shows issues with 7c8d356f2

    start_router();
    start_server();

    for (size_t i = 0; i < 5; ++i) {
        create_app(client_one_);
        auto* one = start_client(client_one_);
        ASSERT_TRUE(one->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        TEST_LOG << "[step] stopping the app";
        stop_client(client_one_);
    }
}

TEST_F(test_restart_clients, test_restart_service_availability) {
    /// another sanity test
    /// keep registering and unregistering the same client (which has a fixed client-id),
    ///  and verify whether it always sees a wanted service available

    start_router();
    start_server();

    for (size_t i = 0; i < 10; ++i) {
        create_app(client_one_);
        auto* one = start_client(client_one_);
        one->request_service(service_instance_);

        ASSERT_TRUE(one->availability_record_.wait_for_last(service_availability::available(service_instance_)));

        TEST_LOG << "[step] stopping the app";
        stop_client(client_one_);
    }
}

/**
 * Test blocking vsomeip messages.
 */
TEST_F(test_restart_clients, block_registration_process) {
    start_router();

    std::future<protocol::id_e> fut = drop_command_once(client_one_, routingmanager_name_, protocol::id_e::ASSIGN_CLIENT_ID);

    // start a client
    create_app(client_one_);
    auto* one = start_client(client_one_);
    ASSERT_TRUE(await_connection(client_one_, routingmanager_name_));

    ASSERT_FALSE(one->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED, std::chrono::seconds(1)));

    // sanity check that the right message was dropped
    ASSERT_TRUE(fut.wait_for(common::scaled_timeout(std::chrono::seconds(5))) == std::future_status::ready);
    ASSERT_EQ(fut.get(), protocol::id_e::ASSIGN_CLIENT_ID);

    // and that application eventually registers
    EXPECT_TRUE(one->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
}

TEST_F(test_restart_clients, second_client_unaffected_by_first_release) {
    /**
     * Regression test: remove_client_request() must only affect the releasing client.
     * Setup: two clients both requesting the same service.
     * Action: client A releases and re-requests.
     * Expected: client B's availability_record_ gets no new entries; client A gets available again.
     **/
    start_router();
    start_server();

    create_app(client_one_);
    create_app(client_two_);

    auto* client_a = start_client(client_one_);
    ASSERT_TRUE(client_a->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    auto* client_b = start_client(client_two_);
    ASSERT_TRUE(client_b->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // Both clients request the service
    client_a->request_service(service_instance_);
    ASSERT_TRUE(client_a->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    ASSERT_TRUE(client_a->availability_record_.equals({service_availability::available(service_instance_)}))
            << "Client A: " << client_a->availability_record_;

    client_b->request_service(service_instance_);
    ASSERT_TRUE(client_b->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    ASSERT_TRUE(client_b->availability_record_.equals({service_availability::available(service_instance_)}))
            << "Client B: " << client_b->availability_record_;

    // Client A releases and re-requests
    client_a->release_service(service_instance_);
    client_a->request_service(service_instance_);

    // Client A should see available again
    ASSERT_TRUE(client_a->availability_record_.wait_for_count(service_availability::available(service_instance_), 2));
    EXPECT_TRUE(client_a->availability_record_.equals(
            {service_availability::available(service_instance_), service_availability::available(service_instance_)}))
            << "Client A: " << client_a->availability_record_;

    // Client B should see NO new entries
    EXPECT_TRUE(client_b->availability_record_.equals({service_availability::available(service_instance_)}))
            << "Client B should not be notified: " << client_b->availability_record_;
}

/**
 * Test concurrent registration: deregister from first instance is in queue when
 * register from second instance arrives.
 *
 * Scenario:
 * 1. Start router
 * 2. Start first instance, wait for registration
 * 3. First instance offers and requests service
 * 4. Delay deregister processing to simulate queue buildup
 * 5. Stop first instance (deregister queued)
 * 6. Immediately start second instance (register queued after deregister)
 * 7. Process all queued commands
 * 8. Verify second instance can offer/request and communicate
 */
TEST_F(test_concurrent_registration, deregister_register_queue_ordering) {
    // 1. Start the routing manager
    start_router();

    // 2. Start first instance
    create_app(app_name_);
    auto* first_instance = start_client(app_name_);
    ASSERT_NE(first_instance, nullptr);
    ASSERT_TRUE(first_instance->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // 3. First instance offers and requests service
    first_instance->offer(service_);
    first_instance->request_service(service_);
    ASSERT_TRUE(first_instance->availability_record_.wait_for_last(service_availability::available(service_)));

    // 4. Hold back the deregister processing in the routing manager
    // This ensures the deregister command stays in the queue
    ASSERT_TRUE(delay_message_processing(app_name_, routingmanager_name_, true));

    // 5. Stop first instance - this queues the DEREGISTER_APPLICATION command
    TEST_LOG << "[step] Stopping first instance (deregister will be queued)";
    stop_client(app_name_);

    // 6. Immediately start second instance - this queues REGISTER_APPLICATION after DEREGISTER
    TEST_LOG << "[step] Starting second instance (register queued after deregister)";
    create_app(app_name_);
    auto* second_instance = start_client(app_name_);
    ASSERT_NE(second_instance, nullptr);

    // Wait for the second instance's socket to be established before releasing the delay.
    // (start_client only waits for io_context assignment, not for the TCP connection)
    ASSERT_TRUE(await_connection(app_name_, routingmanager_name_));

    // Allow the routing manager to process queued messages (DEREGISTER then REGISTER)
    ASSERT_TRUE(delay_message_processing(app_name_, routingmanager_name_, false));

    // 7. Second instance should register successfully (new connection has no delay)
    ASSERT_TRUE(second_instance->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // Second instance offers and requests the service
    second_instance->offer(service_);
    second_instance->request_service(service_);
    EXPECT_TRUE(second_instance->availability_record_.wait_for_last(service_availability::available(service_)));
}

/**
 * Test concurrent registration with a client verifying service reachability.
 *
 * Scenario similar to above but with an additional client that
 * verifies the service offered by the second instance is reachable.
 */
TEST_F(test_concurrent_registration, deregister_register_service_reachable_by_client) {
    // Start router
    start_router();

    // Create and start a client that will request the service
    std::string const client_name{"client"};
    create_app(client_name);
    auto* client = start_client(client_name);
    ASSERT_NE(client, nullptr);
    ASSERT_TRUE(client->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // Client requests the service
    client->request_service(service_);

    // Start first instance that offers the service
    create_app(app_name_);
    auto* first_instance = start_client(app_name_);
    ASSERT_NE(first_instance, nullptr);
    ASSERT_TRUE(first_instance->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // First instance offers service
    std::vector<uint8_t> payload_v1{0x01, 0x02};
    first_instance->answer_request(req_, [payload_v1] { return payload_v1; });
    first_instance->offer(service_);

    // Wait for client to see the service available
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(service_)));

    // Client sends request and verifies the reply from the first instance
    client->send_request(req_);
    ASSERT_TRUE(client->wait_for_messages({payload_v1}));

    client->availability_record_.clear();
    client->message_record_.clear();

    // Hold back deregister processing
    ASSERT_TRUE(delay_message_processing(app_name_, routingmanager_name_, true));

    // Stop first instance
    TEST_LOG << "[step] Stopping first instance";
    stop_client(app_name_);

    // Immediately start second instance
    TEST_LOG << "[step] Starting second instance";
    create_app(app_name_);
    auto* second_instance = start_client(app_name_);
    ASSERT_NE(second_instance, nullptr);

    // Wait for the second instance's socket to be established before releasing the delay.
    ASSERT_TRUE(await_connection(app_name_, routingmanager_name_));

    // Allow the routing manager to process queued messages (DEREGISTER then REGISTER)
    ASSERT_TRUE(delay_message_processing(app_name_, routingmanager_name_, false));

    // Second instance should register (new connection has no delay)
    ASSERT_TRUE(second_instance->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // Second instance offers service with different payload
    std::vector<uint8_t> payload_v2{0x03, 0x04};
    second_instance->answer_request(req_, [payload_v2] { return payload_v2; });
    second_instance->offer(service_);

    // Client should see service available again (after potential unavailable)
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(service_)));

    // Verify the second instance is actually serving by checking the v2 payload
    client->send_request(req_);
    EXPECT_TRUE(client->wait_for_messages({payload_v2}));
}

/**
 * Smoke test: repeated start/stop of the same application name.
 */
TEST_F(test_concurrent_registration, repeated_start_stop) {
    start_router();

    for (size_t iteration = 0; iteration < 10; ++iteration) {
        TEST_LOG << "[iteration] " << iteration;

        // Start instance
        create_app(app_name_);
        auto* instance = start_client(app_name_);
        ASSERT_NE(instance, nullptr);
        ASSERT_TRUE(instance->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        // Offer and request service
        instance->offer(service_);
        instance->request_service(service_);
        ASSERT_TRUE(instance->availability_record_.wait_for_last(service_availability::available(service_)));

        // Stop instance
        stop_client(app_name_);
    }
    stop_client(routingmanager_name_);
}

/**
 * Concurrent registration with deregister/register queuing on alternating iterations.
 */
TEST_F(test_concurrent_registration, repeated_concurrent_registration_with_queuing) {
    start_router();

    for (size_t iteration = 0; iteration < 5; ++iteration) {
        TEST_LOG << "[iteration] " << iteration;

        // Start instance
        create_app(app_name_);
        auto* instance = start_client(app_name_);
        ASSERT_NE(instance, nullptr);
        ASSERT_TRUE(instance->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        // Offer and request service
        instance->offer(service_);
        instance->request_service(service_);
        ASSERT_TRUE(instance->availability_record_.wait_for_last(service_availability::available(service_)));

        // Hold back deregister to create queue scenario
        ASSERT_TRUE(delay_message_processing(app_name_, routingmanager_name_, true));

        // Stop instance - deregister is queued
        stop_client(app_name_);

        // Create next instance before releasing queue - register is queued after deregister
        create_app(app_name_);
        auto* next_instance = start_client(app_name_);
        ASSERT_NE(next_instance, nullptr);

        // Wait for the second instance's socket to be established before releasing the delay.
        ASSERT_TRUE(await_connection(app_name_, routingmanager_name_));

        // Release queued routing manager messages to process deregister/register in order
        ASSERT_TRUE(delay_message_processing(app_name_, routingmanager_name_, false));

        // Next instance should register successfully (new connection has no delay)
        ASSERT_TRUE(next_instance->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        // Stop this instance normally
        stop_client(app_name_);
    }
    stop_client(routingmanager_name_);
}

TEST_F(test_client_lifecycle, resubscribe_while_acked_replays_cache_without_duplicate_subscribe) {
    start_apps();

    // Wait for the client to subscribe and receive the initial field value from the server.
    ASSERT_TRUE(subscribe_to_field());
    send_field_message();
    ASSERT_TRUE(client_->message_record_.wait_for(field_checker_));

    // Clear records so only activity from the re-subscribe onward is visible.
    client_->message_record_.clear();
    clear_command_record(server_name_, routingmanager_name_);

    // Re-subscribe without the server sending any new notification. The routing_manager_client
    // must replay the cached field value locally via send_back_cached_event_unlocked().
    client_->subscribe_field(offered_field_);
    EXPECT_FALSE(wait_for_command(client_name_, routingmanager_name_, protocol::id_e::SUBSCRIBE_ID, socket_role::client,
                                  std::chrono::milliseconds(200)));

    // The replayed notification must arrive on the client.
    EXPECT_TRUE(client_->message_record_.wait_for(field_checker_)) << client_->message_record_;

    // No NOTIFY_ID must have been sent by the server during this window —
    // proving the notification came from local cache replay, not a fresh server emission.
    EXPECT_FALSE(wait_for_command(server_name_, routingmanager_name_, protocol::id_e::NOTIFY_ID, socket_role::server));
}

TEST_F(test_client_lifecycle, resubscribe_after_service_restart_delivers_fresh_notification_not_cache) {
    start_apps();

    ASSERT_TRUE(subscribe_to_field());
    send_field_message();
    ASSERT_TRUE(client_->message_record_.wait_for(field_checker_));

    // Stop the service offer. Client must see the service go unavailable.
    stop_offer();
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)));

    // Confirm that re-subscribing while the service is unavailable does NOT replay the stale v1 value.
    // on_stop_offer_service() must have reset initial_notification_received_, so no cache replay fires.
    client_->message_record_.clear();
    client_->subscribe_field(offered_field_);
    EXPECT_FALSE(client_->message_record_.wait_for(field_checker_, std::chrono::milliseconds(200)));

    // Re-offer the service with a new field payload (v2).
    std::vector<unsigned char> const payload_v2{0xBB};
    message_checker const field_checker_v2{std::nullopt, service_instance_, offered_field_.event_id_,
                                           vsomeip::message_type_e::MT_NOTIFICATION, payload_v2};

    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->send_event(offered_field_, payload_v2);
    server_->offer(service_instance_);

    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(service_instance_)));

    // Re-subscription is automatic: when the service re-offers, send_pending_commands() replays
    // pending_subscriptions_. Because on_stop_offer_service() reset initial_notification_received_,
    // no stale cache replay fires — the client must wait for the fresh v2 notification from the server.

    EXPECT_TRUE(client_->message_record_.wait_for(field_checker_v2));
    // The last recorded message must be v2, not the stale v1.
    EXPECT_TRUE(client_->message_record_.wait_for_last(field_checker_v2));
}

// A provider-side cyclic FIELD must keep poking its subscribers over time. The provider_event owns
// the cyclic timer; routing_manager_client::periodic_notify does the actual sending. Driven only by
// the timer, a subscriber must receive more than the single on-change value.
TEST_F(test_client_lifecycle, cyclic_field_keeps_poking_subscriber) {
    event_ids const cyclic_field{service_instance_, 0x8005, 0x8};
    auto const cycle = common::scaled_timeout(std::chrono::milliseconds(5));

    start_apps([&] {
        server_->get_application()->offer_event(cyclic_field.si_.service_, cyclic_field.si_.instance_, cyclic_field.event_id_,
                                                {cyclic_field.eventgroup_id_}, vsomeip::event_type_e::ET_FIELD, cycle,
                                                false /*change_resets_cycle*/, true /*update_on_change*/, nullptr,
                                                cyclic_field.reliability_);
    });

    request_service();
    client_->subscribe_field(cyclic_field);
    ASSERT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(cyclic_field)));

    // Set the field once: this stores the value and starts the cycle.
    server_->send_event(cyclic_field, {0x00});

    // Solely driven by the cyclic timer, more than two notifications must arrive within a scaled 30ms window.
    ASSERT_TRUE(client_->message_record_.wait_for([](auto const& record) { return record.size() > 2; },
                                                  common::scaled_timeout(std::chrono::milliseconds(30))));
}

/**
 * Test fixture for verifying that a single IO thread does not deadlock during stop.
 *
 * With the default configuration (2 IO threads), the stop sequence could rely on
 * a second thread to complete asynchronous work. With only 1 IO thread, the stop
 * continuation must not block the sole thread — otherwise the application hangs.
 */
struct test_single_io_thread : public base_fake_socket_fixture {
    static constexpr auto router_name_ = "routingmanagerd";
    static constexpr auto server_name_ = "server";
    static constexpr auto client_name_ = "client";

    ecu_config config_ = [] {
        ecu_config cfg;
        cfg.apps_ = {application_config{router_name_, 0x0100, 1}, application_config{server_name_, 0x3489, 1},
                     application_config{client_name_, 0x3490, 1}};
        cfg.routing_config_ = local_tcp_config{.router_name_ = router_name_,
                                               .host_ = boost::asio::ip::make_address("127.0.0.1"),
                                               .guest_ = boost::asio::ip::make_address("127.0.0.1")};
        cfg.sd_ = false;
        return cfg;
    }();

    ecu_setup ecu_{"single_io", config_, *socket_manager_};

    service_instance service_{.service_ = 0x3344, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    event_ids field_{service_, 0x8003, 0x6};

    void start_apps() {
        ecu_.prepare();
        ecu_.start_apps();
    }
};

TEST_F(test_single_io_thread, stop_flushes_queued_messages_with_one_io_thread) {
    /**
     * Verify that endpoint flushing during stop works correctly with a single
     * IO thread and that queued messages are delivered to the receiver.
     *
     * 1. Start all apps (router, server, client) each with threads=1
     * 2. Offer a service and subscribe to a field
     * 3. Delay the send-completion callback on the server→client connection
     *    so messages pile up in the server's local endpoint send queue
     * 4. Send several event notifications from the server
     * 5. Stop the server — this triggers endpoint flushing
     * 6. Release the send delay so the queued data can flow
     * 7. Verify the client received all notifications
     */
    start_apps();

    auto* server = ecu_.apps_[server_name_];
    auto* client = ecu_.apps_[client_name_];
    ASSERT_NE(server, nullptr);
    ASSERT_NE(client, nullptr);

    ASSERT_TRUE(server->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    ASSERT_TRUE(client->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    server->offer_field(field_.si_, field_.to_event_spec());
    server->offer(service_);

    client->request_service(service_);
    client->subscribe_field(field_);
    ASSERT_TRUE(client->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(field_)));

    // Hold back send-completion callbacks from the server so that notifications
    // pile up in the server's local endpoint send queue.
    ASSERT_TRUE(delay_sending(client_name_, server_name_, true, socket_role::server));

    server->send_event(field_, {0x01});
    server->send_event(field_, {0x02});
    server->send_event(field_, {0x03});

    // Stop the server while messages are still queued.
    // With 1 IO thread this must not deadlock — the async stop continuation
    // allows the flushing work to complete on the same thread.
    // (use vsomeip application directly to avoid joining the io thread)
    server->get_application()->stop();

    // Release the queued send completions so the endpoint can finish flushing
    // and the routing manager forwards the notifications.
    ASSERT_TRUE(delay_sending(client_name_, server_name_, false, socket_role::server));

    // The client should eventually receive the last notification.
    message_checker const field_checker{std::nullopt, service_, field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                        std::vector<unsigned char>{0x03}};
    EXPECT_TRUE(client->message_record_.wait_for(field_checker, std::chrono::seconds(5)))
            << "Client did not receive all flushed notifications\n"
            << client->message_record_;

    ecu_.stop_one(client_name_);
    ecu_.stop_one(router_name_);
}

// Regression tests "Decouple consumer vs. provider error handler".
// A routing_manager_client can be, toward the same peer, both PROVIDER (accepted
// socket for a service it offers) and CONSUMER (outbound socket for one it consumes),
// on two distinct sockets keyed by client_t. A failure on one must tear down only
// that role. Here A offers S1 (B subscribes) and consumes S2 (B offers); we fail one
// socket and assert the other role of A survives.
struct test_provider_consumer_error_isolation : public base_fake_socket_fixture {
    test_provider_consumer_error_isolation() {
        use_configuration("multiple_client_one_process.json");
        create_app(routingmanager_name_);
        create_app(a_name_);
        create_app(b_name_);
        create_app(c_name_);
    }

    // A: offers S1, consumes S2 (bound to the file-scope server/client names).
    std::string const& a_name_{server_name_};
    // B: offers S2, consumes S1.
    std::string const& b_name_{client_name_};
    // C: a second consumer of S1 that offers nothing (models a new, live provider peer).
    std::string const& c_name_{client_name_two_};

    // S1 is offered by A and consumed by B.
    service_instance s1_{.service_ = 0x3344, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    event_ids ev1_{s1_, 0x8002, 0x1};
    // S2 is offered by B and consumed by A.
    service_instance s2_{.service_ = 0x3345, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    event_ids ev2_{s2_, 0x8002, 0x1};

    std::vector<unsigned char> s1_payload_{0x11, 0x22};
    std::vector<unsigned char> s2_payload_{0x33, 0x44};

    static message_checker notification_checker(service_instance const& _si, vsomeip::event_t _event,
                                                std::vector<unsigned char> const& _payload) {
        return message_checker{std::nullopt, _si, _event, vsomeip::message_type_e::MT_NOTIFICATION, _payload};
    }

    app* rm_{};
    app* a_{};
    app* b_{};
    app* c_{};

    // Brings the bidirectional provider/consumer relationship into a verified
    // steady state: both directed local sockets exist and both directions
    // actually carry a notification.
    void bring_up_bidirectional() {
        rm_ = start_client(routingmanager_name_);
        ASSERT_NE(rm_, nullptr);
        ASSERT_TRUE(await_connectable(routingmanager_name_));

        a_ = start_client(a_name_);
        ASSERT_NE(a_, nullptr);
        ASSERT_TRUE(a_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        b_ = start_client(b_name_);
        ASSERT_NE(b_, nullptr);
        ASSERT_TRUE(b_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        // A offers S1, B offers S2.
        a_->offer_event(ev1_.si_, ev1_.to_event_spec());
        a_->offer(s1_);
        b_->offer_event(ev2_.si_, ev2_.to_event_spec());
        b_->offer(s2_);

        // B consumes S1 (provider connection B -> A).
        b_->request_service(s1_);
        ASSERT_TRUE(b_->availability_record_.wait_for_last(service_availability::available(s1_)));
        b_->subscribe_event(ev1_);
        ASSERT_TRUE(b_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev1_)));

        // A consumes S2 (consumer connection A -> B).
        a_->request_service(s2_);
        ASSERT_TRUE(a_->availability_record_.wait_for_last(service_availability::available(s2_)));
        a_->subscribe_event(ev2_);
        ASSERT_TRUE(a_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev2_)));

        // Both directed local sockets between A and B must exist before we
        // fault-inject one of them.
        ASSERT_TRUE(await_connection(b_name_, a_name_)); // provider: B -> A
        ASSERT_TRUE(await_connection(a_name_, b_name_)); // consumer: A -> B
        // Confirm they really are two independent directed connections.
        ASSERT_GE(connection_count(b_name_, a_name_), 1u);
        ASSERT_GE(connection_count(a_name_, b_name_), 1u);

        // Baseline: both directions actually deliver a notification.
        a_->send_event(ev1_, s1_payload_);
        b_->send_event(ev2_, s2_payload_);
        ASSERT_TRUE(b_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
                << "baseline S1 notification not received by B: " << b_->message_record_;
        ASSERT_TRUE(a_->message_record_.wait_for(notification_checker(s2_, ev2_.event_id_, s2_payload_)))
                << "baseline S2 notification not received by A: " << a_->message_record_;
    }

    // Injects into @p _target a routing_info RIE_ADD as if the routing manager announced that
    // @p _client offers @p _si at (@p _address, @p _port).
    [[nodiscard]] bool inject_routing_info_add(std::string const& _target, client_t _client, service_instance const& _si,
                                               boost::asio::ip::address_v4 const& _address, port_t _port) {
        protocol::routing_info_entry_data entry;
        entry.type_ = protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE;
        entry.client_ = _client;
        entry.address_ = _address;
        entry.port_ = _port;
        entry.services_.push_back({.key_ = {_si.service_, _si.instance_, major_version_t{0x1}}, .minor_version_ = minor_version_t{0x0}});
        auto const cmd = protocol::create_routing_info_cmd(client_t{0x0} /* VSOMEIP_ROUTING_CLIENT */, {entry});
        std::vector<unsigned char> payload(protocol::wire_size(cmd));
        protocol::serialize(cmd, payload.data());
        return inject_command_tcp(_target, routingmanager_name_, payload, socket_role::client);
    }
};

// Test 1 (happy path, provider state intact):
// Failing ONLY A's CONSUMER socket (the outbound A -> B endpoint) must NOT drop
// B's subscription to the service A offers. A must keep serving S1 to B.
TEST_F(test_provider_consumer_error_isolation, consumer_socket_failure_keeps_provided_service_alive) {
    bring_up_bidirectional();

    // A is the connector in A -> B, so socket_role::client targets exactly A's
    // outbound consumer endpoint and leaves the B -> A provider socket up.
    ASSERT_TRUE(disconnect(a_name_, boost::asio::error::connection_reset, b_name_, std::nullopt, socket_role::client));

    // Barrier: the consumer-side cleanup for the failed A -> B socket marks the
    // peer-offered service S2 unavailable at A. Waiting for it guarantees the
    // error handler has run before we probe the provider role.
    ASSERT_TRUE(a_->availability_record_.wait_for_any(service_availability::unavailable(s2_)))
            << "consumer cleanup barrier not reached: " << a_->availability_record_;

    // Provider path (B -> A) must be untouched: B keeps receiving fresh S1.
    b_->message_record_.clear();
    std::vector<unsigned char> const next_s1{0x55, 0x66};
    a_->send_event(ev1_, next_s1);
    // Receiving the fresh S1 notification above already proves A's accepted
    // provider connection to B is still alive.
    EXPECT_TRUE(b_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, next_s1)))
            << "B stopped receiving S1 after A's consumer socket failed: " << b_->message_record_;
}

// Test 2 (different code path, consumer state intact):
// Failing ONLY A's PROVIDER socket (the accepted B -> A endpoint) must NOT tear
// down A's outbound consumer endpoint to B. We assert the consumer subscription
// is NOT disturbed: A must not be forced to re-subscribe to S2.
TEST_F(test_provider_consumer_error_isolation, provider_socket_failure_does_not_disturb_consumer_subscription) {
    bring_up_bidirectional();

    // Only observe subscription activity that happens AFTER the fault.
    a_->subscription_record_.clear();

    // Fail the whole B -> A connection (A's accepted provider endpoint); A's
    // outbound A -> B consumer socket stays up.
    ASSERT_TRUE(disconnect(b_name_, boost::asio::error::connection_reset, a_name_, boost::asio::error::connection_reset));

    // Provider cleanup barrier: wait for B to mark S1 unavailable so the provider-side error handler has run before probing A's consumer
    // role.
    ASSERT_TRUE(b_->availability_record_.wait_for_any(service_availability::unavailable(s1_)))
            << "provider cleanup barrier not reached: " << b_->availability_record_;

    // The consumer endpoint to B must stay intact: A must NOT be driven to
    // re-subscribe to S2. A consumer teardown + re-request.
    EXPECT_FALSE(a_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(ev2_),
                                                       common::scaled_timeout(std::chrono::milliseconds(500))))
            << "A re-subscribed to S2 after a provider-socket failure (consumer endpoint was torn down): " << a_->subscription_record_;

    // And the untouched consumer socket still delivers fresh S2 notifications.
    a_->message_record_.clear();
    std::vector<unsigned char> const next_s2{0x77, 0x88};
    b_->send_event(ev2_, next_s2);
    // Receiving the fresh S2 notification above already proves A's outbound
    // consumer connection to B is still alive.
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s2_, ev2_.event_id_, next_s2)))
            << "A stopped receiving S2 after A's provider socket failed: " << a_->message_record_;
}

// Test 3 (edge case, no cross-role side effects):
// A PROVIDER-socket failure must NOT mark the peer-offered service unavailable
// on the consumer side, and must NOT trigger the consumer re-request path.
TEST_F(test_provider_consumer_error_isolation, provider_socket_failure_does_not_mark_consumed_service_unavailable) {
    bring_up_bidirectional();

    // Only look at availability transitions that happen AFTER the fault.
    a_->availability_record_.clear();

    // Fail the whole B -> A connection (A's accepted provider endpoint); A's
    // outbound A -> B consumer socket stays up.
    ASSERT_TRUE(disconnect(b_name_, boost::asio::error::connection_reset, a_name_, boost::asio::error::connection_reset));

    // Provider cleanup barrier: wait for B to mark S1 unavailable so the provider-side teardown ran before we assert the negative on A's
    // consumer side.
    ASSERT_TRUE(b_->availability_record_.wait_for_any(service_availability::unavailable(s1_)))
            << "provider cleanup barrier not reached: " << b_->availability_record_;

    // Before the change, the provider error also ran the consumer cleanup block,
    // which marked S2 unavailable and re-requested it. It must not happen now.
    EXPECT_FALSE(a_->availability_record_.wait_for_any(service_availability::unavailable(s2_),
                                                       common::scaled_timeout(std::chrono::milliseconds(200))))
            << "A wrongly marked the consumed service S2 unavailable on a provider-socket failure: " << a_->availability_record_;
}

// Test 4 (routing-info path, live provider of a NEW client survives):
// The old client is stale on the CONSUMER side only; its provider slot at address:(port + 1) has
// been taken over by a new, live client (here C, which only consumes our S1, so A keeps no consumer
// entry for it). A new routing_info at address:port must drop ONLY the stale consumer entry and
// MUST NOT tear down the live provider connection of the new client.
//
// The whole sequence is driven by the real system, because what leaves A stale is subtle:
//  - A requests S2 from B but never sends to it, so A's consumer entry for B has NO endpoint, and
//    therefore no cleanup handler that could ever retire it.
//  - When B goes down, the routing host notices and sends the RIE_DELETE for S2. That retires S2's
//    availability.
//    B's address:port mapping stays behind in A's consumer_ table.
//  - C then binds the port B freed (get_local_server_port hands out the lowest free port of the
//    guest range), so A's leftover mapping now collides with a live client.
TEST_F(test_provider_consumer_error_isolation, stale_consumer_does_not_tear_down_live_provider_of_new_client) {

    rm_ = start_client(routingmanager_name_);
    ASSERT_NE(rm_, nullptr);
    ASSERT_TRUE(await_connectable(routingmanager_name_));
    a_ = start_client(a_name_);
    ASSERT_NE(a_, nullptr);
    ASSERT_TRUE(a_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    a_->offer_event(ev1_.si_, ev1_.to_event_spec());
    a_->offer(s1_);

    // B offers S2 and A requests it, so A takes a consumer entry for B carrying B's address:port.
    // A never sends to B, so that entry never gets an endpoint.
    b_ = start_client(b_name_);
    ASSERT_NE(b_, nullptr);
    ASSERT_TRUE(b_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    b_->offer(s2_);
    b_->offer_event(ev2_.si_, ev2_.to_event_spec());
    a_->request_service(s2_);
    ASSERT_TRUE(a_->availability_record_.wait_for_last(service_availability::available(s2_)))
            << "A never saw B's S2: " << a_->availability_record_;

    auto const stale_port = server_port(b_name_);
    ASSERT_TRUE(stale_port.has_value()) << "could not resolve B's server port";
    auto const old_client = b_->get_client_id();

    // B goes down. The routing host detects it and tells A, which retires S2 — but B's
    // address:port mapping survives in A's consumer_ table, with no endpoint behind it.
    stop_client(b_name_);
    ASSERT_TRUE(a_->availability_record_.wait_for_any(service_availability::unavailable(s2_)))
            << "A was not told that B's S2 is gone: " << a_->availability_record_;

    // C is the new, live client. It binds the port B just freed and only CONSUMES S1, so A holds
    // no consumer entry for it — only its accepted provider endpoint C -> A at (address, port + 1).
    c_ = start_client(c_name_);
    ASSERT_NE(c_, nullptr);
    ASSERT_TRUE(c_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    ASSERT_EQ(server_port(c_name_), stale_port) << "C did not reuse B's port, so there is no address collision to exercise";
    ASSERT_NE(c_->get_client_id(), old_client) << "C reused B's client id, which resolves the collision without this path";

    c_->request_service(s1_);
    ASSERT_TRUE(c_->availability_record_.wait_for_last(service_availability::available(s1_)));
    c_->subscribe_event(ev1_);
    ASSERT_TRUE(c_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev1_)));
    ASSERT_TRUE(await_connection(c_name_, a_name_)); // provider connection C -> A

    a_->send_event(ev1_, s1_payload_);
    ASSERT_TRUE(c_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "baseline S1 notification not received by C: " << c_->message_record_;

    // Only observe post-trigger effects.
    c_->availability_record_.clear();
    c_->message_record_.clear();
    a_->availability_record_.clear();

    // C offers a service A requests, so the routing host announces C at the very address:port A
    // still maps to the departed B. This is A's first routing_info about C, so
    // get_client_by_address resolves the OLD client and its leftover consumer entry is dropped;
    // but the provider endpoint at (port + 1) is bound to C (a different, live client) => it must
    // survive.
    service_instance const new_service{.service_ = 0x7A02, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    a_->request_service(new_service);
    c_->offer(new_service);

    // Barrier: A processed the routing_info that carries the collision.
    ASSERT_TRUE(a_->availability_record_.wait_for_any(service_availability::available(new_service)))
            << "A never saw C's new service, so the takeover routing_info was not processed: " << a_->availability_record_;

    // The live provider connection C -> A must be untouched: C must NOT see S1 go unavailable.
    EXPECT_FALSE(c_->availability_record_.wait_for_any(service_availability::unavailable(s1_),
                                                       common::scaled_timeout(std::chrono::milliseconds(300))))
            << "C's live provider connection was wrongly torn down (S1 went unavailable): " << c_->availability_record_;

    // And the untouched provider connection still delivers fresh S1 to C.
    std::vector<unsigned char> const fresh{0xAB, 0xCD};
    a_->send_event(ev1_, fresh);
    EXPECT_TRUE(c_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, fresh)))
            << "C stopped receiving S1 after an unrelated new-client routing_info: " << c_->message_record_;
}

// Test 5 (routing-info path, stale provider of the OLD client is torn down):
// The old client (B) is stale on BOTH roles as A sees it: A still has a consumer entry for it (A
// consumes S2 from B) AND its accepted provider endpoint B -> A at address:(port + 1) is still
// bound to B. A new routing_info at address:port must drop the consumer entry AND tear down that
// stale provider endpoint.
TEST_F(test_provider_consumer_error_isolation, stale_consumer_and_provider_of_old_client_are_both_dropped) {
    bring_up_bidirectional();

    auto const b_port = server_port(b_name_);
    ASSERT_TRUE(b_port.has_value()) << "could not resolve B's server port";
    auto const localhost = boost::asio::ip::make_address_v4("127.0.0.1");

    client_t const new_client = 0x7777;
    ASSERT_NE(b_->get_client_id(), new_client);
    service_instance const new_service{.service_ = 0x7A02, .instance_ = 0x1, .major_ = 1};

    // Only observe post-trigger effects.
    a_->availability_record_.clear();
    b_->availability_record_.clear();

    // A new client id shows up at B's exact address:port (B gone, a new app took its slot, while B's
    // stale routing state on A has not been cleaned yet).
    ASSERT_TRUE(inject_routing_info_add(a_name_, new_client, new_service, localhost, *b_port));

    // Consumer cleanup barrier: A drops the service B offered (S2) => the old-client block ran.
    ASSERT_TRUE(a_->availability_record_.wait_for_any(service_availability::unavailable(s2_)))
            << "old-client consumer cleanup barrier not reached on A: " << a_->availability_record_;

    // The stale provider endpoint B -> A was torn down by the guard's trigger_error(): B's consumer
    // connection to A breaks, so B sees the service it consumes there (S1) go unavailable.
    EXPECT_TRUE(b_->availability_record_.wait_for_any(service_availability::unavailable(s1_)))
            << "stale provider endpoint of old client B was not torn down (B kept S1): " << b_->availability_record_;
}

// Regression tests "Split the event registration set into producer vs. consumer sets"
// Pending_event_registrations_ was split into a PROVIDER set (provider_mutex_) and a CONSUMER set
// (consumer_mutex_). Each app is both provider and consumer, so both sets are populated, covering
// register_event() (push + direct send) and unregister_event() (erase).
// A offers S1/ev1 + consumes S2/ev2; B offers S2/ev2 + consumes S1/ev1.
struct test_pending_event_registration_split : public base_fake_socket_fixture {
    test_pending_event_registration_split() {
        use_configuration("multiple_client_one_process.json");
        create_app(routingmanager_name_);
        create_app(a_name_);
        create_app(b_name_);
    }

    std::string const& a_name_{server_name_};
    std::string const& b_name_{client_name_};

    // S1 is offered by A and consumed by B; S2 is offered by B and consumed by A.
    service_instance s1_{.service_ = 0x3344, .instance_ = 0x1, .major_ = 1};
    event_ids ev1_{s1_, 0x8002, 0x1};
    service_instance s2_{.service_ = 0x3345, .instance_ = 0x1, .major_ = 1};
    event_ids ev2_{s2_, 0x8002, 0x1};

    std::vector<unsigned char> s1_payload_{0x11, 0x22};
    std::vector<unsigned char> s2_payload_{0x33, 0x44};

    static message_checker notification_checker(service_instance const& _si, vsomeip::event_t _event,
                                                std::vector<unsigned char> const& _payload) {
        return message_checker{std::nullopt, _si, _event, vsomeip::message_type_e::MT_NOTIFICATION, _payload};
    }

    app* rm_{};
    app* a_{};
    app* b_{};

    // Brings A into a state where it holds BOTH a provided event registration (ev1) and a
    // consumed event registration (ev2), each verified to work.
    void bring_up() {
        rm_ = start_client(routingmanager_name_);
        ASSERT_NE(rm_, nullptr);
        ASSERT_TRUE(await_connectable(routingmanager_name_));

        a_ = start_client(a_name_);
        ASSERT_NE(a_, nullptr);
        ASSERT_TRUE(a_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        b_ = start_client(b_name_);
        ASSERT_NE(b_, nullptr);
        ASSERT_TRUE(b_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        a_->offer_event(ev1_.si_, ev1_.to_event_spec());
        a_->offer(s1_);
        b_->offer_event(ev2_.si_, ev2_.to_event_spec());
        b_->offer(s2_);

        b_->request_service(s1_);
        ASSERT_TRUE(b_->availability_record_.wait_for_last(service_availability::available(s1_)));
        b_->subscribe_event(ev1_);
        ASSERT_TRUE(b_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev1_)));

        a_->request_service(s2_);
        ASSERT_TRUE(a_->availability_record_.wait_for_last(service_availability::available(s2_)));
        a_->subscribe_event(ev2_);
        ASSERT_TRUE(a_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev2_)));
    }

    // Asserts a fresh notification currently flows in BOTH directions: A -> B for the
    // provided event (ev1) and B -> A for the consumed event (ev2).
    void assert_both_directions_deliver(std::vector<unsigned char> const& _s1, std::vector<unsigned char> const& _s2) {
        a_->send_event(ev1_, _s1);
        b_->send_event(ev2_, _s2);
        ASSERT_TRUE(b_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, _s1)))
                << "provided event ev1 not delivered to B: " << b_->message_record_;
        ASSERT_TRUE(a_->message_record_.wait_for(notification_checker(s2_, ev2_.event_id_, _s2)))
                << "consumed event ev2 not delivered to A: " << a_->message_record_;
    }
};

// Test 1 (happy path, both sets populated via register_event):
// An app that both provides ev1 and consumes ev2 registers each event into its role-matching
// pending set; both registrations are honored end-to-end.
TEST_F(test_pending_event_registration_split, provider_and_consumer_registrations_are_both_honored) {
    bring_up();
    assert_both_directions_deliver(s1_payload_, s2_payload_);
}

// Test 2 (edge case, role-scoped unregister_event):
// Stopping the OFFER of ev1 (is_provided=true) must erase it from the provider set ONLY, leaving
// the consumed ev2 registration untouched and still delivering.
TEST_F(test_pending_event_registration_split, stopping_provided_event_does_not_disturb_consumed_registration) {
    bring_up();
    assert_both_directions_deliver(s1_payload_, s2_payload_);

    // Provider-side unregister -> erases ev1 from provided_event_registrations_.
    a_->get_application()->stop_offer_event(s1_.service_, s1_.instance_, ev1_.event_id_);

    // The consumer-side registration (ev2) must be unaffected: A still receives fresh S2.
    a_->message_record_.clear();
    std::vector<unsigned char> const next_s2{0x9A, 0xBC};
    b_->send_event(ev2_, next_s2);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s2_, ev2_.event_id_, next_s2)))
            << "A stopped receiving consumed S2 after stopping its provided ev1: " << a_->message_record_;
}

// Test 3 (different code path, the consumer branch of unregister_event):
// Mirror of Test 2: releasing the CONSUMED event ev2 (is_provided=false) must erase it from the
// consumer set ONLY, leaving the provided ev1 registration untouched and still delivering to B.
TEST_F(test_pending_event_registration_split, releasing_consumed_event_does_not_disturb_provided_registration) {
    bring_up();
    assert_both_directions_deliver(s1_payload_, s2_payload_);

    // Consumer-side unregister -> erases ev2 from consumed_event_registrations_.
    a_->get_application()->release_event(s2_.service_, s2_.instance_, ev2_.event_id_);

    // The provider-side registration (ev1) must be unaffected: B still receives fresh S1.
    b_->message_record_.clear();
    std::vector<unsigned char> const next_s1{0xDE, 0xF0};
    a_->send_event(ev1_, next_s1);
    EXPECT_TRUE(b_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, next_s1)))
            << "B stopped receiving provided S1 after A released its consumed ev2: " << b_->message_record_;
}

// Test 4 (same event in BOTH split sets — the CommonAPI "stub + proxy in one process" pattern):
// A single app A offers ev1 (populating the PROVIDER set) and also subscribes to its OWN ev1
// (populating the CONSUMER set), so the identical (service, instance, event) lives in both split sets
// at once. An external consumer B subscribes to the same ev1. A single notification from A must reach
// BOTH A (self-consumption) and B (regular provider -> consumer delivery).
TEST_F(test_pending_event_registration_split, same_event_offered_and_consumed_by_one_app) {
    rm_ = start_client(routingmanager_name_);
    ASSERT_NE(rm_, nullptr);
    ASSERT_TRUE(await_connectable(routingmanager_name_));

    a_ = start_client(a_name_);
    ASSERT_NE(a_, nullptr);
    ASSERT_TRUE(a_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    b_ = start_client(b_name_);
    ASSERT_NE(b_, nullptr);
    ASSERT_TRUE(b_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // A offers ev1 (provider set) and subscribes to its OWN ev1 (consumer set): same event, both sets.
    a_->offer_event(ev1_.si_, ev1_.to_event_spec());
    a_->offer(s1_);
    a_->request_service(s1_);
    a_->subscribe_event(ev1_);
    ASSERT_TRUE(a_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev1_)))
            << "A failed to subscribe to its own offered ev1";

    // B consumes the same ev1 from A.
    b_->request_service(s1_);
    ASSERT_TRUE(b_->availability_record_.wait_for_last(service_availability::available(s1_)));
    b_->subscribe_event(ev1_);
    ASSERT_TRUE(b_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev1_)))
            << "B failed to subscribe to A's ev1";

    // One notification must reach both the self-subscriber (A) and the external subscriber (B).
    a_->send_event(ev1_, s1_payload_);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own offered+consumed ev1: " << a_->message_record_;
    EXPECT_TRUE(b_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "B did not receive A's ev1: " << b_->message_record_;
}

// A single app A that both offers and self-subscribes to ev1_, used to probe what notify()'s and
// notify_one()'s _force argument actually does: bypass the FIELD no-change dedup in
// provider_event::update() / update_without_subscriber() (see implementation/routing/src/provider_event.cpp).
struct test_force_notify_dedup : public base_fake_socket_fixture {
    test_force_notify_dedup() {
        use_configuration("multiple_client_one_process.json");
        create_app(routingmanager_name_);
        create_app(a_name_);
    }

    std::string const& a_name_{server_name_};

    service_instance s1_{.service_ = 0x3344, .instance_ = 0x1, .major_ = 1};
    event_ids ev1_{s1_, 0x8002, 0x1};
    std::vector<unsigned char> s1_payload_{0x11, 0x22};

    static message_checker notification_checker(service_instance const& _si, vsomeip::event_t _event,
                                                std::vector<unsigned char> const& _payload) {
        return message_checker{std::nullopt, _si, _event, vsomeip::message_type_e::MT_NOTIFICATION, _payload};
    }

    app* rm_{};
    app* a_{};

    // Brings A up as both provider and self-subscriber of ev1_, offered as FIELD or plain EVENT.
    // A non-zero _cycle offers ev1_ as a cyclic event/field instead of a plain one-shot offer.
    void bring_up_self_subscribed(vsomeip::event_type_e _type, std::chrono::milliseconds _cycle = {}) {
        rm_ = start_client(routingmanager_name_);
        ASSERT_NE(rm_, nullptr);
        ASSERT_TRUE(await_connectable(routingmanager_name_));

        a_ = start_client(a_name_);
        ASSERT_NE(a_, nullptr);
        ASSERT_TRUE(a_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        a_->request_service(s1_);
        a_->subscribe_event(ev1_);

        // A offers ev1 (provider set) and subscribes to its OWN ev1 (consumer set)
        if (_cycle.count() > 0) {
            a_->get_application()->offer_event(s1_.service_, s1_.instance_, ev1_.event_id_, {ev1_.eventgroup_id_}, _type, _cycle,
                                               false /*change_resets_cycle*/, true /*update_on_change*/, nullptr, ev1_.reliability_);
        } else if (_type == vsomeip::event_type_e::ET_FIELD) {
            a_->offer_field(ev1_.si_, ev1_.to_event_spec());
        } else {
            a_->offer_event(ev1_.si_, ev1_.to_event_spec());
        }
        a_->offer(s1_);

        ASSERT_TRUE(a_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(ev1_)))
                << "A failed to subscribe to its own offered ev1";
    }
};

// Test 1 (one app offers and consumes the same service) checks that the notify with force = true,
// same payload after a previous notify is respected and the consumer receives it. It then
// re-notifies with the same payload but this time with force = false, no notification should reach
// the consumer
TEST_F(test_force_notify_dedup, force_send_event_with_no_change) {
    bring_up_self_subscribed(vsomeip::event_type_e::ET_FIELD);

    // Send notification, must reach the self-subscriber (A)
    a_->send_event(ev1_, s1_payload_);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own offered+consumed ev1: " << a_->message_record_;

    // Send the same payload with force = true, must reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event(ev1_, s1_payload_, true);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own offered+consumed ev1: " << a_->message_record_;

    // Send the same payload yet again, this time with force = false again, must NOT reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event(ev1_, s1_payload_, false);
    EXPECT_FALSE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_), std::chrono::milliseconds(300)))
            << "A received its own offered+consumed ev1: " << a_->message_record_;
}

// Test 2: same scenario as Test 1, but with ev1_ offered as a plain EVENT instead of a FIELD.
// The no-change dedup is field-only, so a repeated notify with the same payload and force = false must
// still reach the self-subscriber (A) for a plain event.
TEST_F(test_force_notify_dedup, force_send_event_with_no_change_for_event) {
    bring_up_self_subscribed(vsomeip::event_type_e::ET_EVENT);

    // Send notification, must reach the self-subscriber (A)
    a_->send_event(ev1_, s1_payload_);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own offered+consumed ev1: " << a_->message_record_;

    // Send the same payload with force = true, must reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event(ev1_, s1_payload_, true);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own offered+consumed ev1: " << a_->message_record_;

    // Send the same payload yet again with force = false: unlike a field, a plain event has no
    // no-change dedup, so it must still reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event(ev1_, s1_payload_, false);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own offered+consumed ev1 (plain event, force=false): " << a_->message_record_;
}

// Test 3: field_dedup already gates on !timer_, so a cyclic FIELD never applies the same-value dedup
// in the first place -- force is a no-op for it. This guards against a regression where force would
// additionally retrigger/duplicate the cyclic send: a forced same-payload notify sent well within the
// cycle period must reach the self-subscriber exactly once.
TEST_F(test_force_notify_dedup, force_send_event_does_not_double_notify_on_cyclic_field) {
    bring_up_self_subscribed(vsomeip::event_type_e::ET_FIELD, common::scaled_timeout(std::chrono::milliseconds(2000)));

    // Set the field once: stores the value and starts the cycle timer.
    a_->send_event(ev1_, s1_payload_);
    ASSERT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own offered+consumed ev1: " << a_->message_record_;

    // Re-send the same payload with force = true, well within the cycle period: must reach the
    // self-subscriber exactly once -- force must not retrigger/duplicate the cyclic send.
    a_->message_record_.clear();
    a_->send_event(ev1_, s1_payload_, true);
    ASSERT_TRUE(a_->message_record_.wait_for([](auto const& record) { return record.size() >= 1; },
                                             common::scaled_timeout(std::chrono::milliseconds(50))))
            << "A did not receive the forced notification on its cyclic field: " << a_->message_record_;
    EXPECT_FALSE(a_->message_record_.wait_for([](auto const& record) { return record.size() > 1; },
                                              common::scaled_timeout(std::chrono::milliseconds(50))))
            << "A received more than one notification for a single forced send on a cyclic field: " << a_->message_record_;
}

// Test 4: notify_one() analog of Test 1. routing_manager_client::notify_one() reaches
// provider_event::update_without_subscriber(), which applies the identical field_dedup gate
// (bypassed by _force) as update() does for notify(). A targets its own client id via notify_one.
TEST_F(test_force_notify_dedup, force_send_event_one_with_no_change) {
    bring_up_self_subscribed(vsomeip::event_type_e::ET_FIELD);

    // notify_one, targeting A's own client id, must reach the self-subscriber (A)
    a_->send_event_one(ev1_, s1_payload_, a_->get_client_id());
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own notify_one-ed ev1: " << a_->message_record_;

    // Send the same payload with force = true, must reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event_one(ev1_, s1_payload_, a_->get_client_id(), true);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own notify_one-ed ev1: " << a_->message_record_;

    // Send the same payload yet again, this time with force = false again, must NOT reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event_one(ev1_, s1_payload_, a_->get_client_id(), false);
    EXPECT_FALSE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_), std::chrono::milliseconds(300)))
            << "A received its own notify_one-ed ev1: " << a_->message_record_;
}

// Test 5: notify_one() analog of Test 2. Same as Test 4, but ev1_ is offered as a plain EVENT
// instead of a FIELD, so update_without_subscriber's field_dedup never applies -- a repeated
// notify_one with the same payload and force = false must still reach the self-subscriber (A).
TEST_F(test_force_notify_dedup, force_send_event_one_with_no_change_for_event) {
    bring_up_self_subscribed(vsomeip::event_type_e::ET_EVENT);

    // notify_one, targeting A's own client id, must reach the self-subscriber (A)
    a_->send_event_one(ev1_, s1_payload_, a_->get_client_id());
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own notify_one-ed ev1: " << a_->message_record_;

    // Send the same payload with force = true, must reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event_one(ev1_, s1_payload_, a_->get_client_id(), true);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own notify_one-ed ev1: " << a_->message_record_;

    // Send the same payload yet again with force = false: unlike a field, a plain event has no
    // no-change dedup, so it must still reach the self-subscriber (A)
    a_->message_record_.clear();
    a_->send_event_one(ev1_, s1_payload_, a_->get_client_id(), false);
    EXPECT_TRUE(a_->message_record_.wait_for(notification_checker(s1_, ev1_.event_id_, s1_payload_)))
            << "A did not receive its own notify_one-ed ev1 (plain event, force=false): " << a_->message_record_;
}

struct test_payload_set : public test_client_lifecycle {
    void start_apps_gated() {
        start_router();
        ASSERT_TRUE(setup_data_pipe(server_name_, routingmanager_name_, socket_role::client, r2s_gate_->get_data_pipe()));
        start_server();
        start_client_app();
    }

    std::shared_ptr<command_gate> r2s_gate_ = command_gate::create();
};

/**
 * A stop offer that is still in flight must not clear the payload of a field
 * that the application has already re-offered.
 *
 * Sequence being reproduced:
 *   1. the application stop-offers the service (e.g. a stub re-registration),
 *   2. it immediately re-offers it and refills the field payload,
 *   3. the DELETE_SERVICE_INSTANCE belonging to step 1 only now reaches the
 *      application's own client library and runs on_stop_offer_service.
 *
 * If on_stop_offer_service iterates the *provided* events, is_set_ of the
 * freshly refilled field is cleared and every later notification is answered
 * with "Event payload not (yet) set!" / "Initial value ... not yet set",
 * for the whole lifetime of the application.
 */
TEST_F(test_payload_set, stale_stop_offer_must_not_clear_reoffered_field_payload) {

    start_apps_gated();

    // This is required for the issue to happen, as the app receives the stop offer
    // itself sent which would unset the payload
    server_->request_service(service_instance_);

    // Baseline: the field has a value and reaches the consumer.
    send_field_message();
    ASSERT_TRUE(subscribe_to_field());
    ASSERT_TRUE(client_->message_record_.wait_for(field_checker_)) << client_->message_record_;
    client_->message_record_.clear();

    // Hold the next ROUTING_INFO on its way to the offering application.
    r2s_gate_->block_at(vsomeip_v3::protocol::id_e::ROUTING_INFO_ID);

    stop_offer();
    ASSERT_TRUE(r2s_gate_->wait_for_blocked());

    // Re-offer and refill the payload while the stop offer is still held back.
    // These are local operations in the application's own client library, so
    // they complete even though the router -> server direction is blocked.
    server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    server_->offer(service_instance_);
    server_->send_event(offered_field_, field_payload_);

    // Release the stale stop offer.
    r2s_gate_->block(false);

    // Wait until the stale stop offer has actually been processed by the
    // offering application. The gate sits on the router -> server link, so the
    // delete is delivered ahead of the add that follows it; the server seeing
    // its own service available again proves the delete is already through.
    ASSERT_TRUE(server_->availability_record_.wait_for_last(service_availability::available(service_instance_)));

    client_->message_record_.clear();

    client_->subscribe_field(offered_field_);
    ASSERT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));

    EXPECT_TRUE(client_->message_record_.wait_for(field_checker_)) << client_->message_record_;
}

struct test_late_routing_info : public test_client_lifecycle {
    // Start the applications without the client receiving the offer for the event.
    // This way, the subscription stay on client pending subscriptions,
    // and will only be sent after the offer is received by the client.
    void start_apps_without_offer() {
        start_router();

        server_ = start_client(server_name_);
        ASSERT_NE(server_, nullptr);
        ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        server_->offer_event(offered_event_.si_, offered_event_.to_event_spec());

        start_client_app();
    }
};

// Ensure that no consumer endpoint is created after the client has began to stop
// To do so, begin the stop process on the client, and after deliver an offer for a service
// which the client has subscribed, and as such is stored in its pending subscriptions
TEST_F(test_late_routing_info, no_consumer_endpoint_is_created_once_the_client_is_deregistered) {
    start_apps_without_offer();

    // Subscribe the service so it stays on the client pending subscriptions
    client_->request_service(service_instance_);
    client_->subscribe_event(offered_event_);

    // Dont let the offer reach the client
    // The offer will sit on the client socket, waiting to be processed
    clear_command_record(client_name_, routingmanager_name_);
    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, true, socket_role::client));
    server_->offer(service_instance_);
    // Ensure that the offer has reached the client socket
    ASSERT_TRUE(wait_for_command(client_name_, routingmanager_name_, vsomeip_v3::protocol::id_e::ROUTING_INFO_ID, socket_role::client));

    // Keep the client sender endpoint busy with a send that never completes, so the flush started by
    // stop() cannot finish before the offer is processed.
    ASSERT_TRUE(delay_sending(client_name_, routingmanager_name_, true, socket_role::client));
    // Request an unrelated service so that the client sender endpoint keeps sending
    client_->request_service(service_instance_two_);

    // Begin the stop process of the client, and only after deliver the offer to it.
    client_->get_application()->stop();
    ASSERT_TRUE(delay_message_processing(client_name_, routingmanager_name_, false, socket_role::client));

    EXPECT_FALSE(await_connection(client_name_, server_name_, common::scaled_timeout(std::chrono::milliseconds(100))))
            << "the client opened a consumer connection to the offering application after it had begun stopping";
}
}

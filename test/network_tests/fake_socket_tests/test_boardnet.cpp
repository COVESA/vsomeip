// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "sample_configurations.hpp"

#include "helpers/app.hpp"
#include "helpers/attribute_recorder.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/ecu_setup.hpp"
#include "helpers/message_checker.hpp"
#include "helpers/command_gate.hpp"
#include "helpers/command_record.hpp"
#include "helpers/fake_socket_factory.hpp"
#include "helpers/service_state.hpp"
#include "helpers/someip_gate.hpp"
#include "helpers/command_gate.hpp"
#include "sample_interfaces.hpp"

#include "common/timeout_scale.hpp"

#include <boost/asio/error.hpp>
#include <vsomeip/enumeration_types.hpp>
#include <vsomeip/vsomeip.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <csignal>
#include <unistd.h>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace vsomeip_v3::testing {

// Generic handler to block specific ACKs by client_id
class ack_blocker {
public:
    std::map<uint16_t, std::shared_ptr<std::promise<void>>> client_releases_;
    std::set<uint16_t> blocked_clients_; // Track which clients are currently blocked
    std::vector<uint16_t> client_order_; // Order of clients to map ACKs to
    size_t ack_counter_{0};
    size_t subscribe_counter_{0};
    std::mutex mtx_;
    std::condition_variable cv_;
    std::condition_variable cv_subscribe_;

    // Register a promise to block a specific client
    void block_client(uint16_t client_id) {
        std::scoped_lock lock(mtx_);
        client_releases_[client_id] = std::make_shared<std::promise<void>>();
        client_order_.push_back(client_id);
    }

    // Release a specific client
    void release_client(uint16_t client_id) {
        std::unique_lock lock(mtx_);
        auto it = client_releases_.find(client_id);
        if (it != client_releases_.end()) {
            it->second->set_value();
            client_releases_.erase(it); // Remove after releasing
        }
    }

    // Wait until a specific client is blocked
    bool wait_for_client_blocked(uint16_t client_id, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
        std::unique_lock lock(mtx_);
        return cv_.wait_for(lock, timeout, [this, client_id]() { return blocked_clients_.find(client_id) != blocked_clients_.end(); });
    }

    // Wait until N SUBSCRIBE messages have been received (without blocking them)
    bool wait_for_subscribe_count(size_t count, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
        std::unique_lock lock(mtx_);
        return cv_subscribe_.wait_for(lock, timeout, [this, count]() { return subscribe_counter_ >= count; });
    }

    // Handler that will be called for each message
    bool operator()(command_message const& _cmd) {
        if (_cmd.id_ != protocol::id_e::SUBSCRIBE_ACK_ID) {
            return false; // Does not block, continues processing
        }

        std::unique_lock lock(mtx_);

        // Map ACK by order: 1st ACK -> client_order_[0], 2nd ACK -> client_order_[1], etc.
        size_t ack_index = ack_counter_++;
        uint16_t client_id = 0;
        if (ack_index < client_order_.size()) {
            client_id = client_order_[ack_index];
        }

        if (client_id == 0) {
            return false; // No mapping for this ACK
        }

        auto it = client_releases_.find(client_id);
        if (it == client_releases_.end()) {
            return false; // No promise for this client
        }

        auto promise_ptr = it->second;
        TEST_LOG << "Blocking SUBSCRIBE_ACK #" << (ack_index + 1) << " for client 0x" << std::hex << client_id;

        // Mark as blocked and notify waiters
        blocked_clients_.insert(client_id);
        cv_.notify_all();

        // Unlock before waiting on the promise
        lock.unlock();
        promise_ptr->get_future().wait();

        // Re-lock to unmark as blocked
        lock.lock();
        blocked_clients_.erase(client_id);

        TEST_LOG << "Released SUBSCRIBE_ACK #" << (ack_index + 1) << " for client 0x" << std::hex << client_id;

        return false; // Does not drop the message
    }
};

std::string const router_one_name_ = "router_one";
std::string const router_two_name_ = "router_two";
std::string const ecu_two_server_name_ = "ecu_two_server";
std::string const ecu_one_client_name_ = "ecu_one_client";
std::string const ecu_one_server_name_ = "ecu_one_server";
std::string const ecu_two_client_name_ = "ecu_two_client";

struct test_boardnet_helper : public base_fake_socket_fixture {
    test_boardnet_helper() { }
    ~test_boardnet_helper() {
        for (auto [name, vsip_app] : apps_) {
            stop_client(name);
        }
        for (auto env : env_vars_) {
            ::unsetenv(env.c_str());
        }
    }

    app* start_application(std::string _app_name, std::string _config) {
        auto env{"VSOMEIP_CONFIGURATION_" + _app_name};
        if (!env_vars_.count(env)) {
            ::setenv(env.c_str(), config_path(_config).c_str(), 1);
            env_vars_.insert(env);
        }
        create_app(_app_name);
        auto* vsip_app = start_client(_app_name);
        apps_[_app_name] = vsip_app;

        return vsip_app;
    }

    void stop_application(std::string _app_name) {
        stop_client(_app_name);
        apps_.erase(_app_name);
    }

    [[nodiscard]] bool successfully_registered(app* _app) {
        return _app && _app->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED);
    }

    void start_all_apps() {
        router_one_ = start_application(router_one_name_, "ecu_one.json");
        ecu_one_client_ = start_application(ecu_one_client_name_, "ecu_one.json");
        router_two_ = start_application(router_two_name_, "ecu_two.json");
        ecu_two_server_ = start_application(ecu_two_server_name_, "ecu_two.json");
        ASSERT_TRUE(successfully_registered(router_two_));
        ASSERT_TRUE(successfully_registered(router_one_));
        ASSERT_TRUE(successfully_registered(ecu_two_server_));
        ASSERT_TRUE(successfully_registered(ecu_one_client_));
    }

    [[nodiscard]] bool await_service(app* _client, std::optional<service_availability> expected_availability = std::nullopt) {
        if (!expected_availability) {
            expected_availability = service_availability::available(service_instance_);
        }
        return _client->availability_record_.wait_for_last(*expected_availability);
    }

    [[nodiscard]] bool subscribe_to_event(app* _client) {
        _client->subscribe_event(offered_event_);
        return _client->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_));
    }

    [[nodiscard]] bool subscribe_to_field(app* _client) {
        _client->subscribe_field(offered_field_);
        return _client->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_));
    }

    interface boardnet_interface_{0x3344};
    service_instance service_instance_{boardnet_interface_.instance_};
    event_ids offered_field_{boardnet_interface_.instance_, boardnet_interface_.fields_[0]};
    event_ids offered_event_{boardnet_interface_.instance_, boardnet_interface_.events_[0]};

    message_checker field_checker_{std::nullopt, boardnet_interface_.instance_, boardnet_interface_.fields_[0].event_id_,
                                   vsomeip::message_type_e::MT_NOTIFICATION, std::vector<unsigned char>{}};

    boost::asio::ip::udp::endpoint const ecu_one_sd_comm_{boost::asio::ip::make_address("127.0.0.1"), 30490};
    boost::asio::ip::udp::endpoint const ecu_two_sd_comm_{boost::asio::ip::make_address("127.0.0.2"), 30490};

    /// Endpoint used for SOME/IP communication between client and server (hosts).
    boost::asio::ip::udp::endpoint const ecu_one_client_port_{boost::asio::ip::make_address("127.0.0.1"), 30491};

    std::map<std::string, app*> apps_;
    std::set<std::string> env_vars_;

    app* router_one_{};
    app* router_two_{};
    app* ecu_one_client_{};
    app* ecu_two_server_{};
};

TEST_F(test_boardnet_helper, test_boardnet_service_availability) {
    router_one_ = start_application(router_one_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(router_one_));

    router_two_ = start_application(router_two_name_, "ecu_two.json");
    ASSERT_TRUE(successfully_registered(router_two_));

    router_one_->request_service(service_instance_);
    router_two_->offer(boardnet_interface_);

    ASSERT_TRUE(await_service(router_one_));

    router_two_->stop_offer(service_instance_);
    ASSERT_TRUE(await_service(router_one_, service_availability::unavailable(service_instance_)));
}

TEST_F(test_boardnet_helper, test_boardnet_initial_event) {
    router_two_ = start_application(router_two_name_, "ecu_two.json");
    ASSERT_TRUE(successfully_registered(router_two_));

    ecu_two_server_ = start_application(ecu_two_server_name_, "ecu_two.json");

    router_one_ = start_application(router_one_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(router_one_));

    router_one_->request_service(service_instance_);
    ecu_two_server_->offer(boardnet_interface_);
    ecu_two_server_->send_event(offered_field_, {0x5, 0x3});

    ASSERT_TRUE(await_service(router_one_));

    router_one_->subscribe_event(offered_field_);

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(router_one_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << router_one_->message_record_;

    // restarting ecu_blue
    TEST_LOG << "Stopping router two";
    stop_application(router_two_name_);
    router_one_->availability_record_.clear();
    router_one_->message_record_.clear();
    TEST_LOG << "Restarting router two";
    start_application(router_two_name_, "ecu_two.json");

    ASSERT_TRUE(await_service(router_one_));
    EXPECT_TRUE(router_one_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << router_one_->message_record_;
}

TEST_F(test_boardnet_helper, property_mismatch_regression) {
    // Regression test for property mismatch issue, where if a two clients request the same service though with different minors, with only
    // one of them fully matching the offered service, both would get the service availability and be able to manipulate the service
    // interface. When the client that required the correct minor releases the service, the remaining one would no longer be able to use the
    // boardnet service.
    //
    // 1. start applications (ECU one (Router+Client one + Client two) , ECU two (Router+Server)).
    // 2. Server offers the service with minor 1.
    // 3. Client one requests the service with minor 1.
    // 4. Client two requests and subscribes the service with minor 2 (wrong minor).
    // 5. Both clients should see the service as available.
    // 6. Client one releases the service.
    // 7. Server sends a notification.
    // 8. Client two receives message.

    // Create router and clients.
    start_all_apps();
    // Create second client
    auto ecu_one_client_two = start_application("ecu_one_client_two", "ecu_one.json");
    ASSERT_TRUE(successfully_registered(ecu_one_client_two));

    service_instance si_right_minor{service_instance_.service_, service_instance_.instance_, 1, 1};
    service_instance si_wrong_minor{service_instance_.service_, service_instance_.instance_, 1, 2};
    event_ids event_right_minor{si_right_minor, 0x8002, 0x1, vsomeip::reliability_type_e::RT_UNRELIABLE};
    event_ids event_wrong_minor{si_wrong_minor, 0x8002, 0x1, vsomeip::reliability_type_e::RT_UNRELIABLE};

    // Server offers the service.
    ecu_two_server_->offer_field(event_right_minor.si_, event_right_minor.to_event_spec());
    ecu_two_server_->offer(si_right_minor);

    // Client one requests the service using the right minor version.
    ecu_one_client_->request_service(si_right_minor);
    // Client two requests the service using the wrong minor version.
    ecu_one_client_two->request_service(si_wrong_minor);
    ecu_one_client_two->subscribe_event(event_wrong_minor);

    // Clients receive availability.
    ASSERT_TRUE(ecu_one_client_->availability_record_.wait_for_last(service_availability::available(si_right_minor)));
    ASSERT_TRUE(ecu_one_client_two->availability_record_.wait_for_last(service_availability::available(si_wrong_minor)));

    // Client one releases the service.
    ecu_one_client_->release_service(si_right_minor);

    // Server sends a notification
    ecu_two_server_->send_event(event_right_minor, {0x5, 0x3});

    // Client two should still be able to receive notification.
    message_checker const expected_message{std::nullopt, si_right_minor, event_wrong_minor.event_id_,
                                           vsomeip::message_type_e::MT_NOTIFICATION, std::vector<uint8_t>({0x5, 0x3})};
    ASSERT_TRUE(ecu_one_client_two->message_record_.wait_for(expected_message)) << ecu_one_client_two->message_record_;
}

TEST_F(test_boardnet_helper, local_offer_rejected_when_already_offered_remotely) {
    // A local app offering a service instance already offered remotely must be rejected.

    start_all_apps();
    auto* ecu_one_server = start_application(ecu_one_server_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(ecu_one_server));

    // ECU two offers first, so router_one learns the instance as remote.
    ecu_two_server_->offer(boardnet_interface_);
    ecu_one_client_->request_service(service_instance_);
    ASSERT_TRUE(await_service(ecu_one_client_));

    // Local app on ECU one tries to offer the same instance; must be rejected.
    ecu_one_server->offer(boardnet_interface_);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Only the remote provider owns it: stopping it makes the client unavailable.
    ecu_two_server_->stop_offer(service_instance_);
    ASSERT_TRUE(await_service(ecu_one_client_, service_availability::unavailable(service_instance_)));
}

TEST_F(test_boardnet_helper, stop_offer_of_rejected_local_offer_keeps_remote_provider) {

    start_all_apps();
    auto* ecu_one_server = start_application(ecu_one_server_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(ecu_one_server));

    ecu_two_server_->offer(boardnet_interface_);
    ecu_one_client_->request_service(service_instance_);
    ASSERT_TRUE(await_service(ecu_one_client_));
    ASSERT_TRUE(subscribe_to_event(ecu_one_client_));

    ecu_one_server->offer(boardnet_interface_);
    ASSERT_TRUE(wait_for_command(ecu_one_server_name_, router_one_name_, protocol::id_e::OFFER_SERVICE_ID, socket_role::server));

    ecu_one_server->stop_offer(service_instance_);
    // Same connection, so the router has handled the STOP_OFFER once this request is answered.
    ecu_one_server->request_service(service_instance_);
    ASSERT_TRUE(await_service(ecu_one_server));

    ecu_two_server_->send_event(offered_event_, {0x15, 0x36});
    message_checker const expected_event{std::nullopt, service_instance_, offered_event_.event_id_,
                                         vsomeip::message_type_e::MT_NOTIFICATION, std::vector<uint8_t>({0x15, 0x36})};
    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for(expected_event)) << ecu_one_client_->message_record_;
    EXPECT_TRUE(await_service(ecu_one_client_));
}

TEST_F(test_boardnet_helper, rejected_local_offer_is_accepted_after_stop_offer_once_remote_is_gone) {

    start_all_apps();
    auto* ecu_one_server = start_application(ecu_one_server_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(ecu_one_server));

    ecu_two_server_->offer(boardnet_interface_);
    ecu_one_client_->request_service(service_instance_);
    ASSERT_TRUE(await_service(ecu_one_client_));

    ecu_one_server->offer(boardnet_interface_);
    ASSERT_TRUE(wait_for_command(ecu_one_server_name_, router_one_name_, protocol::id_e::OFFER_SERVICE_ID, socket_role::server));

    // The rejected local offer does not take over.
    ecu_two_server_->stop_offer(service_instance_);
    ASSERT_TRUE(await_service(ecu_one_client_, service_availability::unavailable(service_instance_)));

    ecu_one_server->stop_offer(service_instance_);
    ASSERT_TRUE(wait_for_command(ecu_one_server_name_, router_one_name_, protocol::id_e::STOP_OFFER_SERVICE_ID, socket_role::server));

    ecu_one_server->offer(boardnet_interface_);
    EXPECT_TRUE(await_service(ecu_one_client_));
}

TEST_F(test_boardnet_helper, repeated_stop_offer_reaches_the_router_once) {

    start_all_apps();
    auto record = command_record::create();
    set_custom_command_handler(ecu_one_server_name_, router_one_name_, record->create_collector(ecu_one_server_name_), socket_role::client);
    set_custom_command_handler(router_one_name_, ecu_one_server_name_, record->create_collector(ecu_one_server_name_), socket_role::server);
    auto* ecu_one_server = start_application(ecu_one_server_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(ecu_one_server));

    ecu_one_client_->request_service(service_instance_);
    ecu_one_server->offer(boardnet_interface_);
    ASSERT_TRUE(await_service(ecu_one_client_));

    ecu_one_server->stop_offer(service_instance_);
    ecu_one_server->stop_offer(service_instance_);
    ecu_one_server->stop_offer(service_instance_);
    ASSERT_TRUE(await_service(ecu_one_client_, service_availability::unavailable(service_instance_)));

    // Same connection, so the earlier stop-offers have been handled once the re-offer is visible.
    ecu_one_server->offer(boardnet_interface_);
    ASSERT_TRUE(await_service(ecu_one_client_));
    EXPECT_EQ(record->count(protocol::id_e::STOP_OFFER_SERVICE_ID), 1u) << *record;
}

TEST_F(test_boardnet_helper, subscription_without_own_offer) {
    // Regression test for race condition where a subscription nack is sent due to service info not being ready to accept remote
    // subscriptioins. This occured with previous implementation that controlled if remote subscriptions were able to be accecpted if the
    // offer sent by the ECU was also received by the own offering ECU (check_sent_messages). On some non-deterministic scenarios, partner
    // ECUs could receive the the offer and send a subscribe without the offering ECU handled its own offer, this would lead a subscription
    // nack.

    // To replicate the behavior of the offering ECU "delaying/not receiving" its own offer, we're blocking all multicast joins for this
    // router.
    ignore_router_all_multicast_joins(router_two_name_, true);

    // Observe SD traffic received on ecu_one's unicast SD endpoint.
    auto sd_gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {ecu_one_sd_comm_, router_one_name_}, sd_gate->get_data_pipe()));

    // Create router and clients.
    start_all_apps();

    // Client requests service and subscribes to it.
    ecu_one_client_->request_service(service_instance_);
    ecu_one_client_->subscribe_field(offered_field_);

    // Server offers service.
    ecu_two_server_->offer(boardnet_interface_);

    // Previously, this would fail as a subscription nack would be sent.
    EXPECT_FALSE(sd_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 0}, std::chrono::seconds(1)));
}

TEST_F(test_boardnet_helper, offer_service_before_event) {
    /// Test subscription handling when the event/field offering is delayed from the service offer.

    // Observe SD traffic received on ecu_one's unicast SD endpoint.
    auto sd_gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {ecu_one_sd_comm_, router_one_name_}, sd_gate->get_data_pipe()));

    start_all_apps();

    // Client requests service and subscribes to it
    ecu_one_client_->request_service(service_instance_);
    ecu_one_client_->subscribe_field(offered_field_);

    // Server offers service. SD offers are sent.
    ecu_two_server_->offer(boardnet_interface_.instance_);

    // Client receives service availability and tries to subscribe to field, NACK must be received.
    EXPECT_TRUE(sd_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 0}));
    EXPECT_FALSE(sd_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 3}, std::chrono::milliseconds(500)));

    // Release service
    ecu_one_client_->release_service(service_instance_);

    // Offer events and fields
    for (auto const& event : boardnet_interface_.events_) {
        ecu_two_server_->offer_event(boardnet_interface_.instance_, event);
    }
    for (auto const& field : boardnet_interface_.fields_) {
        ecu_two_server_->offer_field(boardnet_interface_.instance_, field);
    }

    // Request and subscribe again.
    ecu_one_client_->request_service(service_instance_);
    ecu_one_client_->subscribe_field(offered_field_);

    ecu_two_server_->send_event(offered_field_, {0x5, 0x3});

    // Subscription must eventually succeed. A transient NACK can still occur here while SD
    // state converges (e.g. a resubscribe racing with the server's event registration), so we
    // don't fail on that alone - only once subscribed do we require the state to be settled.
    ASSERT_TRUE(ecu_one_client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));
    sd_gate->block_at({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 0});
    EXPECT_FALSE(sd_gate->wait_for_blocked(std::chrono::seconds(1)));
    sd_gate->block(false);

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
}

TEST_F(test_boardnet_helper, offer_event_before_service) {
    /// Test subscription handling when the event/field are offered before the service.

    // Observe SD traffic received on ecu_one's unicast SD endpoint.
    auto sd_gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {ecu_one_sd_comm_, router_one_name_}, sd_gate->get_data_pipe()));

    start_all_apps();

    // Client requests service and subscribes to it
    ecu_one_client_->request_service(service_instance_);
    ecu_one_client_->subscribe_field(offered_field_);

    // Offer events and fields
    for (auto const& event : boardnet_interface_.events_) {
        ecu_two_server_->offer_event(boardnet_interface_.instance_, event);
    }
    for (auto const& field : boardnet_interface_.fields_) {
        ecu_two_server_->offer_field(boardnet_interface_.instance_, field);
    }

    // No ACK or NACK should be received, SD must not offer service only based on event and field.
    EXPECT_FALSE(sd_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 0}, std::chrono::seconds(1)));
    EXPECT_FALSE(sd_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 3}, std::chrono::seconds(1)));

    // Server offers service.
    ecu_two_server_->offer(boardnet_interface_.instance_);

    // Successful subscription.
    EXPECT_FALSE(sd_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 0}, std::chrono::seconds(1)));
    EXPECT_TRUE(sd_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 3}));
    EXPECT_TRUE(ecu_one_client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)));

    ecu_two_server_->send_event(offered_field_, {0x5, 0x3});

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
}

TEST_F(test_boardnet_helper, wildcard_requester_receives_events_of_a_remote_instance) {

    start_all_apps();

    ecu_one_client_->request_service({.service_ = service_instance_.service_,
                                      .instance_ = vsomeip::ANY_INSTANCE,
                                      .major_ = service_instance_.major_,
                                      .minor_ = service_instance_.minor_});
    ecu_two_server_->offer(boardnet_interface_);

    ASSERT_TRUE(await_service(ecu_one_client_)) << "the wildcard request must report the concrete instance available";

    ASSERT_TRUE(subscribe_to_field(ecu_one_client_)) << "Subscription failed." << "\nRecord: " << ecu_one_client_->subscription_record_;

    ecu_two_server_->send_event(offered_field_, {0x5, 0x3});

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
}

TEST_F(test_boardnet_helper, initial_event_received_after_availability_flap) {

    /**
     * Regression test for the race condition in routing_manager_impl::subscribe()
     * where the `if (inserted)` guard around `discovery_->subscribe()` prevents
     * the SD subscribe from being sent when the subscriber is already present in
     * the eventgroups_ set (inserted=false).
     *
     * The subscriber ends up in the set WITHOUT a corresponding SD subscribe
     * having been sent when subscribe() is called during a brief availability
     * flap: add_routing_info adds the service → del_routing_info immediately
     * removes it.  Between those two operations the ROUTING_INFO(ADD_SERVICE)
     * is dispatched to the client.  When the client's pending subscription fires
     * (on seeing ADD_SERVICE), the SUBSCRIBE command arrives at
     * routing_manager_impl AFTER del_routing_info has already removed the
     * service from services_.  So:
     *   - add_subscriber()  → inserted=true  (set was cleared by del_routing_info)
     *   - find_service()    → null            (service gone from services_)
     *   - discovery_->subscribe() NOT called
     *   - subscriber STUCK in eventgroups_ set
     *
     * When the service truly comes back and the client re-subscribes:
     *   - add_subscriber()  → inserted=false  (already in set from the flap)
     *   - if (inserted) block SKIPPED entirely
     *   - discovery_->subscribe() NOT called  ← root cause
     *   - server never delivers the initial event → timeout
     *
     * The gate defers ROUTING_INFO(ADD_SERVICE) delivery to the client until
     * AFTER del_routing_info has removed the service from services_, making
     * the race deterministic without valgrind.
     */

    // -------------------------------------------------------------------------
    // Phase 1: establish baseline subscription and receive initial event
    // -------------------------------------------------------------------------
    router_two_ = start_application(router_two_name_, "ecu_two.json");
    ecu_two_server_ = start_application(ecu_two_server_name_, "ecu_two.json");
    router_one_ = start_application(router_one_name_, "ecu_one.json");

    auto gate = command_gate::create();
    ASSERT_TRUE(setup_data_pipe(ecu_one_client_name_, router_one_name_, socket_role::client, gate->get_data_pipe()));

    ecu_one_client_ = start_application(ecu_one_client_name_, "ecu_one.json");

    ASSERT_TRUE(successfully_registered(router_two_));
    ASSERT_TRUE(successfully_registered(router_one_));
    ASSERT_TRUE(successfully_registered(ecu_two_server_));
    ASSERT_TRUE(successfully_registered(ecu_one_client_));

    ecu_one_client_->request_service(service_instance_);
    ecu_two_server_->offer(boardnet_interface_);
    ecu_two_server_->send_event(offered_field_, {0x01});

    ecu_one_client_->subscribe_field(offered_field_);
    ASSERT_TRUE(ecu_one_client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_field_)))
            << "Initial subscription must be acknowledged";

    message_checker const initial_checker{std::nullopt, service_instance_, offered_field_.event_id_,
                                          vsomeip::message_type_e::MT_NOTIFICATION, std::vector<unsigned char>{0x01}};
    ASSERT_TRUE(ecu_one_client_->message_record_.wait_for(initial_checker)) << "Client must receive initial event with value {0x01}";

    // -------------------------------------------------------------------------
    // Phase 2: trigger the availability flap
    //
    // Sequence at routing_manager_impl (router_one) side:
    //   (a) stop_offer (first)  → del_routing_info: subscriber cleared, service gone
    //       ROUTING_INFO(DEL_SERVICE) → client sees UNAVAILABLE  [delivered normally]
    //       NOTE: we then wait > cyclic_offer_delay before (c). Otherwise the
    //       SD STOP_OFFER graceful window would suppress the
    //       second OFFER and router_one would never emit ADD_SERVICE.
    //   (b) Arm gate to block on first ROUTING_INFO from router_one
    //   (c) re-offer            → router_one calls add_routing_info:
    //       service in services_; ROUTING_INFO(ADD_SERVICE) → blocked by gate
    //   (d) wait_for_blocked()  → ADD_SERVICE held in gate; service IS in services_
    //   (e) stop_offer (second) → del_routing_info: service GONE from services_;
    //       ROUTING_INFO(DEL_SERVICE) also buffered in gate
    //   (f) sleep(200ms)        → del_routing_info guaranteed to have completed
    //   (g) gate releases → client processes ADD_SERVICE + DEL_SERVICE:
    //       ADD_SERVICE → on_availability(true) → SUBSCRIBE sent
    //         ↳ routing_manager_impl::subscribe():
    //             inserted = add_subscriber()  → TRUE  (set cleared by del_routing_info (e))
    //             find_service()               → NULL  (service gone from (e))
    //             discovery_->subscribe()  NOT called
    //             subscriber STUCK in eventgroups_ set
    //       DEL_SERVICE → on_availability(false)
    // -------------------------------------------------------------------------

    ecu_one_client_->availability_record_.clear();
    ecu_one_client_->message_record_.clear();

    // (a) First stop_offer: DEL_SERVICE delivered to client normally.
    ecu_two_server_->stop_offer(service_instance_);
    ASSERT_TRUE(ecu_one_client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)))
            << "Client must see service as unavailable after stop_offer";

    // Wait out the SD STOP_OFFER graceful window: an offer within cyclic_offer_delay
    // would be suppressed and no ADD_SERVICE would reach router_one (gate would never trigger).
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));

    // (b) Arm gate to block on the first ROUTING_INFO from router_one.
    gate->block_at(protocol::id_e::ROUTING_INFO_ID);

    // (c) Re-offer: router_one calls add_routing_info and sends ADD_SERVICE.
    ecu_two_server_->offer(boardnet_interface_);

    // (d) Wait until ADD_SERVICE is captured inside the gate.
    ASSERT_TRUE(gate->wait_for_blocked()) << "Gate must have captured the ADD_SERVICE ROUTING_INFO";

    // (e) Stop again: del_routing_info runs; service is now GONE from services_.
    ecu_two_server_->stop_offer(service_instance_);

    // (f) Give router_one's SD thread time to process the STOP_OFFER and complete
    // del_routing_info so the service is definitely absent from services_.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // (g) Release gate: client receives ADD_SERVICE (stale) + DEL_SERVICE.
    //     ADD_SERVICE → on_availability(true) → SUBSCRIBE → inserted=true, find_service=null
    //                                         → subscriber stuck, no SD subscribe sent
    //     DEL_SERVICE → on_availability(false)
    ecu_one_client_->availability_record_.clear();
    gate->block(false);

    ASSERT_TRUE(ecu_one_client_->availability_record_.wait_for_any(service_availability::available(service_instance_)))
            << "Client must briefly see stale availability (ADD_SERVICE processed)";
    ASSERT_TRUE(ecu_one_client_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)))
            << "Client must end up unavailable (DEL_SERVICE processed)";

    // -------------------------------------------------------------------------
    // Phase 3: real offer — verify the initial event IS delivered
    // -------------------------------------------------------------------------
    ecu_one_client_->message_record_.clear();

    ecu_two_server_->offer(boardnet_interface_);
    ecu_two_server_->send_event(offered_field_, {0x02});

    message_checker const resubscribe_checker{std::nullopt, service_instance_, offered_field_.event_id_,
                                              vsomeip::message_type_e::MT_NOTIFICATION, std::vector<unsigned char>{0x02}};
    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for(resubscribe_checker))
            << "Client must receive initial event after availability flap.";
}

struct test_field_routing : test_boardnet_helper { };

TEST_F(test_field_routing, test_routing_with_str_on_server_side) {

    // 1. start applications (ECU one (Router+Client) , ECU two (Router+Server))
    // 2. Server offers the boardnet interface
    // 3. Client subscribes to the boardnet interface
    // 4. ECU two is suspended
    // 5. Client should see the service as unavailable
    // 6. ECU two is suspended for 250ms
    // 7. ECU two is resumed
    // 8. ECU one should see the service as available again
    // 9. Client should auto subscribe again

    // 1.
    start_all_apps();

    // 2.
    ecu_two_server_->offer(boardnet_interface_);

    // 3.
    ecu_one_client_->request_service(service_instance_);
    ASSERT_TRUE(subscribe_to_event(ecu_one_client_));

    // 4.
    router_two_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);

    // 5.
    // once we are suspended, ECU two sends STOP OFFERs to the 'boardnet'
    // ECU one, will process these offers, the routing info is removed by the router (ECU one)
    // and therefore, it is expected the router to notify the client about the service unavailability
    ASSERT_TRUE(await_service(ecu_one_client_, service_availability::unavailable(service_instance_)));

    // 6.
    // This delay is purposely added to simulate a 'suspend'
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    // 7.
    router_two_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    // 8.
    // Note there is no need to re-offer the service
    // Once ECU two is resumed, it will re-offer the 'boardnet' service
    // The service should be automatically available without even to re-request the client side
    ASSERT_TRUE(await_service(ecu_one_client_));

    // 9.
    // Once the service is available again, the client should auto-subscribe again to the offered event
    ASSERT_TRUE(ecu_one_client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_)));
}

TEST_F(test_field_routing, test_routing_with_str_on_client_side) {

    // 1. start applications (ECU one (Router+Client) , ECU two (Router+Server))
    // 2. Server offers the boardnet interface
    // 3. Client subscribes to the boardnet interface
    // 4. ECU one is suspended
    // 5. Client should see the service as unavailable
    // 6. ECU one is suspended for 250ms
    // 7. ECU one is resumed
    // 8. ECU one should see the service as available again
    // 9. Client should auto subscribe again

    // 1.
    start_all_apps();

    // 2.
    ecu_two_server_->offer(boardnet_interface_);

    // 3.
    ecu_one_client_->request_service(service_instance_);
    ASSERT_TRUE(subscribe_to_event(ecu_one_client_));

    // 4.
    router_one_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);

    // 5.
    // even though ECU two did not suspend, the client should regardless see the service as unavailable
    // once we are suspended, del_routing_info is called for the 'boardnet' services
    ASSERT_TRUE(await_service(ecu_one_client_, service_availability::unavailable(service_instance_)));

    // 6.
    // This delay is purposely added to simulate a 'suspend'
    std::this_thread::sleep_for(std::chrono::milliseconds(250));

    // 7.
    router_one_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    // 8.
    // Boardnet offers by ECU two, will now process normally once resumed and service discovery is started again
    ASSERT_TRUE(await_service(ecu_one_client_));

    // 9.
    // Once the service is available again, the client should now be able to subscribe again
    ASSERT_TRUE(ecu_one_client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_)));
}

TEST_F(test_field_routing, server_router_router_client) {
    start_all_apps();

    ecu_one_client_->subscribe(boardnet_interface_);
    ecu_two_server_->offer(boardnet_interface_);
    ecu_two_server_->send_event(offered_field_, {0x5, 0x3});

    ASSERT_TRUE(await_service(ecu_one_client_));

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
}
TEST_F(test_field_routing, server_router_router) {
    router_two_ = start_application(router_two_name_, "ecu_two.json");
    ASSERT_TRUE(successfully_registered(router_two_));

    ecu_two_server_ = start_application(ecu_two_server_name_, "ecu_two.json");
    ASSERT_TRUE(ecu_two_server_ && ecu_two_server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    router_one_ = start_application(router_one_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(router_one_));

    router_one_->subscribe(boardnet_interface_);
    ecu_two_server_->offer(boardnet_interface_);
    ecu_two_server_->send_event(offered_field_, {0x5, 0x3});

    ASSERT_TRUE(await_service(router_one_));

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(router_one_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << router_one_->message_record_;
}
TEST_F(test_field_routing, router_router_client) {
    router_two_ = start_application(router_two_name_, "ecu_two.json");
    ASSERT_TRUE(successfully_registered(router_two_));

    router_one_ = start_application(router_one_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(router_one_));
    ecu_one_client_ = start_application(ecu_one_client_name_, "ecu_one.json");
    ASSERT_TRUE(ecu_one_client_ && ecu_one_client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    ecu_one_client_->subscribe(boardnet_interface_);
    router_two_->offer(boardnet_interface_);
    router_two_->send_event(offered_field_, {0x5, 0x3});

    ASSERT_TRUE(await_service(ecu_one_client_));

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
}
TEST_F(test_field_routing, router_router) {
    router_two_ = start_application(router_two_name_, "ecu_two.json");
    ASSERT_TRUE(successfully_registered(router_two_));

    router_one_ = start_application(router_one_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(router_one_));

    router_one_->subscribe(boardnet_interface_);
    router_two_->offer(boardnet_interface_);
    router_two_->send_event(offered_field_, {0x5, 0x3});

    ASSERT_TRUE(await_service(router_one_));

    field_checker_.payload_ = {0x5, 0x3};
    EXPECT_TRUE(router_one_->message_record_.wait_for_last(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << router_one_->message_record_;
}

struct test_shadow_events : test_boardnet_helper {
    void offer_event() {
        ASSERT_EQ(offered_event_.eventgroup_id_, offered_field_.eventgroup_id_);
        ecu_two_server_->offer_event(offered_event_.si_, offered_event_.to_event_spec());
    }
    void offer_field() {
        ASSERT_EQ(offered_event_.eventgroup_id_, offered_field_.eventgroup_id_);
        ecu_two_server_->offer_field(offered_field_.si_, offered_field_.to_event_spec());
    }
    void subscribe_to_event() { ecu_one_client_->subscribe_event(offered_event_); }
    void subscribe_to_field() { ecu_one_client_->subscribe_field(offered_field_); }

    void send_event() { ecu_two_server_->send_event(offered_event_, event_payload_); }
    void send_field() { ecu_two_server_->send_event(offered_field_, field_payload_); }

    std::vector<unsigned char> const field_payload_{0x22, 0x22};
    std::vector<unsigned char> const event_payload_{0x11, 0x11};
    message_checker const field_checker_{std::nullopt, service_instance_, offered_field_.event_id_,
                                         vsomeip::message_type_e::MT_NOTIFICATION, field_payload_};
    message_checker const event_checker_{std::nullopt, service_instance_, offered_event_.event_id_,
                                         vsomeip::message_type_e::MT_NOTIFICATION, event_payload_};
};
TEST_F(test_shadow_events, permute_eventgroup_sub_canonical_order) {
    start_all_apps();
    offer_event();
    offer_field();
    ecu_two_server_->offer(service_instance_);

    ecu_one_client_->request_service(service_instance_);
    subscribe_to_event();
    subscribe_to_field();

    send_field();
    ASSERT_TRUE(ecu_one_client_->message_record_.wait_for_any(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
    send_event();
    ASSERT_TRUE(ecu_one_client_->message_record_.wait_for_any(event_checker_))
            << "Failed to receive event." << "\nRecord: " << ecu_one_client_->message_record_;
}
TEST_F(test_shadow_events, permute_eventgroup_sub_subscribe_to_field_after_event) {
    start_all_apps();
    offer_event();
    offer_field();
    ecu_two_server_->offer(service_instance_);

    ecu_one_client_->request_service(service_instance_);
    subscribe_to_event();
    ASSERT_TRUE(ecu_one_client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_)));

    send_event();
    ASSERT_TRUE(ecu_one_client_->message_record_.wait_for_any(event_checker_))
            << "Failed to receive event." << "\nRecord: " << ecu_one_client_->message_record_;

    subscribe_to_field();
    send_field();
    ASSERT_TRUE(ecu_one_client_->message_record_.wait_for_any(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
}

TEST_F(test_shadow_events, permute_eventgroup_sub_subscribe_to_field_with_init_value_after_event) {
    start_all_apps();
    offer_event();
    offer_field();
    ecu_two_server_->offer(service_instance_);
    send_field();

    ecu_one_client_->request_service(service_instance_);
    subscribe_to_event();
    ASSERT_TRUE(ecu_one_client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_)));

    send_event();
    ASSERT_TRUE(ecu_one_client_->message_record_.wait_for_any(event_checker_))
            << "Failed to receive event." << "\nRecord: " << ecu_one_client_->message_record_;

    subscribe_to_field();
    ASSERT_TRUE(ecu_one_client_->message_record_.wait_for_any(field_checker_))
            << "Failed to receive field event." << "\nRecord: " << ecu_one_client_->message_record_;
}
TEST_F(test_boardnet_helper, test_boardnet_subscription_selective_event) {
    /**
     * When we receive multiple selective event subscriptions simultaneously
     * for the same Service/Instance/Eventgroup,the first thread adds the
     * client to the map and uses that map to process the subscription,
     * but another thread may start processing the next subscription, adding
     * the client to the map and starting to process with the current state
     * of the map, causing the ACK subscription not to be sent because the
     * second subscription, when it started, did not have the client from the
     * first subscription marked as ACK, leaving one client always in PENDING.
     * To replicate the issue, it is necessary to ensure that the SUBSCRIBE_ACK
     * from the previous subscription is processed while the next subscription
     * is being processed, so that the client map for each subscription does
     * not yet have the ACK information from the previous client.
     **/

    router_two_ = start_application(router_two_name_, "ecu_two.json");
    ASSERT_TRUE(successfully_registered(router_two_)) << "Router_two did not register";

    auto ecu_two_client = start_application(ecu_two_client_name_, "ecu_two.json");
    ASSERT_TRUE(successfully_registered(ecu_two_client)) << "ECU_two_C1 did not register";

    router_one_ = start_application(router_one_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(router_one_)) << "Router_one did not register";

    auto ecu_one_server = start_application(ecu_one_server_name_, "ecu_one.json");
    ASSERT_TRUE(successfully_registered(ecu_one_server)) << "ECU_one_C1 did not register";

    router_two_->request_service(service_instance_);
    ecu_two_client->request_service(service_instance_);

    ecu_one_server->offer_event(offered_event_.si_, offered_event_.to_event_spec());
    ecu_one_server->offer(service_instance_);

    // Wait for service availability on all clients
    ASSERT_TRUE(router_two_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << "Router_two did not see service availability";
    ASSERT_TRUE(ecu_two_client->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << "ECU_two_C1 did not see service availability";

    // Get Client IDs from applications
    const uint16_t router_two_id = router_two_->get_client_id();

    // Create the blocker and set up the handler ONCE
    ack_blocker blocker;

    // Handler for SUBSCRIBE_ACK (ecu_one_server -> router_one_)
    set_custom_command_handler(ecu_one_server_name_, router_one_name_, std::ref(blocker), socket_role::client);

    // Handler for SUBSCRIBE tracking
    set_custom_command_handler(
            ecu_one_server_name_, router_one_name_,
            [&blocker](command_message const& _cmd) {
                if (_cmd.id_ == protocol::id_e::SUBSCRIBE_ID) {
                    {
                        std::scoped_lock lock(blocker.mtx_);
                        ++blocker.subscribe_counter_;
                        blocker.cv_subscribe_.notify_all();
                    }
                }
                return false; // Don't block
            },
            socket_role::server);

    // Register which clients we want to block
    blocker.block_client(router_two_id);

    // Subscribe all three clients - ACKs will be blocked automatically
    router_two_->subscribe_selective(offered_event_);

    // Wait for SUBSCRIBE ACK message of router_two_ to be blocked on ecu_one_server
    blocker.wait_for_client_blocked(router_two_id);

    ecu_two_client->subscribe_selective(offered_event_);

    // Wait for SUBSCRIBE message of ecu_two_client to be sent to ecu_one_server
    blocker.wait_for_subscribe_count(2);
    // Release client 1's SUBSCRIPTION ACK to allow it to proceed
    blocker.release_client(router_two_id);

    // Block SD messages from ECU TWO to ECU ONE to prevent more subscriptions to be sent
    ASSERT_TRUE(delay_boardnet_sending(ecu_two_sd_comm_, true));

    // Wait for subscription confirmations
    ASSERT_TRUE(router_two_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_)))
            << "Router two subscription confirmation failed";

    ASSERT_TRUE(ecu_two_client->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(offered_event_)))
            << "ECU two C1 subscription confirmation failed";

    // Unblock SD communication from ECU TWO to ECU ONE
    ASSERT_TRUE(delay_boardnet_sending(ecu_two_sd_comm_, false));

    ecu_one_server->stop_offer(service_instance_);
}

struct guest_offering : public base_fake_socket_fixture {
    ecu_setup ecu_one_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_config{boardnet::ecu_two_config}.add_interface({interfaces::boardnet::service_3344}),
                       *socket_manager_};
};

TEST_F(guest_offering, guests_provide_and_consume_interface) {
    // add anonymous guest client to both ecus
    ecu_one_.add_guest({"guest_client", std::nullopt});
    ecu_two_.add_guest({"guest_server", std::nullopt});
    // setup both configurations for all apps
    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    // ecu_two offers the service on the boardnet
    auto* server = ecu_two_.apps_["guest_server"];
    server->offer(interfaces::boardnet::service_3344);

    // ecu_one's dynamic client subscribes to it
    auto* client = ecu_one_.apps_["guest_client"];
    client->subscribe(interfaces::boardnet::service_3344);

    EXPECT_TRUE(client->availability_record_.wait_for_last(service_availability::available(interfaces::boardnet::service_3344.instance_)));
    // wait_for_any, because we also subscribe for the event and this might come in last
    EXPECT_TRUE(client->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(
            event_ids{interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.fields_[0]})));
}

TEST_F(guest_offering, replicate_vhal_behavior) {
    // Replication of VHAL behavior, where a service is stopped and offered again during high CPU loads or whatever other situation that
    // might introduce any kind of scheduling delay in vsomeip, the daemon could processes an incoming subscription request triggered by
    // offers sent previously of the stop offer, and internally the service is offered again, but any offer have yet to be sent by SD,
    // vsomeip would respond with a SubscribeACK and sends the initial event, though the other ecu will ignore it as at that moment it
    // doesn't receive the offer.

    // Create router and clients.
    ecu_one_.add_guest({"guest_client", std::nullopt});
    ecu_two_.add_guest({"guest_server", std::nullopt});

    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* server = ecu_two_.apps_["guest_server"];
    auto* client = ecu_one_.apps_["guest_client"];

    // Create and setup sd gates to replicate high scheduling delays in network stack.
    std::shared_ptr<someip_gate> router_one_multicast_sd_gate = someip_gate::create();
    std::shared_ptr<someip_gate> router_one_sending_sd_gate = someip_gate::create();
    // Observe SD traffic received on ecu_one's unicast SD endpoint (e.g. the SubscribeAck).
    std::shared_ptr<someip_gate> router_one_unicast_sd_receive_gate = someip_gate::create();

    boost::asio::ip::udp::endpoint const multicast_ep{boost::asio::ip::make_address("224.224.224.0"), ecu_one_.sd_endpoint().port()};
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {multicast_ep, router_one_name_}, router_one_multicast_sd_gate->get_data_pipe()));
    ASSERT_TRUE(
            set_udp_data_pipe({ecu_one_.sd_endpoint(), router_one_name_}, udp_party::any(), router_one_sending_sd_gate->get_data_pipe()));
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {ecu_one_.sd_endpoint(), router_one_name_},
                                  router_one_unicast_sd_receive_gate->get_data_pipe()));

    // Block the offer to ensure the no client request is sent before the service is offered, as this would be the trigger a unicast offer,
    // so offer and when the datagram reaches the "network stack", allow the client to request the service.
    router_one_multicast_sd_gate->block_at({sd::entry_type_e::OFFER_SERVICE, 3}, 1);
    // Server offers service.
    server->offer(interfaces::boardnet::service_3344);
    ASSERT_TRUE(router_one_multicast_sd_gate->wait_for_blocked());
    router_one_multicast_sd_gate->block(false);
    // Client requests service and subscriptions must be blocked.
    router_one_sending_sd_gate->block_at({sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}, 1);
    client->request_service(interfaces::boardnet::service_3344.instance_);
    client->subscribe(interfaces::boardnet::service_3344);
    EXPECT_TRUE(client->availability_record_.wait_for_last(service_availability::available(interfaces::boardnet::service_3344.instance_)));
    // Subscription has been blocked by sender gate.
    ASSERT_TRUE(router_one_sending_sd_gate->wait_for_blocked());

    // Server stops offering the service, client needs to see it.
    server->stop_offer(interfaces::boardnet::service_3344.instance_);
    EXPECT_TRUE(
            client->availability_record_.wait_for_last(service_availability::unavailable(interfaces::boardnet::service_3344.instance_)));

    // Server offers again the service, though it must be blocked as the client can not receive it.
    router_one_multicast_sd_gate->block_at({sd::entry_type_e::OFFER_SERVICE, 3}, 1);
    server->offer(interfaces::boardnet::service_3344);
    // Set initial event.
    server->send_event({interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.fields_[0]}, {0x5, 0x3});
    // Offer blocked by receiving ecu one multicast sd endpoint.
    ASSERT_TRUE(router_one_multicast_sd_gate->wait_for_blocked(std::chrono::seconds(3)));

    // Release the client subscription and wait for the sub ack.
    router_one_sending_sd_gate->block(false);
    EXPECT_TRUE(router_one_unicast_sd_receive_gate->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 3}));

    // Initial event never received as the client endpoint has been destroyed when the stop offer was received.
    message expected_message{client_session{0, 1},
                             interfaces::boardnet::service_3344.instance_,
                             interfaces::boardnet::service_3344.fields_[0].event_id_,
                             vsomeip::message_type_e::MT_NOTIFICATION,
                             {0x5, 0x3}};
    EXPECT_FALSE(client->message_record_.wait_for_last(expected_message));
}

struct server_offering_multiple_fields : public base_fake_socket_fixture {

    // Custom interface with 10 fields
    std::vector<event_spec> const fields_specs_{
            {0x8002, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}, {0x8003, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE},
            {0x8004, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}, {0x8005, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE},
            {0x8006, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}, {0x8007, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE},
            {0x8008, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}, {0x8009, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE},
            {0x800a, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}, {0x800b, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    interface multi_field_service_{0x3344, {}, fields_specs_};
    ecu_config ecu_one_config_extended_{boardnet::ecu_one_config};
    ecu_config ecu_two_config_extended_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_config_extended_.add_interface({multi_field_service_}), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_config_extended_.add_interface({multi_field_service_}), *socket_manager_};

    void prepare_ecus_and_apps() {
        ecu_one_.add_guest({"guest_server", 0x1337});
        ecu_two_.add_guest({"guest_client", 0x1338});

        ecu_one_.prepare();
        ecu_two_.prepare();

        ecu_one_.start_apps();
        ecu_two_.start_apps();
    }
};

TEST_F(server_offering_multiple_fields, guests_provide_and_consume_multiple_fields) {
    // Purpose is purely to test the trivial scenario where there is a consumer that is interested in
    // multiple fields of the same service, and the provider offers all these fields together.
    // This is to verify that there are no issues with the handling of multiple fields in the
    // same service, and that the client can receive events from all these fields without any problem.

    prepare_ecus_and_apps();

    auto* server = ecu_one_.apps_["guest_server"];
    server->offer(multi_field_service_);

    // We need it to set the respective payloads for the events of each field,
    // so we send them before subscribing, they should be cached and delivered once the subscription is done
    for (size_t i = 0; i < fields_specs_.size(); ++i) {
        std::vector<unsigned char> payload{static_cast<unsigned char>(0x10 + i), static_cast<unsigned char>(i)};
        server->send_event({multi_field_service_.instance_, multi_field_service_.fields_[i]}, payload);
    }

    // ecu_one's dynamic client subscribes to all 10 fields
    auto* client = ecu_two_.apps_["guest_client"];
    client->request_service(multi_field_service_.instance_);

    // Assert because it no longer makes sense to further continue with the test steps
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(interfaces::boardnet::service_3344.instance_)));

    // Note that the provider will be registering all the events
    // otherwise, initial events for all fields won't be received
    client->subscribe(multi_field_service_);

    // Verify client receives all 10 events using message_checker for flexible matching
    // These should be the cached events from before subscription
    for (size_t i = 0; i < fields_specs_.size(); ++i) {
        std::vector<unsigned char> expected_payload{static_cast<unsigned char>(0x10 + i), static_cast<unsigned char>(i)};
        message_checker checker{std::nullopt, multi_field_service_.instance_, multi_field_service_.fields_[i].event_id_,
                                vsomeip::message_type_e::MT_NOTIFICATION, expected_payload};
        EXPECT_TRUE(client->message_record_.wait_for_any(checker))
                << "Failed to receive event for field 0x" << std::hex << (multi_field_service_.fields_[0].event_id_ + i)
                << "\nRecord: " << client->message_record_.to_string();
    }
}

TEST_F(server_offering_multiple_fields, graceful_stop_offer) {
    // Tests the graceful stop offer mechanism, where after a STOP OFFER, the routing manager starts a timer during which new offers
    // for the same service are not propagated immediately, but deferred until the timer expires.

    prepare_ecus_and_apps();
    auto* server = ecu_one_.apps_["guest_server"];
    auto* client = ecu_two_.apps_["guest_client"];

    client->request_service(multi_field_service_.instance_);
    server->offer(multi_field_service_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_)));

    server->stop_offer(multi_field_service_.instance_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::unavailable(multi_field_service_.instance_)));

    client->availability_record_.clear();

    // Offer inside the graceful stop offer window: must NOT propagate immediately.
    server->offer(multi_field_service_);
    EXPECT_FALSE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_),
                                                            std::chrono::milliseconds(500)))
            << "Offer must not propagate during graceful stop-offer window.";

    // No further user-side calls: the routing manager must auto-emit the
    // deferred offer when the timer expires. Wait for offer delay cycle + initial wait phase.
    EXPECT_TRUE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_),
                                                           std::chrono::milliseconds(2600)))
            << "Pending in-window offer was not auto-emitted after graceful timeout.";
}

TEST_F(server_offering_multiple_fields, graceful_stop_offer_after_str) {
    // Tests the graceful stop offer mechanism, where the cycle STOP OFFER/OFFER happens right after a STR.
    prepare_ecus_and_apps();
    auto* server = ecu_one_.apps_["guest_server"];
    auto* router_one = ecu_one_.router_;
    auto* client = ecu_two_.apps_["guest_client"];

    client->request_service(multi_field_service_.instance_);

    router_one->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    router_one->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    server->offer(multi_field_service_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_)));

    server->stop_offer(multi_field_service_.instance_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::unavailable(multi_field_service_.instance_)));

    client->availability_record_.clear();

    // Offer inside the graceful stop offer window: must NOT propagate immediately.
    server->offer(multi_field_service_);
    // Wait at least initial wait phase (max default 100ms) + offer delay cycle (max default 500ms) + some margin.
    ASSERT_FALSE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_),
                                                            std::chrono::milliseconds(650)))
            << "Offer must not propagate during graceful stop-offer window.";

    // No further user-side calls: the routing manager must auto-emit the
    // deferred offer when the timer expires. Wait for offer delay cycle + initial wait phase.
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_),
                                                           std::chrono::milliseconds(2600)))
            << "Pending in-window offer was not auto-emitted after graceful timeout.";
}

TEST_F(server_offering_multiple_fields, graceful_stop_offer_before_str_) {
    // Tests the graceful stop offer mechanism, where the cycle STOP OFFER/OFFER happens right before a STR.
    prepare_ecus_and_apps();
    auto* server = ecu_one_.apps_["guest_server"];
    auto* router_one = ecu_one_.router_;
    auto* client = ecu_two_.apps_["guest_client"];

    client->request_service(multi_field_service_.instance_);

    server->offer(multi_field_service_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_)));

    server->stop_offer(multi_field_service_.instance_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::unavailable(multi_field_service_.instance_)));

    server->offer(multi_field_service_);
    // Offer inside the graceful stop-offer window must not propagate on its own.
    ASSERT_FALSE(client->availability_record_.wait_for_count(service_availability::available(multi_field_service_.instance_), 2,
                                                             std::chrono::milliseconds(100)))
            << "Offer must not propagate during graceful stop-offer window.";

    router_one->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    router_one->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    // Debounced offer are immediately propagated after a STR, so the offer must be received immediately.
    // Wait at least initial wait phase (max default 100ms) + offer delay cycle (max default 500ms) + some margin.
    ASSERT_TRUE(client->availability_record_.wait_for_count(service_availability::available(multi_field_service_.instance_), 2,
                                                            std::chrono::milliseconds(650)))
            << "Debounced offer must propagate immediately after a STR.";

    // The offer/stop offer cycle inside the window must not have triggered any other availability change.
    EXPECT_TRUE(client->availability_record_.equals({service_availability::available(multi_field_service_.instance_),
                                                     service_availability::unavailable(multi_field_service_.instance_),
                                                     service_availability::available(multi_field_service_.instance_)}))
            << client->availability_record_;
}

TEST_F(server_offering_multiple_fields, graceful_stop_offer_before_and_after_str) {
    // Tests the graceful stop offer mechanism, where the cycle STOP OFFER/OFFER happens before and after a STR.
    prepare_ecus_and_apps();
    auto* server = ecu_one_.apps_["guest_server"];
    auto* router_one = ecu_one_.router_;
    auto* client = ecu_two_.apps_["guest_client"];

    client->request_service(multi_field_service_.instance_);

    server->offer(multi_field_service_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_)));

    server->stop_offer(multi_field_service_.instance_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::unavailable(multi_field_service_.instance_)));

    server->offer(multi_field_service_);
    // Offer inside the graceful stop-offer window must not propagate on its own.
    ASSERT_FALSE(client->availability_record_.wait_for_count(service_availability::available(multi_field_service_.instance_), 2,
                                                             std::chrono::milliseconds(100)))
            << "Offer must not propagate during graceful stop-offer window.";

    router_one->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    router_one->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    // Debounced offer are immediately propagated after a STR, so the offer must be received immediately.
    // Wait at least initial wait phase (max default 100ms) + offer delay cycle (max default 500ms) + some margin.
    ASSERT_TRUE(client->availability_record_.wait_for_count(service_availability::available(multi_field_service_.instance_), 2,
                                                            std::chrono::milliseconds(650)))
            << "Debounced offer must propagate immediately after a STR.";

    server->stop_offer(multi_field_service_.instance_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::unavailable(multi_field_service_.instance_)));

    server->offer(multi_field_service_);
    // Wait at least initial wait phase (max default 100ms) + offer delay cycle (max default 500ms) + some margin.
    ASSERT_FALSE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_),
                                                            std::chrono::milliseconds(650)));

    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(multi_field_service_.instance_),
                                                           std::chrono::milliseconds(2500)));

    // Both offer/stop offer cycles inside the window must not have triggered any other availability change.
    EXPECT_TRUE(client->availability_record_.equals({service_availability::available(multi_field_service_.instance_),
                                                     service_availability::unavailable(multi_field_service_.instance_),
                                                     service_availability::available(multi_field_service_.instance_),
                                                     service_availability::unavailable(multi_field_service_.instance_),
                                                     service_availability::available(multi_field_service_.instance_)}))
            << client->availability_record_;
}

struct tcp_notifications : public base_fake_socket_fixture {

    // Custom interface with a service that has events being notified via tcp and udp
    std::vector<event_spec> const event_specs_both_{{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE},
                                                    {0x8002, {0x2}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    interface both_interface{0x3345, {}, event_specs_both_};
    // Second service to check if offering two services via tcp does not cause issues
    interface second_interface{0x3346, {}, event_specs_both_};

    ecu_config ecu_one_config_tcp_cfg{boardnet::ecu_one_config};
    ecu_config ecu_two_config_tcp_cfg{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_config_tcp_cfg, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_config_tcp_cfg.add_interface({both_interface, second_interface}), *socket_manager_};

    event_ids tcp_offered_field{both_interface.instance_, both_interface.fields_[0]};
    event_ids udp_offered_field{both_interface.instance_, both_interface.fields_[1]};

    event_ids second_interface_tcp_offered_field{second_interface.instance_, second_interface.fields_[0]};
};

TEST_F(tcp_notifications, test_tcp_and_udp_boardnet_initial_event) {

    // Test steps:
    // 1. start applications (ECU one (Router+Client) , ECU two (Router+Server))
    // 2. Server offers the TCP+UDP boardnet interface and notifies
    // 3. Both ECU one apps (Router+Client) subscribe to the service,
    //    with the router subscribing via TCP and the client via UDP
    // 4. Both client should receive the notification

    // 1.
    ecu_one_.add_app(ecu_one_client_name_);
    ecu_two_.add_app(ecu_two_server_name_);
    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* router_one_ = ecu_one_.router_;
    auto* ecu_one_client_ = ecu_one_.apps_[ecu_one_client_name_];
    auto* ecu_two_server_ = ecu_two_.apps_[ecu_two_server_name_];

    // 2.
    std::vector<unsigned char> event_payload = {0x5, 0x3};

    ecu_two_server_->offer(both_interface);

    ecu_two_server_->send_event(tcp_offered_field, event_payload);
    ecu_two_server_->send_event(udp_offered_field, event_payload);
    ecu_two_server_->offer(second_interface);
    ecu_two_server_->send_event(second_interface_tcp_offered_field, event_payload);

    // 3.
    router_one_->request_service(both_interface.instance_);
    ecu_one_client_->request_service(both_interface.instance_);
    ecu_one_client_->request_service(second_interface.instance_);

    router_one_->subscribe_event({tcp_offered_field});
    ecu_one_client_->subscribe_event({udp_offered_field});
    ecu_one_client_->subscribe_event({second_interface_tcp_offered_field});

    // 4.
    message_checker tcp_checker{std::nullopt, both_interface.instance_, tcp_offered_field.event_id_,
                                vsomeip::message_type_e::MT_NOTIFICATION, event_payload};
    EXPECT_TRUE(router_one_->message_record_.wait_for_any(tcp_checker))
            << "Failed to receive tcp field" << "\nRecord: " << router_one_->message_record_;

    message_checker udp_checker{std::nullopt, both_interface.instance_, udp_offered_field.event_id_,
                                vsomeip::message_type_e::MT_NOTIFICATION, event_payload};

    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for_any(udp_checker))
            << "Failed to receive udp field" << "\nRecord: " << ecu_one_client_->message_record_;

    message_checker second_checker{std::nullopt, second_interface.instance_, second_interface_tcp_offered_field.event_id_,
                                   vsomeip::message_type_e::MT_NOTIFICATION, event_payload};

    EXPECT_TRUE(ecu_one_client_->message_record_.wait_for_any(second_checker))
            << "Failed to receive second field" << "\nRecord: " << ecu_one_client_->message_record_;
}

static ecu_config change_ecu_one_cfg_name(std::string name) {
    ecu_config cfg{boardnet::ecu_one_config};
    std::get<local_tcp_config>(*cfg.routing_config_).router_name_ = name;
    cfg.apps_[0].name_ = name;
    return cfg;
}

struct tcp_offers : public base_fake_socket_fixture {

    // Custom interface with a service that has events being notified via tcp and udp
    std::vector<event_spec> const event_specs_both_{{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE},
                                                    {0x8002, {0x2}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    interface both_interface{0x3345, {}, event_specs_both_};
    // Second service to check if offering two services via tcp does not cause issues
    interface second_interface{0x3346, {}, event_specs_both_};

    ecu_config ecu_one_config_tcp_cfg{change_ecu_one_cfg_name("rrouter_one")};
    ecu_config ecu_two_config_tcp_cfg{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_config_tcp_cfg, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_config_tcp_cfg.add_interface({both_interface, second_interface}), *socket_manager_};

    event_ids tcp_offered_field{both_interface.instance_, both_interface.fields_[0]};
    event_ids udp_offered_field{both_interface.instance_, both_interface.fields_[1]};

    event_ids second_interface_tcp_offered_field{second_interface.instance_, second_interface.fields_[0]};
};

// Regression test: io_contexts are registered by name when created, so the start order of
// the ECUs (and the alphabetical order of their names, "rrouter_one" vs "router_two") must
// not influence which io_context belongs to which router.
TEST_F(tcp_offers, auxiliary_context_slot_does_not_steal_router_io_context) {
    // ECU two starts FIRST.
    ecu_two_.add_app(ecu_two_server_name_);
    ecu_two_.prepare();
    ecu_two_.start_apps();
    auto* ecu_two_server_ = ecu_two_.apps_[ecu_two_server_name_];

    // ECU one starts SECOND.
    ecu_one_.add_app(ecu_one_client_name_);
    ecu_one_.prepare();
    ecu_one_.start_apps();

    auto* router_one_ = ecu_one_.router_;

    ecu_two_server_->offer(both_interface);

    // Verify end-to-end: router_one_ must be able to see the offered service.
    router_one_->request_service(both_interface.instance_);

    ASSERT_TRUE(router_one_->availability_record_.wait_for_last(service_availability::available(both_interface.instance_)))
            << "router_one_ (\"rrouter_one\") did not receive service availability — "
               "likely because its io_context was not properly assigned.";
}

struct length_field_too_big : public base_fake_socket_fixture {
    interface interface_tcp_{0x1234, {}, {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}}};
    interface interface_udp_{0x1235};

    method_t method_ = 0x8001;
    request request_tcp_{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, {}};
    message expected_reply_tcp_{
            client_session{0x100 /*client id*/, 1}, interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_RESPONSE, {}};

    request request_udp_{interface_udp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, {}};
    message expected_reply_udp_{
            client_session{0x100 /*client id*/, 1}, interface_udp_.instance_, method_, vsomeip::message_type_e::MT_RESPONSE, {}};

    ecu_config ecu_one_config_{boardnet::ecu_one_config};
    ecu_config ecu_two_config_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_config_, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_config_.add_interface({interface_tcp_, interface_udp_}), *socket_manager_};

    boost::asio::ip::udp::endpoint src_ep_ = boost::asio::ip::udp::endpoint(ecu_one_.config().unicast_ip_, 30491);
    boost::asio::ip::udp::endpoint dst_ep_ = boost::asio::ip::udp::endpoint(ecu_two_.config().unicast_ip_, 30502);
    boost::asio::ip::udp::endpoint multicast_ep_ = boost::asio::ip::udp::endpoint(boost::asio::ip::make_address("224.224.224.0"), 30490);

    [[nodiscard]] bool successfully_registered(app* _app) {
        return _app && _app->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED);
    }
};

TEST_F(length_field_too_big, length_field_too_big_tcp) {
    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* router_one_ = ecu_one_.router_;
    auto* router_two_ = ecu_two_.router_;

    router_two_->answer_request(request_tcp_, [] { return std::vector<unsigned char>{}; });
    router_two_->offer(interface_tcp_);
    router_one_->request_service(interface_tcp_.instance_);

    auto bad_request_payload = construct_someip_raw_message(static_cast<uint16_t>(interface_tcp_.instance_.service_), // service id
                                                            static_cast<uint16_t>(method_), // method id
                                                            static_cast<uint32_t>(0x04000000), // spoofed length
                                                            static_cast<uint16_t>(router_one_->get_client()), // client id
                                                            static_cast<uint16_t>(0x0001), // session id
                                                            static_cast<uint8_t>(0x01), // proto version
                                                            static_cast<uint8_t>(0x01), // iface version
                                                            static_cast<uint8_t>(0x00), // message type
                                                            static_cast<uint8_t>(0x00) // return code
    );

    ASSERT_TRUE(router_one_->availability_record_.wait_for_last(service_availability::available(interface_tcp_.instance_)));

    inject_message_tcp("router_one", "router_two", bad_request_payload);

    // will go AVAILABLE -> UNAVAILABLE -> AVAILABLE due to connection restart
    ASSERT_TRUE(router_one_->availability_record_.wait_for_sequence({service_availability::available(interface_tcp_.instance_),
                                                                     service_availability::unavailable(interface_tcp_.instance_),
                                                                     service_availability::available(interface_tcp_.instance_)}))
            << router_one_->availability_record_.to_string();
    ASSERT_FALSE(router_one_->message_record_.wait_for_last(expected_reply_tcp_, std::chrono::milliseconds(500)))
            << router_one_->message_record_.to_string();

    auto good_request_payload = construct_someip_raw_message(static_cast<uint16_t>(interface_tcp_.instance_.service_), // service id
                                                             static_cast<uint16_t>(method_), // method id
                                                             static_cast<uint32_t>(0x00000008), // correct length
                                                             static_cast<uint16_t>(router_one_->get_client()), // client id
                                                             static_cast<uint16_t>(0x0001), // session id
                                                             static_cast<uint8_t>(0x01), // proto version
                                                             static_cast<uint8_t>(0x01), // iface version
                                                             static_cast<uint8_t>(0x00), // message type
                                                             static_cast<uint8_t>(0x00) // return code
    );
    inject_message_tcp("router_one", "router_two", good_request_payload);
    ASSERT_TRUE(router_one_->message_record_.wait_for_last(expected_reply_tcp_)) << router_one_->message_record_.to_string();
}

TEST_F(length_field_too_big, length_field_too_big_udp) {
    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* router_one_ = ecu_one_.router_;
    auto* router_two_ = ecu_two_.router_;

    router_two_->answer_request(request_udp_, [] { return std::vector<unsigned char>{}; });
    router_two_->offer(interface_udp_);
    router_one_->request_service(interface_udp_.instance_);

    auto bad_request_payload = construct_someip_raw_message(static_cast<uint16_t>(interface_udp_.instance_.service_), // service id
                                                            static_cast<uint16_t>(method_), // method id
                                                            static_cast<uint32_t>(0x04000000), // spoofed length
                                                            static_cast<uint16_t>(router_one_->get_client()), // client id
                                                            static_cast<uint16_t>(0x0001), // session id
                                                            static_cast<uint8_t>(0x01), // proto version
                                                            static_cast<uint8_t>(0x01), // iface version
                                                            static_cast<uint8_t>(0x00), // message type
                                                            static_cast<uint8_t>(0x00) // return code
    );

    ASSERT_TRUE(router_one_->availability_record_.wait_for_last(service_availability::available(interface_udp_.instance_)));

    inject_message_udp(src_ep_, dst_ep_, bad_request_payload);

    // no availability should be reported on UDP connections
    ASSERT_FALSE(router_one_->availability_record_.wait_for_last(service_availability::unavailable(interface_udp_.instance_),
                                                                 std::chrono::milliseconds(100)));
    ASSERT_FALSE(router_one_->message_record_.wait_for_last(expected_reply_udp_, std::chrono::milliseconds(500)))
            << router_one_->message_record_.to_string();

    auto good_request_payload = construct_someip_raw_message(static_cast<uint16_t>(interface_udp_.instance_.service_), // service id
                                                             static_cast<uint16_t>(method_), // method id
                                                             static_cast<uint32_t>(0x00000008), // correct length
                                                             static_cast<uint16_t>(router_one_->get_client()), // client id
                                                             static_cast<uint16_t>(0x0001), // session id
                                                             static_cast<uint8_t>(0x01), // proto version
                                                             static_cast<uint8_t>(0x01), // iface version
                                                             static_cast<uint8_t>(0x00), // message type
                                                             static_cast<uint8_t>(0x00) // return code
    );
    inject_message_udp(src_ep_, dst_ep_, good_request_payload);
    ASSERT_TRUE(router_one_->message_record_.wait_for_last(expected_reply_udp_)) << router_one_->message_record_.to_string();
}

/**
 * The server ECU receives a request before it suspends and answers it only later. The response belongs to the previous
 * cycle and must not reach the client after the resume.
 **/
struct response_across_suspend : public base_fake_socket_fixture {
    interface interface_tcp_{0x1234, {}, {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}}};
    interface interface_udp_{0x1235};
    method_t method_ = 0x8001;

    // a single client port: after the resume the client is back on the same port, like a peer with a fixed port
    ecu_config ecu_one_config_ = [] {
        ecu_config cfg{boardnet::ecu_one_config};
        cfg.client_ports_ = client_port_config{.remote_ports_ = {30501, 30599}, .client_ports_ = {30491, 30491}};
        return cfg;
    }();
    ecu_config ecu_two_config_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_config_, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_config_.add_interface({interface_tcp_, interface_udp_}), *socket_manager_};

    app* client_{};
    app* server_{};

    std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<std::shared_ptr<vsomeip::message>> requests_;

    void start(interface const& _interface) {
        ecu_one_.prepare();
        ecu_two_.prepare();
        ecu_one_.start_apps();
        ecu_two_.start_apps();

        client_ = ecu_one_.router_;
        server_ = ecu_two_.router_;

        server_->get_application()->register_message_handler(_interface.instance_.service_, _interface.instance_.instance_, method_,
                                                             [this](std::shared_ptr<vsomeip::message> const& _request) {
                                                                 std::scoped_lock lock{mtx_};
                                                                 requests_.push_back(_request);
                                                                 cv_.notify_all();
                                                             });
        server_->offer(_interface);
        client_->request_service(_interface.instance_);
        ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(_interface.instance_)));
    }

    [[nodiscard]] std::shared_ptr<vsomeip::message> await_request(size_t _count) {
        std::unique_lock lock{mtx_};
        if (!cv_.wait_for(lock, common::scaled_timeout(std::chrono::seconds(3)), [&] { return requests_.size() >= _count; })) {
            return nullptr;
        }
        return requests_[_count - 1];
    }

    void respond(std::shared_ptr<vsomeip::message> const& _request) {
        server_->get_application()->send(vsomeip::runtime::get()->create_response(_request));
    }

    // the routing host handles the commands of an application in order, so once this is answered it handled the previous ones
    void await_routing_host() {
        auto done = std::make_shared<std::promise<void>>();
        server_->get_application()->get_offered_services_async(vsomeip::offer_type_e::OT_LOCAL, [done](auto const&) { done->set_value(); });
        ASSERT_EQ(done->get_future().wait_for(common::scaled_timeout(std::chrono::seconds(3))), std::future_status::ready);
    }

    [[nodiscard]] message response_to(std::shared_ptr<vsomeip::message> const& _request, interface const& _interface) const {
        return message{client_session{_request->get_client(), _request->get_session()},
                       _interface.instance_,
                       method_,
                       vsomeip::message_type_e::MT_RESPONSE,
                       {}};
    }

    void suspend(interface const& _interface) {
        server_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
        ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(_interface.instance_)));
    }

    void resume(interface const& _interface) {
        server_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
        ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(_interface.instance_)));
    }

    void answered_after_resume(interface const& _interface, bool _reliable) {
        request const req{_interface.instance_, method_, vsomeip::message_type_e::MT_REQUEST, _reliable};

        // 1.
        ASSERT_NO_FATAL_FAILURE(start(_interface));
        client_->send_request(req);
        auto const stale = await_request(1);
        ASSERT_TRUE(stale);

        // 2.
        ASSERT_NO_FATAL_FAILURE(suspend(_interface));
        ASSERT_NO_FATAL_FAILURE(resume(_interface));

        // 3.
        respond(stale);

        // 4.
        client_->send_request(req);
        auto const fresh = await_request(2);
        ASSERT_TRUE(fresh);
        respond(fresh);

        ASSERT_TRUE(client_->message_record_.wait_for_last(response_to(fresh, _interface))) << client_->message_record_.to_string();
        // a leaked response of 3. would have been sent before the one of 4., so it is already recorded
        EXPECT_FALSE(client_->message_record_.wait_for_any(response_to(stale, _interface), std::chrono::milliseconds(0)))
                << client_->message_record_.to_string();
    }
};

TEST_F(response_across_suspend, response_sent_while_suspended_does_not_leave_after_resume_udp) {
    /**
     * 1. the client sends a request
     * 2. the server ECU suspends before answering it
     * 3. the server answers while suspended -> there is no socket to send it
     * 4. the server ECU resumes
     * 5. the client sends another request, which the server answers
     * -> only the response of 5. reaches the client
     **/
    request const req{interface_udp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, false};

    // 1.
    ASSERT_NO_FATAL_FAILURE(start(interface_udp_));
    client_->send_request(req);
    auto const stale = await_request(1);
    ASSERT_TRUE(stale);

    // 2.
    ASSERT_NO_FATAL_FAILURE(suspend(interface_udp_));

    // 3.
    respond(stale);
    ASSERT_NO_FATAL_FAILURE(await_routing_host());

    // 4.
    ASSERT_NO_FATAL_FAILURE(resume(interface_udp_));

    // 5.
    client_->send_request(req);
    auto const fresh = await_request(2);
    ASSERT_TRUE(fresh);
    respond(fresh);

    ASSERT_TRUE(client_->message_record_.wait_for_last(response_to(fresh, interface_udp_))) << client_->message_record_.to_string();
    // a leaked response of 3. would have been sent before the one of 5., so it is already recorded
    EXPECT_FALSE(client_->message_record_.wait_for_any(response_to(stale, interface_udp_), std::chrono::milliseconds(0)))
            << client_->message_record_.to_string();
}

TEST_F(response_across_suspend, request_of_previous_cycle_answered_after_resume_is_not_delivered_udp) {
    /**
     * 1. the client sends a request
     * 2. the server ECU suspends and resumes before answering it
     * 3. the server answers the request of 1.
     * 4. the client sends another request, which the server answers
     * -> only the response of 4. reaches the client
     **/
    answered_after_resume(interface_udp_, false);
}

TEST_F(response_across_suspend, request_of_previous_cycle_answered_after_resume_is_not_delivered_tcp) {
    /**
     * 1. the client sends a request
     * 2. the server ECU suspends and resumes before answering it
     * 3. the server answers the request of 1.
     * 4. the client sends another request, which the server answers
     * -> only the response of 4. reaches the client
     **/
    answered_after_resume(interface_tcp_, true);
}

TEST_F(length_field_too_big, direct_consume_multicast) {
    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* router_one_ = ecu_one_.router_;
    auto* router_two_ = ecu_two_.router_;

    ASSERT_TRUE(successfully_registered(router_one_));
    ASSERT_TRUE(successfully_registered(router_two_));

    router_one_->request_service(interface_udp_.instance_);

    ASSERT_TRUE(await_multicast_join(multicast_ep_.address(), 2 /*ecu_one + ecu_two*/));
    auto valid_offer = construct_offer({interface_udp_.instance_, interface_udp_.events_[0]}, ecu_two_.config().unicast_ip_, 30501);
    inject_message_udp_multicast(ecu_two_.sd_endpoint(), multicast_ep_, valid_offer);
    ASSERT_TRUE(router_one_->availability_record_.wait_for_last(service_availability::available(interface_udp_.instance_)));
}

struct release_after_fire_and_forget : public base_fake_socket_fixture {
    interface interface_tcp_{0x901a, {}, {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}}};
    interface interface_udp_{0x901b, {}, {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}}};
    // reliable port shared with interface_tcp_: both services use the same client endpoint
    interface interface_tcp_shared_{0x901c, {}, {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}}};

    method_t method_ = 0x0004;
    std::vector<unsigned char> payload_{0xca, 0xfe};
    request request_tcp_{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, payload_};
    request request_udp_{interface_udp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, false, payload_};

    ecu_setup ecu_one_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    ecu_setup ecu_two_{
            "ecu_two",
            with_interfaces(with_interfaces(boardnet::ecu_two_config, {interface_tcp_, interface_udp_}), {interface_tcp_shared_}),
            *socket_manager_};

    [[nodiscard]] port_t provider_tcp_port(service_instance _si) const {
        for (auto const& svc : ecu_two_.config().services_) {
            if (svc.si_ == _si && svc.reliable_port_) {
                return svc.reliable_port_->port_;
            }
        }
        throw std::logic_error{"service has no configured reliable port"};
    }
    boost::asio::ip::tcp::endpoint const provider_tcp_{ecu_two_.config().unicast_ip_, provider_tcp_port(interface_tcp_.instance_)};

    std::string const client_name_{"ecu_one_client"};
    app* client_{};
    app* server_{};

    // _router_requests: the router's own app is the requester; it skips the client-side availability check
    void start(interface const& _interface, bool _await_availability = true, bool _router_requests = false) {
        ecu_one_.add_app(client_name_);
        ecu_one_.prepare();
        ecu_two_.prepare();
        ecu_two_.start_apps();
        ecu_one_.start_apps();

        server_ = ecu_two_.router_;
        client_ = _router_requests ? ecu_one_.router_ : ecu_one_.apps_[client_name_];
        ASSERT_TRUE(server_ && server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        ASSERT_TRUE(client_ && client_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

        server_->offer(_interface);
        client_->request_service(_interface.instance_);
        if (_await_availability) {
            ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(_interface.instance_)));
        }
    }
};

// The sole requester sends a REQUEST_NO_RETURN and releases the service while it is still batched.
TEST_F(release_after_fire_and_forget, tcp_request_delivered_before_release) {
    start(interface_tcp_);

    client_->send_request(request_tcp_);
    client_->release_service(interface_tcp_.instance_);

    EXPECT_TRUE(server_->wait_for_messages({payload_})) << server_->message_record_;
}

TEST_F(release_after_fire_and_forget, udp_request_delivered_before_release) {
    start(interface_udp_);

    client_->send_request(request_udp_);
    client_->release_service(interface_udp_.instance_);

    EXPECT_TRUE(server_->wait_for_messages({payload_})) << server_->message_record_;
}

// Same method twice within the retention time: two trains are pending at release.
TEST_F(release_after_fire_and_forget, tcp_two_requests_delivered_before_release) {
    start(interface_tcp_);

    client_->send_request(request_tcp_);
    client_->send_request(request_tcp_);
    client_->release_service(interface_tcp_.instance_);

    EXPECT_TRUE(server_->wait_for_messages({payload_, payload_})) << server_->message_record_;
}

TEST_F(release_after_fire_and_forget, udp_two_requests_delivered_before_release) {
    start(interface_udp_);

    client_->send_request(request_udp_);
    client_->send_request(request_udp_);
    client_->release_service(interface_udp_.instance_);

    EXPECT_TRUE(server_->wait_for_messages({payload_, payload_})) << server_->message_record_;
}

// A write is still in flight when the release arrives.
TEST_F(release_after_fire_and_forget, tcp_request_delivered_with_write_in_flight) {
    start(interface_tcp_);

    request first{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x01}};
    request second{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x02}};

    // first is delivered, but its send_cbk is held: stop() sees a write in flight
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(first);
    ASSERT_TRUE(server_->wait_for_messages({first.payload_})) << server_->message_record_;

    client_->send_request(second);
    client_->release_service(interface_tcp_.instance_);
    ASSERT_TRUE(wait_for_command(client_name_, ecu_one_.router_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, false, socket_role::client));

    EXPECT_TRUE(server_->wait_for_messages({first.payload_, second.payload_})) << server_->message_record_;
}

// The router's connection to the provider is still being set up when the release arrives.
TEST_F(release_after_fire_and_forget, tcp_request_delivered_when_released_while_connecting) {
    hold_connections(provider_tcp_);
    start(interface_tcp_, false, true);
    ASSERT_TRUE(await_held_connection(provider_tcp_));

    client_->send_request(request_tcp_);
    client_->release_service(interface_tcp_.instance_);
    ASSERT_TRUE(wait_for_command(ecu_one_.router_name_, ecu_one_.router_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));
    release_held_connections(provider_tcp_);

    EXPECT_TRUE(server_->wait_for_messages({payload_})) << server_->message_record_;
}

TEST_F(release_after_fire_and_forget, tcp_request_discarded_when_connect_fails_while_draining) {
    hold_connections(provider_tcp_);
    start(interface_tcp_, false, true);
    ASSERT_TRUE(await_held_connection(provider_tcp_));

    client_->send_request(request_tcp_);
    client_->release_service(interface_tcp_.instance_);
    ASSERT_TRUE(wait_for_command(ecu_one_.router_name_, ecu_one_.router_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));
    release_held_connections(provider_tcp_, boost::asio::error::connection_refused);

    EXPECT_FALSE(server_->wait_for_messages({payload_}, std::chrono::seconds(1))) << server_->message_record_;
}

// A response that arrives while the released endpoint is still draining is not forwarded.
TEST_F(release_after_fire_and_forget, tcp_response_dropped_while_draining) {
    start(interface_tcp_);

    request const its_request{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, true, payload_};
    std::promise<void> respond;
    std::shared_future<void> const respond_future = respond.get_future().share();
    server_->answer_request(its_request, [respond_future] {
        respond_future.wait_for(std::chrono::seconds(3));
        return std::vector<unsigned char>{0x01};
    });

    // the request is delivered, but its send_cbk is held: the drain stays open
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(its_request);
    ASSERT_TRUE(server_->message_record_.wait_for_any(
            message_checker{std::nullopt, interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, payload_}));

    client_->release_service(interface_tcp_.instance_);
    ASSERT_TRUE(wait_for_command(client_name_, ecu_one_.router_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));
    respond.set_value();

    message_checker const response{std::nullopt, interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_RESPONSE,
                                   std::vector<unsigned char>{0x01}};
    EXPECT_FALSE(client_->message_record_.wait_for_any(response, std::chrono::milliseconds(500))) << client_->message_record_;
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, false, socket_role::client));
}

// Suspend is not a release: what is still queued is discarded right away.
TEST_F(release_after_fire_and_forget, tcp_queued_request_discarded_on_suspend) {
    start(interface_tcp_, true, true);

    request first{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x01}};
    request second{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x02}};

    // first is delivered, but its send_cbk is held: second stays queued
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(first);
    ASSERT_TRUE(server_->wait_for_messages({first.payload_})) << server_->message_record_;

    client_->send_request(second);
    client_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(interface_tcp_.instance_)));
    // false once the stopped endpoint has closed the connection; a draining endpoint would still hold it
    std::ignore = delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, false, socket_role::client);

    EXPECT_FALSE(server_->wait_for_messages({first.payload_, second.payload_}, std::chrono::seconds(1))) << server_->message_record_;
}

// The released service shares its endpoint with another one: the StopOffer of that one drains it.
TEST_F(release_after_fire_and_forget, tcp_queued_request_delivered_on_stop_offer_of_shared_endpoint) {
    ASSERT_EQ(provider_tcp_port(interface_tcp_.instance_), provider_tcp_port(interface_tcp_shared_.instance_));
    start(interface_tcp_, true, true);
    server_->offer(interface_tcp_shared_);
    client_->request_service(interface_tcp_shared_.instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(interface_tcp_shared_.instance_)));

    request first{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x01}};
    request second{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x02}};

    // first is delivered, but its send_cbk is held: second stays queued
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(first);
    ASSERT_TRUE(server_->wait_for_messages({first.payload_})) << server_->message_record_;

    client_->send_request(second);
    // the endpoint stays: interface_tcp_shared_ still uses it
    client_->release_service(interface_tcp_.instance_);
    server_->stop_offer(interface_tcp_shared_.instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(interface_tcp_shared_.instance_)));
    // false once the stopped endpoint has closed the connection; a draining endpoint still holds it
    std::ignore = delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, false, socket_role::client);

    EXPECT_TRUE(server_->wait_for_messages({first.payload_, second.payload_})) << server_->message_record_;
}

// Same as above, but the last service on the shared endpoint goes away by TTL expiry instead of a StopOffer.
TEST_F(release_after_fire_and_forget, tcp_queued_request_delivered_on_ttl_expiry_of_shared_endpoint) {
    ASSERT_EQ(provider_tcp_port(interface_tcp_.instance_), provider_tcp_port(interface_tcp_shared_.instance_));
    ecu_two_.config().service_discovery_.ttl_ = 1;
    auto provider_sd_gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe({ecu_two_.sd_endpoint(), ecu_two_.router_name_}, udp_party::any(), provider_sd_gate->get_data_pipe()));
    start(interface_tcp_, true, true);
    server_->offer(interface_tcp_shared_);
    client_->request_service(interface_tcp_shared_.instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(interface_tcp_shared_.instance_)));

    request first{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x01}};
    request second{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x02}};

    // first is delivered, but its send_cbk is held: second stays queued
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(first);
    ASSERT_TRUE(server_->wait_for_messages({first.payload_})) << server_->message_record_;

    client_->send_request(second);
    // the endpoint stays: interface_tcp_shared_ still uses it
    client_->release_service(interface_tcp_.instance_);
    // no more offers: interface_tcp_shared_ expires
    provider_sd_gate->block(true);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(interface_tcp_shared_.instance_),
                                                            std::chrono::seconds(5)));
    // false once the stopped endpoint has closed the connection; a draining endpoint still holds it
    std::ignore = delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, false, socket_role::client);

    EXPECT_TRUE(server_->wait_for_messages({first.payload_, second.payload_})) << server_->message_record_;
    provider_sd_gate->block(false);
}

// A suspend force-closes an endpoint that is still draining after a release.
TEST_F(release_after_fire_and_forget, tcp_draining_endpoint_closed_on_suspend) {
    start(interface_tcp_, true, true);

    request first{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x01}};
    request second{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x02}};

    // first is delivered, but its send_cbk is held: the release leaves the endpoint draining with second queued
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(first);
    ASSERT_TRUE(server_->wait_for_messages({first.payload_})) << server_->message_record_;

    client_->send_request(second);
    client_->release_service(interface_tcp_.instance_);
    ASSERT_TRUE(wait_for_command(ecu_one_.router_name_, ecu_one_.router_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));
    client_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    // false once the endpoint has closed the connection; a draining endpoint would still hold it
    std::ignore = delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, false, socket_role::client);

    EXPECT_FALSE(server_->wait_for_messages({first.payload_, second.payload_}, std::chrono::seconds(1))) << server_->message_record_;
}

// Stopping the routing manager force-closes an endpoint that is still draining after a release.
TEST_F(release_after_fire_and_forget, tcp_draining_endpoint_closed_on_routing_stop) {
    start(interface_tcp_, true, true);

    request first{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x01}};

    // first is delivered, but its send_cbk is held: after the release the endpoint keeps draining
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(first);
    ASSERT_TRUE(server_->wait_for_messages({first.payload_})) << server_->message_record_;
    client_->release_service(interface_tcp_.instance_);
    ASSERT_TRUE(wait_for_command(ecu_one_.router_name_, ecu_one_.router_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    ecu_one_.router_->stop();

    // below the 1 s drain timeout: only a force-close passes
    EXPECT_TRUE(drop_watch.wait(std::chrono::milliseconds(500)));
}

// A draining endpoint whose send never completes is closed once the drain timeout expires.
TEST_F(release_after_fire_and_forget, tcp_draining_endpoint_closed_after_drain_timeout) {
    start(interface_tcp_, true, true);

    request first{interface_tcp_.instance_, method_, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true, {0x01}};

    // first is delivered, but its send_cbk is held: the endpoint keeps draining
    ASSERT_TRUE(delay_boardnet_completion(ecu_one_.router_name_, ecu_two_.router_name_, true, socket_role::client));
    client_->send_request(first);
    ASSERT_TRUE(server_->wait_for_messages({first.payload_})) << server_->message_record_;

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    client_->release_service(interface_tcp_.instance_);

    EXPECT_FALSE(drop_watch.wait(std::chrono::milliseconds(500)));
    EXPECT_TRUE(drop_watch.wait(std::chrono::milliseconds(1500)));
}

// Control: without the release the request is delivered.
TEST_F(release_after_fire_and_forget, tcp_request_delivered_without_release) {
    start(interface_tcp_);

    client_->send_request(request_tcp_);

    EXPECT_TRUE(server_->wait_for_messages({payload_})) << server_->message_record_;
}

struct interface_manipulation : public base_fake_socket_fixture {

    std::vector<event_spec> const event_specs_both_{{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE},
                                                    {0x8002, {0x2}, vsomeip::reliability_type_e::RT_UNRELIABLE}};

    std::vector<event_spec> events = {event_spec{0x8003, {0x3}, vsomeip::reliability_type_e::RT_UNRELIABLE}};

    interface interface_{0x3345, events, event_specs_both_};

    ecu_config ecu_one_cfg{boardnet::ecu_one_config};
    ecu_config ecu_two_cfg{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg.add_interface({interface_}), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg, *socket_manager_};

    event_ids tcp_field{interface_.instance_, interface_.fields_[0]};
    event_ids udp_field{interface_.instance_, interface_.fields_[1]};
};

TEST_F(interface_manipulation, pending_sd_offers_are_sent) {
    /*
     * Check that all offers added to pending_sd_offers_ map
     * are sent, received and subscribed successfully
     * For this, set the routing interface as DOWN before
     * offering the services to guarantee that they end up
     * on the map
     *
     * ECU one - server: offers service
     *
     * ECU two - router: subscribes event via tcp
     *         - client: subscribes event via udp
     *
     * Also check that both tcp and udp boardnet communication
     * is interrupted when routing interface is down
     */

    // prepare ECUs
    ecu_one_.add_app("server");
    ecu_two_.add_app("client");

    ecu_one_.prepare();
    ecu_two_.prepare();

    // set network interface as down
    ecu_one_.set_routing(fake_netlink_connector::state_e::DOWN);
    ecu_two_.set_routing(fake_netlink_connector::state_e::DOWN);

    ecu_one_.start_router();
    ecu_two_.start_router();

    // start apps and offer/subscribe services
    ecu_one_.start_one("server");
    ecu_two_.start_one("client");

    auto* client = ecu_two_.apps_["client"];
    auto* router_two = ecu_two_.router_;

    auto* server = ecu_one_.apps_["server"];

    server->offer(interface_);
    std::vector<unsigned char> event_payload = {0x5, 0x3};
    server->send_event(tcp_field, event_payload);
    server->send_event(udp_field, event_payload);

    // ecu_two client and router subscribes to them
    client->request_service(interface_.instance_);
    router_two->request_service(interface_.instance_);
    client->subscribe_event({udp_field});
    router_two->subscribe_event({tcp_field});

    // there should be no availability reported nor subscription/events on ecu_two_
    EXPECT_FALSE(client->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                           std::chrono::milliseconds(100)));
    EXPECT_FALSE(router_two->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));
    EXPECT_FALSE(client->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_field),
                                                           std::chrono::milliseconds(100)));
    EXPECT_FALSE(router_two->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(tcp_field),
                                                               std::chrono::milliseconds(100)));

    message_checker udp_checker{std::nullopt, interface_.instance_, udp_field.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                event_payload};

    message_checker tcp_checker{std::nullopt, interface_.instance_, tcp_field.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                event_payload};

    EXPECT_FALSE(router_two->message_record_.wait_for(tcp_checker, std::chrono::milliseconds(100)))
            << "Received tcp field while link is down" << "\nRecord: " << router_two->message_record_;
    EXPECT_FALSE(client->message_record_.wait_for(udp_checker, std::chrono::milliseconds(100)))
            << "Received udp field while link is down" << "\nRecord: " << client->message_record_;

    // set network interface as up
    ecu_one_.set_routing(fake_netlink_connector::state_e::UP);
    ecu_two_.set_routing(fake_netlink_connector::state_e::UP);

    // expect everything
    EXPECT_TRUE(client->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_field)));
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(tcp_field)));

    EXPECT_TRUE(router_two->message_record_.wait_for(tcp_checker))
            << "Failed to receive tcp field" << "\nRecord: " << router_two->message_record_;
    EXPECT_TRUE(client->message_record_.wait_for(udp_checker)) << "Failed to receive udp field" << "\nRecord: " << client->message_record_;
}

TEST_F(interface_manipulation, interface_down_offering_side) {
    /*
     * Check that all offers added to pending_sd_offers_ map
     * are sent, received and subscribed successfully
     * For this, set the routing interface as DOWN (only on
     * offering side) before offering the services to guarantee
     * that they end up on the map
     *
     * ECU one - server: offers service
     *
     * ECU two - router: subscribes event via tcp
     *         - client: subscribes event via udp
     *
     * Also check that both tcp and udp boardnet communication
     * is interrupted when routing interface is down
     */

    // prepare ECUs
    ecu_one_.add_app("server");
    ecu_two_.add_app("client");

    ecu_one_.prepare();
    ecu_two_.prepare();

    // set network interface as down
    ecu_one_.set_routing(fake_netlink_connector::state_e::DOWN);

    ecu_one_.start_router();
    ecu_two_.start_router();

    // start apps and offer/subscribe services
    ecu_one_.start_one("server");
    ecu_two_.start_one("client");

    auto* client = ecu_two_.apps_["client"];
    auto* router_two = ecu_two_.router_;

    auto* server = ecu_one_.apps_["server"];

    server->offer(interface_);
    std::vector<unsigned char> event_payload = {0x5, 0x3};
    server->send_event(tcp_field, event_payload);
    server->send_event(udp_field, event_payload);

    // ecu_two client and router subscribes to them
    client->request_service(interface_.instance_);
    router_two->request_service(interface_.instance_);
    client->subscribe_event({udp_field});
    router_two->subscribe_event({tcp_field});

    // there should be no availability reported nor subscription/events on ecu_two_
    EXPECT_FALSE(client->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                           std::chrono::milliseconds(100)));
    EXPECT_FALSE(router_two->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));
    EXPECT_FALSE(client->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_field),
                                                           std::chrono::milliseconds(100)));
    EXPECT_FALSE(router_two->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(tcp_field),
                                                               std::chrono::milliseconds(100)));

    message_checker udp_checker{std::nullopt, interface_.instance_, udp_field.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                event_payload};

    message_checker tcp_checker{std::nullopt, interface_.instance_, tcp_field.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                event_payload};

    EXPECT_FALSE(router_two->message_record_.wait_for(tcp_checker, std::chrono::milliseconds(100)))
            << "Received tcp field while link is down" << "\nRecord: " << router_two->message_record_;
    EXPECT_FALSE(client->message_record_.wait_for(udp_checker, std::chrono::milliseconds(100)))
            << "Received udp field while link is down" << "\nRecord: " << client->message_record_;

    // set network interface as up
    ecu_one_.set_routing(fake_netlink_connector::state_e::UP);

    // expect everything
    EXPECT_TRUE(client->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_field)));
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(tcp_field)));

    EXPECT_TRUE(router_two->message_record_.wait_for(tcp_checker))
            << "Failed to receive tcp field" << "\nRecord: " << router_two->message_record_;
    EXPECT_TRUE(client->message_record_.wait_for(udp_checker)) << "Failed to receive udp field" << "\nRecord: " << client->message_record_;
}

TEST_F(interface_manipulation, interface_down_consuming_side) {
    /*
     * Check that all offers are sent, received and subscribed
     * successfully. For this, set the routing interface as
     * DOWN (only on consuming side).
     *
     * ECU one - server: offers service
     *
     * ECU two - router: subscribes event via tcp
     *         - client: subscribes event via udp
     *
     * Also check that both tcp and udp boardnet communication
     * is interrupted when routing interface is down
     */

    // prepare ECUs
    ecu_one_.add_app("server");
    ecu_two_.add_app("client");

    ecu_one_.prepare();
    ecu_two_.prepare();

    // set network interface as down
    ecu_two_.set_routing(fake_netlink_connector::state_e::DOWN);

    ecu_one_.start_router();
    ecu_two_.start_router();

    // start apps and offer/subscribe services
    ecu_one_.start_one("server");
    ecu_two_.start_one("client");

    auto* client = ecu_two_.apps_["client"];
    auto* router_two = ecu_two_.router_;

    auto* server = ecu_one_.apps_["server"];

    server->offer(interface_);
    std::vector<unsigned char> event_payload = {0x5, 0x3};
    server->send_event(tcp_field, event_payload);
    server->send_event(udp_field, event_payload);

    // ecu_two client and router subscribes to them
    client->request_service(interface_.instance_);
    router_two->request_service(interface_.instance_);
    client->subscribe_event({udp_field});
    router_two->subscribe_event({tcp_field});

    // there should be no availability reported nor subscription/events on ecu_two_
    EXPECT_FALSE(client->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                           std::chrono::milliseconds(100)));
    EXPECT_FALSE(router_two->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));
    EXPECT_FALSE(client->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_field),
                                                           std::chrono::milliseconds(100)));
    EXPECT_FALSE(router_two->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(tcp_field),
                                                               std::chrono::milliseconds(100)));

    message_checker udp_checker{std::nullopt, interface_.instance_, udp_field.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                event_payload};

    message_checker tcp_checker{std::nullopt, interface_.instance_, tcp_field.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                event_payload};

    EXPECT_FALSE(router_two->message_record_.wait_for(tcp_checker, std::chrono::milliseconds(100)))
            << "Received tcp field while link is down" << "\nRecord: " << router_two->message_record_;
    EXPECT_FALSE(client->message_record_.wait_for(udp_checker, std::chrono::milliseconds(100)))
            << "Received udp field while link is down" << "\nRecord: " << client->message_record_;

    // set network interface as up
    ecu_two_.set_routing(fake_netlink_connector::state_e::UP);

    // expect everything
    EXPECT_TRUE(client->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_field)));
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(tcp_field)));

    EXPECT_TRUE(router_two->message_record_.wait_for(tcp_checker))
            << "Failed to receive tcp field" << "\nRecord: " << router_two->message_record_;
    EXPECT_TRUE(client->message_record_.wait_for(udp_checker)) << "Failed to receive udp field" << "\nRecord: " << client->message_record_;
}

TEST_F(interface_manipulation, routing_apps_offer_and_subscribe) {
    /*
     * Check that if the routing apps are who offer or subscribe
     * to the services, they too have the same behaviour when routing
     * interface goes down. Same steps as previous test
     *
     * ECU one - router_one: offers service
     *
     * ECU two - router_two: subscribes service
     */

    // prepare ECUs
    ecu_one_.prepare();
    ecu_two_.prepare();

    // set network interface as down before offering
    ecu_one_.set_routing(fake_netlink_connector::state_e::DOWN);
    ecu_two_.set_routing(fake_netlink_connector::state_e::DOWN);

    ecu_one_.start_router();
    ecu_two_.start_router();

    auto* router_two = ecu_two_.router_;
    auto* router_one = ecu_one_.router_;

    // offer/subscribe services
    router_one->offer(interface_);
    router_two->subscribe(interface_);

    // there should be no availability reported
    EXPECT_FALSE(router_two->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));

    // set network interface as up
    ecu_one_.set_routing(fake_netlink_connector::state_e::UP);
    ecu_two_.set_routing(fake_netlink_connector::state_e::UP);

    // check for successful subscription
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(
            event_subscription::successfully_subscribed_to({interface_.instance_, interface_.events_[0]})));
}

TEST_F(interface_manipulation, interface_down_after_successful_subscription) {
    /*
     * Check that if the network interface goes down after successful
     * subscriptions, everything recovers once it goes up again
     *
     * ECU one - router_one: offers service
     *
     * ECU two - router_two: subscribes service
     */

    // prepare ECUs
    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_router();
    ecu_two_.start_router();

    auto* router_two = ecu_two_.router_;
    auto* router_one = ecu_one_.router_;

    // offer/subscribe services
    router_one->offer(interface_);
    router_two->subscribe(interface_);

    // check for successful subscription
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(
            event_subscription::successfully_subscribed_to({interface_.instance_, interface_.events_[0]})));

    // clear record so the unavailability barrier below waits for the down-triggered event
    // instead of matching any availability change recorded during setup
    router_two->availability_record_.clear();

    // set network interface as down
    ecu_one_.set_routing(fake_netlink_connector::state_e::DOWN);
    ecu_two_.set_routing(fake_netlink_connector::state_e::DOWN);

    // wait for the remote service to become unavailable to ensure related callbacks have been handled
    ASSERT_TRUE(router_two->availability_record_.wait_for_any(service_availability::unavailable(interface_.instance_)));

    // clear record as to not check for previous available services
    router_two->availability_record_.clear();

    // there should be no new availability reported
    EXPECT_FALSE(router_two->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));

    // set network interface as up
    ecu_one_.set_routing(fake_netlink_connector::state_e::UP);
    ecu_two_.set_routing(fake_netlink_connector::state_e::UP);

    // check for successful subscription
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(
            event_subscription::successfully_subscribed_to({interface_.instance_, interface_.events_[0]})));
}

TEST_F(interface_manipulation, interface_down_internal_comm_still_up) {
    /*
     * Check that even if interface goes down, internal communication
     * is unaffected
     *
     * ECU one - router_one: offers service
     *         - client: subscribes service
     *
     * ECU two - router_two : subscribes service
     */

    ecu_one_.add_guest({"client", std::nullopt});

    // prepare ECUs
    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_router();
    ecu_two_.start_router();

    ecu_one_.start_one("client");

    auto* router_one = ecu_one_.router_;
    auto* router_two = ecu_two_.router_;
    auto* client = ecu_one_.apps_["client"];

    // offer/subscribe services
    router_one->offer(interface_);
    router_two->subscribe(interface_);
    client->subscribe(interface_);

    // check for successful subscription
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(
            event_subscription::successfully_subscribed_to({interface_.instance_, interface_.events_[0]})));
    EXPECT_TRUE(client->subscription_record_.wait_for_any(
            event_subscription::successfully_subscribed_to({interface_.instance_, interface_.events_[0]})));

    // clear record so the unavailability barrier below waits for the down-triggered event
    // instead of matching any availability change recorded during setup
    router_two->availability_record_.clear();

    // set network interface as down
    ecu_one_.set_routing(fake_netlink_connector::state_e::DOWN);
    ecu_two_.set_routing(fake_netlink_connector::state_e::DOWN);

    // wait for the remote service to become unavailable to ensure related callbacks have been handled
    ASSERT_TRUE(router_two->availability_record_.wait_for_any(service_availability::unavailable(interface_.instance_)));

    // clear record as to not check for previous available services
    router_two->availability_record_.clear();

    // there should be no new availability reported
    EXPECT_FALSE(router_two->availability_record_.wait_for_any(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)))
            << router_two->availability_record_.to_string();
    EXPECT_FALSE(client->availability_record_.wait_for_any(service_availability::unavailable(interface_.instance_),
                                                           std::chrono::milliseconds(100)))
            << client->availability_record_.to_string();

    // set network interface as up
    ecu_one_.set_routing(fake_netlink_connector::state_e::UP);
    ecu_two_.set_routing(fake_netlink_connector::state_e::UP);

    // check for successful subscription
    EXPECT_TRUE(router_two->subscription_record_.wait_for_any(
            event_subscription::successfully_subscribed_to({interface_.instance_, interface_.events_[0]})));
}

struct test_offer_stop_offer_subscription : base_fake_socket_fixture {
    void start_apps() {
        consumer_ecu_.add_app(client_name_);
        provider_ecu_.add_app(server_name_);

        consumer_ecu_.prepare();
        provider_ecu_.prepare();

        ASSERT_TRUE(setup_data_pipe(client_name_, consumer_ecu_.router_name_, socket_role::server, c2r_gate_->get_data_pipe()));

        consumer_ecu_.start_apps();
        provider_ecu_.start_apps();

        server_ = provider_ecu_.apps_[server_name_];
        client_ = consumer_ecu_.apps_[client_name_];
    }

    std::string const client_name_{"client"};
    std::string const server_name_{"server"};

    interface interface_{0x1000, {}, {event_spec{0x8001, {0x8001}, vsomeip::reliability_type_e::RT_UNRELIABLE}}};
    ecu_setup provider_ecu_{"provider", ecu_config{boardnet::ecu_one_config}.add_interface({interface_}), *socket_manager_};
    ecu_setup consumer_ecu_{"consumer", boardnet::ecu_three_config, *socket_manager_};

    event_ids field_{interface_.instance_, interface_.fields_[0]};

    app* server_;
    app* client_;

    std::shared_ptr<command_gate> c2r_gate_ = command_gate::create();
};

TEST_F(test_offer_stop_offer_subscription, subscriptions_are_acknowledged_after_a_stop_offer_offer_cycle) {
    /**
     * Regression test:
     * When a router receives a subscription for a boardnet service, after having
     * dealt with a stop_offer, the subscription was never forwarded to the boardnet.
     **/
    start_apps();
    server_->offer(interface_);
    c2r_gate_->block_at(vsomeip_v3::protocol::id_e::SUBSCRIBE_ID);
    client_->subscribe(interface_);

    ASSERT_TRUE(c2r_gate_->wait_for_blocked());
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(interface_.instance_)));
    server_->stop_offer(interface_.instance_);
    ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::unavailable(interface_.instance_)));

    c2r_gate_->block(false);
    server_->offer(interface_);

    EXPECT_TRUE(client_->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(field_)));
}

// Regression test to reproduce a crash:
//
// send_error() erases the TCP send target while its async write completion (send_cbk) is still
// pending; once the target is recreated by a notification and the held completion is released,
// send_cbk runs on an empty queue and crashes in read_uint16_be.
struct tcp_send_error_target_recreate : public base_fake_socket_fixture {

    std::vector<event_spec> const reliable_field_{{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}};
    interface tcp_interface_{0x3346, {}, reliable_field_};

    vsomeip::method_t const method_{0x8001};

    ecu_config ecu_one_config_{boardnet::ecu_one_config};
    ecu_config ecu_two_config_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_config_, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_config_.add_interface({tcp_interface_}), *socket_manager_};

    event_ids tcp_field_{tcp_interface_.instance_, tcp_interface_.fields_[0]};

    [[nodiscard]] message_checker notification_checker(std::vector<unsigned char> _payload) const {
        return message_checker{std::nullopt, tcp_interface_.instance_, tcp_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                               std::move(_payload)};
    }

    // Builds a well-framed SOME/IP request with a WRONG protocol version (0xFF instead of 0x01).
    // The frame is accepted by the endpoint and forwarded to routing_manager_impl::on_message(),
    // where check_error() returns E_WRONG_PROTOCOL_VERSION and send_error() is invoked on the TCP
    // server endpoint, targeting the request's source (router_one).
    [[nodiscard]] std::vector<unsigned char> bad_protocol_request(app* _client) {
        return construct_someip_raw_message(static_cast<uint16_t>(tcp_interface_.instance_.service_), // service id
                                            static_cast<uint16_t>(method_), // method id
                                            static_cast<uint32_t>(0x00000008), // correct length
                                            static_cast<uint16_t>(_client->get_client()), // client id
                                            static_cast<uint16_t>(0x0001), // session id
                                            static_cast<uint8_t>(0xff), // WRONG protocol version
                                            static_cast<uint8_t>(0x01), // interface version
                                            static_cast<uint8_t>(0x00), // message type (MT_REQUEST)
                                            static_cast<uint8_t>(0x00) // return code
        );
    }

    // Polls until at least _count write completions are held on router_two's TCP server socket, or
    // the timeout elapses. Returns whether the count was reached.
    bool wait_for_held(size_t _count, std::chrono::milliseconds _timeout) {
        auto const deadline = std::chrono::steady_clock::now() + _timeout;
        do {
            if (held_boardnet_completion_count(router_one_name_, router_two_name_, socket_role::server) == _count) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } while (std::chrono::steady_clock::now() < deadline);
        return held_boardnet_completion_count(router_one_name_, router_two_name_, socket_role::server) == _count;
    }
};

TEST_F(tcp_send_error_target_recreate, recreate_after_send_error_does_not_crash) {

    ecu_one_.prepare();
    ecu_two_.prepare();
    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* router_one_ = ecu_one_.router_;
    auto* router_two_ = ecu_two_.router_;

    router_two_->offer(tcp_interface_);
    router_one_->request_service(tcp_interface_.instance_);
    router_one_->subscribe_event(tcp_field_);

    EXPECT_TRUE(router_one_->availability_record_.wait_for_last(service_availability::available(tcp_interface_.instance_)));
    EXPECT_TRUE(router_one_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(tcp_field_)));

    router_two_->send_event(tcp_field_, {0x01});
    EXPECT_TRUE(router_one_->message_record_.wait_for_any(notification_checker({0x01}))) << router_one_->message_record_;
    router_one_->message_record_.clear();

    // Hold every outgoing write completion on router_two's TCP server socket so that
    // server_endpoint_impl::send_cbk does not run until released.
    ASSERT_TRUE(delay_boardnet_completion(router_one_name_, router_two_name_, true, socket_role::server));

    // Steps 1 + 2: force send_error on the TCP connection (held).
    auto bad_request = bad_protocol_request(router_one_);
    inject_message_tcp(router_one_name_, router_two_name_, bad_request);
    ASSERT_TRUE(wait_for_held(1, std::chrono::seconds(2))) << "send_error did not produce a held write completion";

    // Step 3: recreate the target with a normal notification (also held). The bounded wait gives
    // the recreate time to settle before release.If the target is not recreated, it is not possible
    // to verify that the notification was held because it is queued in the same target and therefore
    // will not increment the counter.
    router_two_->send_event(tcp_field_, {0x02});
    ASSERT_TRUE(wait_for_command(router_two_name_, router_two_name_, protocol::id_e::NOTIFY_ID, socket_role::server))
            << "router_two did not receive the 0x02 NOTIFY that recreates the target";
    wait_for_held(2, std::chrono::seconds(1));

    // Step 4: unblock send_cbk.
    ASSERT_TRUE(delay_boardnet_completion(router_one_name_, router_two_name_, false, socket_role::server));

    // The routing manager must have survived: the recreate notification and a subsequent one are
    // both delivered to router_one.
    EXPECT_TRUE(router_one_->message_record_.wait_for_any(notification_checker({0x02}))) << router_one_->message_record_;

    router_two_->send_event(tcp_field_, {0x03});
    EXPECT_TRUE(router_one_->message_record_.wait_for_any(notification_checker({0x03}))) << router_one_->message_record_;
}

struct test_someip_record : public base_fake_socket_fixture {
    // UDP boardnet (unreliable)
    ecu_setup ecu_one_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_config{boardnet::ecu_two_config}.add_interface({interfaces::boardnet::service_3344}),
                       *socket_manager_};

    // TCP boardnet (reliable)
    std::vector<event_spec> const tcp_events_{{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}};
    interface tcp_interface_{0x4455, tcp_events_, {}};

    ecu_config ecu_three_cfg_{boardnet::ecu_one_config};
    ecu_config ecu_four_cfg_ = [this]() {
        ecu_config cfg{{tcp_interface_}};
        cfg.apps_ = {application_config{"router_two", 0x6311}};
        cfg.unicast_ip_ = boost::asio::ip::make_address("127.0.0.3");
        cfg.routing_config_ = local_tcp_config{.router_name_ = "router_two",
                                               .host_ = boost::asio::ip::make_address("127.0.0.6"),
                                               .guest_ = boost::asio::ip::make_address("127.0.0.6")};
        cfg.network_ = "vsomeip-two";
        return cfg;
    }();

    boost::asio::ip::udp::endpoint client_endpoint() { return {boardnet::ecu_one_config.unicast_ip_, 30491}; }
};

TEST_F(test_someip_record, record_notification_on_udp_endpoint) {
    // Verifies that a SOME/IP notification over UDP boardnet is captured
    // by the SOME/IP recorder on the receiving client endpoint.
    ecu_one_.add_guest({"guest_client", std::nullopt});
    ecu_two_.add_guest({"guest_server", std::nullopt});
    ecu_one_.prepare();
    ecu_two_.prepare();

    // Install a non-blocking someip_gate on the client's receiving UDP endpoint so it
    // records the forwarded SOME/IP notification. Must be set before the endpoint binds.
    auto record_gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {client_endpoint(), ecu_one_.router_name_}, record_gate->get_data_pipe()));

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* server = ecu_two_.apps_["guest_server"];
    auto* client = ecu_one_.apps_["guest_client"];

    server->offer_event(interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.events_[0]);
    server->offer(interfaces::boardnet::service_3344);

    client->request_service(interfaces::boardnet::service_3344.instance_);
    ASSERT_TRUE(client->availability_record_.wait_for_last(service_availability::available(interfaces::boardnet::service_3344.instance_)));
    client->subscribe_event({interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.events_[0]});
    ASSERT_TRUE(client->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(
            event_ids{interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.events_[0]})));

    server->send_event({interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.events_[0]}, {0xAB, 0xCD});

    someip_record_message notification_record{interfaces::boardnet::service_3344.instance_.service_,
                                              interfaces::boardnet::service_3344.events_[0].event_id_,
                                              someip_record_message::ANY_CLIENT,
                                              someip_record_message::ANY_SESSION,
                                              message_type_e::MT_NOTIFICATION,
                                              return_code_e::E_OK};
    EXPECT_TRUE(record_gate->someip_record_.wait_for_any(notification_record))
            << "SOME/IP notification not recorded on client UDP endpoint";

    record_gate->someip_record_.clear();
    EXPECT_FALSE(record_gate->someip_record_.wait_for_any(notification_record, std::chrono::milliseconds(100)))
            << "Record should be empty after clear";
}

TEST_F(test_someip_record, record_notification_on_tcp_boardnet_connection) {
    // Verifies that a reliable (TCP) notification between routers is captured
    // by the SOME/IP recorder on the TCP boardnet handle.
    ecu_setup ecu_tcp_one{"ecu_tcp_one", ecu_three_cfg_, *socket_manager_};
    ecu_setup ecu_tcp_two{"ecu_tcp_two", ecu_four_cfg_, *socket_manager_};

    ecu_tcp_one.add_app("ecu_one_client");
    ecu_tcp_two.add_app("ecu_two_server");
    ecu_tcp_one.prepare();
    ecu_tcp_two.prepare();
    ecu_tcp_one.start_apps();
    ecu_tcp_two.start_apps();

    // Install a non-blocking someip_gate on the receiving (client) side of the
    // router_one -> router_two TCP connection so it records the forwarded
    // SOME/IP messages. Must be set before the connection forms.
    auto record_gate = someip_gate::create();
    ASSERT_TRUE(setup_data_pipe("router_one", "router_two", socket_role::client, record_gate->get_data_pipe()));

    auto* router_one = ecu_tcp_one.router_;
    auto* ecu_two_server = ecu_tcp_two.apps_["ecu_two_server"];

    event_ids tcp_event_ids{tcp_interface_.instance_, tcp_interface_.events_[0]};

    ecu_two_server->offer_event(tcp_event_ids.si_, tcp_event_ids.to_event_spec());
    ecu_two_server->offer(tcp_interface_);

    router_one->request_service(tcp_interface_.instance_);
    ASSERT_TRUE(router_one->availability_record_.wait_for_last(service_availability::available(tcp_interface_.instance_)));
    router_one->subscribe_event(tcp_event_ids);
    ASSERT_TRUE(router_one->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(tcp_event_ids)));

    ecu_two_server->send_event(tcp_event_ids, {0xCA, 0xFE});

    someip_record_message tcp_notification{tcp_interface_.instance_.service_, tcp_interface_.events_[0].event_id_,
                                           someip_record_message::ANY_CLIENT, someip_record_message::ANY_SESSION,
                                           message_type_e::MT_NOTIFICATION,   return_code_e::E_OK};
    EXPECT_TRUE(record_gate->someip_record_.wait_for_any(tcp_notification))
            << "SOME/IP notification not recorded on TCP boardnet connection";

    record_gate->someip_record_.clear();
    EXPECT_FALSE(record_gate->someip_record_.wait_for_any(tcp_notification, std::chrono::milliseconds(100)))
            << "Record should be empty after clear";
}

const interface udp_tcp_service{
        0x3355,
        /*events*/ {{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}},
        /*fields*/ {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}},
};

const interface tcp_only_service{
        0x3366,
        /*events*/ {{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}},
        /*fields*/ {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}},
};

const interface udp_only_service{
        0x3377,
        /*events*/ {{0x8001, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}},
        /*fields*/ {{0x8002, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}},
};

constexpr vsomeip::method_t TEST_METHOD = 0x0421;
const std::vector<unsigned char> TEST_REQUEST_PAYLOAD{0x42};

struct offer_endpoint_readiness : public base_fake_socket_fixture {
    ecu_config provider_config_{boardnet::ecu_two_config};
    ecu_setup provider_ecu_{"ecu_two", provider_config_.add_interface({udp_tcp_service, tcp_only_service, udp_only_service}, 30510),
                            *socket_manager_};
    ecu_setup consumer_ecu_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};

    app* provider_{nullptr};
    app* consumer_{nullptr};

    [[nodiscard]] port_t provider_udp_port(service_instance _si) const {
        for (auto const& svc : provider_config_.services_) {
            if (svc.si_ == _si && svc.unreliable_port_) {
                return svc.unreliable_port_.value();
            }
        }
        throw std::logic_error{"service has no configured unreliable port"};
    }

    [[nodiscard]] port_t provider_tcp_port(service_instance _si) const {
        for (auto const& svc : provider_config_.services_) {
            if (svc.si_ == _si && svc.reliable_port_) {
                return svc.reliable_port_->port_;
            }
        }
        throw std::logic_error{"service has no configured reliable port"};
    }
};

// Server side: the UDP+TCP service must not be announced while its UDP endpoint is down.
TEST_F(offer_endpoint_readiness, udp_tcp_service_is_not_offered_until_both_endpoints_are_up) {
    provider_ecu_.add_guest({"provider", std::nullopt});
    consumer_ecu_.add_guest({"consumer", std::nullopt});

    provider_ecu_.prepare();
    consumer_ecu_.prepare();

    provider_ecu_.start_apps();
    consumer_ecu_.start_apps();

    provider_ = provider_ecu_.apps_["provider"];
    consumer_ = consumer_ecu_.apps_["consumer"];
    ASSERT_NE(provider_, nullptr);
    ASSERT_NE(consumer_, nullptr);

    // Keep the provider's unreliable (UDP) server endpoint from binding so that, when offered,
    // only the reliable (TCP) endpoint is up. TCP and the SD multicast are unaffected.
    fail_on_udp_port_bind(provider_udp_port(udp_tcp_service.instance_), true);

    consumer_->request_service(udp_tcp_service.instance_);
    consumer_->subscribe(udp_tcp_service);

    provider_->offer(udp_tcp_service);

    // The offer is withheld while the UDP endpoint is missing, so the consumer must
    // NOT become available; without it the consumer would wrongly become available from a TCP-only
    // offer.
    EXPECT_FALSE(consumer_->availability_record_.wait_for_last(service_availability::available(udp_tcp_service.instance_),
                                                               std::chrono::seconds(1)))
            << "Consumer became available from an incomplete (TCP-only) offer while the UDP endpoint was down";

    // Bring the UDP endpoint up and re-offer; the full offer must now flow.
    fail_on_udp_port_bind(provider_udp_port(udp_tcp_service.instance_), false);
    provider_->stop_offer(udp_tcp_service.instance_);
    provider_->offer(udp_tcp_service);
    provider_->send_event({udp_tcp_service.instance_, udp_tcp_service.fields_[0]}, {0x42});

    EXPECT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(udp_tcp_service.instance_),
                                                              std::chrono::seconds(8)))
            << "Consumer did not become available after both endpoints were up";

    // The unreliable field is delivered over UDP, proving the service was only announced once the
    // UDP endpoint was really there.
    message_checker udp_event{std::nullopt, udp_tcp_service.instance_, udp_tcp_service.fields_[0].event_id_,
                              vsomeip::message_type_e::MT_NOTIFICATION, std::vector<unsigned char>{0x42}};
    EXPECT_TRUE(consumer_->message_record_.wait_for_any(udp_event, std::chrono::seconds(8)))
            << "Consumer did not receive the unreliable field over UDP after recovery";
}

// Server side: the UDP+TCP service must not be announced while its TCP endpoint is down.
TEST_F(offer_endpoint_readiness, udp_tcp_service_is_not_offered_until_tcp_endpoint_is_up) {
    provider_ecu_.add_guest({"provider", std::nullopt});
    consumer_ecu_.add_guest({"consumer", std::nullopt});

    provider_ecu_.prepare();
    consumer_ecu_.prepare();

    provider_ecu_.start_apps();
    consumer_ecu_.start_apps();

    provider_ = provider_ecu_.apps_["provider"];
    consumer_ = consumer_ecu_.apps_["consumer"];
    ASSERT_NE(provider_, nullptr);
    ASSERT_NE(consumer_, nullptr);

    // Keep the provider's reliable (TCP) server endpoint from binding so that, when offered,
    // only the unreliable (UDP) endpoint is up. UDP and the SD multicast are unaffected.
    fail_on_tcp_port_bind(provider_tcp_port(udp_tcp_service.instance_), true);

    consumer_->request_service(udp_tcp_service.instance_);
    consumer_->subscribe(udp_tcp_service);

    provider_->offer(udp_tcp_service);

    // The offer is withheld while the TCP endpoint is missing, so the consumer must
    // NOT become available; without it the consumer would wrongly become available from a UDP-only
    // offer.
    EXPECT_FALSE(consumer_->availability_record_.wait_for_last(service_availability::available(udp_tcp_service.instance_),
                                                               std::chrono::seconds(1)))
            << "Consumer became available from an incomplete (UDP-only) offer while the TCP endpoint was down";

    // Bring the TCP endpoint up and re-offer; the full offer must now flow.
    fail_on_tcp_port_bind(provider_tcp_port(udp_tcp_service.instance_), false);
    provider_->stop_offer(udp_tcp_service.instance_);
    provider_->offer(udp_tcp_service);

    EXPECT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(udp_tcp_service.instance_),
                                                              std::chrono::seconds(8)))
            << "Consumer did not become available after both endpoints were up";

    // A plain event (unlike a field) is not cached for initial delivery, so wait until the reliable
    // (TCP) subscription is acknowledged before notifying, ensuring the live subscriber is in place.
    ASSERT_TRUE(consumer_->subscription_record_.wait_for_any(
            event_subscription::successfully_subscribed_to({udp_tcp_service.instance_, udp_tcp_service.events_[0]}),
            std::chrono::seconds(8)))
            << "Consumer did not subscribe to the reliable event over TCP after recovery";

    provider_->send_event({udp_tcp_service.instance_, udp_tcp_service.events_[0]}, {0x42});

    // The reliable event is delivered over TCP, proving the service was only announced once the
    // TCP endpoint was really there.
    message_checker tcp_event{std::nullopt, udp_tcp_service.instance_, udp_tcp_service.events_[0].event_id_,
                              vsomeip::message_type_e::MT_NOTIFICATION, std::vector<unsigned char>{0x42}};
    EXPECT_TRUE(consumer_->message_record_.wait_for_any(tcp_event, std::chrono::seconds(8)))
            << "Consumer did not receive the reliable event over TCP after recovery";
}

// Available via TCP only, app sends an unreliable (UDP) request -> the UDP remote client is null -> fall back to the TCP endpoint.
TEST_F(offer_endpoint_readiness, unreliable_request_is_delivered_when_only_tcp_is_up) {
    provider_ecu_.add_guest({"provider", std::nullopt});
    consumer_ecu_.add_guest({"consumer", std::nullopt});

    provider_ecu_.prepare();
    consumer_ecu_.prepare();

    provider_ecu_.start_apps();
    consumer_ecu_.start_apps();

    provider_ = provider_ecu_.apps_["provider"];
    consumer_ = consumer_ecu_.apps_["consumer"];
    ASSERT_NE(provider_, nullptr);
    ASSERT_NE(consumer_, nullptr);

    provider_->offer(tcp_only_service);

    consumer_->request_service(tcp_only_service.instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(tcp_only_service.instance_),
                                                              std::chrono::seconds(5)))
            << "Consumer never saw the service become available";

    request const its_request{tcp_only_service.instance_, TEST_METHOD, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, false,
                              TEST_REQUEST_PAYLOAD};
    consumer_->send_request(its_request);

    message_checker const expected{std::nullopt, tcp_only_service.instance_, TEST_METHOD, vsomeip::message_type_e::MT_REQUEST_NO_RETURN,
                                   TEST_REQUEST_PAYLOAD};
    EXPECT_TRUE(provider_->message_record_.wait_for_any(expected, std::chrono::seconds(5)))
            << "Provider never received the request — it was dropped because the requested reliability had no remote endpoint "
               "while the service was available on the other transport.\nRecord: "
            << provider_->message_record_.to_string();
}

// Available via UDP only, app sends a reliable (TCP) request -> the TCP remote client is null -> fall back to the UDP endpoint.
TEST_F(offer_endpoint_readiness, reliable_request_is_delivered_when_only_udp_is_up) {
    provider_ecu_.add_guest({"provider", std::nullopt});
    consumer_ecu_.add_guest({"consumer", std::nullopt});

    provider_ecu_.prepare();
    consumer_ecu_.prepare();

    provider_ecu_.start_apps();
    consumer_ecu_.start_apps();

    provider_ = provider_ecu_.apps_["provider"];
    consumer_ = consumer_ecu_.apps_["consumer"];
    ASSERT_NE(provider_, nullptr);
    ASSERT_NE(consumer_, nullptr);

    provider_->offer(udp_only_service);

    consumer_->request_service(udp_only_service.instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(udp_only_service.instance_),
                                                              std::chrono::seconds(5)))
            << "Consumer never saw the service become available";

    request const its_request{udp_only_service.instance_, TEST_METHOD, vsomeip::message_type_e::MT_REQUEST_NO_RETURN, true,
                              TEST_REQUEST_PAYLOAD};
    consumer_->send_request(its_request);

    message_checker const expected{std::nullopt, udp_only_service.instance_, TEST_METHOD, vsomeip::message_type_e::MT_REQUEST_NO_RETURN,
                                   TEST_REQUEST_PAYLOAD};
    EXPECT_TRUE(provider_->message_record_.wait_for_any(expected, std::chrono::seconds(5)))
            << "Provider never received the request — it was dropped because the requested reliability had no remote endpoint "
               "while the service was available on the other transport.\nRecord: "
            << provider_->message_record_.to_string();
}

// ecu_three's routing manager reuses ecu_one's client id — the SIP_RPC_701 violation seen in the field.
// After a resume, the offers watchdog terminates the routing manager when none of its own
// offers comes back. It must keep doing so whenever an offer is due, but not when there is nothing to
// offer. An abort kills this whole in-process boardnet, so a must-not-abort test fails by crashing; the
// final re-offer in each of them proves the routing manager is still alive and announcing.
struct offer_watchdog : public offer_endpoint_readiness {
    static constexpr std::chrono::milliseconds watchdog_time_{1000};


    void start_apps(std::chrono::milliseconds _initial_delay = std::chrono::milliseconds::zero()) {
        initial_delay_ = _initial_delay;
        auto const its_delay = static_cast<uint32_t>(_initial_delay.count());
        provider_ecu_.config().with_offers_watchdog(watchdog_time_).with_initial_delay(its_delay, its_delay);
        provider_ecu_.add_guest({"provider", std::nullopt});
        consumer_ecu_.add_guest({"consumer", std::nullopt});

        provider_ecu_.prepare();
        consumer_ecu_.prepare();

        provider_ecu_.start_apps();
        consumer_ecu_.start_apps();

        provider_ = provider_ecu_.apps_["provider"];
        consumer_ = consumer_ecu_.apps_["consumer"];
        ASSERT_NE(provider_, nullptr);
        ASSERT_NE(consumer_, nullptr);
    }

    void set_routing_state(vsomeip::routing_state_e _state) { provider_ecu_.router_->set_routing_state(_state); }

    [[nodiscard]] bool consumer_sees(service_instance const& _si, bool _available, std::chrono::milliseconds _timeout) {
        auto const its_state = _available ? service_availability::available(_si) : service_availability::unavailable(_si);
        return consumer_->availability_record_.wait_for_last(its_state, _timeout);
    }

    // The provider ECU's router app only sees the service once the routing manager took over the offer.
    [[nodiscard]] bool router_has_offer(service_instance const& _si) {
        provider_ecu_.router_->request_service(_si);
        return provider_ecu_.router_->availability_record_.wait_for_last(service_availability::available(_si),
                                                                         common::scaled_timeout(std::chrono::seconds(5)));
    }

    // The watchdog only counts from the end of the initial wait phase; VSOMEIP_TERMINATE then waits 2 s
    // before aborting. One more second of slack.
    [[nodiscard]] std::chrono::milliseconds terminate_window() const {
        return common::scaled_timeout(initial_delay_ + watchdog_time_ + std::chrono::seconds(3));
    }

    std::chrono::milliseconds initial_delay_{0};
};

// 1. the UDP+TCP service only gets its UDP endpoint, SD never announces it
// 2. suspend + resume arms the watchdog, no own offer can come back
TEST_F(offer_watchdog, a_udp_tcp_service_missing_its_tcp_endpoint_does_not_trip_it) {
    start_apps();
    fail_on_tcp_port_bind(provider_tcp_port(udp_tcp_service.instance_), true);
    consumer_->request_service(udp_tcp_service.instance_);
    provider_->offer(udp_tcp_service);
    ASSERT_FALSE(consumer_sees(udp_tcp_service.instance_, true, std::chrono::seconds(1))) << "the UDP-only offer was announced";

    set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
    EXPECT_FALSE(consumer_sees(udp_tcp_service.instance_, true, terminate_window()));

    fail_on_tcp_port_bind(provider_tcp_port(udp_tcp_service.instance_), false);
    provider_->stop_offer(udp_tcp_service.instance_);
    provider_->offer(udp_tcp_service);
    EXPECT_TRUE(consumer_sees(udp_tcp_service.instance_, true, common::scaled_timeout(std::chrono::seconds(8))));
}

// 1. suspend, the consumer loses the service
// 2. resume arms the watchdog, the offer waits for the end of the 1.5 s initial wait phase
// 3. the service is stopped before that, nothing is due anymore
TEST_F(offer_watchdog, stopping_the_only_offer_before_it_is_sent_does_not_trip_it) {
    start_apps(std::chrono::milliseconds(1500));
    consumer_->request_service(udp_only_service.instance_);
    provider_->offer(udp_only_service);
    ASSERT_TRUE(consumer_sees(udp_only_service.instance_, true, common::scaled_timeout(std::chrono::seconds(5))));

    set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    ASSERT_TRUE(consumer_sees(udp_only_service.instance_, false, common::scaled_timeout(std::chrono::seconds(5))));
    set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
    provider_->stop_offer(udp_only_service.instance_);
    EXPECT_FALSE(consumer_sees(udp_only_service.instance_, true, terminate_window())) << "the offer went out before it was stopped";

    provider_->offer(udp_only_service);
    EXPECT_TRUE(consumer_sees(udp_only_service.instance_, true, common::scaled_timeout(std::chrono::seconds(8))));
}

// The first offer after the resume only leaves once the initial wait phase, longer than the watchdog time, ended.
TEST_F(offer_watchdog, an_initial_wait_phase_longer_than_the_watchdog_time_does_not_trip_it) {
    start_apps(watchdog_time_ * 3 / 2);
    consumer_->request_service(udp_only_service.instance_);
    provider_->offer(udp_only_service);
    ASSERT_TRUE(consumer_sees(udp_only_service.instance_, true, common::scaled_timeout(std::chrono::seconds(5))));

    set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    ASSERT_TRUE(consumer_sees(udp_only_service.instance_, false, common::scaled_timeout(std::chrono::seconds(5))));
    set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
    ASSERT_TRUE(consumer_sees(udp_only_service.instance_, true, common::scaled_timeout(std::chrono::seconds(5))));
    EXPECT_FALSE(consumer_sees(udp_only_service.instance_, false, terminate_window()));
}

// 1. the routing manager starts suspended by configuration, the provider offers while it is suspended
// 2. a redundant suspend (no state change), then the first resume arms the watchdog
// 3. the service is stopped before its first offer leaves, nothing is due anymore
TEST_F(offer_watchdog, stopping_the_only_offer_right_after_the_first_resume_from_initial_suspend_does_not_trip_it) {
    provider_ecu_.config().with_initial_state_suspended();
    start_apps(std::chrono::milliseconds(1500));
    consumer_->request_service(udp_only_service.instance_);
    provider_->offer(udp_only_service);
    ASSERT_FALSE(consumer_sees(udp_only_service.instance_, true, std::chrono::seconds(1))) << "announced while suspended";

    set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
    provider_->stop_offer(udp_only_service.instance_);
    EXPECT_FALSE(consumer_sees(udp_only_service.instance_, true, terminate_window())) << "the offer went out before it was stopped";

    provider_->offer(udp_only_service);
    EXPECT_TRUE(consumer_sees(udp_only_service.instance_, true, common::scaled_timeout(std::chrono::seconds(8))));
}

// The death statement runs in a forked child; the parent starts nothing, so it is still single-threaded at the fork.
struct offer_watchdog_DeathTest : public offer_watchdog {
    // The abort is expected: SIGKILL ends the child without a core and without exit-time cleanup, which valgrind
    // runs on one thread after stopping the others, and which can then block on a stdio lock one of them held.
    static void kill_on_abort() {
        struct sigaction its_action { };
        its_action.sa_handler = [](int) { ::raise(SIGKILL); };
        ::sigaction(SIGABRT, &its_action, nullptr);
    }
};

// 1. the SD socket holds everything it is handed, before any offer exists: no send of an offer can still complete
//    after the resume and count as one that came back
// 2. the provider offers a service, the routing manager takes it over, it never leaves
// 3. suspend + resume: the offer is due, but never comes back -> the routing manager terminates
// SD treats an offer it never sends exactly like one that never comes back.
TEST_F(offer_watchdog_DeathTest, an_offer_that_never_comes_back_terminates_the_routing_manager) {
    EXPECT_EXIT(
            {
                kill_on_abort();
                start_apps();
                ASSERT_TRUE(delay_boardnet_sending(provider_ecu_.sd_endpoint(), true));
                consumer_->request_service(udp_only_service.instance_);
                provider_->offer(udp_only_service);
                ASSERT_TRUE(router_has_offer(udp_only_service.instance_)) << "the routing manager never got the offer";
                ASSERT_FALSE(consumer_sees(udp_only_service.instance_, true, std::chrono::seconds(1))) << "the offer left the SD socket";

                set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
                set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
                // Only the abort may end this statement early.
                std::this_thread::sleep_for(terminate_window());
            },
            ::testing::KilledBySignal(SIGKILL), "TERMINATING DUE TO 'No offer was received after resume'");
}

// 1. the provider's router never joins the SD multicast group: its own offers reach the consumer, but never
//    come back to itself
// 2. suspend + resume: the offer leaves, the consumer sees the service again
// 3. the service is stopped before the watchdog expires: nothing is due anymore, but an offer left and never came
//    back -> the routing manager terminates
TEST_F(offer_watchdog_DeathTest, an_offer_that_left_but_never_came_back_terminates_even_if_stopped_since) {
    EXPECT_EXIT(
            {
                kill_on_abort();
                ignore_router_all_multicast_joins(provider_ecu_.router_name_, true);
                start_apps();
                consumer_->request_service(udp_only_service.instance_);
                provider_->offer(udp_only_service);
                ASSERT_TRUE(consumer_sees(udp_only_service.instance_, true, common::scaled_timeout(std::chrono::seconds(5))));

                set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
                ASSERT_TRUE(consumer_sees(udp_only_service.instance_, false, common::scaled_timeout(std::chrono::seconds(5))));
                set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
                ASSERT_TRUE(consumer_sees(udp_only_service.instance_, true, common::scaled_timeout(std::chrono::seconds(5))))
                        << "the offer did not leave";
                provider_->stop_offer(udp_only_service.instance_);
                // Only the abort may end this statement early.
                std::this_thread::sleep_for(terminate_window());
            },
            ::testing::KilledBySignal(SIGKILL), "TERMINATING DUE TO 'No offer was received after resume'");
}

inline ecu_config colliding_consumer_config() {
    ecu_config cfg{boardnet::ecu_three_config};
    cfg.apps_ = {application_config{"router_three", 0x6310}};
    return cfg;
}

// Two consumer ECUs sharing a client id, one provider ECU. The provider resolves the response target
// from the SOME/IP header alone (server_endpoint_impl::to_clients_key -> service|method|client), which
// is identical for both consumers, so the second request overwrites the first one's target.
struct response_target_collision : public base_fake_socket_fixture {
    ecu_setup provider_ecu_{"ecu_two", boardnet::ecu_two_config, *socket_manager_};
    ecu_setup consumer_a_ecu_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    ecu_setup consumer_b_ecu_{"ecu_three", colliding_consumer_config(), *socket_manager_};

    app* provider_{};
    app* consumer_a_{};
    app* consumer_b_{};

    interface const service_ = interfaces::boardnet::service_3344;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::shared_ptr<vsomeip::message>> pending_requests_;

    void start_ecus() {
        provider_ecu_.prepare();
        consumer_a_ecu_.prepare();
        consumer_b_ecu_.prepare();

        provider_ecu_.start_router();
        consumer_a_ecu_.start_router();
        consumer_b_ecu_.start_router();

        provider_ = provider_ecu_.router_;
        consumer_a_ = consumer_a_ecu_.router_;
        consumer_b_ = consumer_b_ecu_.router_;

        // Park requests instead of answering them: both must be outstanding before the first
        // response is sent, otherwise the target map still holds the right entry when consulted.
        provider_->get_application()->register_message_handler(service_.instance_.service_, service_.instance_.instance_, TEST_METHOD,
                                                               [this](std::shared_ptr<vsomeip::message> const& _request) {
                                                                   std::scoped_lock its_lock{mutex_};
                                                                   pending_requests_.push_back(_request);
                                                                   cv_.notify_all();
                                                               });
    }

    [[nodiscard]] bool await_pending_requests(size_t _count) {
        std::unique_lock its_lock{mutex_};
        return cv_.wait_for(its_lock, common::scaled_timeout(std::chrono::seconds(3)), [&] { return pending_requests_.size() >= _count; });
    }

    // Echoes the request payload back so every response is attributable to its requester.
    void answer_pending_requests() {
        std::scoped_lock its_lock{mutex_};
        for (auto const& its_request : pending_requests_) {
            auto its_response = vsomeip::runtime::get()->create_response(its_request);
            its_response->set_payload(vsomeip::runtime::get()->create_payload(its_request->get_payload()->get_data(),
                                                                              its_request->get_payload()->get_length()));
            provider_->get_application()->send(its_response);
        }
    }
};

TEST_F(response_target_collision, each_consumer_receives_only_its_own_response) {
    // SIP_RPC_701: Client ID must be unique vehicle-wide (e.g. via a configurable prefix), not
    // just ECU-local, so it alone can key a response's target - which the collision here violates.
    GTEST_SKIP() << "This test is known to fail due to SIP_RPC_701 violation;";
    start_ecus();

    provider_->offer(service_);

    for (auto* its_consumer : {consumer_a_, consumer_b_}) {
        its_consumer->request_service(service_.instance_);
        ASSERT_TRUE(its_consumer->availability_record_.wait_for_last(service_availability::available(service_.instance_)))
                << "Consumer never saw the service become available.";
    }

    ASSERT_EQ(consumer_a_->get_client_id(), consumer_b_->get_client_id()) << "Both consumers must share a client id for this test.";

    std::vector<unsigned char> const payload_a{0xA1};
    std::vector<unsigned char> const payload_b{0xB2};

    consumer_a_->send_request({service_.instance_, TEST_METHOD, vsomeip::message_type_e::MT_REQUEST, false /* UDP */, payload_a});
    consumer_b_->send_request({service_.instance_, TEST_METHOD, vsomeip::message_type_e::MT_REQUEST, false /* UDP */, payload_b});

    ASSERT_TRUE(await_pending_requests(2)) << "The provider did not receive both requests.";
    answer_pending_requests();

    message_checker const response_a{std::nullopt, service_.instance_, TEST_METHOD, vsomeip::message_type_e::MT_RESPONSE, payload_a};
    message_checker const response_b{std::nullopt, service_.instance_, TEST_METHOD, vsomeip::message_type_e::MT_RESPONSE, payload_b};

    EXPECT_TRUE(consumer_a_->message_record_.wait_for(response_a))
            << "Consumer A never got its response.\nRecord: " << consumer_a_->message_record_;
    EXPECT_TRUE(consumer_b_->message_record_.wait_for(response_b))
            << "Consumer B never got its response.\nRecord: " << consumer_b_->message_record_;

    EXPECT_FALSE(consumer_a_->message_record_.wait_for(response_b, std::chrono::milliseconds(500)))
            << "Consumer A received the response addressed to consumer B.";
    EXPECT_FALSE(consumer_b_->message_record_.wait_for(response_a, std::chrono::milliseconds(500)))
            << "Consumer B received the response addressed to consumer A.";
}

struct test_boardnet : public base_fake_socket_fixture {
    void start_apps() {
        consumer_ecu_.prepare();
        provider_ecu_.prepare();

        consumer_ecu_.start_apps();
        provider_ecu_.start_apps();

        consumer_ = consumer_ecu_.apps_[consumer_name_];
        provider_ = provider_ecu_.apps_[provider_name_];
    }

    std::string const consumer_name_{"consumer"};
    std::string const provider_name_{"provider"};

    interface const interface_{service_instance{.service_ = 0x1000, .instance_ = 0x1, .major_ = 0x1, .minor_ = 0x0},
                               {},
                               {event_spec{0x8001, {0x8001}, vsomeip::reliability_type_e::RT_UNRELIABLE}}};

    ecu_setup consumer_ecu_{"consumer_ecu",
                            [this]() {
                                auto cfg = boardnet::ecu_one_config;
                                cfg.apps_.push_back(application_config{consumer_name_, 0x1001});
                                return cfg;
                            }(),
                            *socket_manager_};
    ecu_setup provider_ecu_{
            "provider_ecu",
            [this]() {
                auto cfg = boardnet::ecu_two_config;
                cfg.services_.clear();
                cfg.apps_.push_back(application_config{
                        provider_name_, 0x2001}); // manually hard-coding the client ids avoids collision during request-response forwarding
                return cfg;
            }()
                    .add_interface({interface_}),
            *socket_manager_};

    app* consumer_;
    app* provider_;

    // Default SD multicast group address (VSOMEIP_SD_DEFAULT_MULTICAST); not overridden here.
    boost::asio::ip::udp::endpoint const multicast_ep_{boost::asio::ip::make_address("224.224.224.0"), 30490};
};

TEST_F(test_boardnet, start_as_suspended_no_offers) {
    /// verify that while starting-as-suspended, no offers are sent out

    provider_ecu_.config().with_initial_state_suspended();
    start_apps();
    consumer_->request_service(interface_.instance_);

    auto const available = service_availability::available(interface_.instance_);
    auto const observation_time = common::scaled_timeout(std::chrono::milliseconds(100));

    provider_->offer(interface_.instance_);
    ASSERT_FALSE(consumer_->availability_record_.wait_for_last(available, observation_time)) << "Service became available while suspended";

    provider_->stop_offer(interface_.instance_);
    ASSERT_FALSE(consumer_->availability_record_.wait_for_last(available, observation_time))
            << "Service became available after stop-offer while suspended";

    // Resuming must not resurrect the offer that was stopped during suspension.
    provider_ecu_.router_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
    ASSERT_FALSE(consumer_->availability_record_.wait_for_last(available, observation_time))
            << "Stopped service became available on resume";

    provider_->offer(interface_.instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(available));
}

TEST_F(test_boardnet, start_as_suspended_no_traffic) {
    /// verify that while starting-as-suspended, no SD traffic goes out

    provider_ecu_.config().with_initial_state_suspended();
    auto gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe({provider_ecu_.sd_endpoint(), provider_ecu_.router_name_}, udp_party::any(), gate->get_data_pipe()));
    gate->block_at(someip_gate::sd_predicate{[](std::shared_ptr<sd::message_impl> const& msg) {
        for (auto const& e : msg->get_entries()) {
            TEST_LOG << "SD entry: type=" << static_cast<int>(e->get_type()) << ", service=0x" << std::hex << e->get_service()
                     << ", instance=0x" << e->get_instance() << ", major=" << static_cast<unsigned>(e->get_major_version());
        }
        return !msg->get_entries().empty();
    }});

    start_apps();
    consumer_->request_service(interface_.instance_);

    auto const available = service_availability::available(interface_.instance_);
    auto const observation_time = common::scaled_timeout(std::chrono::milliseconds(100));

    provider_->offer(interface_.instance_);
    ASSERT_FALSE(gate->wait_for_blocked(observation_time)) << "SD traffic was sent while suspended";

    provider_->stop_offer(interface_.instance_);
    ASSERT_FALSE(gate->wait_for_blocked(observation_time)) << "SD traffic was sent after stop-offer while suspended";

    // Resuming must not resurrect the offer that was stopped during suspension.
    provider_ecu_.router_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
    ASSERT_FALSE(gate->wait_for_blocked(observation_time)) << "SD traffic was sent for the stopped service on resume";

    provider_->offer(interface_.instance_);
    ASSERT_TRUE(gate->wait_for_blocked()) << "No SD traffic was sent after re-offering on resume";
    gate->block(false);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(available));
}

TEST_F(test_boardnet, regression_test_to_avoid_udp_client_restart_loops) {
    // This test checks for a regression where vsomeip would be stuck in an availability loop when
    // an UDP endpoint would receive a connection refused error.
    //
    // This was caused by not observing the service provider's STOP OFFER and trying to send
    // messages to the UDP port where the service was previously offered.
    // configure "kernel behavior" (i.e. when a connected udp socket sends a datagram to a host that has no udp port bound to this address
    // the udp socket receives a connection_refused error on receive - because it received e.g. the icmp message "Destination port
    // unreachable")
    react_on_unassigned_udp_port(true);

    // ensure that a ttl expiry is not leading to an unavailable prematurely
    provider_ecu_.config().service_discovery_.ttl_ = 600;

    // helper to ensure a single OFFER is received
    auto gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {multicast_ep_, consumer_ecu_.router_name_}, gate->get_data_pipe()));
    gate->block_at(someip_gate::sd_trigger{sd::entry_type_e::OFFER_SERVICE, 600}, 2);

    start_apps();
    provider_->offer(interface_.instance_);
    consumer_->request_service(interface_.instance_);

    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(interface_.instance_)));
    // paranoia check: The gate works and we see only a single offer -> nothing in the pipe right now
    ASSERT_TRUE(gate->wait_for_blocked(std::chrono::seconds(30)));

    consumer_->availability_record_.clear();

    provider_ecu_.set_routing(fake_netlink_connector::state_e::DOWN); // now no udp message should reach the provider_ecu

    // this request is not expected to reach the provider. Instead due to the settings above it is expected that the udp client endpoint
    // receives an error.
    consumer_->send_request({interface_.instance_, 0x1111, vsomeip_v3::message_type_e::MT_REQUEST, {}});

    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(interface_.instance_)));
    // flakiness suffices to indicate a problem as the client endpoint should not have toggled "available"
    EXPECT_FALSE(consumer_->availability_record_.wait_for_last(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));
}
TEST_F(test_boardnet, udp_connection_refused_recv) {
    // This test checks for a regression where vsomeip would be stuck in an availability loop when
    // an UDP endpoint would receive a connection refused error.
    //
    // This was caused by not observing the service provider's STOP OFFER and trying to send
    // messages to the UDP port where the service was previously offered.
    // ensure that a ttl expiry is not leading to an unavailable prematurely
    provider_ecu_.config().service_discovery_.ttl_ = 600;

    // helper to ensure a single OFFER is received
    auto gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {multicast_ep_, consumer_ecu_.router_name_}, gate->get_data_pipe()));
    gate->block_at(someip_gate::sd_trigger{sd::entry_type_e::OFFER_SERVICE, 600}, 2);

    start_apps();
    provider_->offer(interface_.instance_);
    consumer_->request_service(interface_.instance_);

    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(interface_.instance_)));
    // paranoia check: The gate works and we see only a single offer -> nothing in the pipe right now
    ASSERT_TRUE(gate->wait_for_blocked(std::chrono::seconds(30)));
    // blocking multicast is not enough, also the unicast messages must be blocked
    provider_ecu_.set_routing(fake_netlink_connector::state_e::DOWN); // now no udp message should reach the provider_ecu

    consumer_->availability_record_.clear();

    // Insert a "Connection refused" error in the client-server connection.
    auto const consumer_endpoint = boost::asio::ip::udp::endpoint(consumer_ecu_.address(), 30491);
    ASSERT_TRUE(insert_udp_recv_error(consumer_endpoint, boost::asio::error::connection_refused));

    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(interface_.instance_)));
    // flakiness suffices to indicate a problem as the client endpoint should not have toggled "available"
    EXPECT_FALSE(consumer_->availability_record_.wait_for_last(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));
}

TEST_F(test_boardnet, udp_connection_refused_send) {
    // This test checks for a regression where vsomeip would be stuck in an availability loop when
    // an UDP endpoint would receive a connection refused error.
    //
    // This was caused by not observing the service provider's STOP OFFER and trying to send
    // messages to the UDP port where the service was previously offered.

    // ensure that a ttl expiry is not leading to an unavailable prematurely
    provider_ecu_.config().service_discovery_.ttl_ = 600;

    // helper to ensure a single OFFER is received
    auto gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {multicast_ep_, consumer_ecu_.router_name_}, gate->get_data_pipe()));
    gate->block_at(someip_gate::sd_trigger{sd::entry_type_e::OFFER_SERVICE, 600}, 2);

    start_apps();
    provider_->offer(interface_.instance_);
    consumer_->request_service(interface_.instance_);

    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(interface_.instance_)));
    // paranoia check: The gate works and we see only a single offer -> nothing in the pipe right now
    ASSERT_TRUE(gate->wait_for_blocked(std::chrono::seconds(30)));
    // blocking multicast is not enough, also the unicast messages must be blocked
    provider_ecu_.set_routing(fake_netlink_connector::state_e::DOWN); // now no udp message should reach the provider_ecu

    consumer_->availability_record_.clear();

    // Insert a "Connection refused" error in the client-server connection.
    auto const consumer_endpoint = boost::asio::ip::udp::endpoint(consumer_ecu_.address(), 30491);
    ASSERT_TRUE(insert_udp_send_error(consumer_endpoint, boost::asio::error::connection_refused));

    // this request is not expected to reach the provider. Instead due to the settings above it is expected that the udp client endpoint
    // receives an error.
    consumer_->send_request({interface_.instance_, 0x1111, vsomeip_v3::message_type_e::MT_REQUEST, {}});

    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(interface_.instance_)));
    // flakiness suffices to indicate a problem as the client endpoint should not have toggled "available"
    EXPECT_FALSE(consumer_->availability_record_.wait_for_last(service_availability::available(interface_.instance_),
                                                               std::chrono::milliseconds(100)));
}
}

// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "sample_configurations.hpp"

#include "../../../implementation/service_discovery/include/eventgroupentry_impl.hpp"
#include "../../../implementation/service_discovery/include/selective_option_impl.hpp"

#include "helpers/app.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/command_gate.hpp"
#include "helpers/ecu_setup.hpp"
#include "helpers/message_checker.hpp"
#include "helpers/someip_gate.hpp"
#include "helpers/someip_message.hpp"

#include "common/timeout_scale.hpp"

#include <vsomeip/vsomeip.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace vsomeip_v3::testing {

std::string const router_one_name_ = "router_one";
std::string const router_two_name_ = "router_two";
std::string const ecu_two_server_name_ = "ecu_two_server";
std::string const ecu_one_client_name_ = "ecu_one_client";
std::string const ecu_one_server_name_ = "ecu_one_server";

struct test_field_resubscribe : public base_fake_socket_fixture {
    std::vector<event_spec> const events_{{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                                          {0x8011, {0x1, 0x5}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                                          {0x8018, {0x4}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    std::vector<event_spec> const fields_{{0x8012, {0x2}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                                          {0x8013, {0x3}, vsomeip::reliability_type_e::RT_RELIABLE},
                                          {0x8014, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                                          {0x8015, {0x1, 0x5}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                                          {0x8016, {0x1, 0x5}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    interface iface_{0x3348, events_, fields_};

    ecu_config ecu_one_cfg_{boardnet::ecu_one_config};
    ecu_config ecu_two_cfg_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_.add_interface({iface_}), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg_.add_interface({iface_}), *socket_manager_};

    event_ids udp_field_{iface_.instance_, iface_.fields_[0]};
    event_ids tcp_field_{iface_.instance_, iface_.fields_[1]};
    event_ids mix_event_group_{iface_.instance_, iface_.fields_[2]};
    event_ids shared_event_group_field_{iface_.instance_, iface_.fields_[4]};
    event_ids plain_event_{iface_.instance_, iface_.events_[2]};

    std::vector<unsigned char> const payload_{0x5, 0x3};

    std::shared_ptr<someip_gate> ecu_one_sd_send_gate_ = someip_gate::create("ecu_one_sd_send_gate");
    std::shared_ptr<someip_gate> ecu_two_sd_send_gate_ = someip_gate::create("ecu_two_sd_send_gate");
    std::shared_ptr<someip_gate> notify_gate_ = someip_gate::create("notify_gate_");

    boost::asio::ip::udp::endpoint client_endpoint() { return {boardnet::ecu_one_config.unicast_ip_, 30491}; }

    void prepare_ecus_and_apps() {
        ecu_one_.add_app(ecu_one_client_name_);
        ecu_one_.add_app(ecu_one_server_name_);
        ecu_two_.add_app(ecu_two_server_name_);

        ecu_one_.prepare();
        ecu_two_.prepare();

        ASSERT_TRUE(
                set_udp_data_pipe({ecu_one_.sd_endpoint(), router_one_name_}, udp_party::any(), ecu_one_sd_send_gate_->get_data_pipe()));
        ASSERT_TRUE(
                set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, udp_party::any(), ecu_two_sd_send_gate_->get_data_pipe()));

        ecu_one_.start_apps();
        ecu_two_.start_apps();
    }
};

TEST_F(test_field_resubscribe, field_resubscribe_recovers_after_lost_initial_notification_udp) {
    // If a field's initial notification is lost, the first cyclic offer arriving at least half a cycle after
    // the subscribe must make the client force a StopSubscribe(ttl=0)+Subscribe pair, which prompts the
    // server to resend the initial value.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {client_endpoint(), router_one_name_}, notify_gate_->get_data_pipe()));

    server->offer(iface_);
    server->send_event(udp_field_, payload_);

    // Arm the gate before subscribing: the subscription triggers the initial field
    // delivery, which the gate must intercept.
    notify_gate_->block_at(
            {.service_ = iface_.instance_.service_, .method_ = udp_field_.event_id_, .type_ = vsomeip::message_type_e::MT_NOTIFICATION});

    router_one->request_service(iface_.instance_);
    router_one->subscribe_field({udp_field_});
    ASSERT_TRUE(notify_gate_->wait_for_blocked());

    // The first cyclic offer arriving at least half a cycle after the subscribe must force a
    // StopSubscribe(ttl=0) immediately followed by Subscribe.
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));

    // Release the withheld notification — recovery should complete.
    notify_gate_->block(false);
    message_checker checker{std::nullopt, iface_.instance_, udp_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, payload_};
    EXPECT_TRUE(router_one->message_record_.wait_for(checker));
}

TEST_F(test_field_resubscribe, field_resubscribe_recovers_after_lost_initial_notification_tcp) {
    // Same scenario as the UDP variant above, but for a TCP-transported field. The
    // initial notification travels over the TCP boardnet connection between the two
    // routers, so it must be intercepted there.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    ASSERT_TRUE(setup_data_pipe(router_one_name_, router_two_name_, socket_role::client, notify_gate_->get_data_pipe()));

    server->offer(iface_);
    server->send_event(tcp_field_, payload_);

    // Arm the gate before subscribing: the subscription triggers the initial field
    // delivery, which the gate must intercept.
    notify_gate_->block_at(
            {.service_ = iface_.instance_.service_, .method_ = tcp_field_.event_id_, .type_ = vsomeip::message_type_e::MT_NOTIFICATION});

    router_one->request_service(iface_.instance_);
    router_one->subscribe_field({tcp_field_});
    ASSERT_TRUE(notify_gate_->wait_for_blocked());

    // The first cyclic offer arriving at least half a cycle after the subscribe must force a
    // StopSubscribe(ttl=0) immediately followed by Subscribe.
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));

    // Release the withheld notification — recovery should complete.
    notify_gate_->block(false);
    message_checker tcp_checker{std::nullopt, iface_.instance_, tcp_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, payload_};
    EXPECT_TRUE(router_one->message_record_.wait_for(tcp_checker));
}

TEST_F(test_field_resubscribe, field_resubscribe_recovers_after_lost_initial_notification_mix_event_group) {
    // Same scenario as the variants above, though for a field in a mixed event group.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {client_endpoint(), router_one_name_}, notify_gate_->get_data_pipe()));

    server->offer(iface_);
    server->send_event(mix_event_group_, payload_);

    // Arm the gate before subscribing: the subscription triggers the initial field
    // delivery, which the gate must intercept.
    notify_gate_->block_at({.service_ = iface_.instance_.service_,
                            .method_ = mix_event_group_.event_id_,
                            .type_ = vsomeip::message_type_e::MT_NOTIFICATION});

    router_one->request_service(iface_.instance_);
    router_one->subscribe_eventgroup_field({mix_event_group_});
    ASSERT_TRUE(notify_gate_->wait_for_blocked());

    // The first cyclic offer arriving at least half a cycle after the subscribe must force a
    // StopSubscribe(ttl=0) immediately followed by Subscribe.
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));

    // Release the withheld notification — recovery should complete.
    notify_gate_->block(false);
    message_checker checker{std::nullopt, iface_.instance_, mix_event_group_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, payload_};
    EXPECT_TRUE(router_one->message_record_.wait_for(checker));
}

TEST_F(test_field_resubscribe, field_resubscribe_recovers_after_lost_initial_notification_shared_event_group) {
    // Same scenario as the variants above, though for fields in the same shared event groups.
    prepare_ecus_and_apps();

    auto* client_one = ecu_one_.apps_[ecu_one_client_name_];
    auto* client_two = ecu_one_.apps_[ecu_one_server_name_];
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {client_endpoint(), router_one_name_}, notify_gate_->get_data_pipe()));

    server->offer(iface_);
    server->send_event(shared_event_group_field_, payload_);

    // Arm the gate before subscribing: the subscription triggers the initial field
    // delivery, which the gate must intercept.
    notify_gate_->block_at({.service_ = iface_.instance_.service_,
                            .method_ = shared_event_group_field_.event_id_,
                            .type_ = vsomeip::message_type_e::MT_NOTIFICATION});

    client_one->request_service(iface_.instance_);
    client_two->request_service(iface_.instance_);
    client_one->subscribe_field({shared_event_group_field_});
    client_one->subscribe_field({iface_.instance_, iface_.fields_[3]});
    client_one->subscribe_field({iface_.instance_, iface_.events_[1]});
    client_two->subscribe_field({shared_event_group_field_});
    client_two->subscribe_field({iface_.instance_, iface_.fields_[3]});
    client_two->subscribe_field({iface_.instance_, iface_.events_[1]});

    ASSERT_TRUE(notify_gate_->wait_for_blocked());

    // The first cyclic offer arriving at least half a cycle after the subscribe must force a
    // StopSubscribe(ttl=0) immediately followed by Subscribe.
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));

    // Release the withheld notification — recovery should complete.
    notify_gate_->block(false);
    message_checker checker{std::nullopt, iface_.instance_, shared_event_group_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                            payload_};
    EXPECT_TRUE(client_one->message_record_.wait_for(checker));
    EXPECT_TRUE(client_two->message_record_.wait_for(checker));

    // A later cyclic offer shall still trigger a StopSubscribe+Subscribe pair, because one of the fields is
    // still missing the initial notification.
    ecu_one_sd_send_gate_->sd_record_.clear();
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));
}

TEST_F(test_field_resubscribe, field_resubscribe_repeats_while_value_still_missing) {
    // Retries are unbounded by design: as long as the field's value never arrives,
    // subsequent cyclic offers must keep forcing the stop+subscribe pair.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {client_endpoint(), router_one_name_}, notify_gate_->get_data_pipe()));

    server->offer(iface_);
    server->send_event(udp_field_, payload_);

    notify_gate_->block_at(
            {.service_ = iface_.instance_.service_, .method_ = udp_field_.event_id_, .type_ = vsomeip::message_type_e::MT_NOTIFICATION});

    router_one->request_service(iface_.instance_);
    router_one->subscribe_field({udp_field_});
    ASSERT_TRUE(notify_gate_->wait_for_blocked());

    // First forced resubscribe, once half a cycle has passed without the initial value.
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}));

    // The notification stays blocked — a later cyclic offer must trigger it again.
    ecu_one_sd_send_gate_->sd_record_.clear();
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}));
}

TEST_F(test_field_resubscribe, no_forced_resubscribe_for_plain_event) {
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    server->offer(iface_);
    server->send_event(plain_event_, payload_);

    router_one->request_service(iface_.instance_);
    router_one->subscribe_event({plain_event_});

    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}, std::chrono::seconds(2)));
    ASSERT_FALSE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, std::chrono::seconds(2)));
}

TEST_F(test_field_resubscribe, no_forced_resubscribe_once_initial_value_delivered) {
    // Regression guard for the healthy path: once the initial notification is
    // delivered normally, subsequent cyclic offers must not force a resubscribe.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    server->offer(iface_);
    server->send_event(udp_field_, payload_);

    router_one->request_service(iface_.instance_);
    router_one->subscribe_field({udp_field_});

    message_checker checker{std::nullopt, iface_.instance_, udp_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, payload_};
    ASSERT_TRUE(router_one->message_record_.wait_for(checker));

    ecu_one_sd_send_gate_->sd_record_.clear();
    EXPECT_FALSE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}));
}

TEST_F(test_field_resubscribe, field_resubscribe_late_field_registration) {
    // Ensure the initial notification is properly tracked even if the field
    // is registered after a notification has been sent for another field of the eventgroup.
    prepare_ecus_and_apps();

    auto* client_one = ecu_one_.apps_[ecu_one_client_name_];
    auto* client_two = ecu_one_.apps_[ecu_one_server_name_];
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {client_endpoint(), router_one_name_}, notify_gate_->get_data_pipe()));

    server->offer(iface_);
    server->send_event(shared_event_group_field_, payload_);

    client_one->request_service(iface_.instance_);
    client_two->request_service(iface_.instance_);
    client_one->subscribe_field({shared_event_group_field_});
    client_two->subscribe_field({shared_event_group_field_});

    message_checker checker{std::nullopt, iface_.instance_, shared_event_group_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                            payload_};
    EXPECT_TRUE(client_one->message_record_.wait_for(checker));
    EXPECT_TRUE(client_two->message_record_.wait_for(checker));

    ecu_one_sd_send_gate_->sd_record_.clear();

    // Clients now subscribe to another field in the same shared event group, which has not yet been notified.
    client_one->subscribe_field({iface_.instance_, iface_.fields_[3]});
    client_two->subscribe_field({iface_.instance_, iface_.fields_[3]});

    // A cyclic offer arriving at least half a cycle after the subscribe must force a StopSubscribe(ttl=0)
    // immediately followed by Subscribe, because the newly registered field has not yet been notified.
    ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));
}

constexpr auto half_cycle_ = std::chrono::milliseconds(VSOMEIP_SD_DEFAULT_CYCLIC_OFFER_DELAY / 2);

// The repetition phase doubles its delay each round, so pinning the base delay puts the offers at
// known times (~200/600/1400/3000ms) and lands the 600ms one inside the grace period the tests
// observe. Left unset, vsomeip's own 10ms default would finish the whole burst before the tests
// start looking.
constexpr uint32_t repetitions_base_delay_{200};

struct test_forced_resubscribe_timing : public base_fake_socket_fixture {

    std::vector<event_spec> const events_{{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                                          {0x8017, {0x6}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    std::vector<event_spec> const fields_{{0x8012, {0x2}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    interface iface_{0x334a, events_, fields_};

    ecu_config ecu_one_cfg_{boardnet::ecu_one_config};
    ecu_config ecu_two_cfg_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_.add_interface({iface_}), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg_.add_interface({iface_}), *socket_manager_};

    event_ids udp_field_{iface_.instance_, iface_.fields_[0]};
    event_ids plain_only_event_{iface_.instance_, iface_.events_[1]};

    std::vector<unsigned char> const payload_{0x5, 0x3};

    std::shared_ptr<someip_gate> ecu_one_sd_send_gate_ = someip_gate::create();
    std::shared_ptr<someip_gate> ecu_two_sd_multicast_gate_ = someip_gate::create();
    std::shared_ptr<someip_gate> ecu_two_sd_unicast_gate_ = someip_gate::create();
    std::shared_ptr<someip_gate> notify_gate_ = someip_gate::create();

    boost::asio::ip::udp::endpoint const multicast_ep_{boost::asio::ip::make_address("224.224.224.0"), 30490};

    boost::asio::ip::udp::endpoint client_endpoint() { return {boardnet::ecu_one_config.unicast_ip_, 30491}; }

    void prepare_ecus_and_apps() {
        for (auto* its_ecu : {&ecu_one_, &ecu_two_}) {
            its_ecu->config().service_discovery_.repetitions_base_delay_ = repetitions_base_delay_;
        }

        ecu_two_.add_app(ecu_two_server_name_);

        ecu_one_.prepare();
        ecu_two_.prepare();

        ASSERT_TRUE(
                set_udp_data_pipe({ecu_one_.sd_endpoint(), router_one_name_}, udp_party::any(), ecu_one_sd_send_gate_->get_data_pipe()));
        // SubscribeAcks are unicast and cyclic offers are multicast. someip_gate blocking stalls the
        // whole pipe, so they need separate pipes: stalling the acks must not hold back the offers.
        ASSERT_TRUE(set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, {ecu_one_.sd_endpoint(), router_one_name_},
                                      ecu_two_sd_unicast_gate_->get_data_pipe()));
        ASSERT_TRUE(set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, {multicast_ep_},
                                      ecu_two_sd_multicast_gate_->get_data_pipe()));

        ecu_one_.start_apps();
        ecu_two_.start_apps();
    }

    // Subscribes to the field and withholds its initial notification.
    // Returns once the notification is withheld, which on a slow run can be after the repetition-phase
    // offer at ~200ms was already answered.
    void subscribe_field_with_initial_value_withheld() {
        auto* server = ecu_two_.apps_[ecu_two_server_name_];

        ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {client_endpoint(), router_one_name_}, notify_gate_->get_data_pipe()));

        server->offer(iface_);
        server->send_event(udp_field_, payload_);

        notify_gate_->block_at({.service_ = iface_.instance_.service_,
                                .method_ = udp_field_.event_id_,
                                .type_ = vsomeip::message_type_e::MT_NOTIFICATION});

        ecu_one_.router_->request_service(iface_.instance_);
        ecu_one_.router_->subscribe_field({udp_field_});
        ASSERT_TRUE(notify_gate_->wait_for_blocked());
    }
};

// The negative windows, where we expect the StopSubscribe/Subscribe to not happen,
// should not be scaled. If we scale the windows, we could receive a cyclic offer
// outside the grace period which would trigger a StopSubscribe/Subscribe.
TEST_F(test_forced_resubscribe_timing, no_forced_resubscribe_within_half_cycle_of_subscribe_when_initial_field_notification_withheld) {
    prepare_ecus_and_apps();

    // Don't send the initial notification to the field event, which should trigger the StopSubscribe/Subscribe.
    subscribe_field_with_initial_value_withheld();

    // Check that the client sent the initial subscribe and the one answering the repetition phase offer.
    EXPECT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_count({sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}, 2, half_cycle_ * 9 / 10));
    // Check that the service consumer doesn't send a StopSubscribe within the grace period.
    EXPECT_FALSE(
            ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, std::chrono::milliseconds(1)));

    // Once half a cycle has passed without the initial value, the pair must go out.
    EXPECT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));
}

TEST_F(test_forced_resubscribe_timing, forced_resubscribe_when_subscribe_ack_withheld) {
    prepare_ecus_and_apps();

    auto* server = ecu_two_.apps_[ecu_two_server_name_];
    server->offer(iface_);

    // Stall the SubscribeAck on the unicast pipe. Offers keep arriving over multicast, so the
    // service stays available and its TTL keeps being refreshed.
    ecu_two_sd_unicast_gate_->block_at(someip_gate::sd_trigger{sd::entry_type_e::SUBSCRIBE_EVENTGROUP_ACK, 3});

    ecu_one_.router_->request_service(iface_.instance_);
    ecu_one_.router_->subscribe_event({plain_only_event_});
    ASSERT_TRUE(ecu_two_sd_unicast_gate_->wait_for_blocked());

    ecu_one_sd_send_gate_->sd_record_.clear();

    // Check that the service consumer doesn't send a StopSubscribe within the grace period.
    // Use a slightly smaller window to ensure that we are really within the grace period, and it didn't elapse already.
    EXPECT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}, half_cycle_ * 9 / 10));
    EXPECT_FALSE(
            ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, std::chrono::milliseconds(1)));

    // No field is involved, so this pair can only be driven by the missing SubscribeAck.
    EXPECT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_sequence(
            {{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}}));
}

// Tests for the selective subscriptions.
// An eventgroup is selective only when it holds exactly one event and that event was registered as
// ET_SELECTIVE_EVENT, so the interface below carries a single event in its own eventgroup and both
// subscribers must go through subscribe_selective. Only ecu_two offers the service.
struct test_selective_subscription : public base_fake_socket_fixture {
    std::string const subscriber_name_ = "selective_subscriber";

    interface iface_{0x334b, {event_spec{0x8018, {0x7}, vsomeip::reliability_type_e::RT_UNRELIABLE}}, {}};

    ecu_config ecu_one_cfg_{boardnet::ecu_one_config};
    ecu_config ecu_two_cfg_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_.add_interface({iface_}), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg_.add_interface({iface_}), *socket_manager_};

    event_ids selective_event_{iface_.instance_, iface_.events_[0]};

    std::shared_ptr<someip_gate> ecu_two_sd_unicast_gate_ = someip_gate::create();

    std::shared_ptr<attribute_recorder<someip_sd_record_message>> sd_record_ =
            std::make_shared<attribute_recorder<someip_sd_record_message>>();
    std::shared_ptr<attribute_recorder<std::set<vsomeip::client_t>>> selective_clients_ =
            std::make_shared<attribute_recorder<std::set<vsomeip::client_t>>>();
    std::shared_ptr<attribute_recorder<vsomeip::client_t>> subscribing_clients_ = std::make_shared<attribute_recorder<vsomeip::client_t>>();

    std::shared_ptr<data_pipe> sd_send_pipe_ = std::make_shared<data_pipe>(static_cast<data_pipe::external_message_checker_t>(
            [its_sd_record = sd_record_, its_selective_clients = selective_clients_](someip_message const& _message) {
                if (_message.sd_) {
                    for (auto const& its_entry : _message.sd_->get_entries()) {
                        its_sd_record->record(someip_sd_record_message{its_entry->get_type(), its_entry->get_ttl()});
                        if (its_entry->get_type() == sd::entry_type_e::SUBSCRIBE_EVENTGROUP) {
                            auto const its_eventgroup_entry = std::static_pointer_cast<sd::eventgroupentry_impl>(its_entry);
                            if (auto const its_option = its_eventgroup_entry->get_selective_option()) {
                                its_selective_clients->record(its_option->get_clients());
                            }
                        }
                    }
                }
                return data_pipe_state::OPEN;
            }));

    void prepare_ecus_and_apps() {
        for (auto* its_ecu : {&ecu_one_, &ecu_two_}) {
            its_ecu->config().service_discovery_.repetitions_base_delay_ = repetitions_base_delay_;
        }

        ecu_one_.add_app(subscriber_name_);
        ecu_two_.add_app(ecu_two_server_name_);

        ecu_one_.prepare();
        ecu_two_.prepare();

        ASSERT_TRUE(set_udp_data_pipe({ecu_one_.sd_endpoint(), router_one_name_}, udp_party::any(), sd_send_pipe_));
        // SubscribeAcks are unicast and cyclic offers are multicast. someip_gate blocking stalls the
        // whole pipe, so they need separate pipes: stalling the acks must not hold back the offers.
        ASSERT_TRUE(set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, {ecu_one_.sd_endpoint(), router_one_name_},
                                      ecu_two_sd_unicast_gate_->get_data_pipe()));

        ecu_one_.start_apps();
        ecu_two_.start_apps();

        ASSERT_TRUE(ecu_one_.router_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        ASSERT_TRUE(ecu_one_.apps_[subscriber_name_]->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    }
};

TEST_F(test_selective_subscription, selective_subscription_grows_the_client_option) {
    prepare_ecus_and_apps();

    auto* client_one = ecu_one_.router_;
    auto* client_two = ecu_one_.apps_[subscriber_name_];
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    server->register_group_subscription_handler(selective_event_,
                                                [its_subscribing_clients = subscribing_clients_](vsomeip::client_t _client, vsomeip::uid_t,
                                                                                                 vsomeip::gid_t, std::string const&,
                                                                                                 bool _is_subscribed) {
                                                    if (_is_subscribed) {
                                                        its_subscribing_clients->record(_client);
                                                    }
                                                    return true;
                                                });

    server->offer(iface_);

    client_one->request_service(iface_.instance_);
    client_two->request_service(iface_.instance_);

    std::set<vsomeip::client_t> const its_first_client{client_one->get_client_id()};
    std::set<vsomeip::client_t> const its_clients{client_one->get_client_id(), client_two->get_client_id()};

    client_one->subscribe_selective(selective_event_);
    ASSERT_TRUE(selective_clients_->wait_for_last(its_first_client))
            << "the first Subscribe carried no selective option, expected client " << client_one->get_client_id()
            << ", recorded: " << selective_clients_->to_string();
    ASSERT_TRUE(client_one->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(selective_event_)))
            << "the first client was never acknowledged";
    ASSERT_TRUE(subscribing_clients_->wait_for_last(client_one->get_client_id()))
            << "the provider was not told about the first client, expected " << client_one->get_client_id()
            << ", recorded: " << subscribing_clients_->to_string();

    // The acknowledgement answering the joining client lists every client of the eventgroup, so only
    // the ones still waiting may be reported upwards. Subscribing the second client once the first one
    // is acknowledged is what makes that observable.
    client_one->subscription_record_.clear();
    subscribing_clients_->clear();

    client_two->subscribe_selective(selective_event_);
    EXPECT_TRUE(selective_clients_->wait_for_last(its_clients))
            << "the Subscribe for the joining client did not carry both clients, expected " << client_one->get_client_id() << " and "
            << client_two->get_client_id() << ", recorded: " << selective_clients_->to_string();

    EXPECT_TRUE(subscribing_clients_->wait_for_last(client_two->get_client_id()))
            << "the provider was not told about the joining client, expected " << client_two->get_client_id()
            << ", recorded: " << subscribing_clients_->to_string();
    EXPECT_FALSE(subscribing_clients_->wait_for_any(client_one->get_client_id(), std::chrono::seconds(1)))
            << "the provider was told about the established client again, recorded: " << subscribing_clients_->to_string();

    EXPECT_TRUE(client_two->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(selective_event_)));
    EXPECT_FALSE(client_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(selective_event_),
                                                               std::chrono::seconds(1)))
            << "the established client was acknowledged a second time, recorded: " << client_one->subscription_record_.to_string();

    // Both clients are acknowledged and no field is involved, so nothing is ever waiting and the pair
    // must never be forced.
    EXPECT_FALSE(sd_record_->wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, std::chrono::seconds(3)));
}

TEST_F(test_selective_subscription, forced_resubscribe_covers_every_selective_client) {
    prepare_ecus_and_apps();

    auto* client_one = ecu_one_.router_;
    auto* client_two = ecu_one_.apps_[subscriber_name_];
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    server->offer(iface_);

    // Stall the SubscribeAck on the unicast pipe, so both clients stay unacknowledged and both end up
    // in the waiting set. Offers keep arriving over multicast, so the service stays available.
    ecu_two_sd_unicast_gate_->block_at(someip_gate::sd_trigger{sd::entry_type_e::SUBSCRIBE_EVENTGROUP_ACK, 3});

    client_one->request_service(iface_.instance_);
    client_two->request_service(iface_.instance_);

    // Subscribe the clients one after the other.
    client_one->subscribe_selective(selective_event_);
    std::set<vsomeip::client_t> const its_first_client{client_one->get_client_id()};
    ASSERT_TRUE(selective_clients_->wait_for_last(its_first_client))
            << "expected client " << client_one->get_client_id() << ", recorded: " << selective_clients_->to_string();

    client_two->subscribe_selective(selective_event_);
    std::set<vsomeip::client_t> const its_clients{client_one->get_client_id(), client_two->get_client_id()};
    ASSERT_TRUE(selective_clients_->wait_for_last(its_clients))
            << "both clients were never part of the same subscription, expected " << client_one->get_client_id() << " and "
            << client_two->get_client_id() << ", recorded: " << selective_clients_->to_string();

    sd_record_->clear();
    selective_clients_->clear();

    // Check that the service consumer doesn't send a StopSubscribe within the grace period.
    EXPECT_TRUE(sd_record_->wait_for_any({sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}, half_cycle_ * 9 / 10));
    EXPECT_FALSE(sd_record_->wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, std::chrono::milliseconds(1)));

    // One pair for the eventgroup, not one per client, and it must still address both of them.
    EXPECT_TRUE(
            sd_record_->wait_for_sequence({{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}},
                                          common::scaled_timeout(std::chrono::seconds(5))));
    EXPECT_TRUE(selective_clients_->wait_for_last(its_clients))
            << "the forced Subscribe dropped a client, expected " << client_one->get_client_id() << " and " << client_two->get_client_id()
            << ", recorded: " << selective_clients_->to_string();
}

// The acknowledgement state is the one thing tracked per client, so it is the only way two clients of
// the same selective subscription can diverge: the field-missing condition is per eventgroup, and this
// interface has no field at all, so a withheld ack is the only thing that can force the pair.
TEST_F(test_selective_subscription, unacknowledged_client_forces_a_resubscribe_for_the_whole_eventgroup) {
    prepare_ecus_and_apps();

    auto* client_one = ecu_one_.router_;
    auto* client_two = ecu_one_.apps_[subscriber_name_];
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    server->offer(iface_);

    client_one->request_service(iface_.instance_);
    client_two->request_service(iface_.instance_);

    client_one->subscribe_selective(selective_event_);
    ASSERT_TRUE(client_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(selective_event_)))
            << "the first client was never acknowledged";

    // Stall the unicast pipe only once the first client is acknowledged, so every later ack is held
    // and the second client can never be acknowledged. Offers keep arriving over multicast.
    ecu_two_sd_unicast_gate_->block_at(someip_gate::sd_trigger{sd::entry_type_e::SUBSCRIBE_EVENTGROUP_ACK, 3});

    client_two->subscribe_selective(selective_event_);
    ASSERT_TRUE(ecu_two_sd_unicast_gate_->wait_for_blocked()) << "no acknowledgement was held back";

    EXPECT_FALSE(client_two->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(selective_event_),
                                                               std::chrono::seconds(1)))
            << "the second client was acknowledged even though its ack was held";

    sd_record_->clear();
    selective_clients_->clear();

    // The pair is built per eventgroup, so the unacknowledged client makes it tear down and
    // re-establish the acknowledged client's subscription as well.
    EXPECT_TRUE(
            sd_record_->wait_for_sequence({{sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}, {sd::entry_type_e::SUBSCRIBE_EVENTGROUP, 3}},
                                          common::scaled_timeout(std::chrono::seconds(5))));
    std::set<vsomeip::client_t> const its_clients{client_one->get_client_id(), client_two->get_client_id()};
    EXPECT_TRUE(selective_clients_->wait_for_any(its_clients))
            << "the forced Subscribe did not address both clients, expected " << client_one->get_client_id() << " and "
            << client_two->get_client_id() << ", recorded: " << selective_clients_->to_string();
}

// Ensure that when a second selective subscription is received while the first is still pending,
// the subscription does not expire when its TTL is reached and the service consumer does not re-subscribe.
// Previously, if this situation happened a child subscription would be created and never deleted or updated.
// Eventually, this subscription would expire and the service consumer would send a Subscribe NACK to the client.
TEST_F(test_selective_subscription, joining_client_while_the_first_is_pending_keeps_the_subscription_alive) {
    prepare_ecus_and_apps();

    auto* client_one = ecu_one_.router_;
    auto* client_two = ecu_one_.apps_[subscriber_name_];
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    // Hold the acceptance of the first subscription until the provider receives the second one.
    // The child subscription is created before the subscribe is answered, so the first client is still
    // pending exactly when the child copies its state.
    auto accept_mutex = std::make_shared<std::mutex>();
    auto held_accept = std::make_shared<std::function<void(bool)>>();
    server->get_application()->register_async_subscription_handler(
            selective_event_.si_.service_, selective_event_.si_.instance_, selective_event_.eventgroup_id_,
            [its_subscribing_clients = subscribing_clients_, accept_mutex,
             held_accept](vsomeip::client_t _client, const vsomeip_sec_client_t*, std::string const&, bool _is_subscribed,
                          std::function<void(bool)> _accept) {
                if (!_is_subscribed) {
                    _accept(true);
                    return;
                }

                its_subscribing_clients->record(_client);

                std::function<void(bool)> its_first_accept;
                {
                    std::scoped_lock its_lock{*accept_mutex};
                    if (!*held_accept) {
                        *held_accept = _accept;
                        return;
                    }
                    its_first_accept = *held_accept;
                }

                its_first_accept(true);
                _accept(true);
            });

    server->offer(iface_);

    client_one->request_service(iface_.instance_);
    client_two->request_service(iface_.instance_);

    client_one->subscribe_selective(selective_event_);
    std::set<vsomeip::client_t> const its_first_client{client_one->get_client_id()};
    ASSERT_TRUE(selective_clients_->wait_for_last(its_first_client))
            << "the first Subscribe carried no selective option, expected client " << client_one->get_client_id()
            << ", recorded: " << selective_clients_->to_string();

    client_two->subscribe_selective(selective_event_);
    std::set<vsomeip::client_t> const its_clients{client_one->get_client_id(), client_two->get_client_id()};
    ASSERT_TRUE(selective_clients_->wait_for_last(its_clients))
            << "both clients were never part of the same subscription, expected " << client_one->get_client_id() << " and "
            << client_two->get_client_id() << ", recorded: " << selective_clients_->to_string();

    // A second notification for a client means its subscription was torn down and re-established.
    EXPECT_FALSE(subscribing_clients_->wait_for_count(client_one->get_client_id(), 2, std::chrono::seconds(4)))
            << "the provider was told about the first client twice, so the subscription expired and was re-established, recorded: "
            << subscribing_clients_->to_string();
}

const interface service_3344_instance_2{0x3344,
                                        {event_spec{0x8001, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}},
                                        {event_spec{0x8002, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}},
                                        0x2};

struct increased_initial_delay_with_multiple_instances : public base_fake_socket_fixture {

    void start_apps() {
        ecu_two_.add_guest({"guest_server", 0x1337});

        ecu_one_.prepare();
        ecu_two_.prepare();

        ecu_one_.start_apps();
        ecu_two_.start_apps();

        server_ = ecu_two_.apps_["guest_server"];

        ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        // A router joins the SD multicast group only after its external routing is ready. Before that, an offer gets no endpoints
        // and stopping it sends no StopOffer.
        ASSERT_TRUE(await_multicast_join(multicast_ep_.address(), 2));

        router_one_sd_gate_ = someip_gate::create();
        ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {multicast_ep_, router_one_name_}, router_one_sd_gate_->get_data_pipe()));
    }

    void block_at_stop_offer(service_instance _si) {
        router_one_sd_gate_->block_at(someip_gate::sd_predicate{[_si](std::shared_ptr<sd::message_impl> const& _message) {
            auto const& its_entries = _message->get_entries();
            return std::any_of(its_entries.begin(), its_entries.end(), [&_si](auto const& _entry) {
                return _entry->get_type() == sd::entry_type_e::OFFER_SERVICE && _entry->get_ttl() == 0
                        && _entry->get_instance() == _si.instance_;
            });
        }});
    }

    ecu_setup ecu_one_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two",
                       ecu_config{boardnet::ecu_two_config}
                               .with_initial_delay(10000, 10000)
                               .add_interface({interfaces::boardnet::service_3344, service_3344_instance_2}, 30502),
                       *socket_manager_};

    // Default SD multicast group address (VSOMEIP_SD_DEFAULT_MULTICAST); not overridden here.
    boost::asio::ip::udp::endpoint const multicast_ep_{boost::asio::ip::make_address("224.224.224.0"), 30490};

    std::shared_ptr<someip_gate> router_one_sd_gate_;
    app* server_{};
};

// This test verifies that vSomeIP sends a StopOffer for each service instance stopped during the initial wait phase, even if the service
// was never announced. To ensure we never leave the initial wait phase, we configure the initial_delay to 10 seconds.
TEST_F(increased_initial_delay_with_multiple_instances, sends_stop_offer_for_each_service_instance) {
    start_apps();

    const auto first_instance = interfaces::boardnet::service_3344.instance_;
    const auto second_instance = service_3344_instance_2.instance_;

    server_->offer(first_instance);
    server_->offer(second_instance);

    block_at_stop_offer(first_instance);
    server_->stop_offer(first_instance);
    ASSERT_TRUE(router_one_sd_gate_->wait_for_blocked(common::scaled_timeout(std::chrono::seconds(2))));

    block_at_stop_offer(second_instance);
    server_->stop_offer(second_instance);
    EXPECT_TRUE(router_one_sd_gate_->wait_for_blocked(common::scaled_timeout(std::chrono::seconds(2))));
}

struct sd_repetition_phase : public base_fake_socket_fixture {

    void start_apps() {
        ecu_two_.add_app(ecu_two_server_name_);

        ecu_one_.prepare();
        ecu_two_.prepare();

        ASSERT_TRUE(set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, udp_party::any(), sd_send_gate_->get_data_pipe()));

        ecu_one_.start_apps();
        ecu_two_.start_apps();

        server_ = ecu_two_.apps_[ecu_two_server_name_];
        ASSERT_NE(server_, nullptr);
        ASSERT_TRUE(server_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        // A router joins the SD multicast group only after its external routing is ready. Before that, an offer gets no endpoints
        // and is never sent.
        ASSERT_TRUE(await_multicast_join(multicast_ep_.address(), 2));
    }

    // Default service discovery configuration: the test is about vsomeip's own repetition phase.
    // ecu_one only receives the offers.
    ecu_setup ecu_one_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_config{boardnet::ecu_two_config}.add_interface({interfaces::boardnet::service_3344}),
                       *socket_manager_};

    // Default SD multicast group address (VSOMEIP_SD_DEFAULT_MULTICAST); not overridden here.
    boost::asio::ip::udp::endpoint const multicast_ep_{boost::asio::ip::make_address("224.224.224.0"), 30490};

    std::shared_ptr<someip_gate> sd_send_gate_ = someip_gate::create();
    app* server_{};
};

// The offer is sent once, followed by repetitions_max_ repetitions. The timer
// expiry that ends the repetition phase must not send yet another offer.
// With the defaults (10ms base delay, 3 repetitions, 1000ms cyclic offer delay) the offers go out at
// ~0/10/30/70ms and the phase ends at ~150ms, where the extra offer used to be sent. The next offer is a
// main phase one, which comes at least half a cyclic offer delay after the end of the repetition phase.
// The quiet window is not scaled: scaling it could let that main phase offer in.
TEST_F(sd_repetition_phase, sends_repetitions_max_offers_in_repetition_phase) {
    start_apps();

    server_->offer(interfaces::boardnet::service_3344.instance_);

    auto const& its_sd_config = ecu_two_.config().service_discovery_;
    someip_sd_record_message const its_offer{sd::entry_type_e::OFFER_SERVICE, static_cast<ttl_t>(its_sd_config.ttl_)};
    auto const its_expected = size_t{1} + its_sd_config.repetitions_max_;

    ASSERT_TRUE(sd_send_gate_->sd_record_.wait_for_count(its_offer, its_expected)) << sd_send_gate_->sd_record_;
    EXPECT_FALSE(sd_send_gate_->sd_record_.wait_for_count(its_offer, its_expected + 1, std::chrono::milliseconds(500)))
            << sd_send_gate_->sd_record_;
}

struct sd_header_validation : public base_fake_socket_fixture {
    ecu_setup ecu_one_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", boardnet::ecu_two_config, *socket_manager_};

    void prepare_ecus_and_apps() {
        ecu_one_.add_guest({"guest_client", 0x1338});
        ecu_two_.add_guest({"guest_server", 0x1337});

        ecu_one_.prepare();
        ecu_two_.prepare();

        ecu_one_.start_apps();
        ecu_two_.start_apps();
    }
};

TEST_F(sd_header_validation, prs_someipsd_00154_sd_offer_with_nonzero_client_id_is_rejected) {
    // SD messages shall have a Client-ID set to 0x0000.
    // Verify that an incoming SD OFFER message carrying a non-zero Client-ID is silently
    // discarded by the receiver (ECU one), while an identical message with Client-ID = 0x0000
    // is accepted and causes normal service availability signalling.

    prepare_ecus_and_apps();

    auto* client = ecu_one_.apps_["guest_client"];
    client->request_service(interfaces::boardnet::service_3344.instance_);

    // construct_offer() builds a well-formed SD OFFER with Client-ID = 0x0000.
    // We then overwrite bytes 8–9 (VSOMEIP_CLIENT_POS_MIN) with a non-zero value to
    // simulate a non-compliant sender.
    auto malformed_offer = construct_offer({interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.events_[0]},
                                           boardnet::ecu_two_config.unicast_ip_, 30501);
    // SOME/IP header: bytes 8–9 are the Client-ID (big-endian).
    malformed_offer[VSOMEIP_CLIENT_POS_MIN] = 0xDE;
    malformed_offer[VSOMEIP_CLIENT_POS_MIN + 1] = 0xAD;

    send_someip_sd_message(malformed_offer, ecu_two_.sd_endpoint(), ecu_one_.sd_endpoint());

    // ECU one must NOT process the offer; service availability must NOT be reported.
    EXPECT_FALSE(client->availability_record_.wait_for_last(service_availability::available(interfaces::boardnet::service_3344.instance_)))
            << "SD OFFER with non-zero Client-ID (0xDEAD) was incorrectly accepted";
    ;

    // --- Valid offer: Client-ID = 0x0000 ---
    // The identical offer with the correct Client-ID must be accepted and trigger
    // service availability on ECU one.
    auto valid_offer = construct_offer({interfaces::boardnet::service_3344.instance_, interfaces::boardnet::service_3344.events_[0]},
                                       boardnet::ecu_two_config.unicast_ip_, 30501);

    send_someip_sd_message(valid_offer, ecu_two_.sd_endpoint(), ecu_one_.sd_endpoint());

    EXPECT_TRUE(client->availability_record_.wait_for_last(service_availability::available(interfaces::boardnet::service_3344.instance_)))
            << "SD OFFER with Client-ID = 0x0000 was not accepted, recorded: " << client->availability_record_;
}

struct sd_initial_wait_phase : public base_fake_socket_fixture {
    ecu_setup ecu_one_{"ecu_one", boardnet::ecu_one_config, *socket_manager_};
    // The initial delay keeps ecu_two in the initial wait phase for the whole test.
    ecu_setup ecu_two_{
            "ecu_two",
            ecu_config{boardnet::ecu_two_config}.with_initial_delay(10000, 10000).add_interface({interfaces::boardnet::service_3344}),
            *socket_manager_};

    boost::asio::ip::udp::endpoint const multicast_ep_{boost::asio::ip::make_address("224.224.224.0"), 30490};
};

// A server must not answer a FindService while its offer is still in the initial wait phase.
TEST_F(sd_initial_wait_phase, find_is_not_answered_during_initial_wait_phase) {
    ecu_one_.add_guest({"guest_client", 0x1338});
    ecu_two_.add_guest({"guest_server", 0x1337});

    ecu_one_.prepare();
    ecu_two_.prepare();

    ecu_one_.start_apps();
    ecu_two_.start_apps();

    auto* client = ecu_one_.apps_["guest_client"];
    auto* server = ecu_two_.apps_["guest_server"];

    ASSERT_TRUE(server->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    ASSERT_TRUE(client->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    // A router joins the SD multicast group only after its external routing is ready, which the offer needs to get its endpoints.
    ASSERT_TRUE(await_multicast_join(multicast_ep_.address(), 2));

    auto sent_by_router_two = someip_gate::create("sent_by_router_two");
    ASSERT_TRUE(set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, udp_party::any(), sent_by_router_two->get_data_pipe()));
    auto received_by_router_two = someip_gate::create("received_by_router_two");
    ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {multicast_ep_, router_two_name_}, received_by_router_two->get_data_pipe()));

    server->offer(interfaces::boardnet::service_3344.instance_);
    ASSERT_TRUE(wait_for_command("guest_server", router_two_name_, protocol::id_e::OFFER_SERVICE_ID, socket_role::server));
    client->request_service(interfaces::boardnet::service_3344.instance_);

    auto const has_entry = [](sd::entry_type_e _type) {
        return [_type](auto const& _record) {
            return std::any_of(_record.begin(), _record.end(),
                               [_type](auto const& _entry) { return _entry.id_ == _type && _entry.ttl_ > 0; });
        };
    };
    ASSERT_TRUE(received_by_router_two->sd_record_.wait_for(has_entry(sd::entry_type_e::FIND_SERVICE)));
    EXPECT_FALSE(sent_by_router_two->sd_record_.wait_for(has_entry(sd::entry_type_e::OFFER_SERVICE),
                                                         common::scaled_timeout(std::chrono::milliseconds(500))))
            << sent_by_router_two->sd_record_;
}

TEST_F(test_field_resubscribe, multiple_clients_partial_unsubscribe) {
    prepare_ecus_and_apps();

    auto* client_one = ecu_one_.apps_[ecu_one_client_name_];
    auto* client_two = ecu_one_.apps_[ecu_one_server_name_];
    auto* server = ecu_two_.apps_[ecu_two_server_name_];

    server->offer(iface_);
    server->send_event(udp_field_, payload_);

    client_one->request_service(iface_.instance_);
    client_two->request_service(iface_.instance_);

    client_one->subscribe_field({udp_field_});
    client_two->subscribe_field({udp_field_});

    message_checker checker{std::nullopt, iface_.instance_, udp_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, payload_};
    ASSERT_TRUE(client_one->message_record_.wait_for(checker));
    ASSERT_TRUE(client_two->message_record_.wait_for(checker));

    ecu_one_sd_send_gate_->sd_record_.clear();
    client_one->message_record_.clear();
    client_two->message_record_.clear();

    client_one->release_service(iface_.instance_);

    EXPECT_FALSE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0},
                                                                common::scaled_timeout(std::chrono::milliseconds(100))));

    std::vector<unsigned char> const updated_payload{0x8, 0x9};
    server->send_event(udp_field_, updated_payload);

    message_checker updated_checker{std::nullopt, iface_.instance_, udp_field_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION,
                                    updated_payload};
    EXPECT_TRUE(client_two->message_record_.wait_for(updated_checker));
    EXPECT_FALSE(client_one->message_record_.wait_for(updated_checker, common::scaled_timeout(std::chrono::milliseconds(100))));

    client_two->release_service(iface_.instance_);

    EXPECT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP, 0}));
}

/// What a subscription handler invocation on the offering application reported.
enum class subscription_report_e { subscribed, unsubscribed };

inline std::ostream& operator<<(std::ostream& _out, subscription_report_e _report) {
    return _out << (_report == subscription_report_e::subscribed ? "subscribed" : "unsubscribed");
}

/// The same report, together with the remote client it was about. A selective subscription is
/// reported once per client, so the client is what tells its reports apart.
struct client_subscription_report {
    client_t client_{};
    subscription_report_e report_{};

    bool operator==(client_subscription_report const& _other) const = default;
};

inline std::ostream& operator<<(std::ostream& _out, client_subscription_report const& _report) {
    return _out << "{" << hex4(_report.client_) << " " << _report.report_ << "}";
}

struct test_subscription_expiration : public base_fake_socket_fixture {
    static constexpr auto subscribed = subscription_report_e::subscribed;
    static constexpr auto unsubscribed = subscription_report_e::unsubscribed;

    // A one second subscription ttl keeps these tests quick, and offers five times per second
    // keep an on-time renewal from ever being a close call: the peer renews its subscription on
    // every offer it receives, so ecu_two's cyclic-offer delay is also the renewal cadence.
    test_subscription_expiration() {
        ecu_one_.config().service_discovery_.ttl_ = 1;
        ecu_two_.config().service_discovery_.cyclic_offer_delay_ = renewal_cadence_;
    }

    static constexpr std::chrono::milliseconds renewal_cadence_{200};

    // The recorders below are declared after the ECUs, so they are destroyed while the apps are
    // still dispatching: stop the apps - joining their dispatch threads - while they are alive.
    ~test_subscription_expiration() override {
        ecu_one_.stop_apps();
        ecu_two_.stop_apps();
    }

    interface const iface_{0x3348,
                           {event_spec{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}},
                           {event_spec{0x8002, {0x2}, vsomeip::reliability_type_e::RT_UNRELIABLE}}};

    ecu_setup ecu_one_{"ecu_one", ecu_config{boardnet::ecu_one_config}.add_interface({iface_}), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_config{boardnet::ecu_two_config}.add_interface({iface_}), *socket_manager_};

    event_ids udp_event_{iface_.instance_, iface_.events_[0]};
    event_ids field_{iface_.instance_, iface_.fields_[0]};

    std::vector<unsigned char> const payload_{0x7, 0x1};

    app* server_{nullptr};

    /// One entry per subscription-handler invocation on the offering application. An expiring
    /// remote subscription reaches the offering application as an EXPIRE_ID command, which
    /// surfaces there as an `unsubscribed`.
    attribute_recorder<subscription_report_e> provider_subscriptions_;

    /// The same invocations, keyed by the remote client they were about.
    attribute_recorder<client_subscription_report> provider_client_subscriptions_;

    /// ecu_one puts its own service-discovery ttl into the SUBSCRIBE entries it sends, so this is
    /// the lifetime ecu_two applies to the remote subscription it stores.
    std::chrono::seconds subscription_ttl() const { return std::chrono::seconds(ecu_one_.config().service_discovery_.ttl_); }

    /// What ecu_two sends back for a SUBSCRIBE of ecu_one, once the offering application accepted it.
    someip_sd_record_message subscribe_ack() const {
        return {sd::entry_type_e::SUBSCRIBE_EVENTGROUP_ACK, static_cast<ttl_t>(subscription_ttl().count())};
    }

    void prepare_ecus_and_apps() {
        ecu_two_.add_app(ecu_two_server_name_);

        ecu_one_.prepare();
        ecu_two_.prepare();

        ASSERT_TRUE(
                set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, udp_party::any(), ecu_two_sd_send_gate_->get_data_pipe()));

        ecu_one_.start_apps();
        ecu_two_.start_apps();

        server_ = ecu_two_.apps_[ecu_two_server_name_];
        ASSERT_NE(server_, nullptr);
        server_->register_group_subscription_handler(udp_event_, [this](client_t, uid_t, gid_t, std::string const&, bool _subscribed) {
            provider_subscriptions_.record(_subscribed ? subscribed : unsubscribed);
            return true;
        });
    }

    void establish_subscription() {
        server_->offer(iface_);
        ecu_one_.router_->request_service(iface_.instance_);
        ecu_one_.router_->subscribe_event({udp_event_});
        ASSERT_TRUE(ecu_one_.router_->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_event_)));
        ASSERT_TRUE(provider_subscriptions_.wait_for_last(subscribed)) << provider_subscriptions_;
    }

    /// Silences ecu_one on the boardnet: it keeps believing it is subscribed, but none of its
    /// SUBSCRIBE renewals reach ecu_two any more, so the remote subscription ecu_two stores runs
    /// out of ttl. Nothing else is torn down, so the expiration timer is the only thing that can
    /// drop that subscription.
    void silence_subscriber(bool _silent) { socket_manager_->set_block_udp_messages(ecu_one_.address(), _silent); }

    std::shared_ptr<someip_gate> ecu_two_sd_send_gate_ = someip_gate::create();

    /// ttl of the subscriptions the frozen peer injects, independent of the ttl ecu_one puts into
    /// the entries it sends itself.
    static constexpr ttl_t peer_subscription_ttl_{1};

    /// The reboot storm has no second stack: ecu_two is not started there, its address only serves
    /// as the source of the injected datagrams.
    boost::asio::ip::udp::endpoint peer_sd_endpoint_{boardnet::ecu_two_config.unicast_ip_, 30490};
    port_t peer_event_port_{30491};

    std::shared_ptr<someip_gate> ecu_one_sd_send_gate_ = someip_gate::create();

    /// Sits on the commands the offering application sends back to its routing manager. The tests
    /// close it on the answer an ack-based teardown waits for, so a teardown that still needs that
    /// answer cannot complete.
    std::shared_ptr<command_gate> offering_app_gate_ = command_gate::create();

    void prepare_offering_ecu_one() {
        ecu_one_.add_app(ecu_one_server_name_);
        ecu_one_.prepare();

        ASSERT_TRUE(
                set_udp_data_pipe({ecu_one_.sd_endpoint(), router_one_name_}, udp_party::any(), ecu_one_sd_send_gate_->get_data_pipe()));
        ASSERT_TRUE(setup_data_pipe(ecu_one_server_name_, router_one_name_, socket_role::server, offering_app_gate_->get_data_pipe()));

        ecu_one_.start_apps();

        server_ = ecu_one_.apps_[ecu_one_server_name_];
        ASSERT_NE(server_, nullptr);
        server_->register_group_subscription_handler(field_, [this](client_t _client, uid_t, gid_t, std::string const&, bool _subscribed) {
            auto const its_report = _subscribed ? subscribed : unsubscribed;
            provider_subscriptions_.record(its_report);
            provider_client_subscriptions_.record({_client, its_report});
            return true;
        });
    }

    /// SubscribeEventgroup of a peer whose session identifier does not advance while it keeps the
    /// reboot flag set: is_reboot() reads every datagram whose session the previous one already
    /// used as a reboot. @param _selective_clients adds a selective option, so the eventgroup
    /// stores one remote subscription per client set instead of one for the whole peer.
    void inject_subscribe(session_t _session, std::set<client_t> const& _selective_clients = {}) {
        auto const its_message = construct_subscription(field_, peer_sd_endpoint_.address(), peer_event_port_,
                                                        {.major_ = iface_.instance_.major_,
                                                         .ttl_ = peer_subscription_ttl_,
                                                         .session_ = _session,
                                                         .reboot_flag_ = true,
                                                         .selective_clients_ = _selective_clients});
        send_someip_sd_message(its_message, peer_sd_endpoint_, ecu_one_.sd_endpoint());
    }

    // Frozen session id: trips is_reboot() on every second datagram.
    void inject_frozen_subscribe() { inject_subscribe(0x0001); }

    /// ecu_one acknowledges a new remote subscription only after the offering application answered
    /// it, so that answer, and any the application sent before it, has reached the routing manager.
    [[nodiscard]] bool wait_for_acks_to_peer(size_t _count) {
        return ecu_one_sd_send_gate_->sd_record_.wait_for_count({sd::entry_type_e::SUBSCRIBE_EVENTGROUP_ACK, peer_subscription_ttl_},
                                                                _count);
    }

    [[nodiscard]] bool offering_app_answered_a_teardown() const {
        return offering_app_gate_->wait_for_blocked(std::chrono::milliseconds::zero());
    }

    void offer_from_ecu_one() {
        server_->offer(iface_);

        ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for([](auto const& _records) {
            return std::any_of(_records.begin(), _records.end(),
                               [](auto const& _r) { return _r.id_ == sd::entry_type_e::OFFER_SERVICE && _r.ttl_ > 0; });
        })) << "ecu_one never offered the service: "
            << ecu_one_sd_send_gate_->sd_record_;
    }
};

TEST_F(test_subscription_expiration, a_subscription_re_established_after_an_expiry_can_expire_again) {
    // A remote subscription whose SUBSCRIBE renewals stop arriving must be expired by the
    // subscription-expiration timer and reported to the offering application once. Expiring it
    // must not leave anything behind that is permanently marked expired: the expiration pass skips
    // subscriptions that are already marked, so a leftover entry would make every later expiry of
    // that eventgroup impossible.
    prepare_ecus_and_apps();
    establish_subscription();

    silence_subscriber(true);
    ASSERT_TRUE(provider_subscriptions_.wait_for_last(unsubscribed))
            << "the silenced subscription never expired: " << provider_subscriptions_;

    // Let ecu_one through again; its next renewal re-establishes the subscription from scratch.
    ecu_two_sd_send_gate_->sd_record_.clear();
    silence_subscriber(false);
    ASSERT_TRUE(provider_subscriptions_.wait_for_last(subscribed))
            << "the subscription was not re-established: " << provider_subscriptions_;
    // The re-subscription reaches the offering application on the same connection as the expiry,
    // so a repeated expiry issued before it would be in the record by now.
    EXPECT_TRUE(provider_subscriptions_.equals({subscribed, unsubscribed, subscribed}))
            << "the expired subscription was reported more than once: " << provider_subscriptions_;
    ASSERT_TRUE(ecu_two_sd_send_gate_->sd_record_.wait_for_any(subscribe_ack())) << ecu_two_sd_send_gate_->sd_record_;

    server_->send_event(udp_event_, payload_);
    message_checker its_checker{std::nullopt, iface_.instance_, udp_event_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, payload_};
    ASSERT_TRUE(ecu_one_.router_->message_record_.wait_for(its_checker)) << ecu_one_.router_->message_record_;

    // Second round: the re-established subscription must be expirable just like the first one.
    silence_subscriber(true);
    EXPECT_TRUE(provider_subscriptions_.wait_for_count(unsubscribed, 2))
            << "the re-established subscription never expired: " << provider_subscriptions_;
}

TEST_F(test_subscription_expiration, renewals_keep_the_remote_subscription_alive) {
    // The mirror image of the expiry tests: while the renewals do keep arriving, the expiration
    // timer must never drop the subscription, no matter how many expiration deadlines it walks
    // past. A subscription refreshed by a renewal that lands around its deadline must survive.
    prepare_ecus_and_apps();
    establish_subscription();

    // ecu_one renews on every offer of ecu_two, which ecu_two acknowledges. The initial offer and
    // the repetition phase account for repetitions_max_ + 1 of them and every later one comes
    // renewal_cadence_ after the previous, so this waits for about two subscription ttls.
    size_t const its_acks =
            ecu_two_.config().service_discovery_.repetitions_max_ + 1 + static_cast<size_t>(2 * subscription_ttl() / renewal_cadence_);
    ASSERT_TRUE(ecu_two_sd_send_gate_->sd_record_.wait_for_count(subscribe_ack(), its_acks, common::scaled_timeout(5 * subscription_ttl())))
            << "ecu_one stopped renewing: " << ecu_two_sd_send_gate_->sd_record_;
    EXPECT_TRUE(provider_subscriptions_.equals({subscribed})) << "a renewed subscription was expired: " << provider_subscriptions_;

    // ... and it is still a working subscription, not just an unreported one.
    server_->send_event(udp_event_, payload_);
    message_checker its_checker{std::nullopt, iface_.instance_, udp_event_.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, payload_};
    EXPECT_TRUE(ecu_one_.router_->message_record_.wait_for(its_checker)) << ecu_one_.router_->message_record_;
}

TEST_F(test_subscription_expiration, subscription_expiration_timer_does_not_spin_after_reboot_storm) {
    // Reboot detection has to finish the teardown of the remote subscription it expires: the
    // SubscribeEventgroup of the very datagram that tripped the detection establishes the next
    // subscription, so a teardown still waiting for the offering application leaves an entry
    // behind that is marked expired and carries an expiration in the past. expire_subscriptions()
    // then keeps reporting that past timestamp as the next deadline to schedule, and the
    // expiration timer fires back to back for good.
    prepare_offering_ecu_one();
    offer_from_ecu_one();

    // Three reboots are enough: the first one starts the chain, the ones after it are the ones
    // that used to tear down the wrong entry of it.
    constexpr size_t its_reboots{3};

    // Reboot teardown must not need the offering application to answer it. This closes the
    // application's command pipe on the first UNSUBSCRIBE_ACK it sends - the answer an ack-based
    // teardown waits for - so a teardown that still waits for it cannot finish and leaves the
    // subscription behind, marked expired and with an expiration in the past. Every answer the
    // application sends after it is held too, so the new subscription is never acknowledged.
    offering_app_gate_->block_at(protocol::id_e::UNSUBSCRIBE_ACK_ID, 0);

    // The first datagram is the one that makes the peer known; reboot detection needs a second
    // one reusing its session identifier. Every new subscription is acknowledged before the next
    // datagram goes out, so a reboot never lands on one the offering application is still answering.
    inject_frozen_subscribe();
    ASSERT_TRUE(provider_subscriptions_.wait_for_count(subscribed, 1))
            << "the injected subscription never reached the offering application: " << provider_subscriptions_;
    ASSERT_TRUE(wait_for_acks_to_peer(1)) << ecu_one_sd_send_gate_->sd_record_;

    for (size_t its_reboot = 1; its_reboot <= its_reboots; ++its_reboot) {
        inject_frozen_subscribe();
        ASSERT_TRUE(provider_subscriptions_.wait_for_count(unsubscribed, its_reboot))
                << "reboot " << its_reboot << " did not remove the subscription of the rebooted peer: " << provider_subscriptions_;
        ASSERT_TRUE(provider_subscriptions_.wait_for_count(subscribed, its_reboot + 1))
                << "reboot " << its_reboot << " did not re-establish the subscription: " << provider_subscriptions_;
        ASSERT_TRUE(wait_for_acks_to_peer(2 * its_reboot))
                << "reboot " << its_reboot << " left the new subscription unacknowledged"
                << (offering_app_answered_a_teardown() ? ", a teardown waited for an answer: " : ": ") << ecu_one_sd_send_gate_->sd_record_;

        // The next datagram reuses the session identifier of this one, so it is only a renewal
        // and sets up the reboot the following iteration triggers.
        inject_frozen_subscribe();
    }
    EXPECT_FALSE(offering_app_answered_a_teardown()) << "a reboot asked the offering application to answer the teardown";

    // Nothing refreshes the subscription left over from the last reboot any more, so it lapses on
    // its own ttl - once.
    ASSERT_TRUE(provider_subscriptions_.wait_for_count(unsubscribed, its_reboots + 1,
                                                       common::scaled_timeout(2 * std::chrono::seconds(peer_subscription_ttl_))))
            << "the subscription of the gone peer never expired: " << provider_subscriptions_;

    std::vector<subscription_report_e> its_expected{subscribed};
    for (size_t its_round = 0; its_round <= its_reboots; ++its_round) {
        its_expected.push_back(unsubscribed);
        if (its_round < its_reboots) {
            its_expected.push_back(subscribed);
        }
    }

    // The spin itself is caught by base_fake_socket_fixture::TearDown().
    EXPECT_TRUE(provider_subscriptions_.equals(its_expected)) << provider_subscriptions_;
}

TEST_F(test_subscription_expiration, reboot_detection_removes_every_entry_of_a_selective_subscription) {
    // A selective subscription that gains a client is stored as a chain until the offering
    // application accepts that client: the entry the new client came in on is kept as a child of
    // the one that was there before. Reboot detection must take the whole chain down - removing
    // one entry of it by identity is what tells a chain apart from a single subscription - and the
    // peer must be able to subscribe again right after.
    prepare_offering_ecu_one();
    offer_from_ecu_one();

    constexpr client_t its_first_client{0x1111};
    constexpr client_t its_second_client{0x2222};

    // Two datagrams with advancing session identifiers, so neither of them is read as a reboot.
    inject_subscribe(0x0001, {its_first_client});
    ASSERT_TRUE(provider_client_subscriptions_.wait_for_any({its_first_client, subscribed}))
            << "the selective subscription never reached the offering application: " << provider_client_subscriptions_;
    ASSERT_TRUE(wait_for_acks_to_peer(1)) << ecu_one_sd_send_gate_->sd_record_;

    // Holding back the offering application's answer for the second client keeps the entry it came
    // in on a pending child when the reboot arrives.
    offering_app_gate_->block_at(protocol::id_e::SUBSCRIBE_ACK_ID, 0);
    inject_subscribe(0x0002, {its_first_client, its_second_client});
    ASSERT_TRUE(provider_client_subscriptions_.wait_for_any({its_second_client, subscribed}))
            << "the second client of the selective subscription was not subscribed: " << provider_client_subscriptions_;
    ASSERT_TRUE(offering_app_gate_->wait_for_blocked());

    // Reusing the session identifier of the previous datagram trips reboot detection, and the
    // SubscribeEventgroup of that same datagram must establish the subscription again, for both
    // clients, on top of an eventgroup the teardown left empty.
    inject_subscribe(0x0002, {its_first_client, its_second_client});
    ASSERT_TRUE(provider_client_subscriptions_.wait_for_sequence(
            {{its_first_client, subscribed}, {its_first_client, unsubscribed}, {its_first_client, subscribed}}))
            << "the first client was not removed and subscribed again: " << provider_client_subscriptions_;
    ASSERT_TRUE(provider_client_subscriptions_.wait_for_sequence(
            {{its_second_client, subscribed}, {its_second_client, unsubscribed}, {its_second_client, subscribed}}))
            << "the second client was not removed and subscribed again: " << provider_client_subscriptions_;

    // Taking the chain down must not need the offering application to answer it: the held answers
    // go through now, but the gate closes on the first UNSUBSCRIBE_ACK, so a teardown that waits for
    // one leaves the new subscription unacknowledged.
    offering_app_gate_->block_at(protocol::id_e::UNSUBSCRIBE_ACK_ID, 0);
    ASSERT_TRUE(wait_for_acks_to_peer(2)) << "the subscription was not acknowledged again"
                                          << (offering_app_answered_a_teardown() ? ", a teardown waited for an answer: " : ": ")
                                          << ecu_one_sd_send_gate_->sd_record_;
    EXPECT_FALSE(offering_app_answered_a_teardown()) << "the teardown of the chain asked the offering application to answer it";

    // And it is a subscription like any other: with the peer gone it expires on its own ttl.
    EXPECT_TRUE(provider_client_subscriptions_.wait_for_sequence({{its_first_client, subscribed},
                                                                  {its_first_client, unsubscribed},
                                                                  {its_first_client, subscribed},
                                                                  {its_first_client, unsubscribed}},
                                                                 common::scaled_timeout(2 * std::chrono::seconds(peer_subscription_ttl_))))
            << "the re-established selective subscription never expired: " << provider_client_subscriptions_;
    EXPECT_TRUE(provider_client_subscriptions_.wait_for_sequence({{its_second_client, subscribed},
                                                                  {its_second_client, unsubscribed},
                                                                  {its_second_client, subscribed},
                                                                  {its_second_client, unsubscribed}}))
            << "the re-established selective subscription never expired: " << provider_client_subscriptions_;
}

struct duplicate_remote_subscribe : public base_fake_socket_fixture {
    std::vector<event_spec> const fields_{{0x8020, {0x3}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                                          {0x8021, {0x4}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    interface iface_{0x3349, {}, fields_};

    ecu_config ecu_one_cfg_{boardnet::ecu_one_config};
    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_.add_interface({iface_}), *socket_manager_};

    event_ids pending_field_{iface_.instance_, iface_.fields_[0]};
    event_ids fresh_field_{iface_.instance_, iface_.fields_[1]};

    std::vector<unsigned char> const field_payload_{0x42, 0x13};

    void prepare_offering_ecu() {
        ecu_one_.add_app(ecu_one_server_name_);
        ecu_one_.prepare();

        ASSERT_TRUE(
                set_udp_data_pipe({ecu_one_.sd_endpoint(), router_one_name_}, udp_party::any(), ecu_one_sd_send_gate_->get_data_pipe()));
        ASSERT_TRUE(
                setup_data_pipe(ecu_one_server_name_, ecu_one_.router_name_, socket_role::server, subscribe_ack_gate_->get_data_pipe()));

        ecu_one_.start_apps();

        ecu_one_.apps_[ecu_one_server_name_]->offer(iface_);
        // The eventgroups only exist once the offer has been processed; subscribing earlier is NACKed.
        ASSERT_TRUE(ecu_one_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::OFFER_SERVICE, 3}))
                << "service was never offered, recorded: " << ecu_one_sd_send_gate_->sd_record_.to_string();
        // Records SUBSCRIBE_EVENTGROUP_ACK entries into acked_eventgroups_ without ever blocking -- reuses the
        // already-registered gate instead of a second set_udp_data_pipe() for the same (sender, receiver).
        ecu_one_sd_send_gate_->block_at(someip_gate::sd_predicate{[this](std::shared_ptr<sd::message_impl> const& _msg) {
            for (auto const& its_entry : _msg->get_entries()) {
                if (its_entry->get_type() == sd::entry_type_e::SUBSCRIBE_EVENTGROUP_ACK && its_entry->get_ttl() > 0) {
                    acked_eventgroups_.record(std::static_pointer_cast<sd::eventgroupentry_impl>(its_entry)->get_eventgroup());
                }
            }
            return false;
        }});

        ASSERT_TRUE(set_udp_data_pipe({boost::asio::ip::udp::endpoint{ecu_one_.address(), 30501}, router_one_name_}, udp_party::any(),
                                      initial_notify_pipe_));

        ecu_one_.apps_[ecu_one_server_name_]->send_event(pending_field_, field_payload_);
        ecu_one_.apps_[ecu_one_server_name_]->send_event(fresh_field_, field_payload_);
    }

    void subscribe_from_peer(std::vector<event_ids> const& _events) {
        send_someip_sd_message(construct_subscription(_events, subscriber_endpoint().address(), subscriber_endpoint().port()),
                               remote_sd_endpoint(), ecu_one_.sd_endpoint());
    }

    /// Eventgroups ecu_one acknowledged on the wire.
    attribute_recorder<vsomeip::eventgroup_t> acked_eventgroups_;
    attribute_recorder<vsomeip::event_t> initial_notifications_;

    std::shared_ptr<data_pipe> initial_notify_pipe_ =
            std::make_shared<data_pipe>(static_cast<data_pipe::external_message_checker_t>([this](someip_message const& _message) {
                if (_message.msg_ && _message.msg_->get_message_type() == vsomeip::message_type_e::MT_NOTIFICATION) {
                    initial_notifications_.record(_message.msg_->get_method());
                }
                return data_pipe_state::OPEN;
            }));

    /// Records the SD entries ecu_one puts on the wire.
    std::shared_ptr<someip_gate> ecu_one_sd_send_gate_ = someip_gate::create();
    /// Withholds the offering app's answer to the remote subscriptions.
    std::shared_ptr<command_gate> subscribe_ack_gate_ = command_gate::create();

    /// Unicast endpoint the injected subscriptions come from.
    boost::asio::ip::udp::endpoint subscriber_endpoint() { return {boardnet::ecu_two_config.unicast_ip_, 30501}; }
    boost::asio::ip::udp::endpoint remote_sd_endpoint() { return {boardnet::ecu_two_config.unicast_ip_, 30490}; }
};

TEST_F(duplicate_remote_subscribe, duplicate_entry_does_not_suppress_the_acknowledgement_of_its_neighbours) {
    // A peer may repeat a SubscribeEventgroup it has not been answered yet, batched in the same SD
    // message as a subscription the offering side has never seen. The repeated entry carries no new
    // client and is merged into the still pending subscription. That must neither cost the message's
    // other entry its SubscribeEventgroupAck, nor make the offering side re-send the merged field's
    // initial event (the still-pending parent already accounts for it).
    prepare_offering_ecu();

    // Hold the app's answers, so the repeated entry is processed while the first one is pending.
    subscribe_ack_gate_->block_at(protocol::id_e::SUBSCRIBE_ACK_ID);

    subscribe_from_peer({pending_field_});
    ASSERT_TRUE(subscribe_ack_gate_->wait_for_blocked()) << "offering app never answered the first remote subscription";

    clear_command_record(ecu_one_server_name_, ecu_one_.router_name_);
    subscribe_from_peer({pending_field_, fresh_field_});
    ASSERT_TRUE(wait_for_command(ecu_one_server_name_, ecu_one_.router_name_, protocol::id_e::SUBSCRIBE_ID, socket_role::client))
            << "the fresh subscription never reached the offering app";

    subscribe_ack_gate_->block(false);

    EXPECT_TRUE(acked_eventgroups_.wait_for_any(fresh_field_.eventgroup_id_))
            << "eventgroup " << std::hex << fresh_field_.eventgroup_id_
            << " was never acknowledged, acknowledged: " << acked_eventgroups_.to_string();

    // Each field's initial value must reach the subscriber exactly once ...
    ASSERT_TRUE(initial_notifications_.wait_for_count(fresh_field_.event_id_, 1))
            << "fresh field initial value was never delivered, seen: " << initial_notifications_.to_string();
    ASSERT_TRUE(initial_notifications_.wait_for_count(pending_field_.event_id_, 1))
            << "pending field initial value was never delivered, seen: " << initial_notifications_.to_string();
    // ... and the merged duplicate must not produce a second one for the repeated field.
    EXPECT_FALSE(initial_notifications_.wait_for_count(pending_field_.event_id_, 2, common::scaled_timeout(std::chrono::milliseconds(500))))
            << "the merged duplicate re-sent the initial event, seen: " << initial_notifications_.to_string();
}

// Tests for a suspend that lands while service_discovery_impl::on_offer_debounce_timer_expired() runs. It used
// to cause two issues:
// - When the handler sent the first offer of a service: it took the service out of collected_offers_ before
//   inserting it in repetition_phase_timers_, with the operations NOT being covered by the same lock,
//   (the remove from the collected_offers_ was covered by a mutex, which was then unlocked, and a different
//   mutex was locked when inserting the offer in the repetition_phase_timers_) at the same time that stop_offer_service
//   was looking to remove the service from either of the maps.
//   In the gap between the locks, the offer was not found in either map, only in the function local variable.
//   This resulted in an offer, that should have been removed, to be inserted in the repetition phase after the stop offer.
// - On any run of the handler the suspend cancel() cannot stop a handler that is already running or queued,
//   and the handler re-arms the timer, so the debounce loop kept running while suspended.
//
// Both tests suspend while the first offer of a service is held, as that is a point where the handler is known
// to be running.
//
// To hit that window deterministically, the router's IO thread is held while inside the send: the someip_gate
// sd_predicate on the router's SD send pipe runs synchronously on the sending thread, i.e. inside
// service_discovery_impl::send(), and blocks there (first_offer_hold) for a fixed time. The test thread issues
// the stop while the handler is held.
//
// What the test must avoid while the hold is active:
// - The predicate runs with socket_manager's global mutex and the gate's and data pipe's mutexes held. Every
//   harness call taking them blocks until the hold ends: set_udp_data_pipe(), the gate's block()/block_at()/
//   wait_for_blocked(), starting or stopping apps, binding, connecting, closing or destroying a fake socket, and
//   every UDP send of every ECU. Such a call between wait_held() and the stop delays the stop, possibly past the
//   end of the hold. Hence a single ECU, no consumers, and nothing but the stop after wait_held().
// - The hold's duration is a guess: the test cannot observe the stop reaching stop_offer_service(). A stop
//   reaching it after the hold ended runs after the handler, and the test passes without having exercised the
//   race. It never fails because of it.

/// Holds the router's IO thread at the first offer of the armed service, for a fixed time (see above).
struct first_offer_hold {
    explicit first_offer_hold(std::chrono::milliseconds _duration) : duration_(_duration) { }

    void arm(vsomeip::service_t _service) {
        std::scoped_lock lock(mtx_);
        armed_ = _service;
    }

    /// Called by the sd_predicate, i.e. on the router's IO thread inside service_discovery_impl::send().
    void on_offer(vsomeip::service_t _service, vsomeip::ttl_t _ttl) {
        std::unique_lock lock(mtx_);
        if (!armed_ || *armed_ != _service || _ttl == 0) {
            return;
        }
        armed_.reset();
        held_ = true;
        cv_.notify_all();
        // Ends by itself: the stop issued meanwhile blocks the test thread until the hold ends.
        (void)cv_.wait_for(lock, duration_, [this] { return released_; });
    }

    [[nodiscard]] bool wait_held(std::chrono::milliseconds _timeout) {
        std::unique_lock lock(mtx_);
        return cv_.wait_for(lock, _timeout, [this] { return held_; });
    }

    /// Ends the hold early. One-shot: once released, nothing is held any more.
    void release() {
        std::scoped_lock lock(mtx_);
        released_ = true;
        cv_.notify_all();
    }

private:
    std::chrono::milliseconds const duration_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::optional<vsomeip::service_t> armed_;
    bool held_{false};
    bool released_{false};
};

struct test_stop_during_first_offer : public base_fake_socket_fixture {
    /// An OfferService entry sent by the router's SD; ttl_ == 0 is a StopOffer.
    struct sent_offer {
        vsomeip::service_t service_{};
        vsomeip::ttl_t ttl_{};
        std::chrono::steady_clock::time_point time_{};

        // A hidden friend: attribute_recorder::to_string() finds it through the argument's class.
        friend std::ostream& operator<<(std::ostream& _out, sent_offer const& _offer) {
            return _out << "{" << std::hex << _offer.service_ << std::dec << " ttl=" << _offer.ttl_ << "}";
        }
    };

    // A leaked repetition timer ticks ~200/600/1400ms after the first offer. The resume follows that offer by
    // little more than the suspend, so these ticks fall inside the resume's initial wait.
    static constexpr std::chrono::milliseconds initial_delay_{1500};
    static constexpr uint32_t repetition_base_delay_{200};

    interface iface_{0x3350};
    interface other_iface_{0x3351};

    ecu_config ecu_cfg_{boardnet::ecu_one_config};
    ecu_setup ecu_{"ecu_one", ecu_cfg_.add_interface({iface_}, 30510).add_interface({other_iface_}, 30510), *socket_manager_};
    app* router_{nullptr};

    std::shared_ptr<someip_gate> sd_send_gate_ = someip_gate::create("sd_send_gate");
    std::shared_ptr<attribute_recorder<sent_offer>> sent_offers_ = std::make_shared<attribute_recorder<sent_offer>>();
    // Held long enough for the stop to reach stop_offer_service() (see above).
    std::shared_ptr<first_offer_hold> hold_ = std::make_shared<first_offer_hold>(common::scaled_timeout(std::chrono::milliseconds(200)));

    void start_ecu() {
        ecu_.config().with_initial_delay(static_cast<uint32_t>(initial_delay_.count()), static_cast<uint32_t>(initial_delay_.count()));
        ecu_.config().service_discovery_.repetitions_base_delay_ = repetition_base_delay_;
        ecu_.prepare();

        // Every SD message the router sends passes the predicate, on the router's IO thread.
        ASSERT_TRUE(set_udp_data_pipe({ecu_.sd_endpoint(), router_one_name_}, udp_party::any(), sd_send_gate_->get_data_pipe()));
        sd_send_gate_->block_at(someip_gate::sd_predicate{[sent_offers = sent_offers_, hold = hold_](auto const& _message) {
            auto const its_now = std::chrono::steady_clock::now();
            for (auto const& its_entry : _message->get_entries()) {
                if (its_entry->get_type() == sd::entry_type_e::OFFER_SERVICE) {
                    sent_offers->record({its_entry->get_service(), its_entry->get_ttl(), its_now});
                }
            }
            // Recorded first, so the held message's offers are visible while it is held.
            for (auto const& its_entry : _message->get_entries()) {
                if (its_entry->get_type() == sd::entry_type_e::OFFER_SERVICE) {
                    hold->on_offer(its_entry->get_service(), its_entry->get_ttl());
                }
            }
            // Only observes, never blocks the gate.
            return false;
        }});

        ecu_.start_apps();
        router_ = ecu_.router_;
        ASSERT_TRUE(router_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    }

    // Runs _stop on the test thread while the first offer of iface_ is held. _stop returns once the hold ended by
    // itself and the stop went through.
    void stop_during_first_offer(std::function<void()> const& _stop) {
        ASSERT_TRUE(hold_->wait_held(common::scaled_timeout(initial_delay_ + std::chrono::seconds(3))))
                << "the first offer of iface_ was never sent, sent: " << *sent_offers_;
        _stop();
    }

    // Time of the first offer (TTL > 0) of _service sent at or after _since, if sent within _timeout.
    std::optional<std::chrono::steady_clock::time_point>
    wait_for_offer(vsomeip::service_t _service, std::chrono::steady_clock::time_point _since, std::chrono::milliseconds _timeout) {
        std::optional<std::chrono::steady_clock::time_point> its_time;
        (void)sent_offers_->wait_for(
                [&](auto const& _offers) {
                    for (auto const& its_offer : _offers) {
                        if (its_offer.service_ == _service && its_offer.ttl_ > 0 && its_offer.time_ >= _since) {
                            its_time = its_offer.time_;
                            return true;
                        }
                    }
                    return false;
                },
                _timeout);
        return its_time;
    }

    void TearDown() override {
        // A failed assertion can leave a hold to come, which would stall the teardown for its duration.
        hold_->release();
        base_fake_socket_fixture::TearDown();
    }
};

// A suspend called during the first offer of a service in the middle of the offer debounce timer
// would leave the offer in the repetition phase, being offered after the resume without respecting the initial wait phase.
// Check that when the router resumes, the offer is only sent after the initial wait phase,
// and thus not because the offer is in repetition phase.
TEST_F(test_stop_during_first_offer, suspend_during_the_first_offer_leaves_no_offer_in_repetition_phase) {
    start_ecu();

    hold_->arm(iface_.instance_.service_);
    router_->offer(iface_);
    stop_during_first_offer([this] { router_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED); });

    auto const its_resumed_at = std::chrono::steady_clock::now();
    router_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    auto const its_offered_at =
            wait_for_offer(iface_.instance_.service_, its_resumed_at, common::scaled_timeout(initial_delay_ + std::chrono::seconds(3)));
    ASSERT_TRUE(its_offered_at) << "iface_ was never offered after the resume, sent: " << *sent_offers_;
    EXPECT_GE(*its_offered_at - its_resumed_at, initial_delay_)
            << "iface_ was offered " << std::chrono::duration_cast<std::chrono::milliseconds>(*its_offered_at - its_resumed_at).count()
            << "ms after the resume, sent: " << *sent_offers_;
}

// Check that the offer debounce timer is not running while suspended by offering a service when suspended.
// Previously, an offer was sent before the initial wait phase was over, since the timer would be running when suspended.
// Currently, the new offer should only be sent after the initial wait phase is over.
TEST_F(test_stop_during_first_offer, offer_made_during_a_suspend_waits_the_initial_wait_after_resume) {
    start_ecu();

    hold_->arm(iface_.instance_.service_);
    router_->offer(iface_);
    stop_during_first_offer([this] { router_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED); });

    router_->offer(other_iface_);
    // A loop still running would move other_iface_ into a repetition timer within one debounce tick (20ms).
    std::this_thread::sleep_for(common::scaled_timeout(std::chrono::milliseconds(100)));

    auto const its_resumed_at = std::chrono::steady_clock::now();
    router_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    auto const its_offered_at = wait_for_offer(other_iface_.instance_.service_, its_resumed_at,
                                               common::scaled_timeout(initial_delay_ + std::chrono::seconds(3)));
    ASSERT_TRUE(its_offered_at) << "other_iface_ was never offered after the resume, sent: " << *sent_offers_;
    EXPECT_GE(*its_offered_at - its_resumed_at, initial_delay_)
            << "other_iface_ was offered "
            << std::chrono::duration_cast<std::chrono::milliseconds>(*its_offered_at - its_resumed_at).count()
            << "ms after the resume, sent: " << *sent_offers_;
}

// A SubscribeEventgroupNack makes the consumer restart the reliable endpoint of the subscription, as the
// provider NACKs a reliable subscription when it misses the TCP connection from the subscriber. Unless a
// SubscribeEventgroupAck in the same SD message proves the provider has that connection: then the NACK has
// another cause and restarting would only break the eventgroups that are fine.
// A restart reports the services of the endpoint unavailable to the local clients until it reconnected.
struct test_subscription_nack_restart : public base_fake_socket_fixture {
    std::vector<event_spec> const events_{{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE},
                                          {0x8002, {0x2}, vsomeip::reliability_type_e::RT_RELIABLE},
                                          {0x8003, {0x3}, vsomeip::reliability_type_e::RT_UNRELIABLE}};
    interface iface_{0x3350, events_, {}};
    // Offered on the same ports as iface_, so the consumer reaches both services through one TCP connection.
    interface shared_iface_{
            0x3351,
            {{0x8001, {0x1}, vsomeip::reliability_type_e::RT_RELIABLE}, {0x8003, {0x3}, vsomeip::reliability_type_e::RT_UNRELIABLE}},
            {}};

    ecu_config ecu_one_cfg_{boardnet::ecu_one_config};
    ecu_config ecu_two_cfg_{boardnet::ecu_two_config};

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_.add_interface({iface_}).add_interface({shared_iface_}), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg_.add_interface({iface_}).add_interface({shared_iface_}), *socket_manager_};

    event_ids tcp_event_one_{iface_.instance_, iface_.events_[0]};
    event_ids tcp_event_two_{iface_.instance_, iface_.events_[1]};
    event_ids udp_event_{iface_.instance_, iface_.events_[2]};
    event_ids shared_tcp_event_{shared_iface_.instance_, shared_iface_.events_[0]};

    std::string const second_client_name_{"ecu_one_second_client"};

    std::chrono::milliseconds const no_restart_timeout_{common::scaled_timeout(std::chrono::milliseconds(500))};

    void subscribe_all() {
        ecu_one_.add_app(ecu_one_client_name_);
        ecu_one_.add_app(second_client_name_);
        ecu_two_.add_app(ecu_two_server_name_);
        ecu_one_.prepare();
        ecu_two_.prepare();
        ecu_one_.start_apps();
        ecu_two_.start_apps();

        ecu_two_.apps_[ecu_two_server_name_]->offer(iface_);
        ecu_two_.apps_[ecu_two_server_name_]->offer(shared_iface_);

        auto* consumer = ecu_one_.router_;
        consumer->request_service(iface_.instance_);
        consumer->request_service(shared_iface_.instance_);
        ASSERT_TRUE(consumer->availability_record_.wait_for_any(service_availability::available(iface_.instance_)));
        ASSERT_TRUE(consumer->availability_record_.wait_for_any(service_availability::available(shared_iface_.instance_)));
        for (auto const& its_event : {tcp_event_one_, tcp_event_two_, udp_event_, shared_tcp_event_}) {
            consumer->subscribe_event(its_event);
            ASSERT_TRUE(consumer->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(its_event)));
        }
        ASSERT_TRUE(await_connection(ecu_one_.router_name_, ecu_two_.router_name_));

        client_ = ecu_one_.apps_[ecu_one_client_name_];
        client_->request_service(iface_.instance_);
        ASSERT_TRUE(client_->availability_record_.wait_for_last(service_availability::available(iface_.instance_)));

        second_client_ = ecu_one_.apps_[second_client_name_];
        second_client_->request_service(iface_.instance_);
        second_client_->request_service(shared_iface_.instance_);
        ASSERT_TRUE(second_client_->availability_record_.wait_for_any(service_availability::available(iface_.instance_)));
        ASSERT_TRUE(second_client_->availability_record_.wait_for_any(service_availability::available(shared_iface_.instance_)));

        client_->availability_record_.clear();
        second_client_->availability_record_.clear();
    }

    /// The local client saw the service go unavailable and come back.
    [[nodiscard]] bool saw_availability_toggle(app* _client, service_instance const& _si) {
        return _client->availability_record_.wait_for_sequence(
                {service_availability::unavailable(_si), service_availability::available(_si)});
    }

    /// The local client never saw the service go unavailable.
    [[nodiscard]] bool saw_no_unavailability(app* _client, service_instance const& _si) {
        return !_client->availability_record_.wait_for_any(service_availability::unavailable(_si), no_restart_timeout_);
    }

    [[nodiscard]] bool client_saw_availability_toggle() { return saw_availability_toggle(client_, iface_.instance_); }

    [[nodiscard]] bool client_saw_no_unavailability() { return saw_no_unavailability(client_, iface_.instance_); }

    app* client_{nullptr};
    app* second_client_{nullptr};

    /// Answers the subscriptions as the provider would, see construct_subscription_answers.
    void answer(std::vector<std::pair<event_ids, bool>> const& _answers) {
        send_someip_sd_message(construct_subscription_answers(_answers), {boardnet::ecu_three_config.unicast_ip_, 30490},
                               ecu_one_.sd_endpoint());
    }
};

TEST_F(test_subscription_nack_restart, nack_restarts_the_reliable_endpoint) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{tcp_event_two_, false}});

    EXPECT_TRUE(drop_watch.wait()) << "the reliable endpoint was not restarted on a SubscribeEventgroupNack";
    EXPECT_TRUE(client_saw_availability_toggle())
            << "the restart was not reported to the local client, seen: " << client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, ack_in_the_same_message_prevents_the_restart) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{tcp_event_one_, true}, {tcp_event_two_, false}});

    EXPECT_FALSE(drop_watch.wait(no_restart_timeout_))
            << "the reliable endpoint was restarted although a SubscribeEventgroupAck in the same message proved the TCP connection";
    EXPECT_TRUE(client_saw_no_unavailability())
            << "the local client saw the service go unavailable without a restart, seen: " << client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, ack_after_the_nack_in_the_same_message_prevents_the_restart) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{tcp_event_two_, false}, {tcp_event_one_, true}});

    EXPECT_FALSE(drop_watch.wait(no_restart_timeout_))
            << "the reliable endpoint was restarted before the SubscribeEventgroupAck later in the same message was considered";
    EXPECT_TRUE(client_saw_no_unavailability())
            << "the local client saw the service go unavailable without a restart, seen: " << client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, ack_in_a_previous_message_does_not_prevent_the_restart) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{tcp_event_one_, true}});
    answer({{tcp_event_two_, false}});

    EXPECT_TRUE(drop_watch.wait()) << "a SubscribeEventgroupAck of an earlier message prevented the restart, but it proves nothing "
                                      "about the TCP connection when the SubscribeEventgroupNack arrives";
    EXPECT_TRUE(client_saw_availability_toggle())
            << "the restart was not reported to the local client, seen: " << client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, ack_of_an_unreliable_eventgroup_does_not_prevent_the_restart) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{udp_event_, true}, {tcp_event_two_, false}});

    EXPECT_TRUE(drop_watch.wait()) << "a SubscribeEventgroupAck of an unreliable eventgroup prevented the restart, but its "
                                      "subscription carried no TCP option, so it proves nothing about the TCP connection";
    EXPECT_TRUE(client_saw_availability_toggle())
            << "the restart was not reported to the local client, seen: " << client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, nack_of_an_unreliable_eventgroup_does_not_restart) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{udp_event_, false}});

    EXPECT_FALSE(drop_watch.wait(no_restart_timeout_))
            << "a SubscribeEventgroupNack of an unreliable eventgroup restarted the reliable endpoint";
    EXPECT_TRUE(client_saw_no_unavailability())
            << "the first client saw the service go unavailable without a restart " << client_->availability_record_.to_string();
    EXPECT_TRUE(saw_no_unavailability(second_client_, shared_iface_.instance_))
            << "the second client saw the service sharing the connection go unavailable without a restart "
            << second_client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, restart_is_reported_to_every_client_of_the_connection) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{tcp_event_two_, false}});

    EXPECT_TRUE(drop_watch.wait()) << "the reliable endpoint was not restarted on a SubscribeEventgroupNack";
    EXPECT_TRUE(saw_availability_toggle(client_, iface_.instance_))
            << "the restart was not reported to the first client, seen: " << client_->availability_record_.to_string();
    EXPECT_TRUE(saw_availability_toggle(second_client_, iface_.instance_))
            << "the restart was not reported to the second client of the NACKed service, seen: "
            << second_client_->availability_record_.to_string();
    EXPECT_TRUE(saw_availability_toggle(second_client_, shared_iface_.instance_))
            << "the restart was not reported for the service that only shares the connection, seen: "
            << second_client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, no_client_of_the_connection_sees_a_skipped_restart) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{tcp_event_one_, true}, {tcp_event_two_, false}});

    EXPECT_FALSE(drop_watch.wait(no_restart_timeout_))
            << "the reliable endpoint was restarted although a SubscribeEventgroupAck in the same message proved the TCP connection";
    EXPECT_TRUE(saw_no_unavailability(client_, iface_.instance_))
            << "the first client saw the service go unavailable without a restart, seen: " << client_->availability_record_.to_string();
    EXPECT_TRUE(saw_no_unavailability(second_client_, iface_.instance_))
            << "the second client saw the NACKed service go unavailable without a restart, seen: "
            << second_client_->availability_record_.to_string();
    EXPECT_TRUE(saw_no_unavailability(second_client_, shared_iface_.instance_))
            << "the second client saw the service sharing the connection go unavailable without a restart, seen: "
            << second_client_->availability_record_.to_string();
}

TEST_F(test_subscription_nack_restart, ack_of_another_service_on_the_same_connection_prevents_the_restart) {
    subscribe_all();

    auto drop_watch = watch_connection_drop(ecu_one_.router_name_, ecu_two_.router_name_);
    answer({{shared_tcp_event_, true}, {tcp_event_two_, false}});

    EXPECT_FALSE(drop_watch.wait(no_restart_timeout_))
            << "the reliable endpoint was restarted although a SubscribeEventgroupAck of another service on the same connection "
               "proved the TCP connection";
    EXPECT_TRUE(saw_no_unavailability(client_, iface_.instance_))
            << "the first client saw the service go unavailable without a restart, seen: " << client_->availability_record_.to_string();
    EXPECT_TRUE(saw_no_unavailability(second_client_, shared_iface_.instance_))
            << "the second client saw the service sharing the connection go unavailable without a restart, seen: "
            << second_client_->availability_record_.to_string();
}

// The debounce collects offers and finds together: one timer, armed by the first offer or find collected after its last
// expiry, moves everything collected meanwhile into one repetition batch, which is sent in one message and repeated on
// one timer.
struct sent_sd_message {
    struct entry {
        sd::entry_type_e type_{};
        vsomeip::service_t service_{};
        vsomeip::ttl_t ttl_{};
    };

    std::chrono::steady_clock::time_point time_{};
    std::chrono::milliseconds offset_{};
    std::vector<entry> entries_;

    [[nodiscard]] bool carries_offer(vsomeip::service_t _service, bool _alive = true) const {
        return std::any_of(entries_.begin(), entries_.end(), [&](entry const& _entry) {
            return _entry.type_ == sd::entry_type_e::OFFER_SERVICE && _entry.service_ == _service && (_entry.ttl_ > 0) == _alive;
        });
    }

    [[nodiscard]] bool carries_find(vsomeip::service_t _service) const {
        return std::any_of(entries_.begin(), entries_.end(), [&](entry const& _entry) {
            return _entry.type_ == sd::entry_type_e::FIND_SERVICE && _entry.service_ == _service;
        });
    }

    static char const* name_of(entry const& _entry) {
        if (_entry.type_ == sd::entry_type_e::FIND_SERVICE) {
            return "FIND";
        }
        return _entry.ttl_ > 0 ? "OFFER" : "STOP_OFFER";
    }

    friend std::ostream& operator<<(std::ostream& _out, sent_sd_message const& _message) {
        _out << "{@" << _message.offset_.count() << "ms";
        for (auto const& its_entry : _message.entries_) {
            _out << " " << name_of(its_entry) << ":" << std::hex << its_entry.service_ << std::dec;
        }
        return _out << "}";
    }
};

using sent_sd_messages = std::shared_ptr<attribute_recorder<sent_sd_message>>;
using sent_sd_message_predicate = std::function<bool(sent_sd_message const&)>;

// Records every SD message passing _gate into _messages. The predicate only observes, it never blocks the gate.
void record_sd_messages(someip_gate& _gate, sent_sd_messages const& _messages) {
    auto const its_start = std::chrono::steady_clock::now();
    _gate.block_at(someip_gate::sd_predicate{[_messages, its_start](auto const& _message) {
        sent_sd_message its_message;
        its_message.time_ = std::chrono::steady_clock::now();
        its_message.offset_ = std::chrono::duration_cast<std::chrono::milliseconds>(its_message.time_ - its_start);
        for (auto const& its_entry : _message->get_entries()) {
            if (its_entry->get_type() == sd::entry_type_e::OFFER_SERVICE || its_entry->get_type() == sd::entry_type_e::FIND_SERVICE) {
                its_message.entries_.push_back({its_entry->get_type(), its_entry->get_service(), its_entry->get_ttl()});
            }
        }
        _messages->record(its_message);
        return false;
    }});
}

// The first recorded message passing _predicate, waiting up to _timeout for one.
std::optional<sent_sd_message> wait_for_message(sent_sd_messages const& _messages, sent_sd_message_predicate const& _predicate,
                                                std::chrono::milliseconds _timeout = common::scaled_timeout(std::chrono::seconds(3))) {
    std::optional<sent_sd_message> its_message;
    (void)_messages->wait_for(
            [&](auto const& _record) {
                auto const it = std::find_if(_record.begin(), _record.end(), _predicate);
                if (it == _record.end()) {
                    return false;
                }
                its_message = *it;
                return true;
            },
            _timeout);
    return its_message;
}

// A copy of the messages recorded so far.
std::vector<sent_sd_message> recorded(sent_sd_messages const& _messages) {
    std::vector<sent_sd_message> its_copy;
    (void)_messages->wait_for(
            [&](auto const& _record) {
                its_copy = _record;
                return true;
            },
            std::chrono::milliseconds(0));
    return its_copy;
}

size_t count_messages(std::vector<sent_sd_message> const& _messages, sent_sd_message_predicate const& _predicate) {
    return static_cast<size_t>(std::count_if(_messages.begin(), _messages.end(), _predicate));
}

auto offer_of(interface const& _iface, bool _alive = true) {
    return [its_service = _iface.instance_.service_, _alive](sent_sd_message const& _message) {
        return _message.carries_offer(its_service, _alive);
    };
}

auto find_of(interface const& _iface) {
    return [its_service = _iface.instance_.service_](sent_sd_message const& _message) { return _message.carries_find(its_service); };
}

template<typename... Predicates>
auto carries_any(Predicates... _predicates) {
    return [=](sent_sd_message const& _message) { return (_predicates(_message) || ...); };
}

template<typename... Predicates>
auto carries_all(Predicates... _predicates) {
    return [=](sent_sd_message const& _message) { return (_predicates(_message) && ...); };
}

std::chrono::milliseconds::rep ms_between(std::chrono::steady_clock::time_point _from, std::chrono::steady_clock::time_point _to) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(_to - _from).count();
}

struct sd_debounce : public base_fake_socket_fixture {
    // Offered by the router.
    interface iface_{0x3350};
    interface other_iface_{0x3352};
    interface third_iface_{0x3354};
    // Only requested: no ECU offers them, so their finds are never answered.
    interface remote_iface_{0x3351};
    interface other_remote_iface_{0x3353};
    interface third_remote_iface_{0x3355};
    interface fourth_remote_iface_{0x3357};

    ecu_setup ecu_{"ecu_one", ecu_config{boardnet::ecu_one_config}.add_interface({iface_, other_iface_, third_iface_}, 30510),
                   *socket_manager_};
    app* router_{nullptr};

    boost::asio::ip::udp::endpoint const multicast_ep_{boost::asio::ip::make_address("224.224.224.0"), 30490};
    std::shared_ptr<someip_gate> sd_send_gate_ = someip_gate::create("sd_send_gate");
    sent_sd_messages sent_messages_ = std::make_shared<attribute_recorder<sent_sd_message>>();

    // Pins the initial wait phase to _initial_delay, prepares the ECU with the configuration the test set so far, records
    // every SD message its router sends and starts it.
    void start_ecu(std::chrono::milliseconds _initial_delay) {
        ecu_.config().with_initial_delay(static_cast<uint32_t>(_initial_delay.count()), static_cast<uint32_t>(_initial_delay.count()));
        ecu_.prepare();

        ASSERT_TRUE(set_udp_data_pipe({ecu_.sd_endpoint(), router_one_name_}, udp_party::any(), sd_send_gate_->get_data_pipe()));
        record_sd_messages(*sd_send_gate_, sent_messages_);

        ecu_.start_apps();
        router_ = ecu_.router_;
        ASSERT_TRUE(router_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        // The router joins the SD multicast group once its external routing is ready, which the offers need to get their endpoints.
        ASSERT_TRUE(await_multicast_join(multicast_ep_.address()));
    }

    // Offers iface_ as a sentinel and waits for its first offer: once it is on the wire, the initial wait phase is over and the regular
    // debounce collects.
    void pass_initial_wait_phase(std::chrono::milliseconds _initial_delay) {
        router_->offer(iface_);
        ASSERT_TRUE(wait_for_message(sent_messages_, offer_of(iface_),
                                     common::scaled_timeout(_initial_delay + std::chrono::milliseconds(500))));
    }
};

TEST_F(sd_debounce, offer_and_find_of_the_same_debounce_are_sent_in_one_message) {
    std::chrono::milliseconds initial_delay{100};
    start_ecu(initial_delay);

    router_->offer(iface_);
    router_->request_service(remote_iface_.instance_);

    ASSERT_TRUE(wait_for_message(sent_messages_, carries_all(offer_of(iface_), find_of(remote_iface_)),
                                 common::scaled_timeout(initial_delay + std::chrono::milliseconds(500))));
}

// The same for the regular debounce, i.e. once the initial wait phase is over.
TEST_F(sd_debounce, offer_and_find_of_the_same_debounce_are_sent_in_one_message_after_the_initial_wait_phase) {
    std::chrono::milliseconds initial_delay{100};
    start_ecu(initial_delay);
    pass_initial_wait_phase(initial_delay);

    router_->offer(other_iface_);
    router_->request_service(remote_iface_.instance_);

    ASSERT_TRUE(wait_for_message(sent_messages_, carries_all(offer_of(other_iface_), find_of(remote_iface_))));
}

// A request made while suspended is sent after the resume, once the initial wait phase is over, in the message of the offers.
TEST_F(sd_debounce, find_requested_during_a_suspend_waits_the_initial_wait_phase_after_resume) {
    std::chrono::milliseconds initial_delay{100};
    start_ecu(initial_delay);
    pass_initial_wait_phase(initial_delay);

    router_->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
    // Stop offer sent during suspend.
    ASSERT_TRUE(wait_for_message(sent_messages_, offer_of(iface_, false)));

    router_->request_service(remote_iface_.instance_);
    router_->offer(other_iface_);
    // A debounce still running while suspended would send them within one debounce tick (20ms).
    EXPECT_FALSE(wait_for_message(sent_messages_, carries_any(find_of(remote_iface_), offer_of(other_iface_)),
                                  common::scaled_timeout(std::chrono::milliseconds(200))));

    auto const its_resumed_at = std::chrono::steady_clock::now();
    router_->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);

    auto const its_first = wait_for_message(sent_messages_, carries_all(find_of(remote_iface_), offer_of(other_iface_)),
                                            common::scaled_timeout(initial_delay + std::chrono::milliseconds(250)));
    ASSERT_TRUE(its_first);
    EXPECT_GE(its_first->time_ - its_resumed_at, initial_delay);
}

// With repetitions_max 0 there is no repetition phase: a find is sent once, an offer once and then from the main phase
TEST_F(sd_debounce, no_repetitions_when_repetitions_max_is_zero) {
    std::chrono::milliseconds initial_delay{150};
    std::chrono::milliseconds cyclic_offer_delay{500};
    ecu_.config().service_discovery_.repetitions_max_ = 0;
    ecu_.config().service_discovery_.cyclic_offer_delay_ = cyclic_offer_delay;
    start_ecu(initial_delay);

    router_->offer(iface_);
    router_->request_service(remote_iface_.instance_);

    auto const its_first = wait_for_message(sent_messages_, carries_all(offer_of(iface_), find_of(remote_iface_)),
                                            common::scaled_timeout(initial_delay + std::chrono::milliseconds(250)));
    ASSERT_TRUE(its_first);

    // No repetition follows
    auto const after_first = [&](sent_sd_message const& _message) {
        return _message.time_ > its_first->time_ && carries_any(offer_of(iface_), find_of(remote_iface_))(_message);
    };
    EXPECT_FALSE(wait_for_message(sent_messages_, after_first, (cyclic_offer_delay / 2)));

    // The offer is sent again from the main phase, the find never.
    auto const its_cyclic = wait_for_message(
            sent_messages_,
            [&](sent_sd_message const& _message) {
                return _message.time_ > its_first->time_ && offer_of(iface_)(_message) && !find_of(remote_iface_)(_message);
            },
            common::scaled_timeout(2 * cyclic_offer_delay + std::chrono::seconds(3)));
    ASSERT_TRUE(its_cyclic);
    EXPECT_GE(its_cyclic->time_ - its_first->time_, cyclic_offer_delay);
    EXPECT_EQ(1u, count_messages(recorded(sent_messages_), find_of(remote_iface_)));
}

// Many offers and finds, a startup burst within the initial wait phase and then bursts at random times: every one of them is
// sent repetitions_max + 1 times, the entries one debounce collected stay together through their repetition phase, two
// debounces end at least one debounce time apart and the repetitions of a batch keep the doubling delays. The schedule is random
TEST_F(sd_debounce, random_offers_and_finds_are_batched_and_repeated_together) {
    size_t offers_count{60};
    size_t finds_count{100};
    // The startup burst: more entries than one SD datagram holds (16 bytes per entry, VSOMEIP_MAX_UDP_SD_PAYLOAD 1380), so its
    // batch is split, and to be issued well within the initial wait phase.
    size_t startup_burst{100};
    size_t max_burst{8};
    std::chrono::milliseconds initial_delay{500};
    // Long enough for the gaps between messages to tell the debounces apart under load.
    std::chrono::milliseconds debounce_time{100};
    uint32_t repetitions_base_delay{200};
    // Messages closer than this are one send: a batch too big for one datagram is split.
    std::chrono::milliseconds burst_gap{25};
    // The time a message needs from its timer's expiry to the fake socket.
    auto const its_tolerance = common::scaled_timeout(std::chrono::milliseconds(20));

    std::vector<interface> its_offered;
    for (size_t i = 0; i < offers_count; ++i) {
        its_offered.emplace_back(static_cast<vsomeip::service_t>(0x4000 + i));
    }
    std::vector<interface> its_requested;
    for (size_t i = 0; i < finds_count; ++i) {
        its_requested.emplace_back(static_cast<vsomeip::service_t>(0x5000 + i));
    }

    ecu_.config().add_interface(its_offered, 30520).with_debounce_time(debounce_time);
    ecu_.config().service_discovery_.repetitions_base_delay_ = repetitions_base_delay;
    // Keeps the main phase out of the test: every offer seen is a repetition phase one.
    ecu_.config().service_discovery_.cyclic_offer_delay_ = std::chrono::seconds(10);
    start_ecu(initial_delay);

    auto const its_seed = std::random_device{}();
    TEST_LOG << "random schedule seed " << its_seed;
    std::mt19937 its_rng(its_seed);

    // Every offer and find once, in random order: the startup burst first, then bursts of random size separated by pauses of up
    // to three debounces.
    std::vector<std::function<void()>> its_actions;
    for (auto const& its_iface : its_offered) {
        its_actions.emplace_back([this, &its_iface] { router_->offer(its_iface); });
    }
    for (auto const& its_iface : its_requested) {
        its_actions.emplace_back([this, &its_iface] { router_->request_service(its_iface.instance_); });
    }
    std::shuffle(its_actions.begin(), its_actions.end(), its_rng);
    std::uniform_int_distribution<size_t> its_burst_size{1, max_burst};
    std::uniform_int_distribution<std::chrono::milliseconds::rep> its_pause{0, 3 * debounce_time.count()};
    size_t i{0};
    for (; i < startup_burst; ++i) {
        its_actions[i]();
    }
    while (i < its_actions.size()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(its_pause(its_rng)));
        for (auto its_burst = its_burst_size(its_rng); its_burst > 0 && i < its_actions.size(); --its_burst, ++i) {
            its_actions[i]();
        }
    }

    auto const its_reps = ecu_.config().service_discovery_.repetitions_max_;
    auto const its_expected = size_t{its_reps} + 1;
    // The repetition phase of the last batch ends (2^reps - 1) base delays after it opened.
    auto const its_phase = std::chrono::milliseconds(repetitions_base_delay * ((1u << its_reps) - 1));
    auto const all_sent = [&](std::vector<sent_sd_message> const& _messages) {
        return std::all_of(its_offered.begin(), its_offered.end(),
                           [&](interface const& _iface) { return count_messages(_messages, offer_of(_iface)) >= its_expected; })
                && std::all_of(its_requested.begin(), its_requested.end(),
                               [&](interface const& _iface) { return count_messages(_messages, find_of(_iface)) >= its_expected; });
    };
    ASSERT_TRUE(
            sent_messages_->wait_for(all_sent, common::scaled_timeout(initial_delay + debounce_time + its_phase + std::chrono::seconds(3))))
            << "seed " << its_seed << ": not every offer and find was sent " << its_expected << " times, sent: " << *sent_messages_;
    // Lets a repetition too many of the last batches show up.
    std::this_thread::sleep_for(common::scaled_timeout(std::chrono::milliseconds(300)));
    auto const its_messages = recorded(sent_messages_);

    // Bursts: consecutive messages closer than burst_gap are one send.
    std::vector<size_t> its_burst_of(its_messages.size());
    for (size_t i = 0, its_burst = 0; i < its_messages.size(); ++i) {
        if (i > 0 && its_messages[i].time_ - its_messages[i - 1].time_ >= burst_gap) {
            ++its_burst;
        }
        its_burst_of[i] = its_burst;
    }
    // Per entry, the bursts it was sent in and when.
    using entry_key = std::pair<sd::entry_type_e, vsomeip::service_t>;
    struct appearance {
        size_t burst_{};
        std::chrono::steady_clock::time_point time_{};
    };
    std::map<entry_key, std::vector<appearance>> its_appearances;
    for (size_t i = 0; i < its_messages.size(); ++i) {
        for (auto const& its_entry : its_messages[i].entries_) {
            if (its_entry.ttl_ == 0) {
                continue;
            }
            auto& its_list = its_appearances[{its_entry.type_, its_entry.service_}];
            if (its_list.empty() || its_list.back().burst_ != its_burst_of[i]) {
                its_list.push_back({its_burst_of[i], its_messages[i].time_});
            }
        }
    }
    // Batches: the entries first sent in the same burst, by that burst.
    std::map<size_t, std::vector<entry_key>> its_batches;
    for (auto const& [its_key, its_list] : its_appearances) {
        its_batches[its_list.front().burst_].push_back(its_key);
    }
    TEST_LOG << "seed " << its_seed << ": " << its_messages.size() << " messages in "
             << (its_messages.empty() ? 0 : its_burst_of.back() + 1) << " bursts, " << its_batches.size() << " batches";
    auto const describe = [](entry_key const& _key) {
        std::ostringstream its_stream;
        its_stream << (_key.first == sd::entry_type_e::FIND_SERVICE ? "FIND:" : "OFFER:") << std::hex << _key.second;
        return its_stream.str();
    };
    auto const bursts_of = [&](entry_key const& _key) {
        std::vector<size_t> its_bursts;
        for (auto const& its_appearance : its_appearances[_key]) {
            its_bursts.push_back(its_appearance.burst_);
        }
        return its_bursts;
    };

    // 1. Everything was sent exactly repetitions_max + 1 times, offers and finds alike.
    EXPECT_EQ(offers_count + finds_count, its_appearances.size()) << "seed " << its_seed << ", sent: " << *sent_messages_;
    for (auto const& [its_key, its_list] : its_appearances) {
        EXPECT_EQ(its_expected, its_list.size()) << "seed " << its_seed << ": " << describe(its_key) << " was sent " << its_list.size()
                                                 << " times, sent: " << *sent_messages_;
    }

    // 2. The entries of a batch stay together: every repetition of one carries all of them.
    for (auto const& [its_opening, its_keys] : its_batches) {
        auto const its_reference = bursts_of(its_keys.front());
        for (auto const& its_key : its_keys) {
            EXPECT_EQ(its_reference, bursts_of(its_key)) << "seed " << its_seed << ": " << describe(its_key) << " left the batch of "
                                                         << describe(its_keys.front()) << ", sent: " << *sent_messages_;
        }
    }

    // 3. Two debounces end at least one debounce time apart: the timer is only re-armed once it expired.
    std::optional<std::chrono::steady_clock::time_point> its_previous_opening;
    for (auto const& [its_opening, its_keys] : its_batches) {
        auto const its_opened_at = its_appearances[its_keys.front()].front().time_;
        if (its_previous_opening) {
            EXPECT_GE(its_opened_at - *its_previous_opening, debounce_time - its_tolerance)
                    << "seed " << its_seed << ": the batch of " << describe(its_keys.front()) << " opened "
                    << ms_between(*its_previous_opening, its_opened_at) << "ms after the previous one, sent: " << *sent_messages_;
        }
        its_previous_opening = its_opened_at;
    }

    // 4. The k-th repetition of a batch comes (2^k - 1) base delays after its first message.
    for (auto const& [its_opening, its_keys] : its_batches) {
        auto const& its_list = its_appearances[its_keys.front()];
        for (size_t k = 1; k < its_list.size(); ++k) {
            auto const its_delay = std::chrono::milliseconds(repetitions_base_delay * ((1u << k) - 1));
            EXPECT_GE(its_list[k].time_ - its_list.front().time_, its_delay - its_tolerance)
                    << "seed " << its_seed << ": repetition " << k << " of the batch of " << describe(its_keys.front()) << " came "
                    << ms_between(its_list.front().time_, its_list[k].time_) << "ms after its first message, sent: " << *sent_messages_;
        }
    }
}
}

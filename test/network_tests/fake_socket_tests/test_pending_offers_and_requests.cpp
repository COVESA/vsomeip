// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "helpers/app.hpp"
#include "helpers/attribute_recorder.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/command_gate.hpp"
#include "helpers/service_state.hpp"

#include <vsomeip/vsomeip.hpp>
#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <vector>

namespace vsomeip_v3::testing {
static std::string const routingmanager_name_{"routingmanagerd"};
// None of the following have a fixed-id in config.
static std::string const provider_name_{"provider"}; // the incumbent
static std::string const provider_name_two_{"provider_two"}; // the challenger
static std::string const provider_name_three_{"provider_three"}; // a second challenger
static std::string const consumer_name_{"consumer"};

// One routing info entry for a service instance, as sent by the router: added or deleted, and by which provider.
struct routing_info_change {
    protocol::routing_info_entry_type_e type_;
    client_t client_;

    bool operator==(routing_info_change const&) const = default;
    friend std::ostream& operator<<(std::ostream& _out, routing_info_change const& _change) {
        return _out << to_string(_change.type_) << "(" << hex4(_change.client_) << ")";
    }
};

struct test_pending_offers_and_requests : public base_fake_socket_fixture {
    test_pending_offers_and_requests() {
        use_configuration("multiple_client_one_process.json");
        create_app(routingmanager_name_);
        create_app(provider_name_);
        create_app(provider_name_two_);
        create_app(consumer_name_);
    }
    void start_router() {
        routingmanagerd_ = start_client(routingmanager_name_);
        ASSERT_NE(routingmanagerd_, nullptr);
        ASSERT_TRUE(await_connectable(routingmanager_name_));
    }

    void start_provider() {
        provider_ = start_client(provider_name_);
        ASSERT_NE(provider_, nullptr);
        ASSERT_TRUE(provider_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
        provider_->offer(service_instance_);
    }

    void start_provider_two() {
        provider_two_ = start_client(provider_name_two_);
        ASSERT_NE(provider_two_, nullptr);
        ASSERT_TRUE(provider_two_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    }

    void start_consumer() {
        consumer_ = start_client(consumer_name_);
        ASSERT_NE(consumer_, nullptr);
        ASSERT_TRUE(consumer_->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
    }

    // Starts the router, the offering provider (incumbent), the challenger (not offering yet) and the consumer.
    // Every message from the router to the incumbent passes router_to_provider_gate_.
    void start_apps() {
        start_router();
        ASSERT_TRUE(setup_data_pipe(provider_name_, routingmanager_name_, socket_role::client, router_to_provider_gate_->get_data_pipe()));
        start_provider();
        start_provider_two();
        start_consumer();
    }

    service_instance service_instance_{.service_ = 0x3344, .instance_ = 0x1, .major_ = 1, .minor_ = 0};
    service_instance service_instance_two_{.service_ = 0x3345, .instance_ = 0x1, .major_ = 1, .minor_ = 0};

    // Records every routing info entry for _si the router sends to _app.
    // Shared, as the handler is called on io threads until the apps are stopped, i.e. beyond the test body.
    std::shared_ptr<attribute_recorder<routing_info_change>> record_routing_info(std::string const& _app, service_instance const& _si) {
        return record_routing_info(_app, std::vector<service_instance>{_si}).at(_si.service_);
    }

    // Same for several services, one recorder per service: a connection holds a single handler, so one call must record them all.
    std::map<service_t, std::shared_ptr<attribute_recorder<routing_info_change>>>
    record_routing_info(std::string const& _app, std::vector<service_instance> const& _sis) {
        std::map<service_t, std::shared_ptr<attribute_recorder<routing_info_change>>> its_records;
        for (auto const& si : _sis) {
            its_records.emplace(si.service_, std::make_shared<attribute_recorder<routing_info_change>>());
        }
        set_custom_command_handler(
                _app, routingmanager_name_,
                [its_records, _sis](command_message const& _msg) {
                    if (auto const* its_entries = _msg.payload_.get_if<std::vector<protocol::routing_info_entry_data>>();
                        _msg.id_ == protocol::id_e::ROUTING_INFO_ID && its_entries) {
                        for (auto const& e : *its_entries) {
                            for (auto const& s : e.services_) {
                                for (auto const& si : _sis) {
                                    if (s.key_.service == si.service_ && s.key_.instance == si.instance_) {
                                        its_records.at(si.service_)->record({e.type_, e.client_});
                                    }
                                }
                            }
                        }
                    }
                    return false; // do not drop the message
                },
                socket_role::server);
        return its_records;
    }
    std::shared_ptr<command_gate> router_to_provider_gate_ = command_gate::create("router_to_provider");

    app* routingmanagerd_{};
    app* consumer_{};
    app* provider_{};
    app* provider_two_{};
};

TEST_F(test_pending_offers_and_requests, pending_offer_rejected_when_incumbent_answers_ping) {
    /**
     * 0. router, provider (incumbent, offering S), provider_two (challenger) and consumer are started,
     *    S is available to the consumer
     * 1. provider_two offers S with the same major and minor
     * 2. the router parks the offer of provider_two as pending and pings the provider
     * 3. the provider is alive and answers the ping
     * 4. verify that the router sent no routing info for S to the consumer while the offer was pending and on the pong
     * 5. the provider goes away
     * 6. verify that the router rejected the offer of provider_two on the pong: the consumer only gets the RIE_DELETE of the provider,
     *    the offer of provider_two is not executed once the provider is gone
     * Note: the routing info is checked instead of the availability, as the consumer silently ignores a duplicate RIE_ADD for S.
     **/
    start_apps();

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers the same service";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";
    router_to_provider_gate_->block(false);

    // 3.
    ASSERT_TRUE(wait_for_command(provider_name_, routingmanager_name_, protocol::id_e::PONG_ID, socket_role::server))
            << "the provider did not answer the ping";

    // 4.
    // Barrier: the router handles the provider's commands in order, so S2 becoming available means it processed the pong before.
    consumer_->request_service(service_instance_two_);
    provider_->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the offer of provider_two disturbed S: " << routing_info->to_string();

    // 5.
    // Note: stop_client() destroys the app, so provider_ must not be used afterwards.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 6.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; })) << routing_info->to_string();
    // Barrier instead of a negative wait with timeout to avoid delaying test-execution: had the router executed the pending offer of
    // provider_two, it would have announced S to the consumer right after the removal of the provider, so before this unrelated offer.
    provider_two_->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_count(service_availability::available(service_instance_two_), 2))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info))
            << "the rejected offer of provider_two was executed after the provider went away: " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, pending_offer_executed_when_incumbent_dies) {
    /**
     * 0. router, provider (incumbent, offering S), provider_two (challenger) and consumer are started,
     *    S is available to the consumer
     * 1. provider_two offers S with the same major and minor
     * 2. the router parks the offer of provider_two as pending and pings the provider,
     *    the ping is held back, so the provider cannot answer it
     * 3. the provider goes away
     * 4. verify that the router executed the pending offer of provider_two:
     *    - the router sends RIE_DELETE (provider) followed by RIE_ADD (provider_two) to the consumer
     *    - the consumer sees S go unavailable (provider removed) and available again (provider_two offering)
     *    - S is now offered by provider_two: its stop offer takes S down again
     **/
    start_apps();

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    consumer_->availability_record_.clear();
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers the same service";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 3.
    // Note: stop_client() destroys the app, so provider_ must not be used afterwards.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 4.
    // The router removes the provider (RIE_DELETE) before it executes the pending offer (RIE_ADD), both on the same connection.
    std::vector<routing_info_change> expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_two_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the router did not hand S over to provider_two: " << routing_info->to_string();

    std::vector<service_availability> expected{service_availability::unavailable(service_instance_),
                                               service_availability::available(service_instance_)};
    ASSERT_TRUE(consumer_->availability_record_.wait_for([&expected](auto const& _record) { return _record == expected; }))
            << "the pending offer of provider_two was not executed after the provider went away: " << consumer_->availability_record_;

    TEST_LOG << "[step] provider_two stops offering";
    provider_two_->stop_offer(service_instance_);
    expected.push_back(service_availability::unavailable(service_instance_));
    EXPECT_TRUE(consumer_->availability_record_.wait_for([&expected](auto const& _record) { return _record == expected; }))
            << "S is not offered by provider_two: " << consumer_->availability_record_;
}

TEST_F(test_pending_offers_and_requests, offer_of_third_app_rejected_while_another_offer_is_pending) {
    /**
     * While the offer of a challenger is pending, a second challenger offering the same service is rejected at once.
     * The pending offer of the first challenger is not replaced by it.
     *
     * 0. router, provider (incumbent, offering S), provider_two (challenger), provider_three (second challenger) and consumer
     *    are started, S is available to the consumer
     * 1. provider_two offers S with the same major and minor
     * 2. the router parks the offer of provider_two as pending and pings the provider,
     *    the ping is held back, so the provider cannot answer it
     * 3. provider_three offers S with the same major and minor
     * 4. verify that the router rejected the offer of provider_three: no routing info for S to the consumer
     * 5. the provider goes away
     * 6. verify that the router hands S over to provider_two (and not to provider_three):
     *    the consumer gets RIE_DELETE (provider) followed by RIE_ADD (provider_two), and nothing else
     **/
    start_apps();
    create_app(provider_name_three_);
    auto* provider_three = start_client(provider_name_three_);
    ASSERT_NE(provider_three, nullptr);
    ASSERT_TRUE(provider_three->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers the same service";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 3.
    TEST_LOG << "[step] provider_three offers the same service";
    provider_three->offer(service_instance_);

    // 4.
    // Barrier: the router handles the commands of provider_three in order, so S2 becoming available means it processed the offer of S
    // before.
    consumer_->request_service(service_instance_two_);
    provider_three->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the offer of provider_three disturbed S: " << routing_info->to_string();

    // 5.
    // Note: stop_client() destroys the app, so provider_ must not be used afterwards.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 6.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_two_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the router did not hand S over to provider_two: " << routing_info->to_string();
    // Barrier instead of a negative wait: anything the router would announce for S on the provider's removal is sent before this
    // unrelated stop offer reaches the consumer.
    provider_three->stop_offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info)) << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, pending_offer_survives_the_pong_of_another_incumbent) {
    /**
     * A pong only resolves the pending offers waiting for the client that sent it.
     *
     * 0. router, provider (incumbent of S), provider_two (challenger) and consumer are started,
     *    the consumer offers S2 itself (incumbent of S2) and requests S
     * 1. provider_two offers S and S2, the router parks both offers as pending and pings both incumbents,
     *    the ping to the provider is held back, so only the consumer can answer
     * 2. the consumer answers its ping: the pending offer of S2 is rejected, the one of S must stay pending
     * 3. the provider goes away
     * 4. verify that the pending offer of S was still there: the router hands S over to provider_two
     **/
    start_apps();

    // 0.
    consumer_->offer(service_instance_two_);
    routingmanagerd_->request_service(service_instance_two_);
    ASSERT_TRUE(routingmanagerd_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << "the consumer's offer of S2 was not processed";
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();

    // 1.
    TEST_LOG << "[step] provider_two offers S and S2";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    provider_two_->offer(service_instance_two_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 2.
    ASSERT_TRUE(wait_for_command(consumer_name_, routingmanager_name_, protocol::id_e::PONG_ID, socket_role::server))
            << "the consumer did not answer the ping";
    // Barrier: the router handles the consumer's commands in order, so answering this request means it processed the pong before.
    consumer_->request_service(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)));

    // 3.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 4.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_two_client}};
    EXPECT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the pending offer of S was dropped by the consumer's pong: " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, release_drops_pending_rerequest) {
    /**
     * A consumer releases a service while its re-request waits for the pong of the provider.
     * The release must drop the pending request, so the pong must not hand S to the consumer again.
     *
     * 0. router, provider (offering S and S2) and consumer are started, the consumer uses S (which opens consumer -> provider)
     * 1. the consumer -> provider connection breaks: the consumer marks S unavailable and re-requests it from the router
     * 2. the router parks the re-request as pending and pings the provider, the ping is held back
     * 3. the consumer releases S
     * 4. the ping is let through, the provider answers it
     * 5. verify that the pong did not replay the released request: no RIE_ADD of S to the consumer
     * Note: the routing info is checked instead of the availability, as the consumer silently ignores a RIE_ADD for a released service.
     **/
    start_apps();
    provider_->offer(service_instance_two_);

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    consumer_->send_request(request{
            .service_instance_ = service_instance_, .method_ = 0x0421, .message_type_ = vsomeip::message_type_e::MT_REQUEST_NO_RETURN});
    ASSERT_TRUE(await_connection(consumer_name_, provider_name_));
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);

    // 1. + 2.
    TEST_LOG << "[step] breaking the consumer -> provider connection";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    ASSERT_TRUE(disconnect(consumer_name_, boost::asio::error::connection_reset, provider_name_, std::nullopt));
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the re-request of the consumer did not make the router ping the provider";
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)))
            << consumer_->availability_record_;

    // 3.
    TEST_LOG << "[step] the consumer releases S";
    consumer_->release_service(service_instance_);
    ASSERT_TRUE(wait_for_command(consumer_name_, routingmanager_name_, protocol::id_e::RELEASE_SERVICE_ID, socket_role::server));
    // Barrier: RELEASE_SERVICE_ID having reached the router's socket does not mean the router has handled it. The pong arrives on
    // another connection (provider -> router), so the router could handle it first and replay the request. The router handles the
    // consumer's commands in order and answers REQUEST_SERVICE immediately, so S2 becoming available means it handled the RELEASE.
    consumer_->request_service(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;

    // 4.
    router_to_provider_gate_->block(false);
    ASSERT_TRUE(wait_for_command(provider_name_, routingmanager_name_, protocol::id_e::PONG_ID, socket_role::server))
            << "the provider did not answer the ping";

    // 5.
    // Barrier instead of a negative wait: the router handles the provider's commands in order, so S2 becoming unavailable means
    // it processed the pong before. A replayed request would have sent RIE_ADD of S to the consumer before RIE_DELETE of S2.
    provider_->stop_offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the pong replayed the released request: " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, pending_rerequest_answered_on_pong) {
    /**
     * A re-request of a locally offered service is only answered once the provider proved to be alive.
     * Positive counterpart of release_drops_pending_rerequest.
     *
     * 0. router, provider (offering S and S2) and consumer are started, the consumer uses S (which opens consumer -> provider)
     * 1. the consumer -> provider connection breaks: the consumer marks S unavailable and re-requests it from the router
     * 2. the router parks the re-request as pending and pings the provider, the ping is held back
     * 3. verify that the router does not answer the re-request while the ping is pending: no RIE_ADD of S to the consumer
     * 4. the ping is let through, the provider answers it
     * 5. verify that the pong replayed the request: the consumer gets exactly one RIE_ADD of S (by the provider) and S is
     *    available again
     **/
    start_apps();
    provider_->offer(service_instance_two_);

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    consumer_->send_request(request{
            .service_instance_ = service_instance_, .method_ = 0x0421, .message_type_ = vsomeip::message_type_e::MT_REQUEST_NO_RETURN});
    ASSERT_TRUE(await_connection(consumer_name_, provider_name_));
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] breaking the consumer -> provider connection";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    ASSERT_TRUE(disconnect(consumer_name_, boost::asio::error::connection_reset, provider_name_, std::nullopt));
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the re-request of the consumer did not make the router ping the provider";
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)))
            << consumer_->availability_record_;

    // 3.
    // Barrier instead of a negative wait: the router handles the consumer's commands in order, so S2 becoming available means it
    // processed the re-request of S before. An immediately answered re-request would have sent RIE_ADD of S before RIE_ADD of S2.
    consumer_->request_service(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the router answered the re-request before the provider answered the ping: "
                                          << routing_info->to_string();

    // 4.
    TEST_LOG << "[step] letting the ping through";
    router_to_provider_gate_->block(false);

    // 5.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_client}};
    EXPECT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the pong did not replay the pending re-request: " << routing_info->to_string();
    EXPECT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
}

TEST_F(test_pending_offers_and_requests, offer_with_other_minor_from_other_app_is_rejected) {
    /**
     * Another app offering the same service, instance and major with a different minor is a conflict:
     * the router rejects it at once (without postponing it).
     *
     * 0. router, provider (incumbent, offering S 1.0), provider_two (challenger) and consumer are started,
     *    S is available to the consumer
     * 1. provider_two offers S 1.5
     * 2. verify that the router sent no routing info for S to the consumer
     * 3. the provider goes away
     * 4. verify that the offer of provider_two was not parked: the consumer only gets the RIE_DELETE of the provider,
     *    as nothing is executed on the provider's removal
     * Note: the routing info is checked instead of the availability, as the consumer silently ignores a duplicate RIE_ADD for S.
     **/
    service_instance service_instance_minor_5{service_instance_};
    service_instance_minor_5.minor_ = 5;

    start_apps();

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)));
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();

    // 1.
    TEST_LOG << "[step] provider_two offers the same service with a different minor";
    provider_two_->offer(service_instance_minor_5);

    // 2.
    // Barrier: the router handles the commands of provider_two in order, so S2 becoming available means it processed the offer of S
    // before.
    consumer_->request_service(service_instance_two_);
    provider_two_->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the offer of provider_two disturbed S: " << routing_info->to_string();

    // 3.
    // Note: stop_client() destroys the app, so provider_ must not be used afterwards.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; })) << routing_info->to_string();

    // 4.
    // Barrier instead of a negative wait: had the router parked the offer of provider_two, it would have executed it right after the
    // removal of the provider, so before this unrelated stop offer reaches the consumer.
    provider_two_->stop_offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info))
            << "the rejected offer of provider_two was executed after the provider went away: " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, pending_offer_dropped_when_challenger_dies) {
    /**
     * A challenger dies while its offer waits for the incumbent's pong. The router must drop the pending offer:
     * it must neither block the next challenger nor hand S to the dead one once the incumbent dies.
     *
     * 0. provider offers S, provider_two offers S2, consumer sees both
     * 1. provider_two offers S with the same major and minor
     * 2. the router parks the offer as pending and pings the provider; the ping is held back
     * 3. provider_two dies (app::stop() sends no stop offer): S2 goes unavailable, so the router has cleaned it up
     * 4. provider_three offers S: must become the new pending offer, not be rejected because of provider_two
     * 5. the provider dies
     * 6. verify the consumer gets RIE_DELETE (provider) followed by RIE_ADD (provider_three), and nothing else
     **/
    start_apps();
    create_app(provider_name_three_);
    auto* provider_three = start_client(provider_name_three_);
    ASSERT_NE(provider_three, nullptr);
    ASSERT_TRUE(provider_three->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
    consumer_->request_service(service_instance_two_);
    provider_two_->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();
    auto const provider_three_client = provider_three->get_client_id();
    // Both are alive at once, so the ids differ: RIE_ADD(provider_three) in step 6 cannot be confused with one for the dead provider_two.
    ASSERT_NE(provider_two_client, provider_three_client);

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers the same service";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 3.
    TEST_LOG << "[step] stopping provider_two";
    stop_client(provider_name_two_);
    // the router drops a client's pending offers before reporting its services gone, so S2 unavailable = cleanup done.
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << consumer_->availability_record_;

    // 4.
    TEST_LOG << "[step] provider_three offers the same service";
    provider_three->offer(service_instance_);
    // commands of one client are handled in order, so S2 available = offer of S already parked as pending.
    provider_three->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;

    // 5.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 6.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_three_client}};
    EXPECT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the router did not hand S over to provider_three (dead provider_two: " << hex4(provider_two_client)
            << "): " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, pending_offer_dropped_when_challenger_stops_offering) {
    /**
     * A challenger that stops offering while pending must be dropped: it must not block the next challenger nor get S.
     *
     * 0. provider offers S, consumer sees S and requests S2
     * 1. provider_two offers S with the same major and minor
     * 2. the router parks the offer as pending and pings the provider; the ping is held back
     * 3. provider_two stops offering S
     * 4. provider_three offers S: must become the pending offer
     * 5. the provider dies
     * 6. verify the consumer gets RIE_DELETE (provider), RIE_ADD (provider_three) and nothing else
     **/
    start_apps();
    create_app(provider_name_three_);
    auto* provider_three = start_client(provider_name_three_);
    ASSERT_NE(provider_three, nullptr);
    ASSERT_TRUE(provider_three->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
    consumer_->request_service(service_instance_two_);
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();
    auto const provider_three_client = provider_three->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers the same service";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 3.
    TEST_LOG << "[step] provider_two stops offering the service";
    provider_two_->stop_offer(service_instance_);
    // commands of one client are handled in order, so S2 available = stop offer of S processed.
    provider_two_->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the withdrawal of provider_two disturbed S: " << routing_info->to_string();

    // 4.
    TEST_LOG << "[step] provider_three offers the same service";
    provider_three->offer(service_instance_);
    // commands of one client are handled in order and a request is answered at once, so S2 available = offer of S processed.
    provider_three->request_service(service_instance_two_);
    ASSERT_TRUE(provider_three->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << provider_three->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the offer of provider_three disturbed S: " << routing_info->to_string();

    // 5.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 6.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_three_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the router did not hand S over to provider_three (withdrawn provider_two: " << hex4(provider_two_client)
            << "): " << routing_info->to_string();
    // anything announced for S on the provider's removal arrives before this stop offer.
    provider_two_->stop_offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info)) << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, stop_offer_of_a_rejected_third_app_keeps_the_pending_offer) {
    /**
     * A stop offer of a client that is neither the provider nor the challenger must leave the pending offer alone.
     *
     * 0. provider offers S, consumer sees S and requests S2
     * 1. provider_two offers S with the same major and minor
     * 2. the router parks the offer as pending and pings the provider; the ping is held back
     * 3. provider_three offers S: rejected at once
     * 4. provider_three stops offering S
     * 5. the provider dies
     * 6. verify the consumer gets RIE_DELETE (provider), RIE_ADD (provider_two) and nothing else
     **/
    start_apps();
    create_app(provider_name_three_);
    auto* provider_three = start_client(provider_name_three_);
    ASSERT_NE(provider_three, nullptr);
    ASSERT_TRUE(provider_three->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
    consumer_->request_service(service_instance_two_);
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers the same service";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 3. + 4.
    TEST_LOG << "[step] provider_three offers and stops offering the same service";
    provider_three->offer(service_instance_);
    provider_three->stop_offer(service_instance_);
    // commands of one client are handled in order, so S2 available = stop offer of S processed.
    provider_three->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "provider_three disturbed S: " << routing_info->to_string();

    // 5.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 6.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_two_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the stop offer of provider_three dropped the pending offer of provider_two: " << routing_info->to_string();
    // Barrier instead of a negative wait: anything announced for S on the provider's removal arrives before this stop offer.
    provider_three->stop_offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info)) << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, pending_offer_executed_when_incumbent_stops_offering) {
    /**
     * The provider stops offering S while a challenger is pending: the router must hand S over at once, the late pong is a no-op.
     *
     * 0. provider offers S, consumer sees S
     * 1. provider_two offers S with the same major and minor
     * 2. the router parks the offer as pending and pings the provider; the ping is held back
     * 3. the provider stops offering S: the consumer gets RIE_DELETE (provider), RIE_ADD (provider_two)
     * 4. the ping is let through, the provider answers it
     * 5. verify the pong changed nothing
     * 6. provider_two stops offering S
     * 7. verify the consumer gets RIE_DELETE (provider_two)
     **/
    start_apps();

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers the same service";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 3.
    TEST_LOG << "[step] the provider stops offering the service";
    provider_->stop_offer(service_instance_);
    std::vector<routing_info_change> expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_two_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the router did not hand S over to provider_two: " << routing_info->to_string();

    // 4.
    TEST_LOG << "[step] letting the ping through";
    router_to_provider_gate_->block(false);
    ASSERT_TRUE(wait_for_command(provider_name_, routingmanager_name_, protocol::id_e::PONG_ID, socket_role::server,
                                 common::scaled_timeout(std::chrono::seconds(3))))
            << "the provider did not answer the ping";

    // 5.
    // commands of one client are handled in order, so S2 available = pong processed.
    consumer_->request_service(service_instance_two_);
    provider_->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info)) << "the pong disturbed the handover: " << routing_info->to_string();

    // 6. + 7.
    TEST_LOG << "[step] provider_two stops offering the service";
    provider_two_->stop_offer(service_instance_);
    expected_routing_info.push_back({protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_two_client});
    EXPECT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "S is not offered by provider_two: " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, stop_offer_resolves_only_the_pending_offer_of_the_stopped_service) {
    /**
     * A challenger with pending offers on two services withdraws one of them: only that pending offer must go.
     *
     * 0. provider offers S and S2, consumer sees both
     * 1. provider_two offers S and S2 with the same major and minor
     * 2. the router parks both offers as pending and pings the provider; the ping is held back
     * 3. provider_two stops offering S
     * 4. the provider dies
     * 5. verify the consumer gets RIE_DELETE (provider) for S and nothing else, RIE_DELETE (provider), RIE_ADD (provider_two) for S2
     **/
    start_apps();
    provider_->offer(service_instance_two_);

    // 0.
    consumer_->request_service(service_instance_);
    consumer_->request_service(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    ASSERT_TRUE(consumer_->availability_record_.wait_for_any(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
    auto const its_records = record_routing_info(consumer_name_, std::vector<service_instance>{service_instance_, service_instance_two_});
    auto const routing_info = its_records.at(service_instance_.service_);
    auto const routing_info_two = its_records.at(service_instance_two_.service_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers both services";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    provider_two_->offer(service_instance_);
    provider_two_->offer(service_instance_two_);
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the router did not ping the provider";

    // 3.
    TEST_LOG << "[step] provider_two stops offering S";
    provider_two_->stop_offer(service_instance_);
    // commands of one client are handled in order and a request is answered at once, so S2 available = stop offer of S processed.
    provider_two_->request_service(service_instance_two_);
    ASSERT_TRUE(provider_two_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << provider_two_->availability_record_;

    // 4.
    TEST_LOG << "[step] stopping the provider";
    stop_client(provider_name_);

    // 5.
    std::vector<routing_info_change> const expected_routing_info_two{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_two_client}};
    ASSERT_TRUE(routing_info_two->wait_for([&](auto const& _record) { return _record == expected_routing_info_two; }))
            << "the stop offer of S dropped the pending offer of S2: " << routing_info_two->to_string();
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; })) << routing_info->to_string();
    // anything announced for S on the provider's removal arrives before this stop offer.
    provider_two_->stop_offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info)) << "the withdrawn offer of S was executed: " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, pending_rerequest_and_pending_offer_resolved_when_incumbent_stops_offering) {
    /**
     * A re-request and a challenger's offer wait for the same pong when the provider stops offering S: the re-request is
     * dropped with the provider, the challenger gets S and the re-requesting consumer sees S available again from it.
     *
     * 0. provider offers S and S2, consumer uses S (which opens consumer -> provider)
     * 1. the consumer -> provider connection breaks: the consumer marks S unavailable and re-requests it from the router
     * 2. the router parks the re-request as pending and pings the provider; the ping is held back
     * 3. provider_two offers S with the same major and minor: parked as pending on the same ping
     * 4. the provider stops offering S
     * 5. verify the consumer gets RIE_DELETE (provider), RIE_ADD (provider_two) and sees S available, without a pong
     * 6. the ping is let through, the provider answers it; verify the pong changed nothing
     **/
    start_apps();
    provider_->offer(service_instance_two_);

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
    consumer_->send_request(request{
            .service_instance_ = service_instance_, .method_ = 0x0421, .message_type_ = vsomeip::message_type_e::MT_REQUEST_NO_RETURN});
    ASSERT_TRUE(await_connection(consumer_name_, provider_name_));
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();
    auto const provider_two_client = provider_two_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] breaking the consumer -> provider connection";
    router_to_provider_gate_->block_at(protocol::id_e::PING_ID);
    ASSERT_TRUE(disconnect(consumer_name_, boost::asio::error::connection_reset, provider_name_, std::nullopt));
    ASSERT_TRUE(router_to_provider_gate_->wait_for_blocked()) << "the re-request of the consumer did not make the router ping the provider";
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)))
            << consumer_->availability_record_;

    // 3.
    TEST_LOG << "[step] provider_two offers the same service";
    provider_two_->offer(service_instance_);
    // commands of one client are handled in order and a request is answered at once, so S2 available = offer of S processed.
    provider_two_->request_service(service_instance_two_);
    ASSERT_TRUE(provider_two_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << provider_two_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "the re-request or the offer disturbed S: " << routing_info->to_string();

    // 4.
    TEST_LOG << "[step] the provider stops offering the service";
    provider_->stop_offer(service_instance_);

    // 5.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client},
            {protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE, provider_two_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the router did not hand S over to provider_two: " << routing_info->to_string();
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << "the re-requesting consumer did not get S from provider_two: " << consumer_->availability_record_;

    // 6.
    TEST_LOG << "[step] letting the ping through";
    router_to_provider_gate_->block(false);
    ASSERT_TRUE(wait_for_command(provider_name_, routingmanager_name_, protocol::id_e::PONG_ID, socket_role::server,
                                 common::scaled_timeout(std::chrono::seconds(3))))
            << "the provider did not answer the ping";
    // commands of one client are handled in order, so S2 unavailable = pong processed.
    provider_->stop_offer(service_instance_two_);
    ASSERT_TRUE(provider_two_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_two_)))
            << provider_two_->availability_record_;
    EXPECT_TRUE(routing_info->equals(expected_routing_info)) << "the pong disturbed the handover: " << routing_info->to_string();
}

TEST_F(test_pending_offers_and_requests, stop_offer_of_a_non_provider_leaves_the_service_untouched) {
    /**
     * A stop offer of a non-provider must not tear S down: only the provider's own stop offer does.
     *
     * 0. provider offers S 1.0, consumer sees S and requests S2
     * 1. provider_two offers S 1.5: rejected at once
     * 2. provider_two stops offering S 1.5
     * 3. the provider stops offering S
     * 4. verify the consumer gets RIE_DELETE (provider) and sees S unavailable
     **/
    service_instance service_instance_minor_5{service_instance_};
    service_instance_minor_5.minor_ = 5;

    start_apps();

    // 0.
    consumer_->request_service(service_instance_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_)))
            << consumer_->availability_record_;
    consumer_->request_service(service_instance_two_);
    auto const routing_info = record_routing_info(consumer_name_, service_instance_);
    auto const provider_client = provider_->get_client_id();

    // 1. + 2.
    TEST_LOG << "[step] provider_two offers and stops offering the same service with a different minor";
    provider_two_->offer(service_instance_minor_5);
    provider_two_->stop_offer(service_instance_minor_5);
    // commands of one client are handled in order, so S2 available = stop offer of S processed.
    provider_two_->offer(service_instance_two_);
    ASSERT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::available(service_instance_two_)))
            << consumer_->availability_record_;
    EXPECT_TRUE(routing_info->equals({})) << "provider_two disturbed S: " << routing_info->to_string();

    // 3.
    TEST_LOG << "[step] the provider stops offering the service";
    provider_->stop_offer(service_instance_);

    // 4.
    std::vector<routing_info_change> const expected_routing_info{
            {protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE, provider_client}};
    ASSERT_TRUE(routing_info->wait_for([&](auto const& _record) { return _record == expected_routing_info; }))
            << "the stop offer of provider_two tore down the service of the provider: " << routing_info->to_string();
    EXPECT_TRUE(consumer_->availability_record_.wait_for_last(service_availability::unavailable(service_instance_)))
            << consumer_->availability_record_;
}

}

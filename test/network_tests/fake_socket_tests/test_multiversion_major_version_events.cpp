// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "helpers/app.hpp"
#include "helpers/attribute_recorder.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/ecu_config.hpp"
#include "helpers/ecu_setup.hpp"
#include "helpers/message_checker.hpp"
#include "helpers/service_state.hpp"
#include "helpers/someip_gate.hpp"

#include "../../../implementation/service_discovery/include/eventgroupentry_impl.hpp"
#include "../../../implementation/service_discovery/include/message_impl.hpp"
#include "../../../implementation/service_discovery/include/option_impl.hpp"

#include "sample_configurations.hpp"

#include <vsomeip/enumeration_types.hpp>
#include <vsomeip/vsomeip.hpp>

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vsomeip_v3::testing {

// One ECU offers two majors of the same (service, instance), each from its own application and each
// configured as a service of its own, with four fields:
// - the field of eventgroup 1 is unreliable for both majors, but only v1 delivers that eventgroup by multicast;
// - the field of eventgroup 2 is configured unreliable for v1 and reliable for v2;
// - the fields of eventgroups 3 and 4 are unreliable for both majors.
// The consumer of each major sits on a second ECU, which debounces the field of eventgroup 3 for every major and the
// field of eventgroup 2 only for v1.
// The field of eventgroup 4 is debounced by application instead: the consumer of v2 debounces it for every major,
// except that its entry of its own for v2 forwards every update.
struct test_multiversion_major_version_events : public base_fake_socket_fixture {
    static constexpr vsomeip::service_t service_{0x1000};
    static constexpr vsomeip::instance_t instance_{0x1};

    static constexpr vsomeip::event_t multicast_field_{0x8001};
    static constexpr vsomeip::eventgroup_t multicast_eventgroup_{0x0001};
    static constexpr vsomeip::event_t transport_field_{0x8002};
    static constexpr vsomeip::eventgroup_t transport_eventgroup_{0x0002};
    static constexpr vsomeip::event_t debounced_field_{0x8003};
    static constexpr vsomeip::eventgroup_t debounced_eventgroup_{0x0003};
    static constexpr vsomeip::event_t application_debounced_field_{0x8004};
    static constexpr vsomeip::eventgroup_t application_debounced_eventgroup_{0x0004};

    static constexpr char const* multicast_address_{"239.0.0.1"};
    static constexpr vsomeip::port_t multicast_port_{30600};

    // Longer than any wait of the tests: after its first notification, a debounced field forwards nothing more
    static constexpr std::chrono::milliseconds debounce_interval_{10000};

    // _reliability is the one of the field of eventgroup 2
    static interface make_interface_for_major(vsomeip::major_version_t _major, vsomeip::reliability_type_e _reliability) {
        return interface{service_instance{.service_ = service_, .instance_ = instance_, .major_ = _major, .minor_ = 0x0},
                         {},
                         {event_spec{multicast_field_, {multicast_eventgroup_}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                          event_spec{transport_field_, {transport_eventgroup_}, _reliability},
                          event_spec{debounced_field_, {debounced_eventgroup_}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                          event_spec{application_debounced_field_,
                                     {application_debounced_eventgroup_},
                                     vsomeip::reliability_type_e::RT_UNRELIABLE}}};
    }

    // Everything a test needs to know about one major: its first port, who offers it and who consumes it.
    struct major_setup {
        interface interface_;
        vsomeip::port_t port_;
        std::string provider_name_;
        std::string client_name_;
        // Records the subscriptions to the field of eventgroup 2 that reach the provider.
        attribute_recorder<bool> subscribed_{};
        app* provider_{nullptr};
        app* client_{nullptr};

        vsomeip::major_version_t major() const { return interface_.instance_.major_; }
        event_ids multicast_field() const { return {interface_.instance_, interface_.fields_[0]}; }
        event_ids transport_field() const { return {interface_.instance_, interface_.fields_[1]}; }
        event_ids debounced_field() const { return {interface_.instance_, interface_.fields_[2]}; }
        event_ids application_debounced_field() const { return {interface_.instance_, interface_.fields_[3]}; }
        // Notifications carry the major, so a mix-up between the majors shows in the records.
        std::vector<unsigned char> payload() const { return {major()}; }
    };

    std::array<major_setup*, 2> majors() { return {&v1_, &v2_}; }

    void start_apps() {
        for (auto* its_major : majors()) {
            provider_ecu_.add_app(its_major->provider_name_);
        }

        provider_ecu_.prepare();
        consumer_ecu_.prepare();

        provider_ecu_.start_apps();
        consumer_ecu_.start_apps();

        for (auto* its_major : majors()) {
            its_major->provider_ = provider_ecu_.apps_[its_major->provider_name_];
            its_major->client_ = consumer_ecu_.apps_[its_major->client_name_];
            for (auto* its_app : {its_major->provider_, its_major->client_}) {
                ASSERT_TRUE(its_app->app_state_record_.wait_for_last(vsomeip::state_type_e::ST_REGISTERED));
            }
        }
    }

    void offer(std::initializer_list<major_setup*> _majors) {
        for (auto* its_major : _majors) {
            its_major->provider_->register_group_subscription_handler(
                    its_major->transport_field(), [its_major](client_t, uid_t, gid_t, std::string const&, bool _is_subscribed) {
                        its_major->subscribed_.record(_is_subscribed);
                        return true;
                    });
            its_major->provider_->offer(its_major->interface_);
        }
    }

    void request_services(std::initializer_list<major_setup*> _majors) {
        for (auto* its_major : _majors) {
            its_major->client_->request_service(its_major->interface_.instance_);
        }
        for (auto* its_major : _majors) {
            ASSERT_TRUE(its_major->client_->availability_record_.wait_for_last(
                    service_availability::available(its_major->interface_.instance_)));
        }
    }

    major_setup v1_{make_interface_for_major(0x1, vsomeip::reliability_type_e::RT_UNRELIABLE), 30511, "provider_v1", "client_v1"};
    major_setup v2_{make_interface_for_major(0x2, vsomeip::reliability_type_e::RT_RELIABLE), 30521, "provider_v2", "client_v2"};

    // add_interface() gives each entry its ports, starting at port_: v1 gets a UDP port, v2 a UDP and a TCP port.
    ecu_config provider_config() const {
        auto its_config = ecu_config{boardnet::ecu_one_config};
        for (auto const* its_major : {&v1_, &v2_}) {
            its_config.add_interface({its_major->interface_}, its_major->port_);
        }
        return its_config.with_major_version(v1_.interface_.instance_)
                .with_major_version(v2_.interface_.instance_)
                .with_eventgroup_multicast(v1_.interface_.instance_, multicast_eventgroup_, multicast_address_, multicast_port_);
    }

    // The entry of the field of eventgroup 3 names no major version, so both majors use it; the one of the field of
    // eventgroup 2 is for v1 only. The consumers are listed so that they can have debounce entries of their own.
    ecu_config consumer_config() const {
        auto its_config = ecu_config{boardnet::ecu_three_config};
        for (auto const* its_major : {&v1_, &v2_}) {
            its_config.apps_.push_back(application_config{its_major->client_name_, std::nullopt});
        }
        return its_config.with_debounce(v1_.interface_.instance_, debounced_field_, debounce_interval_, false)
                .with_debounce(v1_.interface_.instance_, transport_field_, debounce_interval_, true)
                .with_application_debounce(v2_.client_name_, v2_.interface_.instance_, application_debounced_field_, debounce_interval_,
                                           false)
                .with_application_debounce(v2_.client_name_, v2_.interface_.instance_, application_debounced_field_,
                                           std::chrono::milliseconds{0}, true);
    }

    ecu_setup provider_ecu_{"provider", provider_config(), *socket_manager_};
    ecu_setup consumer_ecu_{"consumer", consumer_config(), *socket_manager_};
};

// The field of eventgroup 2 is unreliable for v1 and reliable for v2: the subscription of each major is
// accepted with its own transport, and each notification reaches the client of its own major.
TEST_F(test_multiversion_major_version_events, each_major_uses_the_reliability_of_its_own_event_configuration) {
    start_apps();
    offer({&v1_, &v2_});
    request_services({&v1_, &v2_});

    for (auto* its_major : majors()) {
        its_major->client_->subscribe_field(its_major->transport_field());
    }
    for (auto* its_major : majors()) {
        ASSERT_TRUE(its_major->subscribed_.wait_for_any(true))
                << "the provider of major " << static_cast<int>(its_major->major()) << " never saw the subscription";
    }

    for (auto* its_major : majors()) {
        its_major->provider_->send_event(its_major->transport_field(), its_major->payload());
    }
    for (auto* its_major : majors()) {
        EXPECT_TRUE(its_major->client_->message_record_.wait_for_any(
                message_checker{std::nullopt, its_major->interface_.instance_, transport_field_, vsomeip::message_type_e::MT_NOTIFICATION,
                                its_major->payload()}))
                << its_major->client_->message_record_;
    }
}

// Only v1 delivers eventgroup 1 by multicast: the SubscribeAck of v1 carries a multicast option, the one of v2 does not.
TEST_F(test_multiversion_major_version_events, only_the_major_with_a_multicast_eventgroup_acknowledges_with_a_multicast_option) {
    struct captured_acks {
        std::mutex mutex_;
        std::map<vsomeip::major_version_t, bool> has_multicast_;
    };
    auto const its_captured = std::make_shared<captured_acks>();
    auto const its_complete = std::make_shared<attribute_recorder<bool>>();

    start_apps();

    auto const its_gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe({provider_ecu_.sd_endpoint(), provider_ecu_.router_name_}, udp_party::any(), its_gate->get_data_pipe()));
    its_gate->block_at(someip_gate::sd_predicate{[its_captured, its_complete](std::shared_ptr<sd::message_impl> const& _message) {
        std::scoped_lock its_lock{its_captured->mutex_};
        for (auto const& its_entry : _message->get_entries()) {
            auto const its_ack = std::dynamic_pointer_cast<sd::eventgroupentry_impl>(its_entry);
            // A SubscribeNack has the entry type of an ack, but no TTL.
            if (!its_ack || its_ack->get_type() != sd::entry_type_e::SUBSCRIBE_EVENTGROUP_ACK || its_ack->get_ttl() == 0
                || its_ack->get_service() != service_ || its_ack->get_eventgroup() != multicast_eventgroup_) {
                continue;
            }
            bool its_multicast(false);
            for (uint8_t its_run : {uint8_t{1}, uint8_t{2}}) {
                for (auto its_index : its_ack->get_options(its_run)) {
                    if (auto its_option = _message->get_option(its_index);
                        its_option && its_option->get_type() == sd::option_type_e::IP4_MULTICAST) {
                        its_multicast = true;
                    }
                }
            }
            its_captured->has_multicast_[its_ack->get_major_version()] = its_multicast;
        }
        if (its_captured->has_multicast_.size() == 2) {
            its_complete->record(true);
        }
        return false;
    }});

    offer({&v1_, &v2_});
    request_services({&v1_, &v2_});
    for (auto* its_major : majors()) {
        its_major->client_->subscribe_field(its_major->multicast_field());
    }

    ASSERT_TRUE(its_complete->wait_for_any(true)) << "not every major acknowledged its subscription";
    std::scoped_lock its_lock{its_captured->mutex_};
    EXPECT_TRUE(its_captured->has_multicast_[v1_.major()]) << "v1 delivers eventgroup 1 by multicast";
    EXPECT_FALSE(its_captured->has_multicast_[v2_.major()]) << "v2 does not deliver eventgroup 1 by multicast";
}

// Both majors use the debounce entry of the field of eventgroup 3, but each with an interval of its own: the notification
// of v1 does not hold back the one of v2.
TEST_F(test_multiversion_major_version_events, the_majors_of_a_debounce_entry_have_an_interval_each) {
    start_apps();
    offer({&v1_, &v2_});
    request_services({&v1_, &v2_});

    for (auto* its_major : majors()) {
        its_major->client_->subscribe_field(its_major->debounced_field());
    }
    for (auto* its_major : majors()) {
        ASSERT_TRUE(its_major->client_->subscription_record_.wait_for_last(
                event_subscription::successfully_subscribed_to(its_major->debounced_field())));
    }

    for (auto* its_major : majors()) {
        its_major->provider_->send_event(its_major->debounced_field(), its_major->payload());
        EXPECT_TRUE(its_major->client_->message_record_.wait_for_any(
                message_checker{std::nullopt, its_major->interface_.instance_, debounced_field_, vsomeip::message_type_e::MT_NOTIFICATION,
                                its_major->payload()}))
                << its_major->client_->message_record_;
    }
}

// Only v1 debounces the field of eventgroup 2, so v2 forwards every change of it.
TEST_F(test_multiversion_major_version_events, a_debounce_entry_of_one_major_does_not_apply_to_another) {
    start_apps();
    offer({&v2_});
    request_services({&v2_});

    v2_.client_->subscribe_field(v2_.transport_field());
    ASSERT_TRUE(v2_.subscribed_.wait_for_any(true)) << "the provider of v2 never saw the subscription";

    for (auto const& its_payload : {v2_.payload(), std::vector<unsigned char>{v2_.major(), 0x1}}) {
        v2_.provider_->send_event(v2_.transport_field(), its_payload);
        EXPECT_TRUE(v2_.client_->message_record_.wait_for_any(message_checker{std::nullopt, v2_.interface_.instance_, transport_field_,
                                                                              vsomeip::message_type_e::MT_NOTIFICATION, its_payload}))
                << v2_.client_->message_record_;
    }
}

// The consumer of v2 debounces the field of eventgroup 4 for every major, but has an entry of its own for v2 that forwards
// every update, so v2 forwards every change of it.
TEST_F(test_multiversion_major_version_events, an_application_debounce_entry_of_a_major_overrides_the_one_without_major) {
    start_apps();
    offer({&v2_});
    request_services({&v2_});

    v2_.client_->subscribe_field(v2_.application_debounced_field());
    ASSERT_TRUE(v2_.client_->subscription_record_.wait_for_last(
            event_subscription::successfully_subscribed_to(v2_.application_debounced_field())));

    for (auto const& its_payload : {v2_.payload(), std::vector<unsigned char>{v2_.major(), 0x1}}) {
        v2_.provider_->send_event(v2_.application_debounced_field(), its_payload);
        EXPECT_TRUE(v2_.client_->message_record_.wait_for_any(message_checker{std::nullopt, v2_.interface_.instance_,
                                                                              application_debounced_field_,
                                                                              vsomeip::message_type_e::MT_NOTIFICATION, its_payload}))
                << v2_.client_->message_record_;
    }
}
}

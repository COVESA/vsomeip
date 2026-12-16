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
#include "helpers/someip_message.hpp"

#include "../../../implementation/service_discovery/include/entry_impl.hpp"
#include "../../../implementation/service_discovery/include/ipv4_option_impl.hpp"
#include "../../../implementation/service_discovery/include/message_impl.hpp"

#include "sample_configurations.hpp"

#include "common/timeout_scale.hpp"

#include <vsomeip/enumeration_types.hpp>
#include <vsomeip/vsomeip.hpp>

#include <gtest/gtest.h>

#include <algorithm>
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

// One ECU offers three majors of the same (service, instance), each from its own application. v1 and
// v2 are configured as services of their own, with their own ports, v3 has no entry of its own and
// uses the entry without "major". The consumer of each major sits on a second ECU.
struct test_multiversion_major_version_ports : public base_fake_socket_fixture {
    static constexpr vsomeip::service_t service_{0x1000};
    static constexpr vsomeip::instance_t instance_{0x1};
    static constexpr vsomeip::method_t method_{0x1111};

    // Each transport has a field in its own eventgroup, so the service gets a UDP and a TCP port.
    static constexpr vsomeip::event_t udp_field_{0x8001};
    static constexpr vsomeip::event_t tcp_field_{0x8002};
    static constexpr vsomeip::eventgroup_t udp_eventgroup_{0x0001};
    static constexpr vsomeip::eventgroup_t tcp_eventgroup_{0x0002};

    // The ports of the entry without "major": first the UDP port, then the TCP port.
    static constexpr vsomeip::port_t default_unreliable_port_{30501};
    static constexpr vsomeip::port_t default_reliable_port_{30502};

    static interface make_interface_for_major(vsomeip::major_version_t _major) {
        return interface{service_instance{.service_ = service_, .instance_ = instance_, .major_ = _major, .minor_ = 0x0},
                         {},
                         {event_spec{udp_field_, {udp_eventgroup_}, vsomeip::reliability_type_e::RT_UNRELIABLE},
                          event_spec{tcp_field_, {tcp_eventgroup_}, vsomeip::reliability_type_e::RT_RELIABLE}}};
    }

    // Everything a test needs to know about one major: its ports, who offers it and who consumes it.
    struct major_setup {
        interface interface_;
        vsomeip::port_t unreliable_port_;
        vsomeip::port_t reliable_port_;
        std::string provider_name_;
        std::string client_name_;
        // Records the subscriptions to the UDP field that reach the provider.
        attribute_recorder<bool> subscribed_{};
        app* provider_{nullptr};
        app* client_{nullptr};

        vsomeip::major_version_t major() const { return interface_.instance_.major_; }
        event_ids udp_field() const { return {interface_.instance_, interface_.fields_[0]}; }
        request udp_request() const { return {interface_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, false, {}}; }
        request tcp_request() const { return {interface_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, true, {}}; }
        // Responses and notifications carry the major, so a mix-up between the majors shows in the records.
        std::vector<unsigned char> payload() const { return {major()}; }
    };

    std::array<major_setup*, 3> majors() { return {&v1_, &v2_, &v3_}; }

    void start_apps() {
        for (auto* its_major : majors()) {
            provider_ecu_.add_app(its_major->provider_name_);
            consumer_ecu_.add_app(its_major->client_name_);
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
            its_major->provider_->answer_request(its_major->udp_request(), [its_payload = its_major->payload()] { return its_payload; });
            its_major->provider_->register_group_subscription_handler(
                    its_major->udp_field(), [its_major](client_t, uid_t, gid_t, std::string const&, bool _is_subscribed) {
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

    boost::asio::ip::udp::endpoint provider_udp(vsomeip::port_t _port) const { return {provider_ecu_.address(), _port}; }

    // Matches a message of service_ on any client and session.
    static someip_record_message record_of(vsomeip::method_t _method, vsomeip::message_type_e _type,
                                           vsomeip::return_code_e _code = vsomeip::return_code_e::E_OK) {
        return {service_, _method, someip_record_message::ANY_CLIENT, someip_record_message::ANY_SESSION, _type, _code};
    }

    // A UDP request for the interface version of _major, as a remote client sends it.
    static std::vector<unsigned char> raw_request(major_setup const& _major, vsomeip::session_t _session) {
        return construct_someip_raw_message(static_cast<uint16_t>(service_), // service id
                                            static_cast<uint16_t>(method_), // method id
                                            static_cast<uint32_t>(0x00000008), // length: no payload
                                            static_cast<uint16_t>(0x3333), // client id
                                            static_cast<uint16_t>(_session), // session id
                                            static_cast<uint8_t>(0x01), // protocol version
                                            static_cast<uint8_t>(_major.major()), // interface version
                                            static_cast<uint8_t>(vsomeip::message_type_e::MT_REQUEST), // message type
                                            static_cast<uint8_t>(0x00) // return code
        );
    }

    major_setup v1_{make_interface_for_major(0x1), 30511, 30512, "provider_v1", "client_v1"};
    major_setup v2_{make_interface_for_major(0x2), 30521, 30522, "provider_v2", "client_v2"};
    major_setup v3_{make_interface_for_major(0x3), default_unreliable_port_, default_reliable_port_, "provider_v3", "client_v3"};

    // add_interface() gives each entry its ports, starting at the UDP port of the major. Only the
    // entries of v1 and v2 get a "major", so the entry of v3 is the one of all other majors.
    ecu_config provider_config() const {
        auto its_config = ecu_config{boardnet::ecu_one_config};
        for (auto const* its_major : {&v1_, &v2_, &v3_}) {
            its_config.add_interface({its_major->interface_}, its_major->unreliable_port_);
        }
        return its_config.with_major_version(v1_.interface_.instance_).with_major_version(v2_.interface_.instance_);
    }

    ecu_setup provider_ecu_{"provider", provider_config(), *socket_manager_};
    ecu_setup consumer_ecu_{"consumer", boardnet::ecu_three_config, *socket_manager_};
};

// The offer of each major carries the ports of that major; v3 is offered on the ports of the entry without "major".
TEST_F(test_multiversion_major_version_ports, each_major_is_offered_on_its_own_ports) {
    struct offered_ports {
        std::optional<vsomeip::port_t> unreliable_;
        std::optional<vsomeip::port_t> reliable_;
    };
    struct captured_offers {
        std::mutex mutex_;
        std::map<vsomeip::major_version_t, offered_ports> ports_;
    };
    auto const its_captured = std::make_shared<captured_offers>();
    auto const its_complete = std::make_shared<attribute_recorder<bool>>();

    start_apps();

    auto const its_gate = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe({provider_ecu_.sd_endpoint(), provider_ecu_.router_name_}, udp_party::any(), its_gate->get_data_pipe()));
    its_gate->block_at(someip_gate::sd_predicate{[its_captured, its_complete](std::shared_ptr<sd::message_impl> const& _message) {
        std::scoped_lock its_lock{its_captured->mutex_};
        for (auto const& its_entry : _message->get_entries()) {
            // A StopOffer has the entry type of an offer, but no TTL.
            if (its_entry->get_type() != sd::entry_type_e::OFFER_SERVICE || its_entry->get_ttl() == 0
                || its_entry->get_service() != service_) {
                continue;
            }
            auto& its_ports = its_captured->ports_[its_entry->get_major_version()];
            for (uint8_t its_run : {uint8_t{1}, uint8_t{2}}) {
                for (auto its_index : its_entry->get_options(its_run)) {
                    if (auto its_option = std::dynamic_pointer_cast<sd::ipv4_option_impl>(_message->get_option(its_index)); its_option) {
                        if (its_option->get_layer_four_protocol() == sd::layer_four_protocol_e::TCP) {
                            its_ports.reliable_ = its_option->get_port();
                        } else {
                            its_ports.unreliable_ = its_option->get_port();
                        }
                    }
                }
            }
        }
        if (its_captured->ports_.size() == 3
            && std::all_of(its_captured->ports_.begin(), its_captured->ports_.end(),
                           [](auto const& _offer) { return _offer.second.unreliable_ && _offer.second.reliable_; })) {
            its_complete->record(true);
        }
        return false;
    }});

    offer({&v1_, &v2_, &v3_});

    ASSERT_TRUE(its_complete->wait_for_any(true)) << "not every major was offered with a UDP and a TCP port";
    std::scoped_lock its_lock{its_captured->mutex_};
    for (auto* its_major : majors()) {
        auto const& its_ports = its_captured->ports_[its_major->major()];
        EXPECT_EQ(its_ports.unreliable_.value_or(0), its_major->unreliable_port_) << "major " << static_cast<int>(its_major->major());
        EXPECT_EQ(its_ports.reliable_.value_or(0), its_major->reliable_port_) << "major " << static_cast<int>(its_major->major());
    }
}

// A request to each major arrives on the UDP port of that major and is answered by its provider. Over
// TCP, each major has a connection of its own.
TEST_F(test_multiversion_major_version_ports, requests_to_each_major_go_through_its_own_ports) {
    start_apps();

    std::map<vsomeip::major_version_t, std::shared_ptr<someip_gate>> its_gates;
    for (auto* its_major : majors()) {
        auto const its_gate = someip_gate::create();
        ASSERT_TRUE(set_udp_data_pipe(udp_party::any(), {provider_udp(its_major->unreliable_port_), provider_ecu_.router_name_},
                                      its_gate->get_data_pipe()));
        its_gates[its_major->major()] = its_gate;
    }

    offer({&v1_, &v2_, &v3_});
    request_services({&v1_, &v2_, &v3_});

    for (auto* its_major : majors()) {
        its_major->client_->send_request(its_major->udp_request());
        EXPECT_TRUE(its_major->client_->wait_for_messages({its_major->payload()})) << its_major->client_->message_record_;
        auto& its_record = its_gates[its_major->major()]->someip_record_;
        EXPECT_TRUE(its_record.wait_for_any(record_of(method_, vsomeip::message_type_e::MT_REQUEST)))
                << "major " << static_cast<int>(its_major->major()) << ": " << its_record;

        its_major->client_->send_request(its_major->tcp_request());
        EXPECT_TRUE(its_major->client_->wait_for_messages({its_major->payload(), its_major->payload()}))
                << its_major->client_->message_record_;
    }
    EXPECT_EQ(connection_count(consumer_ecu_.router_name_, provider_ecu_.router_name_), 3u);
}

// The router matches a request to its instance by the major and the port it arrived on: a request for
// v2 arriving on the port of v1 is answered with an error, although v2 is offered on its own port.
TEST_F(test_multiversion_major_version_ports, a_request_for_v2_on_the_port_of_v1_is_answered_with_wrong_interface_version) {
    start_apps();
    offer({&v1_, &v2_});
    request_services({&v1_, &v2_});

    auto const its_from_v1_port = someip_gate::create();
    ASSERT_TRUE(set_udp_data_pipe({provider_udp(v1_.unreliable_port_), provider_ecu_.router_name_}, udp_party::any(),
                                  its_from_v1_port->get_data_pipe()));

    // Outside the client ports of the consumer, so the answers do not reach its endpoints.
    boost::asio::ip::udp::endpoint const its_source{consumer_ecu_.address(), 40000};

    auto its_request = raw_request(v2_, 0x0001);
    ASSERT_TRUE(inject_message_udp(its_source, provider_udp(v1_.unreliable_port_), its_request));
    EXPECT_TRUE(its_from_v1_port->someip_record_.wait_for_any(
            record_of(method_, vsomeip::message_type_e::MT_ERROR, vsomeip::return_code_e::E_WRONG_INTERFACE_VERSION)))
            << its_from_v1_port->someip_record_;

    // Control: the same request on the port of v2 reaches provider_v2.
    auto its_control = raw_request(v2_, 0x0002);
    ASSERT_TRUE(inject_message_udp(its_source, provider_udp(v2_.unreliable_port_), its_control));
    EXPECT_TRUE(v2_.provider_->message_record_.wait_for_any(
            message_checker{std::nullopt, v2_.interface_.instance_, method_, vsomeip::message_type_e::MT_REQUEST, std::nullopt}))
            << v2_.provider_->message_record_;
}

// A remote subscription is bound to the ports of its major, so a notification of each major leaves
// from the UDP port of that major.
TEST_F(test_multiversion_major_version_ports, a_notification_of_each_major_leaves_from_its_own_port) {
    start_apps();

    std::map<vsomeip::major_version_t, std::shared_ptr<someip_gate>> its_gates;
    for (auto* its_major : majors()) {
        auto const its_gate = someip_gate::create();
        ASSERT_TRUE(set_udp_data_pipe({provider_udp(its_major->unreliable_port_), provider_ecu_.router_name_}, udp_party::any(),
                                      its_gate->get_data_pipe()));
        its_gates[its_major->major()] = its_gate;
    }

    offer({&v1_, &v2_, &v3_});
    request_services({&v1_, &v2_, &v3_});
    for (auto* its_major : majors()) {
        its_major->client_->subscribe_field(its_major->udp_field());
    }
    for (auto* its_major : majors()) {
        ASSERT_TRUE(its_major->subscribed_.wait_for_any(true))
                << "the provider of major " << static_cast<int>(its_major->major()) << " never saw the subscription";
    }

    for (auto* its_major : majors()) {
        its_major->provider_->send_event(its_major->udp_field(), its_major->payload());
    }
    for (auto* its_major : majors()) {
        EXPECT_TRUE(its_major->client_->message_record_.wait_for_any(message_checker{
                std::nullopt, its_major->interface_.instance_, udp_field_, vsomeip::message_type_e::MT_NOTIFICATION, its_major->payload()}))
                << its_major->client_->message_record_;
        auto& its_record = its_gates[its_major->major()]->someip_record_;
        EXPECT_TRUE(its_record.wait_for_any(record_of(udp_field_, vsomeip::message_type_e::MT_NOTIFICATION)))
                << "major " << static_cast<int>(its_major->major()) << ": " << its_record;
    }
}

// Stopping v1 closes its ports only: its TCP connection drops, while v2 keeps its own. Offering v1
// again opens its ports again.
TEST_F(test_multiversion_major_version_ports, stopping_v1_drops_only_its_connection_and_offering_it_again_restores_it) {
    start_apps();
    offer({&v1_, &v2_});
    request_services({&v1_, &v2_});

    for (auto* its_major : {&v1_, &v2_}) {
        its_major->client_->send_request(its_major->tcp_request());
        ASSERT_TRUE(its_major->client_->wait_for_messages({its_major->payload()})) << its_major->client_->message_record_;
    }
    ASSERT_EQ(connection_count(consumer_ecu_.router_name_, provider_ecu_.router_name_), 2u);

    auto const its_drop = watch_connection_drop(consumer_ecu_.router_name_, provider_ecu_.router_name_);
    v1_.provider_->stop_offer(v1_.interface_.instance_);
    ASSERT_TRUE(v1_.client_->availability_record_.wait_for_last(service_availability::unavailable(v1_.interface_.instance_)));
    EXPECT_TRUE(its_drop.wait()) << "the TCP connection of v1 was not dropped";

    v2_.client_->send_request(v2_.tcp_request());
    EXPECT_TRUE(v2_.client_->wait_for_messages({v2_.payload(), v2_.payload()})) << v2_.client_->message_record_;
    EXPECT_EQ(connection_count(consumer_ecu_.router_name_, provider_ecu_.router_name_), 2u) << "v2 had to connect again";

    v1_.provider_->offer(v1_.interface_);
    ASSERT_TRUE(v1_.client_->availability_record_.wait_for_last(service_availability::available(v1_.interface_.instance_)));
    v1_.client_->send_request(v1_.tcp_request());
    EXPECT_TRUE(v1_.client_->wait_for_messages({v1_.payload(), v1_.payload()})) << v1_.client_->message_record_;
    EXPECT_EQ(connection_count(consumer_ecu_.router_name_, provider_ecu_.router_name_), 3u) << "v1 did not get a connection of its own";
}

// The ports of each major are bound on their own: while the UDP port of v2 cannot be bound, v2 is not
// offered, but v1 is. Once the port can be bound, offering v2 again makes it available.
TEST_F(test_multiversion_major_version_ports, a_failed_bind_of_the_port_of_v2_does_not_hold_back_v1) {
    start_apps();
    fail_on_udp_port_bind(v2_.unreliable_port_, true);

    offer({&v1_, &v2_});
    v1_.client_->request_service(v1_.interface_.instance_);
    v2_.client_->request_service(v2_.interface_.instance_);

    ASSERT_TRUE(v1_.client_->availability_record_.wait_for_last(service_availability::available(v1_.interface_.instance_)));
    v1_.client_->send_request(v1_.udp_request());
    EXPECT_TRUE(v1_.client_->wait_for_messages({v1_.payload()})) << v1_.client_->message_record_;
    EXPECT_FALSE(v2_.client_->availability_record_.wait_for_last(service_availability::available(v2_.interface_.instance_),
                                                                 common::scaled_timeout(std::chrono::seconds(1))))
            << "v2 was offered without its UDP port";

    fail_on_udp_port_bind(v2_.unreliable_port_, false);
    v2_.provider_->stop_offer(v2_.interface_.instance_);
    v2_.provider_->offer(v2_.interface_);

    ASSERT_TRUE(v2_.client_->availability_record_.wait_for_last(service_availability::available(v2_.interface_.instance_),
                                                                common::scaled_timeout(std::chrono::seconds(8))));
    v2_.client_->send_request(v2_.udp_request());
    EXPECT_TRUE(v2_.client_->wait_for_messages({v2_.payload()})) << v2_.client_->message_record_;
}
}

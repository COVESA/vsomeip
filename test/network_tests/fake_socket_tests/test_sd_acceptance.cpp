// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "sample_configurations.hpp"

#include "helpers/app.hpp"
#include "helpers/base_fake_socket_fixture.hpp"
#include "helpers/ecu_setup.hpp"
#include "helpers/message_checker.hpp"
#include "helpers/someip_gate.hpp"

#include "common/timeout_scale.hpp"

#include <vsomeip/vsomeip.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <map>
#include <string>
#include <tuple>

namespace vsomeip_v3::testing {

std::string const router_one_name_ = "router_one";
std::string const router_two_name_ = "router_two";

namespace {

/// Activation file paths of the SD acceptance rules, by (first, last, is_range, reliable).
using rules_t = std::map<std::tuple<port_t, port_t, bool, bool>, std::string>;

/// The SD acceptance rules `_router` reports for `_address`.
rules_t rules_of(app& _router, boost::asio::ip::address_v4 const& _address) {
    rules_t its_rules;
    for (auto const& [remote, paths] : _router.get_application()->get_sd_acceptance_required()) {
        if (remote.ip_.is_v4_ && remote.ip_.address_.v4_ == _address.to_bytes()) {
            its_rules[{remote.first_, remote.last_, remote.is_range_, remote.is_reliable_}] = paths;
        }
    }
    return its_rules;
}

/// The rules of one transport that cover `_ranges`.
rules_t rules_for(bool _reliable, std::string const& _paths, std::initializer_list<port_range> _ranges) {
    rules_t its_rules;
    for (auto const& range : _ranges) {
        its_rules[{range.first_, range.last_, range.first_ != range.last_, _reliable}] = _paths;
    }
    return its_rules;
}

rules_t secure_rules(bool _reliable, std::string const& _paths) {
    return rules_for(_reliable, _paths, {default_ports::secure_client, default_ports::secure_client_spare, default_ports::secure_server});
}

rules_t default_rules(bool _reliable, std::string const& _paths) {
    auto its_rules = rules_for(_reliable, _paths,
                               {default_ports::optional_client, default_ports::optional_client_spare, default_ports::optional_server});
    its_rules.merge(secure_rules(_reliable, _paths));
    return its_rules;
}

remote_info_t remote_of(boost::asio::ip::address_v4 const& _address, port_t _first, port_t _last, bool _reliable) {
    return {{.address_ = {_address.to_bytes()}, .is_v4_ = true}, _first, _last, true, _reliable};
}

/// Adds (`_enable`) or removes the default ranges of `_address`, as the IPsec plugin does. Adding also expires what was
/// established with `_address` on the default secure server ports.
void set_rule(app& _router, boost::asio::ip::address_v4 const& _address, bool _reliable, std::string const& _path, bool _enable) {
    _router.set_sd_acceptance_required(
            remote_of(_address, default_ports::secure_server.first_, default_ports::secure_server.last_, _reliable), _path, _enable);
}

/// Activates or deactivates the rules of `_address`, without changing them.
void set_rules_active(app& _router, boost::asio::ip::address_v4 const& _address, bool _enable) {
    _router.set_sd_acceptance_required(remote_of(_address, std::numeric_limits<port_t>::max(), 0, false), "", _enable);
}

bool reject_all(remote_info_t const&) {
    return false;
}
}

struct test_sd_acceptance : public base_fake_socket_fixture {

    // Acceptance rules for a single remote device: the optional (never-secure) ranges are dropped.
    // Only the default secure ranges remain subject to SD acceptance_required.
    acceptance_config secure_only_acceptance_for(boost::asio::ip::address const& _address) {
        acceptance_config rule;
        rule.address_ = _address;
        rule.unreliable_ = {acceptance_port_range{.ports_ = std::nullopt, .type_ = port_type::optional}};
        rule.reliable_ = {acceptance_port_range{.ports_ = std::nullopt, .type_ = port_type::optional}};
        return rule;
    }

    interface const secure_iface{0x3348, {event_spec{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}}, {}};

    ecu_config ecu_one_cfg_ = [this] {
        ecu_config cfg{boardnet::ecu_one_config};
        cfg.client_ports_ = client_port_config{.remote_ports_ = {default_ports::secure_server.first_, default_ports::secure_server.last_},
                                               .client_ports_ = {default_ports::secure_client.first_, default_ports::secure_client.last_}};
        cfg.add_secure_service(secure_iface.instance_);
        cfg.add_acceptance(secure_only_acceptance_for(boardnet::ecu_two_config.unicast_ip_));
        return cfg;
    }();

    ecu_config ecu_two_cfg_ = [this] {
        ecu_config cfg{boardnet::ecu_two_config};
        cfg.client_ports_ = client_port_config{.remote_ports_ = {default_ports::secure_server.first_, default_ports::secure_server.last_},
                                               .client_ports_ = {default_ports::secure_client.first_, default_ports::secure_client.last_}};
        cfg.add_secure_service(secure_iface.instance_);
        cfg.add_acceptance(secure_only_acceptance_for(boardnet::ecu_one_config.unicast_ip_));
        return cfg;
    }();

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_.add_interface({secure_iface}, default_ports::secure_server.first_), *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg_.add_interface({secure_iface}, default_ports::secure_server.first_), *socket_manager_};

    event_ids udp_event_{secure_iface.instance_, secure_iface.events_[0]};

    boost::asio::ip::address_v4 const ecu_two_address_ = boardnet::ecu_two_config.unicast_ip_.to_v4();

    std::shared_ptr<someip_gate> ecu_one_sd_send_gate_ = someip_gate::create();
    std::shared_ptr<someip_gate> ecu_two_sd_send_gate_ = someip_gate::create();

    void prepare_ecus_and_apps() {
        ecu_one_.prepare();
        ecu_two_.prepare();

        ASSERT_TRUE(
                set_udp_data_pipe({ecu_one_.sd_endpoint(), router_one_name_}, udp_party::any(), ecu_one_sd_send_gate_->get_data_pipe()));
        ASSERT_TRUE(
                set_udp_data_pipe({ecu_two_.sd_endpoint(), router_two_name_}, udp_party::any(), ecu_two_sd_send_gate_->get_data_pipe()));

        ecu_one_.start_apps();
        ecu_two_.start_apps();
    }

    /// Adds an "acceptances" entry for `_address` to ecu_one. Must be called before prepare_ecus_and_apps().
    void add_acceptance_to_ecu_one(boost::asio::ip::address_v4 const& _address, std::vector<acceptance_port_range> _unreliable) {
        acceptance_config its_rule;
        its_rule.address_ = _address;
        its_rule.activation_paths_ = {"/cfg"};
        its_rule.unreliable_ = std::move(_unreliable);
        ecu_one_.config().add_acceptance(its_rule);
    }
};

TEST_F(test_sd_acceptance, expire_offer) {
    // Enabling SD acceptance for a remote device must expire everything that was established with
    // that device on the port ranges its acceptance rules cover. Here the service is offered on a
    // secure port, so switching acceptance on for ecu_one must drop the client's availability.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* router_two = ecu_two_.router_;

    router_two->offer(secure_iface);
    router_one->request_service(secure_iface.instance_);
    router_one->subscribe_event({udp_event_});
    ASSERT_TRUE(router_one->availability_record_.wait_for_last(service_availability::available(secure_iface.instance_)));

    router_one->availability_record_.clear();
    remote_info_t enable_acceptance{{.address_ = {boardnet::ecu_two_config.unicast_ip_.to_v4().to_bytes()}, .is_v4_ = true},
                                    std::numeric_limits<port_t>::max(),
                                    0,
                                    true,
                                    false};
    // Enable SD acceptance for router_one on router_two. This will not cause expiration, will only enable ipsec rules for secure ports of
    // remote partner.
    router_one->register_sd_acceptance_handler([&](const remote_info_t& _remote) -> bool {
        if (_remote.ip_.is_v4_ && _remote.ip_.address_.v4_ == boardnet::ecu_two_config.unicast_ip_.to_v4().to_bytes()) {
            return false;
        }

        return true;
    });
    // Mimick ipsec plugin allow_offer.
    router_one->set_sd_acceptance_required(enable_acceptance, "", true);

    // Force scenario of an IKE SA toggle, forcing expiration of services and subscriptions.
    enable_acceptance.last_ = std::numeric_limits<port_t>::max();
    router_one->set_sd_acceptance_required(enable_acceptance);
    ASSERT_TRUE(router_one->availability_record_.wait_for_last(service_availability::unavailable(secure_iface.instance_)));
    ASSERT_FALSE(router_one->availability_record_.wait_for_last(service_availability::available(secure_iface.instance_),
                                                                common::scaled_timeout(std::chrono::milliseconds(500))));
}

TEST_F(test_sd_acceptance, expire_remote_subscription) {
    // Enabling SD acceptance for a remote device must expire everything that was established with
    // that device on the port ranges its acceptance rules cover. Here the service is subscribed on a
    // secure port, so switching acceptance on for ecu_two must drop the remote subscriptions and reject following ones.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* router_two = ecu_two_.router_;

    router_two->offer(secure_iface);
    router_one->request_service(secure_iface.instance_);
    router_one->subscribe_event({udp_event_});
    ASSERT_TRUE(router_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_event_)));

    router_one->subscription_record_.clear();
    ecu_two_sd_send_gate_->sd_record_.clear();
    remote_info_t enable_acceptance{{.address_ = {boardnet::ecu_one_config.unicast_ip_.to_v4().to_bytes()}, .is_v4_ = true},
                                    std::numeric_limits<port_t>::max(),
                                    0,
                                    true,
                                    false};
    // Enable SD acceptance for router_two on router_one. This will not cause expiration, will only enable ipsec rules for secure ports of
    // remote partner.
    router_two->register_sd_acceptance_handler([&](const remote_info_t& _remote) -> bool {
        if (_remote.ip_.is_v4_ && _remote.ip_.address_.v4_ == boardnet::ecu_one_config.unicast_ip_.to_v4().to_bytes()) {
            return false;
        }

        return true;
    });
    // Mimick ipsec plugin allow_offer.
    router_two->set_sd_acceptance_required(enable_acceptance, "", true);

    // Force scenario of an IKE SA toggle, forcing expiration of services and subscriptions.
    enable_acceptance.last_ = std::numeric_limits<port_t>::max();
    router_two->set_sd_acceptance_required(enable_acceptance);
    ASSERT_FALSE(router_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(udp_event_),
                                                               common::scaled_timeout(std::chrono::milliseconds(500))));
    ASSERT_TRUE(ecu_two_sd_send_gate_->sd_record_.wait_for_any({sd::entry_type_e::STOP_SUBSCRIBE_EVENTGROUP_ACK, 0}));
}

TEST_F(test_sd_acceptance, expiration_interleaved_with_offers) {
    
    GTEST_SKIP() << "Skipping, will be fixed in a future task";

    // An SD acceptance expiration racing with offer processing / re-subscription could leave the service
    // half-registered, so the next toggle would not expire it. Every toggle must expire and then recover.
    // Fast re-offers to interleave expirations with offer processing.
    ecu_two_.config().service_discovery_.cyclic_offer_delay_ = std::chrono::milliseconds(5);
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* router_two = ecu_two_.router_;

    router_two->offer(secure_iface);
    router_one->request_service(secure_iface.instance_);
    router_one->subscribe_event({udp_event_});
    ASSERT_TRUE(router_one->availability_record_.wait_for_last(service_availability::available(secure_iface.instance_)));

    remote_info_t enable_acceptance{{.address_ = {boardnet::ecu_two_config.unicast_ip_.to_v4().to_bytes()}, .is_v4_ = true},
                                    std::numeric_limits<port_t>::max(),
                                    0,
                                    true,
                                    false};
    // Accept everything: offers received after an expiration must re-establish the service.
    router_one->register_sd_acceptance_handler([](const remote_info_t&) -> bool { return true; });
    // Mimick ipsec plugin allow_offer.
    router_one->set_sd_acceptance_required(enable_acceptance, "", true);

    // IKE SA toggle, forcing expiration of services and subscriptions.
    remote_info_t toggle_acceptance{enable_acceptance};
    toggle_acceptance.last_ = std::numeric_limits<port_t>::max();

    for (int i = 0; i < 500; ++i) {
        router_one->availability_record_.clear();
        router_one->subscription_record_.clear();
        router_one->set_sd_acceptance_required(toggle_acceptance);
        // The next offer may re-establish the service right after the expiration, so only require that the
        // expiration was observed at all, and that the service and its subscription recover afterwards.
        ASSERT_TRUE(router_one->availability_record_.wait_for_any(service_availability::unavailable(secure_iface.instance_)))
                << "iteration " << i;
        ASSERT_TRUE(router_one->availability_record_.wait_for_last(service_availability::available(secure_iface.instance_)))
                << "iteration " << i;
        ASSERT_TRUE(router_one->subscription_record_.wait_for_last(event_subscription::successfully_subscribed_to(udp_event_)))
                << "iteration " << i;
    }
}

TEST_F(test_sd_acceptance, set_and_remove_rules_at_runtime) {
    // Rules set at runtime for a device without configured rules use the default port ranges, are reported by
    // get_sd_acceptance_required, and are gone once removed for every transport.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;

    // 10.0.0.1 is not configured, so it starts without rules
    auto const unknown_device = boost::asio::ip::make_address_v4("10.0.0.1");
    ASSERT_TRUE(rules_of(*router_one, unknown_device).empty());

    // Removing rules of a device without rules does nothing
    set_rule(*router_one, unknown_device, false, "/a", false);
    EXPECT_TRUE(rules_of(*router_one, unknown_device).empty());

    // Adding UDP rules creates the device, with the default ranges for UDP only
    set_rule(*router_one, unknown_device, false, "/a", true);
    EXPECT_EQ(rules_of(*router_one, unknown_device), default_rules(false, "/a"));

    // Adding TCP rules adds the default ranges for TCP. The paths belong to the device, so both transports report both
    set_rule(*router_one, unknown_device, true, "/b", true);
    auto its_expected = default_rules(false, "/a,/b");
    its_expected.merge(default_rules(true, "/a,/b"));
    EXPECT_EQ(rules_of(*router_one, unknown_device), its_expected);

    // Removing the UDP rules keeps the TCP ones, and all paths
    set_rule(*router_one, unknown_device, false, "/a", false);
    EXPECT_EQ(rules_of(*router_one, unknown_device), default_rules(true, "/a,/b"));

    // Removing the last transport removes the device, including its paths
    set_rule(*router_one, unknown_device, true, "/b", false);
    EXPECT_TRUE(rules_of(*router_one, unknown_device).empty());
}

TEST_F(test_sd_acceptance, removed_configured_rules_come_back_with_default_ranges) {
    // The configured rules of ecu_two only keep the default secure ranges. Once they are removed, adding them again
    // uses all default ranges, the optional ones included.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;

    // ecu_two is configured with the default secure ranges only, for both transports
    auto its_configured = secure_rules(false, "");
    its_configured.merge(secure_rules(true, ""));
    ASSERT_EQ(rules_of(*router_one, ecu_two_address_), its_configured);

    // Removing the UDP rules removes the default secure ranges. UDP has no ranges left, so it is dropped
    set_rule(*router_one, ecu_two_address_, false, "/a", false);
    EXPECT_EQ(rules_of(*router_one, ecu_two_address_), secure_rules(true, "/a"));

    // Adding UDP rules again uses all default ranges, as nothing is left of the configured ones
    set_rule(*router_one, ecu_two_address_, false, "/a", true);
    auto its_expected = default_rules(false, "/a");
    its_expected.merge(secure_rules(true, "/a"));
    EXPECT_EQ(rules_of(*router_one, ecu_two_address_), its_expected);
}

TEST_F(test_sd_acceptance, adding_rules_to_a_configured_transport_without_ranges_uses_the_default_ones) {
    // A configured transport whose ranges are all empty (here reversed) gets the default ranges when adding rules.

    // Reversed ranges are empty, so UDP of 10.0.0.3 is configured, but without any range
    auto const configured_device = boost::asio::ip::make_address_v4("10.0.0.3");
    add_acceptance_to_ecu_one(configured_device,
                              {acceptance_port_range{.ports_ = port_range{2, 1}, .type_ = port_type::secure},
                               acceptance_port_range{.ports_ = port_range{2, 1}, .type_ = port_type::optional}});
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;

    // Without ranges, nothing is reported
    ASSERT_TRUE(rules_of(*router_one, configured_device).empty());

    // Adding UDP rules fills the transport with the default ranges. The configured path "/cfg" shows that the configured
    // entry was used, instead of a new one being created
    set_rule(*router_one, configured_device, false, "/a", true);
    EXPECT_EQ(rules_of(*router_one, configured_device), default_rules(false, "/a,/cfg"));
}

struct test_sd_acceptance_shared_endpoint : public base_fake_socket_fixture {
    // Both services are offered on the same remote port, so router_one reaches them through one shared client endpoint.
    interface const first_iface{0x3348, {event_spec{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}}, {}};
    interface const second_iface{0x3349, {event_spec{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}}, {}};

    ecu_config ecu_one_cfg_ = make_ecu_config(boardnet::ecu_one_config, boardnet::ecu_two_config.unicast_ip_);
    ecu_config ecu_two_cfg_ = make_ecu_config(boardnet::ecu_two_config, boardnet::ecu_one_config.unicast_ip_);

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg_, *socket_manager_};

    event_ids first_event_{first_iface.instance_, first_iface.events_[0]};
    event_ids second_event_{second_iface.instance_, second_iface.events_[0]};

    std::shared_ptr<someip_gate> ecu_one_sd_send_gate_ = someip_gate::create();
    std::shared_ptr<someip_gate> ecu_two_sd_send_gate_ = someip_gate::create();

    ecu_config make_ecu_config(ecu_config _base, boost::asio::ip::address const& _remote) {
        _base.client_ports_ =
                client_port_config{.remote_ports_ = {default_ports::secure_server.first_, default_ports::secure_server.last_},
                                   .client_ports_ = {default_ports::secure_client.first_, default_ports::secure_client.last_}};
        _base.add_secure_service(first_iface.instance_);
        _base.add_secure_service(second_iface.instance_);
        // As in test_sd_acceptance: only the default secure ranges remain subject to SD acceptance_required.
        acceptance_config its_rule;
        its_rule.address_ = _remote;
        its_rule.unreliable_ = {acceptance_port_range{.ports_ = std::nullopt, .type_ = port_type::optional}};
        its_rule.reliable_ = {acceptance_port_range{.ports_ = std::nullopt, .type_ = port_type::optional}};
        _base.add_acceptance(its_rule);
        _base.add_interface({first_iface}, default_ports::secure_server.first_);
        _base.add_interface({second_iface}, default_ports::secure_server.first_);
        return _base;
    }

    /// Notifies the event from ecu_two until ecu_one receives it. A re-subscription may briefly be reported as
    /// acknowledged before the remote side holds it, as a SubscribeAck still in flight for the expired subscription
    /// can not be told apart from one for the new subscription. The remote side must hold it eventually though.
    [[nodiscard]] bool is_delivered(event_ids const& _event, std::vector<unsigned char> const& _payload) {
        message_checker const its_checker{std::nullopt, _event.si_, _event.event_id_, vsomeip::message_type_e::MT_NOTIFICATION, _payload};
        auto const its_deadline = std::chrono::steady_clock::now() + common::scaled_timeout(std::chrono::seconds(3));
        do {
            ecu_two_.router_->send_event(_event, _payload);
            if (ecu_one_.router_->message_record_.wait_for(its_checker, common::scaled_timeout(std::chrono::milliseconds(50)))) {
                return true;
            }
        } while (std::chrono::steady_clock::now() < its_deadline);
        return false;
    }

    void prepare_ecus_and_apps() {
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

TEST_F(test_sd_acceptance_shared_endpoint, expiration_keeps_remote_subscriptions_of_shared_endpoint) {
    // Two services behind the same remote port share one client endpoint. Every toggle expires both, and the fast
    // re-offers race with the cleanup of the expired subscriptions. The StopSubscribes of the expired port must never
    // stop a subscription that was already re-established, so the remote side has to keep delivering the events of
    // both services after every recovery -- the local subscription state alone would not show that.
    ecu_two_.config().service_discovery_.cyclic_offer_delay_ = std::chrono::milliseconds(5);
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;
    auto* router_two = ecu_two_.router_;

    router_two->offer(first_iface);
    router_two->offer(second_iface);
    router_one->request_service(first_iface.instance_);
    router_one->request_service(second_iface.instance_);
    router_one->subscribe_event({first_event_});
    router_one->subscribe_event({second_event_});
    ASSERT_TRUE(router_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(first_event_)));
    ASSERT_TRUE(router_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(second_event_)));

    remote_info_t enable_acceptance{{.address_ = {boardnet::ecu_two_config.unicast_ip_.to_v4().to_bytes()}, .is_v4_ = true},
                                    std::numeric_limits<port_t>::max(),
                                    0,
                                    true,
                                    false};
    router_one->register_sd_acceptance_handler([](const remote_info_t&) -> bool { return true; });
    // Mimick ipsec plugin allow_offer.
    router_one->set_sd_acceptance_required(enable_acceptance, "", true);

    // IKE SA toggle, forcing expiration of services and subscriptions.
    remote_info_t toggle_acceptance{enable_acceptance};
    toggle_acceptance.last_ = std::numeric_limits<port_t>::max();

    for (int i = 0; i < 250; ++i) {
        router_one->availability_record_.clear();
        router_one->subscription_record_.clear();
        router_one->message_record_.clear();
        router_one->set_sd_acceptance_required(toggle_acceptance);
        ASSERT_TRUE(router_one->availability_record_.wait_for_any(service_availability::unavailable(first_iface.instance_)))
                << "iteration " << i;
        ASSERT_TRUE(router_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(first_event_)))
                << "iteration " << i;
        ASSERT_TRUE(router_one->subscription_record_.wait_for_any(event_subscription::successfully_subscribed_to(second_event_)))
                << "iteration " << i;

        // The remote side must still hold both subscriptions.
        std::vector<unsigned char> const its_payload{static_cast<unsigned char>(i >> 8), static_cast<unsigned char>(i)};
        ASSERT_TRUE(is_delivered(first_event_, its_payload)) << "iteration " << i;
        ASSERT_TRUE(is_delivered(second_event_, its_payload)) << "iteration " << i;
    }
}

struct test_sd_acceptance_runtime_rules : public base_fake_socket_fixture {
    // ecu_one has neither acceptance rules nor secure services, so only the rules set at runtime apply. One service is
    // offered inside the default secure ranges, the other outside of every default range.
    interface const protected_iface{0x3350, {event_spec{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}}, {}};
    interface const unprotected_iface{0x3351, {event_spec{0x8010, {0x1}, vsomeip::reliability_type_e::RT_UNRELIABLE}}, {}};
    static constexpr port_t unprotected_port{40001};

    ecu_config ecu_one_cfg_{boardnet::ecu_one_config};
    ecu_config ecu_two_cfg_ = [this] {
        ecu_config cfg{boardnet::ecu_two_config};
        cfg.service_discovery_.cyclic_offer_delay_ = std::chrono::milliseconds(100);
        cfg.add_interface({protected_iface}, default_ports::secure_server.first_);
        cfg.add_interface({unprotected_iface}, unprotected_port);
        return cfg;
    }();

    ecu_setup ecu_one_{"ecu_one", ecu_one_cfg_, *socket_manager_};
    ecu_setup ecu_two_{"ecu_two", ecu_two_cfg_, *socket_manager_};

    boost::asio::ip::address_v4 const ecu_two_address_ = boardnet::ecu_two_config.unicast_ip_.to_v4();

    /// Starts both ecus. ecu_one rejects everything that requires SD acceptance.
    void prepare_ecus_and_apps() {
        ecu_one_.prepare();
        ecu_two_.prepare();

        ecu_one_.start_apps();
        ecu_two_.start_apps();

        ecu_one_.router_->register_sd_acceptance_handler(reject_all);
    }

    void offer_and_request() {
        ecu_two_.router_->offer(protected_iface);
        ecu_two_.router_->offer(unprotected_iface);
        ecu_one_.router_->request_service(protected_iface.instance_);
        ecu_one_.router_->request_service(unprotected_iface.instance_);
    }

    /// Whether ecu_one reports `_iface` as available within the given time.
    [[nodiscard]] bool becomes_available(interface const& _iface,
                                         std::chrono::milliseconds _timeout = common::scaled_timeout(std::chrono::seconds(3))) {
        return ecu_one_.router_->availability_record_.wait_for_any(service_availability::available(_iface.instance_), _timeout);
    }
};

TEST_F(test_sd_acceptance_runtime_rules, active_device_without_rules_protects_every_port) {
    // An active device without any rules protects every port, so neither offer is accepted until it is deactivated.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;

    // Activate ecu_two, which has no rules
    set_rules_active(*router_one, ecu_two_address_, true);

    // Both offers are rejected, even the one outside of every default range
    offer_and_request();
    ASSERT_FALSE(becomes_available(protected_iface, common::scaled_timeout(std::chrono::milliseconds(500))));
    ASSERT_FALSE(becomes_available(unprotected_iface, common::scaled_timeout(std::chrono::milliseconds(500))));

    // Deactivate ecu_two: the rejection is no longer enforced, so the next offers are accepted
    set_rules_active(*router_one, ecu_two_address_, false);
    ASSERT_TRUE(becomes_available(protected_iface));
    ASSERT_TRUE(becomes_available(unprotected_iface));
}

TEST_F(test_sd_acceptance_runtime_rules, transport_without_rules_protects_every_port) {
    // With rules only for TCP, every UDP port is protected. Once UDP has rules as well, only its ports in the default
    // ranges are.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;

    // Adding TCP rules activates ecu_two, but leaves UDP without rules
    set_rule(*router_one, ecu_two_address_, true, "/a", true);

    // Both services are offered over UDP, so both offers are rejected, even the one outside of every default range
    offer_and_request();
    ASSERT_FALSE(becomes_available(protected_iface, common::scaled_timeout(std::chrono::milliseconds(500))));
    ASSERT_FALSE(becomes_available(unprotected_iface, common::scaled_timeout(std::chrono::milliseconds(500))));

    // With UDP rules, the offer outside of the default ranges is no longer protected, the one inside still is
    set_rule(*router_one, ecu_two_address_, false, "/a", true);
    ASSERT_TRUE(becomes_available(unprotected_iface));
    ASSERT_FALSE(becomes_available(protected_iface, common::scaled_timeout(std::chrono::milliseconds(500))));
}

TEST_F(test_sd_acceptance_runtime_rules, removing_the_last_transport_deactivates_the_device) {
    // Removing the last rules of a device also deactivates it. Adding them again activates it, and expires the offers
    // in the given range only.
    prepare_ecus_and_apps();

    auto* router_one = ecu_one_.router_;

    // With UDP rules only, the offer inside the default ranges is rejected, the one outside of them accepted
    set_rule(*router_one, ecu_two_address_, false, "/a", true);
    offer_and_request();
    ASSERT_TRUE(becomes_available(unprotected_iface));
    ASSERT_FALSE(becomes_available(protected_iface, common::scaled_timeout(std::chrono::milliseconds(500))));

    // Removing the UDP rules leaves ecu_two without rules, which also deactivates it, so the next offer is accepted
    set_rule(*router_one, ecu_two_address_, false, "/a", false);
    ASSERT_TRUE(becomes_available(protected_iface));

    // Adding the UDP rules again activates ecu_two, and expires the offers in the given range, the default secure server
    // range. The protected service becomes unavailable, and stays so, as the following offers are rejected
    router_one->availability_record_.clear();
    set_rule(*router_one, ecu_two_address_, false, "/c", true);
    ASSERT_TRUE(router_one->availability_record_.wait_for_any(service_availability::unavailable(protected_iface.instance_)));
    ASSERT_FALSE(becomes_available(protected_iface, common::scaled_timeout(std::chrono::milliseconds(500))));
    // The unprotected service is outside of that range, so it was not expired
    EXPECT_FALSE(router_one->availability_record_.wait_for_any(service_availability::unavailable(unprotected_iface.instance_),
                                                               std::chrono::milliseconds(0)));
}
}

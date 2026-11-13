// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include "service_state.hpp"

#include "../../../../implementation/service_discovery/include/defines.hpp" // for VSOMEIP_SD_DEFAULT_*

#include <boost/asio/ip/address.hpp>
#include <sys/types.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <variant>
#include <optional>
#include <vector>

namespace vsomeip_v3::testing {
struct debounce_config {
    service_instance si_;
    bool has_major_{false};
    vsomeip::event_t event_id_{};
    std::chrono::milliseconds interval_{};
};
struct application_config {
    std::string name_;
    std::optional<client_t> id_;
    std::optional<size_t> threads_ = std::nullopt;
    // The application's own "debounce" entries
    std::vector<debounce_config> debounces_{};
};
struct event_config {
    vsomeip::event_t event_id_{};
    bool is_field_{false};
    bool is_reliable_{false};
};
struct eventgroup_multicast_config {
    std::string address_;
    port_t port_{};
    uint8_t threshold_{};
};
struct eventgroup_config {
    vsomeip::eventgroup_t eventgroup_id_{};
    std::vector<vsomeip::event_t> event_ids_;
    std::optional<eventgroup_multicast_config> multicast_;
};
struct reliable_port_config {
    port_t port_{};
    bool enable_magic_cookies_{false};
};
struct service_config {
    service_instance si_;
    bool has_major_{false};
    std::optional<port_t> unreliable_port_;
    std::optional<reliable_port_config> reliable_port_;
    std::vector<event_config> events_;
    std::vector<eventgroup_config> event_groups_;
    std::optional<someip_tp> tp_;
};

struct local_tcp_config {
    std::string router_name_;
    boost::asio::ip::address host_;
    boost::asio::ip::address guest_;
};

struct port_range {
    port_t first_{};
    port_t last_{};
};

struct client_port_config {
    port_range remote_ports_;
    port_range client_ports_;
};

/// The port ranges vsomeip falls back to when an "acceptances" entry does not list any range.
namespace default_ports {
inline constexpr port_range optional_client{30491, 30499};
inline constexpr port_range optional_client_spare{30898, 30998};
inline constexpr port_range optional_server{30501, 30599};
inline constexpr port_range secure_client{32491, 32499};
inline constexpr port_range secure_client_spare{32898, 32998};
inline constexpr port_range secure_server{32501, 32599};
}

/// Classification of a port range inside an "acceptances" entry. Secure services may only be
/// offered on a `secure` port; `optional` ports are the ones that may carry unprotected traffic.
enum class port_type { optional, secure };

struct acceptance_port_range {
    std::optional<port_range> ports_;
    port_type type_{port_type::optional};
};

/// One entry of the "acceptances" array, i.e. the SD acceptance rules for a single remote device.
struct acceptance_config {
    boost::asio::ip::address address_;
    std::vector<std::string> activation_paths_;
    std::vector<acceptance_port_range> unreliable_;
    std::vector<acceptance_port_range> reliable_;
};

struct service_discovery_config {
    uint32_t initial_delay_min_{VSOMEIP_SD_DEFAULT_INITIAL_DELAY_MIN};
    uint32_t initial_delay_max_{VSOMEIP_SD_DEFAULT_INITIAL_DELAY_MAX};
    // VSOMEIP_SD_DEFAULT_TTL is DEFAULT_TTL (0xFFFFFF, "forever") -- not a usable default for a
    // finite offer TTL, so this keeps its own explicit value instead of that macro.
    uint32_t ttl_{3};
    uint32_t repetitions_max_{VSOMEIP_SD_DEFAULT_REPETITIONS_MAX};
    // Unset -> omitted from the JSON, so vsomeip's own VSOMEIP_SD_DEFAULT_REPETITIONS_BASE_DELAY
    // applies; only set this when a test actually depends on the repetition-phase cadence.
    std::optional<uint32_t> repetitions_base_delay_;
    // Unset -> omitted from the JSON, so vsomeip's own VSOMEIP_SD_DEFAULT_CYCLIC_OFFER_DELAY (1000ms)
    // applies. It is also the cadence at which a peer renews its subscriptions to this ECU, so
    // shortening it lets a test work with a short subscription ttl. Set this to something large when
    // a test needs a FindService reply to reliably go out unicast rather than racing
    // send_uni_or_multicast_offerservice()'s main_phase_timer_ check
    // (last_offer_shorter_half_offer_delay_ago(), service_discovery_impl.cpp) into a multicast reply.
    // vsomeip's own config parsing/usage (configuration_impl.cpp, service_discovery_impl.cpp) treats
    // the raw JSON number as milliseconds with no other unit conversion -- matching that here.
    std::optional<std::chrono::milliseconds> cyclic_offer_delay_;
    // Unset -> omitted from the JSON, so VSOMEIP_SD_DEFAULT_DEBOUNCE_TIME (20ms) applies: the time the SD collects
    // offers and finds before sending them in one message.
    std::optional<std::chrono::milliseconds> debounce_time_;
    // Unset -> omitted from the JSON, so VSOMEIP_SD_OFFERS_WATCHDOG_TIME applies; zero disables the watchdog.
    std::optional<std::chrono::milliseconds> offers_watchdog_;
    // true -> the routing manager starts in RS_SUSPENDED ("initial_state" : "suspended").
    bool initial_state_suspended_{false};
};

struct security_credentials {
    uid_t uid_{};
    gid_t gid_{};
    /// Service instances this uid/gid may offer. An empty list means it may offer nothing --
    /// is_offer_allowed() only accepts what an allow-policy lists explicitly.
    std::vector<service_instance> offers_{};
    /// Service instances this uid/gid may request (all methods).
    std::vector<service_instance> requests_{};
};

/// Credential based security. Every entry of allowed_ becomes an allow-policy for that uid/gid
/// pair; with check_credentials_ set, any other local peer is refused instead of only logged
/// (audit mode). Credentials are only passed over UDS, so this has no effect on local TCP routing.
struct security_config {
    bool check_credentials_{true};
    std::vector<security_credentials> allowed_;
};
struct ecu_config {
    /// Construct an ecu_config from the list of interfaces to offer on the boardnet.
    /// offered:      interfaces this ECU offers on the boardnet (ports auto-assigned from base_port)
    /// base_port:    first port to assign; incremented per offered interface
    ecu_config() = default;
    ecu_config(std::vector<interface> offered, vsomeip::port_t base_port = 30501);

    ecu_config& add_interface(std::vector<interface> offered, vsomeip::port_t base_port = 30501);

    ecu_config& with_initial_delay(uint32_t min, uint32_t max);

    /// Sets service_discovery.debounce_time, the time offers and finds are collected before they are sent in one message.
    ecu_config& with_debounce_time(std::chrono::milliseconds _time);

    /// Sets service_discovery.offers_watchdog, the time an own offer has to come back after a resume.
    ecu_config& with_offers_watchdog(std::chrono::milliseconds _time);

    /// Lets the routing manager start suspended, until the first RS_RESUMED.
    ecu_config& with_initial_state_suspended();

    /// Delivers eventgroup @p _eventgroup of the offered @p _si via multicast.
    ecu_config& with_eventgroup_multicast(service_instance _si, vsomeip::eventgroup_t _eventgroup, std::string _address, port_t _port,
                                          uint8_t _threshold = 1);

    /// Configures the offered @p _si as a service of its own, used only for its major version.
    ecu_config& with_major_version(service_instance _si);

    /// Debounces the notifications of event @p _event of the remote @p _si that this ECU forwards to its applications: at
    /// most one per @p _interval, for every major version or, with @p _has_major, only for the one of @p _si. One call per
    /// service instance and major version.
    ecu_config& with_debounce(service_instance _si, vsomeip::event_t _event, std::chrono::milliseconds _interval, bool _has_major);

    /// Debounces the notifications of event @p _event of the remote @p _si that application @p _app receives: at most one
    /// per @p _interval, or every one with an @p _interval of zero, for every major version or, with @p _has_major, only
    /// for the one of @p _si. Lists @p _app in apps_ unless it is there already. One call per application, service
    /// instance and major version.
    ecu_config& with_application_debounce(std::string const& _app, service_instance _si, vsomeip::event_t _event,
                                          std::chrono::milliseconds _interval, bool _has_major);

    /// Adds an "acceptances" entry, i.e. the SD acceptance rules of one remote device.
    ecu_config& add_acceptance(acceptance_config rule);

    /// Marks a service instance as secure: offers of it are only accepted when they arrive from a
    /// secure port of a device that has acceptance rules configured.
    ecu_config& add_secure_service(service_instance si);

    /// Sets this ECU's own diagnosis address (and, optionally, mask), giving its auto-assigned
    /// client ids (via add_app()/apps_ without an explicit id) their own, non-overlapping range --
    /// needed whenever multiple ecu_setup's share one test process, since utility::get_client_id_base()
    /// is per-network but auto-assignment still starts from the same default range otherwise.
    ecu_config& with_diagnosis(vsomeip::diagnosis_t diagnosis, vsomeip::diagnosis_t mask = 0xFF00);

    std::vector<application_config> apps_;
    std::vector<service_config> services_;
    std::string network_;
    boost::asio::ip::address unicast_ip_{boost::asio::ip::make_address("127.0.0.1")};
    std::optional<std::variant<local_tcp_config, std::string>> routing_config_ = std::string("routingmanagerd"); // defaults to uds
    std::optional<client_port_config> client_ports_ = client_port_config{.remote_ports_ = {30501, 30599}, .client_ports_ = {30491, 30499}};
    std::vector<acceptance_config> acceptances_;
    std::vector<service_instance> secure_services_;
    std::vector<debounce_config> debounces_;
    bool sd_{true};
    service_discovery_config service_discovery_;
    bool uds_preferred_{false};
    /// No security node at all means the security implementation stays switched off.
    std::optional<security_config> security_;
    std::optional<vsomeip::diagnosis_t> diagnosis_;
    std::optional<vsomeip::diagnosis_t> diagnosis_mask_;
};

/// Serializes an ecu_config to a vsomeip-compatible JSON configuration string.
std::string to_json_string(const ecu_config& cfg);

/// Returns a copy of an existing ecu_config with additional boardnet interfaces appended.
inline ecu_config with_interfaces(ecu_config base, std::vector<interface> extra, vsomeip::port_t base_port = 30501) {
    base.add_interface(std::move(extra), base_port);
    return base;
}
}

// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include <boost/asio/ip/address.hpp>
#include <boost/icl/interval_set.hpp>

#include <vsomeip/defines.hpp>
#include <vsomeip/plugin.hpp>
#include <vsomeip/primitive_types.hpp>
#include <vsomeip/vsomeip_sec.h>

#include "trace.hpp"

#include "../../e2e_protection/include/e2exf/config.hpp"
#include "e2e.hpp"

#include "internal.hpp"

#include "../../runtime/include/routing_application.hpp"
#include "../../security/include/policy.hpp"

namespace vsomeip_v3 {

class policy_manager_impl;
class event;
struct debounce_filter_impl_t;

/// Port ranges that require SD acceptance for one transport.
struct sd_acceptance_ports_t {
    /// Semi-secure ("optional") port ranges.
    boost::icl::interval_set<uint16_t> optional_;

    /// Secure port ranges.
    boost::icl::interval_set<uint16_t> secure_;

    bool operator==(const sd_acceptance_ports_t&) const = default;
};

/// SD acceptance rule for one remote device.
struct sd_acceptance_rule_t {
    /// Paths to the files whose presence signals that IPsec is active.
    std::set<std::string> paths_;

    /// UDP port ranges, if any rule exists for that transport.
    std::optional<sd_acceptance_ports_t> unreliable_;

    /// TCP port ranges, if any rule exists for that transport.
    std::optional<sd_acceptance_ports_t> reliable_;

    /// The port ranges of the given transport.
    std::optional<sd_acceptance_ports_t>& ports(bool _reliable) { return _reliable ? reliable_ : unreliable_; }
    const std::optional<sd_acceptance_ports_t>& ports(bool _reliable) const { return _reliable ? reliable_ : unreliable_; }

    /// Whether no transport has a rule left.
    [[nodiscard]] bool empty() const { return !unreliable_ && !reliable_; }

    /// Whether both rules cover the same port ranges. Paths are ignored on purpose.
    [[nodiscard]] bool has_same_ports(const sd_acceptance_rule_t& _other) const {
        return unreliable_ == _other.unreliable_ && reliable_ == _other.reliable_;
    }
};

class configuration {
public:
    virtual ~configuration()
#ifndef ANDROID
            {}
#else
            ;
#endif

    virtual bool load(const std::string& _name) = 0;

    /**
     * @brief Load the optional (routing-manager exclusive) configuration.
     *
     * load() parses the mandatory configuration files only. Whether this
     * application is entitled to the full configuration is the caller's
     * decision - only the routing manager host is.
     */
    virtual void load_optional() = 0;

#ifndef VSOMEIP_DISABLE_SECURITY
    /**
     * @brief Lazy-load security policy for a given host
     *
     * Does nothing if the policy is already loaded or if `_client_host` is nonsense
     */
    virtual void lazy_load_security(const std::string& _client_host, policy_manager_impl& _pm) const = 0;

    /**
     * @brief Load security policies from the retained config elements into the given policy manager.
     *
     * Must be called by each application after it has created its own per-app policy_manager_impl.
     */
    virtual void load_security_policies(policy_manager_impl& _pm) const = 0;
#endif // !VSOMEIP_DISABLE_SECURITY

    virtual const std::string& get_network() const = 0;

    virtual const boost::asio::ip::address& get_unicast_address() const = 0;
    virtual const boost::asio::ip::address& get_netmask() const = 0;
    virtual const std::string& get_device() const = 0;
    virtual diagnosis_t get_diagnosis_address() const = 0;
    virtual diagnosis_t get_diagnosis_mask() const = 0;
    virtual bool is_v4() const = 0;
    virtual bool is_v6() const = 0;

    virtual bool has_console_log() const = 0;
    virtual bool has_file_log() const = 0;
    virtual bool has_dlt_log() const = 0;
    virtual const std::string& get_logfile() const = 0;
    virtual logger::level_e get_loglevel() const = 0;

    virtual const std::string& get_routing_host_name() const = 0;
    virtual const boost::asio::ip::address& get_routing_host_address() const = 0;
    virtual port_t get_routing_host_port() const = 0;

    virtual const boost::asio::ip::address& get_routing_guest_address() const = 0;
    virtual std::set<std::pair<port_t, port_t>> get_routing_guest_ports(uid_t _uid, gid_t _gid) const = 0;

    virtual bool is_local_routing() const = 0;
    virtual bool is_uds_preferred() const = 0;
    virtual routing_state_internal_e get_initial_routing_state() const = 0;

    virtual std::string get_unicast_address(service_t _service, instance_t _instance) const = 0;
    virtual uint16_t get_reliable_port(service_t _service, instance_t _instance, major_version_t _major) const = 0;
    virtual bool has_enabled_magic_cookies(const std::string& _address, uint16_t _port) const = 0;
    virtual uint16_t get_unreliable_port(service_t _service, instance_t _instance, major_version_t _major) const = 0;

    virtual void get_configured_timing_requests(service_t _service, const std::string& _ip_target, uint16_t _port_target, method_t _method,
                                                std::chrono::nanoseconds* _debounce_time,
                                                std::chrono::nanoseconds* _max_retention_time) const = 0;
    virtual void get_configured_timing_responses(service_t _service, const std::string& _ip_service, uint16_t _port_service,
                                                 method_t _method, std::chrono::nanoseconds* _debounce_time,
                                                 std::chrono::nanoseconds* _max_retention_time) const = 0;

    virtual bool is_someip(service_t _service, instance_t _instance) const = 0;

    virtual bool get_client_port(service_t _service, instance_t _instance, uint16_t _remote_port, bool _reliable,
                                 std::map<bool, std::set<uint16_t>>& _used_client_ports, uint16_t& _client_port) const = 0;

    virtual std::set<std::pair<service_t, instance_t>> get_remote_services() const = 0;

    virtual bool get_multicast(service_t _service, instance_t _instance, eventgroup_t _eventgroup, std::string& _address,
                               uint16_t& _port) const = 0;

    virtual uint8_t get_threshold(service_t _service, instance_t _instance, eventgroup_t _eventgroup) const = 0;

    virtual void get_event_update_properties(service_t _service, instance_t _instance, event_t _event, std::chrono::milliseconds& _cycle,
                                             bool& _change_resets_cycle, bool& _update_on_change_) const = 0;

    virtual client_t get_id(const std::string& _name) const = 0;
    virtual bool is_configured_client_id(client_t _id) const = 0;

    virtual size_t get_max_dispatchers(const std::string& _name) const = 0;
    virtual size_t get_max_dispatch_time(const std::string& _name) const = 0;
    virtual size_t get_io_thread_count(const std::string& _name) const = 0;
    virtual int get_io_thread_nice_level(const std::string& _name) const = 0;
    virtual size_t get_request_debounce_time(const std::string& _name) const = 0;
    virtual bool has_session_handling(const std::string& _name) const = 0;

    virtual uint32_t get_max_message_size_local() const = 0;
    virtual uint32_t get_max_message_size_reliable(const std::string& _address, uint16_t _port) const = 0;
    virtual uint32_t get_max_message_size_unreliable() const = 0;
    virtual uint32_t get_buffer_shrink_threshold() const = 0;

    virtual bool is_offered_remote(service_t _service, instance_t _instance) const = 0;

    virtual bool is_local_service(service_t _service, instance_t _instance) const = 0;

    virtual reliability_type_e get_event_reliability(service_t _service, instance_t _instance, event_t _event) const = 0;
    virtual reliability_type_e get_service_reliability(service_t _service, instance_t _instance) const = 0;

    // Service Discovery configuration
    virtual bool is_sd_enabled() const = 0;

    virtual const std::string& get_sd_multicast() const = 0;
    virtual uint16_t get_sd_port() const = 0;
    virtual const std::string& get_sd_protocol() const = 0;

    virtual uint32_t get_sd_initial_delay_min() const = 0;
    virtual uint32_t get_sd_initial_delay_max() const = 0;
    virtual int32_t get_sd_repetitions_base_delay() const = 0;
    virtual uint8_t get_sd_repetitions_max() const = 0;
    virtual ttl_t get_sd_ttl() const = 0;
    virtual int32_t get_sd_cyclic_offer_delay() const = 0;
    virtual uint8_t get_sd_find_initial_debounce_reps() const = 0;
    virtual uint32_t get_sd_find_initial_debounce_time() const = 0;
    virtual uint32_t get_sd_offer_debounce_time() const = 0;
    virtual uint32_t get_sd_find_debounce_time() const = 0;
    virtual bool get_sd_wait_route_netlink_notification() const = 0;
    /**
     * @brief Get the timeout of the service discovery watchdog for stop offers.
     *
     * @return timeout value.
     */
    virtual uint32_t get_sd_stop_offer_watchdog_time() const = 0;

    /**
     * @brief Get the timeout (in milliseconds) of the service discovery watchdog for offers.
     *
     * @return timeout value.
     */
    virtual uint32_t get_sd_offers_watchdog_time() const = 0;

    // Trace configuration
    virtual std::shared_ptr<cfg::trace> get_trace() const = 0;

    // File permissions
    virtual uint32_t get_permissions_uds() const = 0;

    virtual bool log_version() const = 0;
    virtual uint32_t get_version_log_interval(const std::string& _name, bool _is_host) const = 0;
    // Plugins
    virtual std::map<plugin_type_e, std::set<std::string>> get_plugins(const std::string& _name) const = 0;

    virtual std::map<std::string, std::string> get_additional_data(const std::string& _application_name,
                                                                   const std::string& _plugin_name) = 0;

    // E2E
    virtual std::map<e2exf::data_identifier_t, std::shared_ptr<cfg::e2e>> get_e2e_configuration() const = 0;
    virtual bool is_e2e_enabled() const = 0;

    virtual bool log_memory() const = 0;
    virtual uint32_t get_log_memory_interval() const = 0;

    virtual uint32_t get_status_log_interval(const std::string& _name, bool _is_host) const = 0;

    virtual uint32_t get_network_state_log_interval() const = 0;

    // TTL factor
    typedef uint32_t ttl_factor_t;
    typedef std::map<std::pair<service_t, instance_t>, ttl_factor_t> ttl_map_t;
    virtual ttl_map_t get_ttl_factor_offers() const = 0;
    virtual ttl_map_t get_ttl_factor_subscribes() const = 0;

    // Debouncing
    virtual std::shared_ptr<debounce_filter_impl_t> get_default_debounce(service_t _service, instance_t _instance,
                                                                         event_t _event) const = 0;
    virtual std::shared_ptr<debounce_filter_impl_t> get_debounce(const std::string& _name, service_t _service, instance_t _instance,
                                                                 event_t _event) const = 0;

    // Queue size limit endpoints
    typedef uint32_t endpoint_queue_limit_t;
    virtual endpoint_queue_limit_t get_endpoint_queue_limit(const std::string& _address, uint16_t _port) const = 0;
    virtual endpoint_queue_limit_t get_endpoint_queue_limit_local() const = 0;

    // Network options
    virtual uint32_t get_local_tcp_user_timeout() const = 0;
    virtual uint32_t get_local_tcp_keepidle() const = 0;
    virtual uint32_t get_local_tcp_keepintvl() const = 0;
    virtual uint32_t get_local_tcp_keepcnt() const = 0;
    virtual uint32_t get_external_tcp_user_timeout() const = 0;
    virtual uint32_t get_external_tcp_keepidle() const = 0;
    virtual uint32_t get_external_tcp_keepintvl() const = 0;
    virtual uint32_t get_external_tcp_keepcnt() const = 0;

    virtual uint32_t get_max_tcp_restart_aborts() const = 0;
    virtual uint32_t get_max_tcp_connect_time() const = 0;

    // Acceptance handling
    /// SD acceptance rules keyed by the address of the remote device.
    using sd_acceptance_rules_t = std::map<boost::asio::ip::address, sd_acceptance_rule_t>;
    /// The SD acceptance rules as configured. Service discovery owns the runtime state seeded from them.
    virtual const sd_acceptance_rules_t& get_sd_acceptance_rules() const = 0;

    virtual bool is_secure_service(service_t _service, instance_t _instance) const = 0;

    virtual int get_udp_receive_buffer_size() const = 0;

    virtual bool check_routing_credentials(client_t _client, const vsomeip_sec_client_t& _sec_client) const = 0;

    virtual bool check_suppress_events(service_t _service, instance_t _instance, event_t _event) const = 0;

    // SOME/IP-TP
    virtual bool is_tp_client(service_t _service, instance_t _instance, method_t _method) const = 0;
    virtual bool is_tp_service(service_t _service, instance_t _instance, method_t _method) const = 0;
    virtual void get_tp_configuration(service_t _service, instance_t _instance, method_t _method, bool _is_client,
                                      uint16_t& _max_segment_length, uint32_t& _separation_time) const = 0;

    virtual bool log_statistics() const = 0;
    virtual uint32_t get_statistics_interval() const = 0;
    virtual uint32_t get_statistics_min_freq() const = 0;
    virtual uint32_t get_statistics_max_messages() const = 0;

    virtual uint8_t get_max_remote_subscribers() const = 0;

    virtual partition_id_t get_partition_id(service_t _service, instance_t _instance) const = 0;

    // security
    virtual bool is_security_enabled() const = 0;
    virtual bool is_security_external() const = 0;
    virtual bool is_security_audit() const = 0;
    virtual bool is_remote_access_allowed() const = 0;
};

/// Inclusive port range.
struct port_range_t {
    /// Start of the port range.
    uint16_t start_{ANY_PORT};

    /// End (inclusive) of the port range.
    uint16_t end_{ANY_PORT};

    /// Creates a new `port_range_t`.
    port_range_t(const uint16_t _start, const uint16_t _end) : start_(_start), end_(_end) {
        // Fix swapped values.
        if (start_ > end_) {
            std::swap(start_, end_);
        }
    }

    /// Whether the given value is within this port range.
    [[nodiscard]] bool contains(const uint16_t _value) const { return _value >= start_ && _value <= end_; }

    /// Whether both ends of this range are set to `ANY_PORT`.
    [[nodiscard]] bool is_any() const { return start_ == ANY_PORT && end_ == ANY_PORT; }
};

/// Default optional (aka semi-secure) ports of an SD acceptance rule.
[[nodiscard]] inline boost::icl::interval_set<uint16_t> get_default_sd_acceptance_optional_ports() {
    boost::icl::interval_set<uint16_t> its_ports;
    its_ports.add(boost::icl::interval<uint16_t>::closed(30491, 30499)); // client
    its_ports.add(boost::icl::interval<uint16_t>::closed(30898, 30998)); // client spare
    its_ports.add(boost::icl::interval<uint16_t>::closed(30501, 30599)); // server
    return its_ports;
}

/// Default secure ports of an SD acceptance rule.
[[nodiscard]] inline boost::icl::interval_set<uint16_t> get_default_sd_acceptance_secure_ports() {
    boost::icl::interval_set<uint16_t> its_ports;
    its_ports.add(boost::icl::interval<uint16_t>::closed(32491, 32499)); // client
    its_ports.add(boost::icl::interval<uint16_t>::closed(32898, 32998)); // client spare
    its_ports.add(boost::icl::interval<uint16_t>::closed(32501, 32599)); // server
    return its_ports;
}

} // namespace vsomeip_v3

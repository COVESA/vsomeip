// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <map>
#include <memory>
#include <vector>
#include <optional>
#include <chrono>

#include <boost/asio/ip/address.hpp>
#include <boost/asio/io_context.hpp>

#include "../../endpoints/include/endpoint_manager_impl.hpp"
#include "../../routing/include/types.hpp"

#include <vsomeip/message.hpp>

namespace vsomeip_v3 {

class configuration;
class boardnet_endpoint;
class endpoint_definition;
class remote_subscription;

namespace sd {

/// Outcome of service_discovery_host::add_routing_info().
struct add_routing_info_result_t {
    /// The state of the offer, as evaluated against the routing info under the routing manager's lock.
    endpoint_manager_impl::remote_offer_state state_;
    /// Already established endpoints the caller must report via service_discovery::on_endpoint_connected().
    std::vector<std::shared_ptr<boardnet_endpoint>> connected_endpoints_;
};

class service_discovery_host {
public:
    virtual ~service_discovery_host() { }

    virtual boost::asio::io_context& get_io() = 0;

    virtual std::shared_ptr<boardnet_endpoint> create_service_discovery_endpoint(const std::string& _address, uint16_t _port,
                                                                                 bool _reliable) = 0;

    virtual versioned_services_t get_offered_services() const = 0;

    virtual std::shared_ptr<eventgroupinfo> find_eventgroup(service_t _service, instance_t _instance, major_version_t _major,
                                                            eventgroup_t _eventgroup) const = 0;

    virtual bool send_notification(client_t _client, std::shared_ptr<message> _message, bool _force) = 0;

    virtual bool send_via_sd(const std::shared_ptr<endpoint_definition>& _target, const byte_t* _data, uint32_t _size,
                             uint16_t _sd_port) = 0;

    /// Evaluates the offer against the current routing info and adds/updates it accordingly.
    virtual add_routing_info_result_t add_routing_info(service_t _service, instance_t _instance, major_version_t _major,
                                                       minor_version_t _minor, ttl_t _ttl,
                                                       const boost::asio::ip::address& _reliable_address, uint16_t _reliable_port,
                                                       const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port) = 0;

    /**
     * @param _reason the disconnect reason that triggered the removal, if any.
     * @param _drain true on an explicit StopOffer: client endpoints send their pending messages before closing.
     */
    virtual void del_routing_info(service_t _service, instance_t _instance, major_version_t _major, bool _has_reliable,
                                  bool _has_unreliable, bool _trigger_availability,
                                  std::optional<disconnect_reason_e> _reason = std::nullopt, bool _drain = false) = 0;

    /// @return false if the routing info is currently being modified and the check must be retried.
    virtual bool update_routing_info(std::chrono::milliseconds _elapsed) = 0;

    /// @return true if routing info for the remote service is currently known.
    virtual bool has_remote_routing_info(service_t _service, instance_t _instance, major_version_t _major) const = 0;

    /// @return the client endpoint the routing info of the remote service currently uses, without creating one.
    virtual std::shared_ptr<boardnet_endpoint> get_remote_client_endpoint(service_t _service, instance_t _instance, major_version_t _major,
                                                                          bool _reliable) const = 0;

    virtual void on_inbound_unsubscribe(std::shared_ptr<remote_subscription>& _subscription) = 0;

    virtual void on_ack_outbound_subscribe(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                           eventgroup_t _eventgroup) = 0;

    virtual void on_ack_outbound_subscribe_with_multicast(service_t _service, instance_t _instance, major_version_t _major,
                                                          const boost::asio::ip::address& _sender, const boost::asio::ip::address& _address,
                                                          uint16_t _port) = 0;

    virtual std::shared_ptr<boardnet_endpoint> find_or_create_remote_client(service_t _service, instance_t _instance,
                                                                            major_version_t _major, bool _reliable) = 0;

    virtual void expire_subscriptions(const boost::asio::ip::address& _address) = 0;
    virtual void expire_services(const boost::asio::ip::address& _address) = 0;

    virtual void on_inbound_subscribe(std::shared_ptr<remote_subscription>& _subscription) = 0;

    virtual std::chrono::steady_clock::time_point expire_subscriptions(bool _force) = 0;

    virtual std::shared_ptr<serviceinfo> get_offered_service(service_t _service, instance_t _instance, major_version_t _major) const = 0;
    virtual std::vector<std::shared_ptr<serviceinfo>> get_offered_service_instances(service_t _service) const = 0;

    virtual std::set<eventgroup_t> get_subscribed_eventgroups(service_t _service, instance_t _instance, major_version_t _major) = 0;
};

} // namespace sd
} // namespace vsomeip_v3

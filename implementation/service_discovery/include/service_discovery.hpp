// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <boost/asio/ip/address.hpp>

#include <vsomeip/primitive_types.hpp>
#include <vsomeip/enumeration_types.hpp>
#include <vsomeip/handler.hpp>
#include "../../configuration/include/configuration.hpp"
#include "../../routing/include/serviceinfo.hpp"
#include "../../endpoints/include/boardnet_endpoint.hpp"
#include "../include/service_discovery_host.hpp"

namespace vsomeip_v3 {

class eventgroupinfo;

namespace sd {

class service_discovery {
public:
    virtual ~service_discovery() { }

    virtual void init() = 0;
    /// Starts (or resumes) the service discovery. The given offers are collected before the
    /// initial wait phase is started, so that they are sent as soon as it ends.
    virtual void start(const versioned_services_t& _offers, bool _start_offer_watchdog) = 0;
    virtual void stop() = 0;
    virtual void suspend() = 0;
    /// Flushes pending SD messages (e.g. StopOffers) and stops the SD endpoint.
    /// It is restarted on the next start().
    virtual void suspend_endpoint() = 0;

    virtual void request_service(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor, ttl_t _ttl) = 0;
    virtual void release_service(service_t _service, instance_t _instance, major_version_t _major) = 0;

    virtual void subscribe(service_t _service, instance_t _instance, eventgroup_t _eventgroup, major_version_t _major, ttl_t _ttl,
                           client_t _client, const std::shared_ptr<eventgroupinfo>& _info) = 0;
    virtual void unsubscribe(service_t _service, instance_t _instance, major_version_t _major, eventgroup_t _eventgroup,
                             client_t _client) = 0;
    virtual void unsubscribe_all(service_t _service, instance_t _instance, major_version_t _major) = 0;
    /// Like unsubscribe_all(), for a service whose routing info expired
    virtual bool unsubscribe_all_if_expired(service_t _service, instance_t _instance, major_version_t _major,
                                            const std::shared_ptr<boardnet_endpoint>& _expired_reliable,
                                            const std::shared_ptr<boardnet_endpoint>& _expired_unreliable) = 0;
    virtual void unsubscribe_all_on_suspend() = 0;
    virtual void reset_request_sent_counter(service_t _service, instance_t _instance, major_version_t _major) = 0;

    virtual void on_message(const byte_t* _data, length_t _length, const boost::asio::ip::address& _sender, bool _is_multicast) = 0;

    virtual void sent_messages(const byte_t* _data, length_t _size,
                               const boost::asio::ip::address& _remote_address = boost::asio::ip::address()) = 0;

    virtual void on_endpoint_connected(service_t _service, instance_t _instance, major_version_t _major,
                                       const std::shared_ptr<boardnet_endpoint>& _endpoint) = 0;

    virtual void offer_service(const std::shared_ptr<serviceinfo>& _info) = 0;

    /**
     * @brief Stop offering the service described by `_info` and send a StopOffer if required
     *
     * Does *NOT* send a StopOffer if we are already `stop()`ed (aka suspended)
     */
    virtual void stop_offer_service(const std::shared_ptr<serviceinfo>& _info) = 0;
    virtual bool send_collected_stop_offers(const std::vector<std::shared_ptr<serviceinfo>>& _infos) = 0;

    /**
     * @brief Updates remote subscription state, invoked when local application accepts/rejects subscription
     *
     * Which of course, should lead to a SUB ACK/NACK
     */
    virtual void update_remote_subscription(const std::shared_ptr<remote_subscription>& _subscription) = 0;

    virtual void register_sd_acceptance_handler(const sd_acceptance_handler_t& _handler) = 0;
    virtual void register_reboot_notification_handler(const reboot_notification_handler_t& _handler) = 0;
    virtual void remove_remote_offer_type_by_ip(const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) = 0;

    /**
     * @brief Adds (`_enable`) or removes the default SD acceptance port ranges of `_address`
     *
     * Adding keeps the ranges configured for the transport, if any. `_path` is recorded as activation file path.
     */
    virtual void set_sd_acceptance_rule(const boost::asio::ip::address& _address, const std::string& _path, bool _reliable,
                                        bool _enable) = 0;
    /// Enables or disables the SD acceptance rules of `_address`, without changing them.
    virtual void set_sd_acceptance_rules_active(const boost::asio::ip::address& _address, bool _enable) = 0;
    virtual configuration::sd_acceptance_rules_t get_sd_acceptance_rules() const = 0;
};

} // namespace sd
} // namespace vsomeip_v3

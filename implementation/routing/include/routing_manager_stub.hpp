// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <atomic>
#include <unordered_set>
#include <vector>
#include <forward_list>

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/ip/address.hpp>

#include <vsomeip/handler.hpp>
#include <vsomeip/vsomeip_sec.h>
#include <vsomeip/enumeration_types.hpp>

#include "session_tracker.hpp"
#include "types.hpp"
#include "../include/routing_host.hpp"
#include "local_offering_table.hpp"
#include "../../endpoints/include/routing_endpoint_manager.hpp"
#include "../../protocol/include/protocol.hpp"
#include "../../protocol/include/command_types.hpp"

namespace vsomeip_v3 {

class configuration;
class routing_manager_stub_host;
class local_server;
class local_endpoint;
class boardnet_endpoint;

struct debounce_filter_impl_t;
struct policy;

class routing_manager_stub : public routing_host, public std::enable_shared_from_this<routing_manager_stub> {
public:
    routing_manager_stub(routing_manager_stub_host* _host, const std::shared_ptr<configuration>& _configuration, const std::string& _env);
    virtual ~routing_manager_stub();

    void init();
    void start();
    /// Stops the routing roots and flushes the routing endpoints.
    /// The routing endpoints are torn down through their own cleanup handlers, so the teardown is
    /// not done when this returns: the returned hook completes once no routing endpoint remains.
    /// A flush that overruns is escalated to a cleanup request.
    async::hook stop();

    connection_control_response_e change_connection_control(connection_control_request_e _control,
                                                            const boost::asio::ip::address& _guest_address);

    virtual void on_message(const byte_t* _data, length_t _length, const local_client_data& _peer_data) override;

    void on_offer_service(client_t _client, service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor);
    // Body of on_offer_service; expects offerings_mutex_ to be held by the caller.
    void on_offer_service_unlocked(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                   minor_version_t _minor);
    // Atomically (under offerings_mutex_) offer the service only if the endpoint is still established and the
    // service is not already present. Returns true if the offer was performed. Folding the establishment check into
    // the same critical section as the insertion prevents a spurious re-offer from overtaking the stop-offer of a
    // concurrent disconnect. Returns false (no offer) if the endpoint is no longer established or already present.
    bool offer_service_if_established(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                      minor_version_t _minor, const std::shared_ptr<boardnet_endpoint>& _endpoint);
    // Removes the client's offer and resolves the pending offer of the service: dropped if the client is its challenger, returned
    // for execution if the client is the pinged provider.
    [[nodiscard]] pending_offers_to_execute_t on_stop_offer_service(client_t _client, service_t _service, instance_t _instance,
                                                                    major_version_t _major, minor_version_t _minor);

    void send_subscribe_ack(client_t _client, service_t _service, instance_t _instance, major_version_t _major, eventgroup_t _eventgroup,
                            event_t _event);

    bool contained_in_routing_info(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                   minor_version_t _minor) const;
    // Same as contained_in_routing_info but expects offerings_mutex_ to be held by the caller.
    bool contained_in_routing_info_unlocked(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                            minor_version_t _minor) const;
    void handle_requests(const client_t _client, const std::set<protocol::service>& _requests) const;

    [[nodiscard]] pending_offers_to_execute_t deregister_client(client_t _client);

    void on_register_application(client_t _client, const boost::asio::ip::address& _address, port_t _port);

    std::shared_ptr<local_endpoint> find_local_routing_endpoint(client_t _client) const;
    void remove_routing_endpoint(client_t _client);
    bool get_guest(client_t _client, boost::asio::ip::address& _address, port_t& _port) const;
    void print_status() const;

    bool update_security_policy_configuration(uid_t _uid, gid_t _gid, const std::shared_ptr<policy>& _policy,
                                              const std::shared_ptr<payload>& _payload, const security_update_handler_t& _handler);
    bool remove_security_policy_configuration(uid_t _uid, gid_t _gid, const security_update_handler_t& _handler);
    void on_security_update_response(pending_security_update_id_t _id, client_t _client);

    void policy_cache_add(uid_t _uid, const std::shared_ptr<payload>& _payload);
    void policy_cache_remove(uid_t _uid);
    bool is_policy_cached(uid_t _uid) const;

    bool send_update_security_policy_request(client_t _client, pending_security_update_id_t _update_id, uid_t _uid,
                                             const std::shared_ptr<payload>& _payload);
    bool send_remove_security_policy_request(client_t _client, pending_security_update_id_t _update_id, uid_t _uid, gid_t _gid);

    bool send_cached_security_policies(client_t _client);

    bool add_requester_policies(uid_t _uid, gid_t _gid, const std::set<std::shared_ptr<policy>>& _policies);

    void lazy_load(const std::string& _client_host) override;

    std::shared_ptr<policy_manager_impl> get_policy_manager() const override;
    std::shared_ptr<security> get_security() const override;

    void send_suspend() const;

    bool check_local_offer_conflict(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                    minor_version_t _minor);

    /// Offering client of the service, VSOMEIP_ROUTING_CLIENT if it is offered remotely or not at all.
    client_t find_local_provider(service_t _service, instance_t _instance, major_version_t _major) const;

    /// True if the service is offered by a local client (remote offers do not count).
    bool is_locally_available(service_t _service, instance_t _instance, major_version_t _major) const;

    bool handle_service_rerequest(client_t _client, service_t _service, instance_t _instance, major_version_t _major);

    void remove_pending_requests(pending_request_removal_type_e _removal_type, client_t _client, service_t _service = ANY_SERVICE,
                                 instance_t _instance = ANY_INSTANCE);

private:
    client_t find_local_provider(service_t _service, instance_t _instance, major_version_t _major,
                                 [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock) const;

    [[nodiscard]] std::string get_client_info(client_t _client) const;

    pending_offers_to_execute_t on_deregister_application(client_t _client);

    /// Removes the pending offers the deregistering client is part of, as new or as previous offerer.
    ///
    /// @returns Pending offers of the new offerer, to be executed now by the routing manager.
    pending_offers_to_execute_t remove_pending_offers_for_client(client_t _client,
                                                                 [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock);

    void on_offered_service_request(client_t _client, offer_type_e _offer_type);

    // Whether _requester needs the credentials of _provider to accept its connections.
    bool is_credentials_needed(const std::optional<vsomeip_sec_client_t>& _provider, client_t _requester) const;

    void remove_pending_requests_unlocked(pending_request_removal_type_e _removal_type, client_t _client, service_t _service = ANY_SERVICE,
                                          instance_t _instance = ANY_INSTANCE);

    void distribute_credentials(client_t _hoster, service_t _service, instance_t _instance);

    void inform_requesters(client_t _hoster, service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor,
                           protocol::routing_info_entry_type_e _entry);

    bool send_ping(client_t _client, [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock);
    void on_ping(client_t _client);
    void on_pong(client_t _client);

    void init_routing_endpoint();
    void on_ping_timer_expired(boost::system::error_code const& _error);
    void remove_from_pinged_clients(client_t _client, [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock);

    void remove_client_connections(client_t _client);

    void send_client_routing_info(const client_t _target, protocol::routing_info_entry_data _entry) const;
    void send_client_routing_info(const client_t _target, std::vector<protocol::routing_info_entry_data>&& _entries) const;

    void send_client_credentials(client_t _target, const std::set<std::pair<uid_t, gid_t>>& _credentials) const;

    void on_client_id_timer_expired(boost::system::error_code const& _error);

    void get_requester_policies(uid_t _uid, gid_t _gid, std::set<std::shared_ptr<policy>>& _policies) const;
    bool send_requester_policies(const std::unordered_set<client_t>& _clients, const std::set<std::shared_ptr<policy>>& _policies);

    void on_security_update_timeout(const boost::system::error_code& _error, pending_security_update_id_t _id,
                                    std::shared_ptr<boost::asio::steady_timer> _timer);

    pending_security_update_id_t pending_security_update_add(const std::unordered_set<client_t>& _clients);

    std::unordered_set<client_t> pending_security_update_get(pending_security_update_id_t _id);

    bool pending_security_update_remove(pending_security_update_id_t _id, client_t _client);

    bool is_pending_security_update_finished(pending_security_update_id_t _id);

    void add_pending_security_update_handler(pending_security_update_id_t _id, const security_update_handler_t& _handler);
    void add_pending_security_update_timer(pending_security_update_id_t _id);

    void add_local_routing_endpoint(std::shared_ptr<local_endpoint> _ep);
    std::unordered_map<client_t, vsomeip_sec_client_t> get_connected_clients() const;
    async::hook flush_routing_endpoints();

    /// @brief Returns the security credentials of @p _client, taken from its routing connection.
    ///
    /// The sec_client is owned by the local endpoint that accepted the client, which is the only
    /// authoritative source: it is filled once from the peer credentials of that very connection.
    ///
    /// @return the peer's sec_client, or std::nullopt when the client has no routing connection.
    [[nodiscard]] std::optional<vsomeip_sec_client_t> find_sec_client(client_t _client) const;

    static bool send_local(std::shared_ptr<local_endpoint> const& _ep, std::vector<byte_t> const& _data);

private:
    routing_manager_stub_host* host_;
    boost::asio::io_context& io_;
    const std::string env_;

    std::shared_ptr<local_server> uds_root_; // Routing manager endpoint for UDS
    std::shared_ptr<local_server> tcp_root_; // Routing manager endpoint for TCP

    std::atomic<uint32_t> lc_token_{0};

    std::mutex lazy_load_mtx_;

    local_offering_table offered_services_;
    // Mutex protecting offered_services_, pending_offers_, pending_requests_, pinged_clients_ and pinged_clients_timer_
    mutable std::mutex offerings_mutex_;

    // Map to store pending offers.
    // Protected by offerings_mutex_
    // 1st client id in tuple: client id of new offering application
    // 2nd client id in tuple: client id of previously/stored offering application
    versioned_service_instance_map<std::tuple<minor_version_t, client_t, client_t>> pending_offers_;

    // Map to store pending requests.
    // Protected by offerings_mutex_
    // 1st client id corresponds to the id of the offering application
    // 2nd set of client id corresponds to the ids of the requesting applications
    versioned_service_instance_map<std::pair<client_t, std::set<client_t>>> pending_requests_;

    std::shared_ptr<configuration> configuration_;

    bool is_socket_activated_;
    routing_mode_e const routing_mode_;

    // Leaf lock guarding routing_endpoint_manager_: taken under offerings_mutex_, never held while calling into host_.
    mutable std::mutex routing_endpoint_mtx_;
    routing_endpoint_manager routing_endpoint_manager_;

    boost::asio::steady_timer pinged_clients_timer_;
    // Clients currently being pinged (i.e. waiting for a pong).
    // Protected by offerings_mutex_.
    std::map<client_t, boost::asio::steady_timer::time_point> pinged_clients_;

    std::mutex pending_security_updates_mutex_;
    pending_security_update_id_t pending_security_update_id_;
    std::map<pending_security_update_id_t, std::unordered_set<client_t>> pending_security_updates_;

    std::recursive_mutex security_update_handlers_mutex_;
    std::map<pending_security_update_id_t, security_update_handler_t> security_update_handlers_;

    std::mutex security_update_timers_mutex_;
    std::map<pending_security_update_id_t, std::shared_ptr<boost::asio::steady_timer>> security_update_timers_;

    mutable std::mutex updated_security_policies_mutex_;
    std::map<uint32_t, std::shared_ptr<payload>> updated_security_policies_;

    mutable std::mutex requester_policies_mutex_;
    // (uid, gid)
    std::map<std::pair<uint32_t, uint32_t>, std::set<std::shared_ptr<policy>>> requester_policies_;

    // Tracks session ids per client.
    session_tracker sessions_;
};

} // namespace vsomeip_v3

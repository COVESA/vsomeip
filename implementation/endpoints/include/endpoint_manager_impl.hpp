// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <optional>
#include <unordered_map>

#include "../include/boardnet_endpoint_host.hpp"
#include "../include/endpoint_manager_base.hpp"
#include "../include/auxiliary_context.hpp"
#include "../include/local_endpoint.hpp"
#include "../include/endpoint_definition.hpp"
#include "../../utility/include/service_instance_map.hpp"
#include "../../utility/include/async.hpp"
#include "../../protocol/include/command_types.hpp"
#include "vsomeip/primitive_types.hpp"

namespace vsomeip_v3 {

class routing_manager_impl;
class local_server;
class local_acceptor;
class boardnet_endpoint;

class endpoint_manager_impl : public boardnet_endpoint_host, public std::enable_shared_from_this<endpoint_manager_impl> {
public:
    endpoint_manager_impl(routing_manager_impl* const _rm, boost::asio::io_context& _io,
                          const std::shared_ptr<configuration>& _configuration);
    ~endpoint_manager_impl();

    // Stores result of comparing a new offer for a known service instance
    // @see endpoint_manager_impl::is_remote_service_known
    struct remote_offer_state {
        bool reliable_known{false};
        bool unreliable_known{false};
        bool reliable_removed{false};
        bool unreliable_removed{false};
        bool drop_offer{false};
        bool endpoints_changed{false};
    };

    std::shared_ptr<boardnet_endpoint> find_or_create_remote_client(service_t _service, instance_t _instance, major_version_t _major,
                                                                    bool _reliable);

    void find_or_create_remote_client(service_t _service, instance_t _instance, major_version_t _major);
    void is_remote_service_known(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor,
                                 const boost::asio::ip::address& _reliable_address, uint16_t _reliable_port,
                                 const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port,
                                 remote_offer_state& _state) const;
    void add_remote_service_info(service_t _service, instance_t _instance, major_version_t _major,
                                 const std::shared_ptr<endpoint_definition>& _ep_definition);
    void add_remote_service_info(service_t _service, instance_t _instance, major_version_t _major,
                                 const std::shared_ptr<endpoint_definition>& _ep_definition_reliable,
                                 const std::shared_ptr<endpoint_definition>& _ep_definition_unreliable);
    void clear_remote_service_info(service_t _service, instance_t _instance, major_version_t _major, bool _reliable);

    std::shared_ptr<boardnet_endpoint> create_server_endpoint(uint16_t _port, bool _reliable, bool _start);

    std::shared_ptr<boardnet_endpoint> find_server_endpoint(uint16_t _port, bool _reliable) const;

    std::shared_ptr<boardnet_endpoint> find_or_create_server_endpoint(uint16_t _port, bool _reliable, bool _start, service_t _service,
                                                                      instance_t _instance, major_version_t _major,
                                                                      bool _is_multicast = false);
    bool remove_server_endpoint(uint16_t _port, bool _reliable);

    /**
     * @brief Stop and drop the client endpoints of a remote service that no other service still uses.
     *
     * Used when the last requester releases the service: the endpoints first send what they already accepted.
     *
     * @param _disconnect the endpoint disconnect that triggered the removal, if any. A lost connection stops the
     *        endpoint as erroneous, without draining.
     */
    void clear_client_endpoints(service_t _service, instance_t _instance, major_version_t _major, bool _reliable,
                                std::optional<disconnect_reason_e> _disconnect);
    /**
     * @brief Clears the remote service info and the client endpoints, atomically.
     *
     * Clearing both separately would let a concurrent find_or_create_remote_client() recreate a client endpoint from the
     * remote service info in between. Used when the remote service goes away (stop offer, TTL expiry, suspend).
     * @param _drain true on an explicit StopOffer: the endpoint may still hold messages of released services sharing it,
     * so they are sent before closing. Otherwise the client endpoints are stopped right away and pending messages are discarded.
     */
    void clear_remote_service(service_t _service, instance_t _instance, major_version_t _major, bool _reliable,
                              std::optional<disconnect_reason_e> _disconnect, bool _drain = false);
    void find_or_create_multicast_endpoint(service_t _service, instance_t _instance, major_version_t _major,
                                           const boost::asio::ip::address& _sender, const boost::asio::ip::address& _address,
                                           uint16_t _port);

    void clear_multicast_endpoints(service_t _service, instance_t _instance, major_version_t _major);

    bool supports_selective(service_t _service, instance_t _instance) const;

    void print_status() const;

    bool create_routing_root(std::shared_ptr<local_server>& _root, const transport_protocol_e& _type, bool& _is_socket_activated,
                             const std::shared_ptr<routing_host>& _host, const std::string& _env);

    [[nodiscard]] bool is_service_known(service_t _service) const;
    instance_t find_instance(service_t _service, major_version_t _major, boardnet_endpoint* const _endpoint) const;
    instance_t find_instance_multicast(service_t _service, const boost::asio::ip::address& _sender) const;

    bool remove_instance(service_t _service, major_version_t _major, boardnet_endpoint* const _endpoint);

    // boardnet_endpoint_host interface
    void on_connect(std::shared_ptr<boardnet_endpoint> _endpoint);
    void on_disconnect(std::shared_ptr<boardnet_endpoint> _endpoint, disconnect_reason_e _reason);
    bool on_bind_error(std::shared_ptr<boardnet_endpoint> _endpoint, const boost::asio::ip::address& _remote_address, uint16_t _remote_port,
                       uint16_t& _local_port);

    void get_used_client_ports(const boost::asio::ip::address& _remote_address, port_t _remote_port,
                               std::map<bool, std::set<port_t>>& _used_ports);
    void request_used_client_port(const boost::asio::ip::address& _remote_address, port_t _remote_port, bool _reliable, port_t _local_port);
    void release_used_client_port(const boost::asio::ip::address& _remote_address, port_t _remote_port, bool _reliable, port_t _local_port);

    // Statistics
    void log_client_states() const;
    void log_server_states() const;

    std::unordered_map<client_t, vsomeip_sec_client_t> get_connected_clients() const;
    void suspend();
    void resume();
    void start();
    /// The routing endpoints are torn down through their own cleanup handlers, so the teardown is
    /// not done when this returns: the returned hook completes once it is.
    /// Flushes every routing endpoint and completes once no routing endpoint remains.
    /// A flush that overruns is escalated to a cleanup request.
    async::hook stop();

    std::shared_ptr<local_endpoint> find_routing_endpoint(client_t _client) const;
    void remove_routing_endpoint(client_t _client);

    /**
     * drops all routing_endpoints having a peer address equal to @param _address
     **/
    void drop_from(const boost::asio::ip::address& _address);

    bool get_guest(client_t _client, boost::asio::ip::address& _address, port_t& _port) const;

    void add_local_routing_endpoint(std::shared_ptr<local_endpoint> _ep);

private:
    /// Arms on_routing_endpoints_cleaned_ and drops the pending connections
    async::hook flush_routing_endpoints();
    /// Continuation of stop(), once every routing endpoint has been torn down.
    void finish_stop();

    std::shared_ptr<boardnet_endpoint> find_remote_client(service_t _service, instance_t _instance, major_version_t _major, bool _reliable);
    void clear_remote_service_info_unlocked(service_t _service, instance_t _instance, major_version_t _major, bool _reliable);
    /// A client endpoint taken out of the bookkeeping, to be stopped once endpoint_mutex_ is released.
    struct removed_client_endpoint_t {
        std::shared_ptr<boardnet_endpoint> endpoint_;
        boost::asio::ip::address remote_address_;
        port_t remote_port_{0};
        port_t local_port_{0};
    };
    /// Caller holds endpoint_mutex_.
    /// @return the removed client endpoint, if no other service still uses it.
    removed_client_endpoint_t remove_client_endpoint_unlocked(service_t _service, instance_t _instance, major_version_t _major,
                                                              bool _reliable);
    /// Must be called without holding endpoint_mutex_. Stops (RST) released endpoints that are still draining.
    void close_draining_client_endpoints();
    /// Must be called without holding endpoint_mutex_.
    void stop_client_endpoint(const removed_client_endpoint_t& _removed, bool _reliable, std::optional<disconnect_reason_e> _disconnect,
                              bool _drain = false);
    std::shared_ptr<boardnet_endpoint> create_remote_client(service_t _service, instance_t _instance, major_version_t _major,
                                                            bool _reliable);
    std::shared_ptr<boardnet_endpoint> create_client_endpoint(const boost::asio::ip::address& _address, uint16_t _local_port,
                                                              uint16_t _remote_port, bool _reliable);

    // routing root creation helpers
    bool create_local_uds_acceptor(std::shared_ptr<local_acceptor>& _uds_acceptor, const std::string& _endpoint_path,
                                   bool& _is_socket_activated);
    // TCP substitute for UDS on platforms that lack UDS support (non-Linux/QNX).
    bool create_fallback_tcp_acceptor(std::shared_ptr<local_acceptor>& _tcp_acceptor) const;
    // TCP routing root acceptor bound to the configured host address+port; used by guests.
    bool create_local_tcp_acceptor(std::shared_ptr<local_acceptor>& _tcp_acceptor) const;
    void setup_root_server(std::shared_ptr<local_server>& _root, std::shared_ptr<local_acceptor> _acceptor,
                           const std::shared_ptr<routing_host>& _host, const std::string& _env);

    bool is_used_endpoint(boardnet_endpoint* const _endpoint) const;
    bool is_sd_endpoint(uint16_t _port, bool _reliable) const;

    /// @return true if _ep was installed as the live routing endpoint for _client, false if it was
    /// only queued as pending because an existing endpoint for _client is still being cleaned up.
    bool add_local_routing_endpoint_unlocked(client_t _client, const std::shared_ptr<local_endpoint>& _ep);

private:
    boost::asio::io_context& io_;
    std::shared_ptr<configuration> configuration_;
    routing_manager_impl* const router_;

    bool const is_local_routing_;
    bool const is_uds_preferred_;

    mutable std::recursive_mutex endpoint_mutex_;
    // Client endpoints for remote services -- keyed including major version: two majors of the
    // same (service, instance), discovered from different remote hosts, must not collapse into a
    // single tracked endpoint.
    versioned_service_instance_map<std::map<bool, std::shared_ptr<endpoint_definition>>> remote_service_info_;

    versioned_service_instance_map<std::map<bool, std::shared_ptr<boardnet_endpoint>>> remote_services_;

    // (remote address, remote port, reliable, partition)
    using client_endpoint_key_t = std::tuple<boost::asio::ip::address, uint16_t, bool, partition_id_t>;
    using client_endpoints_t = std::map<client_endpoint_key_t, std::shared_ptr<boardnet_endpoint>>;
    client_endpoints_t client_endpoints_;
    // released client endpoints that still send what they accepted; owned here until they report closed
    std::set<std::shared_ptr<boardnet_endpoint>> draining_client_endpoints_;

    // (service, major) -> instance per endpoint
    std::map<std::pair<service_t, major_version_t>, std::map<boardnet_endpoint*, instance_t>> service_instances_;
    // (service, sender)
    std::map<std::pair<service_t, boost::asio::ip::address>, instance_t> service_instances_multicast_;

    // (remote address, remote port) -> local ports per reliability
    std::map<std::pair<boost::asio::ip::address, port_t>, std::map<bool, std::set<port_t>>> used_client_ports_;

    // Server endpoints for local services
    // (local port, reliable)
    using server_endpoint_key_t = std::pair<uint16_t, bool>;
    using server_endpoints_t = std::map<server_endpoint_key_t, std::shared_ptr<boardnet_endpoint>>;
    server_endpoints_t server_endpoints_;

    // Multicast endpoint info (notifications), one per subscribed major
    struct multicast_info_t {
        std::shared_ptr<endpoint_definition> definition_;
        boost::asio::ip::address sender_;
    };
    versioned_service_instance_map<multicast_info_t> multicast_info_;
    auxiliary_context auxiliary_context_;

    mutable std::mutex routing_endpoint_mtx_;
    std::unordered_map<client_t, std::shared_ptr<local_endpoint>> routing_endpoints_;
    std::unordered_map<client_t, std::shared_ptr<local_endpoint>> pending_routing_endpoints_;
    // armed by flush_routing_endpoints(), fired by remove_routing_endpoint() once the last routing
    // endpoint is gone
    async::trigger on_routing_endpoints_cleaned_;
};

} // namespace vsomeip_v3

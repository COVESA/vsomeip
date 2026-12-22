// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <vsomeip/primitive_types.hpp>
#include <vsomeip/vsomeip_sec.h>

#include "endpoint_manager_base.hpp"
#include "../../utility/include/async.hpp"

namespace vsomeip_v3 {

class configuration;
class local_acceptor;
class local_endpoint;
class local_server;
class routing_host;

/**
 * Routing endpoints: the router-side ends of the local connections to the routing manager clients.
 *
 * Two thread-safety contracts:
 * - Creation (create_routing_root) is lock-free and may be called concurrently.
 * - Bookkeeping (everything else) has no mutex of its own: the caller serializes all calls with one mutex
 *   and must not hold it while acting on a returned endpoint.
 **/
class routing_endpoint_manager {
public:
    /// Registers the cleanup handler of a routing endpoint, right before it is started.
    using cleanup_handler_registrar_t = std::function<void(client_t, std::shared_ptr<local_endpoint> const&)>;

    routing_endpoint_manager(boost::asio::io_context& _io, std::shared_ptr<configuration> _configuration,
                             cleanup_handler_registrar_t _register_cleanup_handler);

    // creation

    /// Does not require external synchronization.
    bool create_routing_root(std::shared_ptr<local_server>& _root, const transport_protocol_e& _type, bool& _is_socket_activated,
                             const std::shared_ptr<routing_host>& _host, const std::string& _env) const;

    // bookkeeping, the caller holds the lock

    /// @return true if _ep was installed as the live routing endpoint for _client, false if it was
    /// only queued as pending because an existing endpoint for _client is still being cleaned up.
    bool add(client_t _client, const std::shared_ptr<local_endpoint>& _ep);

    std::shared_ptr<local_endpoint> find(client_t _client) const;

    /// @return the pending endpoint that took the place of _client's, if there was one.
    [[nodiscard]] std::shared_ptr<local_endpoint> remove(client_t _client);

    /// Arms the cleaned trigger and drops the pending endpoints. The hook completes once no routing endpoint remains.
    async::hook flush();

    void request_cleanup_of_all();

    /// drops all routing endpoints having a peer address equal to @param _address
    void drop_from(const boost::asio::ip::address& _address);

    std::unordered_map<client_t, vsomeip_sec_client_t> get_connected_clients() const;

    bool get_guest(client_t _client, boost::asio::ip::address& _address, port_t& _port) const;

    void print_status() const;

private:
    // routing root creation helpers
    bool create_local_uds_acceptor(std::shared_ptr<local_acceptor>& _uds_acceptor, const std::string& _endpoint_path,
                                   bool& _is_socket_activated) const;
    // TCP substitute for UDS on platforms that lack UDS support (non-Linux/QNX).
    bool create_fallback_tcp_acceptor(std::shared_ptr<local_acceptor>& _tcp_acceptor) const;
    // TCP routing root acceptor bound to the configured host address+port; used by guests.
    bool create_local_tcp_acceptor(std::shared_ptr<local_acceptor>& _tcp_acceptor) const;
    void setup_root_server(std::shared_ptr<local_server>& _root, std::shared_ptr<local_acceptor> _acceptor,
                           const std::shared_ptr<routing_host>& _host, const std::string& _env) const;

    boost::asio::io_context& io_;
    std::shared_ptr<configuration> configuration_;
    cleanup_handler_registrar_t const register_cleanup_handler_;

    bool const is_local_routing_;
    bool const is_uds_preferred_;

    std::unordered_map<client_t, std::shared_ptr<local_endpoint>> routing_endpoints_;
    std::unordered_map<client_t, std::shared_ptr<local_endpoint>> pending_routing_endpoints_;
    // armed by flush(), fired by remove() once the last routing endpoint is gone
    async::trigger on_routing_endpoints_cleaned_;
};

} // namespace vsomeip_v3

// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "../include/routing_endpoint_manager.hpp"

#include <sstream>
#include <thread>

#include "logger_ext.hpp"
#include "../include/local_server.hpp"
#include "../include/local_endpoint.hpp"
#include "../include/local_acceptor_uds_impl.hpp"
#include "../include/local_acceptor_tcp_impl.hpp"
#include "../../configuration/include/configuration.hpp"
#include "../../utility/include/utility.hpp"

#ifndef WITHOUT_SYSTEMD
#include <systemd/sd-daemon.h>
#define SYSTEMD_SOCKET_ACTIVATION 1
#endif

#define VSOMEIP_LOG_PREFIX "rem"

namespace vsomeip_v3 {

routing_endpoint_manager::routing_endpoint_manager(boost::asio::io_context& _io, std::shared_ptr<configuration> _configuration,
                                                   cleanup_handler_registrar_t _register_cleanup_handler) :
    io_(_io), configuration_(std::move(_configuration)), register_cleanup_handler_(std::move(_register_cleanup_handler)),
    is_local_routing_(configuration_->is_local_routing()), is_uds_preferred_(configuration_->is_uds_preferred()) { }

bool routing_endpoint_manager::create_local_uds_acceptor(std::shared_ptr<local_acceptor>& _uds_acceptor, const std::string& _endpoint_path,
                                                         bool& _is_socket_activated) const {
#ifdef SYSTEMD_SOCKET_ACTIVATION
    int its_socket{0};
    // systemd socket activation feature: `sd_listen_fds` returns optional file descriptors passed by the system manager
    int32_t num_fd = sd_listen_fds(0);
#endif

#if defined(__linux__) || defined(__QNX__)
#ifdef SYSTEMD_SOCKET_ACTIVATION
    if (num_fd > 1) {
        VSOMEIP_ERROR << "Too many file descriptors received by systemd socket activation! num_fd: " << num_fd;
    } else if (num_fd == 1) {
        its_socket = SD_LISTEN_FDS_START;
        VSOMEIP_INFO << "Using native socket created by systemd socket activation! fd: " << its_socket;
        if (is_local_routing_) {
            try {
                auto its_acceptor = std::make_shared<local_acceptor_uds_impl>(
                        io_, boost::asio::local::stream_protocol::endpoint(_endpoint_path), configuration_);
                if (its_acceptor) {
                    boost::system::error_code its_error;
                    its_acceptor->init(its_error, its_socket);
                    if (its_error) {
                        VSOMEIP_ERROR << "Routing endpoint creation failed. Client ID 0x" << hex4(VSOMEIP_ROUTING_CLIENT) << ": "
                                      << its_error.message();
                        return false;
                    }
                    _uds_acceptor = its_acceptor;
                }
            } catch (const std::exception& e) {
                VSOMEIP_ERROR_P << e.what();
                return false;
            }
        }
        _is_socket_activated = true;
        return true;
    }
#endif /* SYSTEMD_SOCKET_ACTIVATION */

    if (is_local_routing_ || is_uds_preferred_) {
        try {
            VSOMEIP_INFO << "Routing root @ " << _endpoint_path;
            auto its_acceptor = std::make_shared<local_acceptor_uds_impl>(
                    io_, boost::asio::local::stream_protocol::endpoint(_endpoint_path), configuration_);
            if (its_acceptor) {
                boost::system::error_code its_error;
                its_acceptor->init(its_error, std::nullopt);
                if (its_error) {
                    VSOMEIP_ERROR << "Local routing endpoint creation failed. Client ID 0x" << hex4(VSOMEIP_ROUTING_CLIENT) << ": "
                                  << its_error.message();
                    return false;
                }
                _uds_acceptor = its_acceptor;
            }
        } catch (const std::exception& e) {
            VSOMEIP_ERROR_P << e.what();
            return false;
        }
    }
    _is_socket_activated = false;
    return true;

#else
    // On non-Linux/QNX platforms, local routing uses TCP
    return true;
#endif // __linux__ || __QNX__
}

bool routing_endpoint_manager::create_fallback_tcp_acceptor(std::shared_ptr<local_acceptor>& _tcp_acceptor) const {
    (_tcp_acceptor) = nullptr;
#if !defined(__linux__) && !defined(__QNX__)
    try {
        port_t its_port = VSOMEIP_INTERNAL_BASE_PORT;
        VSOMEIP_INFO << "Routing root @ " << its_port;
        auto const its_address = boost::asio::ip::tcp::v4();
        auto its_acceptor = std::make_shared<local_acceptor_tcp_impl>(io_, configuration_);

        if (its_acceptor) {
            boost::system::error_code its_error;
            its_acceptor->init(boost::asio::ip::tcp::endpoint(its_address, its_port), its_error);
            if (its_error) {
                VSOMEIP_ERROR << "Local routing endpoint creation failed. Client ID 0x" << hex4(VSOMEIP_ROUTING_CLIENT) << ": "
                              << its_error.message();
                return false;
            }
            _tcp_acceptor = its_acceptor;
        }
    } catch (const std::exception& e) {
        VSOMEIP_ERROR_P << e.what();
        return false;
    }
#endif // !__linux__ && !__QNX__
    return true;
}

bool routing_endpoint_manager::create_local_tcp_acceptor(std::shared_ptr<local_acceptor>& _tcp_acceptor) const {
    try {
        auto its_address = configuration_->get_routing_host_address();
        auto its_port = configuration_->get_routing_host_port();

        VSOMEIP_INFO << "Routing root @ " << its_address.to_string() << ":" << its_port;

        auto its_acceptor = std::make_shared<local_acceptor_tcp_impl>(io_, configuration_);
        if (its_acceptor) {
            boost::system::error_code its_error;
            int its_retry{0};
            do {
                its_acceptor->init(boost::asio::ip::tcp::endpoint(its_address, its_port), its_error);
                if (its_error) {
                    VSOMEIP_ERROR_P << "Remote routing root endpoint creation failed (" << its_retry << ") Client 0x"
                                    << hex4(VSOMEIP_ROUTING_CLIENT) << ": " << its_error.message();
                    std::this_thread::sleep_for(std::chrono::milliseconds(VSOMEIP_ACCEPTOR_RETRY_TIME));
                }
                its_retry++;
            } while (its_retry < VSOMEIP_ACCEPTOR_MAX_RETRY_TIME && its_error);

            if (its_error) {
                return false;
            }
            _tcp_acceptor = its_acceptor;
        }
    } catch (const std::exception& e) {
        VSOMEIP_ERROR_P << e.what();
        return false;
    }
    return true;
}

void routing_endpoint_manager::setup_root_server(std::shared_ptr<local_server>& _root, std::shared_ptr<local_acceptor> _acceptor,
                                                 const std::shared_ptr<routing_host>& _host, const std::string& _env) const {
    _root = std::make_shared<local_server>(io_, std::move(_acceptor), configuration_, _host, true, _env);
}

bool routing_endpoint_manager::create_routing_root(std::shared_ptr<local_server>& _root, const transport_protocol_e& _type,
                                                   bool& _is_socket_activated, const std::shared_ptr<routing_host>& _host,
                                                   const std::string& _env) const {

    std::stringstream its_endpoint_path_ss;
    its_endpoint_path_ss << utility::get_base_path(configuration_->get_network()) << VSOMEIP_ROUTING_CLIENT;
    const std::string its_endpoint_path = its_endpoint_path_ss.str();

    std::shared_ptr<local_acceptor> acceptor;

    VSOMEIP_INFO << "Creating routing root with transport protocol: " << (_type == transport_protocol_e::UDS ? "UDS" : "TCP");

    if (configuration_->is_local_routing() || (is_uds_preferred_ && _type == transport_protocol_e::UDS)) {
#if defined(__linux__) || defined(__QNX__)
        if (!create_local_uds_acceptor(acceptor, its_endpoint_path, _is_socket_activated)) {
            return false;
        }
#else
        if (!create_fallback_tcp_acceptor(acceptor)) {
            return false;
        }
        _is_socket_activated = false;
#endif // __linux__ || __QNX__
    } else {
        if (!create_local_tcp_acceptor(acceptor)) {
            return false;
        }
        _is_socket_activated = false;
    }

    setup_root_server(_root, acceptor, _host, _env);
    return true;
}

void routing_endpoint_manager::drop_from(const boost::asio::ip::address& _address) {
    for (auto const& [client, ep] : routing_endpoints_) {
        bool const drop = _address == ep->peer_endpoint().address();
        if (drop) {
            VSOMEIP_INFO_P << "dropping connection for client: " << hex4(client) << ", " << ep->name();
            // this is technically not correct, but it should be good enough for now.
            ep->request_cleanup(true); // ensure that we do all the clean-up
        }
    }
    // important to have the lock still acquired, because the endpoints error handler
    // might try to remove something and the pending endpoint should not be promoted due to this.
    for (auto itr = pending_routing_endpoints_.begin(); itr != pending_routing_endpoints_.end();) {
        client_t client = itr->first;
        std::shared_ptr<local_endpoint>& ep = itr->second;
        bool const drop = ep->peer_endpoint().address() == _address;

        if (drop) {
            VSOMEIP_INFO_P << "dropping pending connection for client " << hex4(client) << ", " << ep->name();
            // immediate, data loss is OK
            ep->stop(true);
            itr = pending_routing_endpoints_.erase(itr);
        } else {
            ++itr;
        }
    }
}

std::unordered_map<client_t, vsomeip_sec_client_t> routing_endpoint_manager::get_connected_clients() const {
    std::unordered_map<client_t, vsomeip_sec_client_t> its_clients;
    its_clients.reserve(routing_endpoints_.size());
    for (const auto& [its_client, its_endpoint] : routing_endpoints_) {
        its_clients.insert({its_client, its_endpoint->get_sec_client()});
    }
    return its_clients;
}

bool routing_endpoint_manager::add(client_t _client, const std::shared_ptr<local_endpoint>& _ep) {
    if (auto const it = routing_endpoints_.find(_client); it != routing_endpoints_.end()) {
        VSOMEIP_WARNING_P << "Already existing endpoint found for client 0x" << hex4(_client)
                          << ". Enforcing a clean-up of endpoint:" << it->second->name() << " but queuing endpoint: " << _ep->name();
        if (auto const it2 = pending_routing_endpoints_.find(_client); it2 != pending_routing_endpoints_.end()) {
            VSOMEIP_WARNING_P << "Replacing existing pending for client 0x" << hex4(_client) << ", connection: " << it2->second->name();
            it2->second->stop(true);
        }
        pending_routing_endpoints_[_client] = _ep;
        it->second->request_cleanup(true);
        return false;
    }

    // Remove clients that occupy the same address
    if (auto const addr = _ep->peer_endpoint(); addr != boost::asio::ip::tcp::endpoint{}) {
        for (auto& [id, ep] : routing_endpoints_) {
            if (ep->peer_endpoint() == addr) {
                if (id != _client) {
                    // the other caase we did already take care above.
                    VSOMEIP_WARNING_P << "Deregistering old client " << hex4(id) << " due to new client " << hex4(_client) << " @ " << addr;
                    ep->request_cleanup(true);
                }
                break;
            }
        }
    }

    register_cleanup_handler_(_client, _ep);
    routing_endpoints_[_client] = _ep;
    _ep->start();
    VSOMEIP_INFO_P << "self 0x" << hex4(VSOMEIP_ROUTING_CLIENT) << ", client 0x" << hex4(_client) << ", connection > " << _ep->name();
    return true;
}

std::shared_ptr<local_endpoint> routing_endpoint_manager::find(client_t _client) const {
    if (auto const it = routing_endpoints_.find(_client); it != routing_endpoints_.end()) {
        return it->second;
    }
    return nullptr;
}

std::shared_ptr<local_endpoint> routing_endpoint_manager::remove(client_t _client) {
    std::shared_ptr<local_endpoint> promoted;
    if (auto const it = routing_endpoints_.find(_client); it != routing_endpoints_.end()) {
        it->second->stop(true);
        VSOMEIP_INFO_P << "self 0x" << hex4(VSOMEIP_ROUTING_CLIENT) << " is closing connection to client 0x" << hex4(_client)
                       << " endpoint > " << it->second->name();
        routing_endpoints_.erase(it);
    }
    if (auto const it = pending_routing_endpoints_.find(_client); it != pending_routing_endpoints_.end()) {
        add(_client, it->second);
        promoted = it->second;
        pending_routing_endpoints_.erase(it);
    }
    if (on_routing_endpoints_cleaned_ && routing_endpoints_.empty()) {
        on_routing_endpoints_cleaned_.fire();
        on_routing_endpoints_cleaned_ = {};
    }
    return promoted;
}

async::hook routing_endpoint_manager::flush() {
    on_routing_endpoints_cleaned_ = async::trigger(io_);
    // dropped before the flushes below, as remove() would otherwise promote
    for (auto const& [id, ep] : pending_routing_endpoints_) {
        ep->stop(true); // never "started", so no cleanup handler was ever registered
    }
    pending_routing_endpoints_.clear();
    for (auto const& [id, ep] : routing_endpoints_) {
        // graceful, so that whatever is still queued reaches the clients: the endpoint invokes its
        // own cleanup handler once its queue has drained, which is what removes it from here
        ep->start_flushing();
    }
    auto ret = on_routing_endpoints_cleaned_.get_hook();
    if (routing_endpoints_.empty()) {
        on_routing_endpoints_cleaned_.fire();
        on_routing_endpoints_cleaned_ = {};
    }
    return ret;
}

void routing_endpoint_manager::request_cleanup_of_all() {
    for (auto const& [id, ep] : routing_endpoints_) {
        ep->request_cleanup(true);
    }
}

bool routing_endpoint_manager::get_guest(client_t _client, boost::asio::ip::address& _address, port_t& _port) const {
    if (auto const ep = find(_client); ep) {
        if (auto const peer = ep->peer_endpoint(); peer != boost::asio::ip::tcp::endpoint{}) {
            _address = peer.address();
            // _ep->peer_endpoint().port() - 1 because we need to pass the server port
            _port = peer.port() - 1;
            return true;
        }
    }
    return false;
}

void routing_endpoint_manager::print_status() const {
    VSOMEIP_INFO << "status local routing endpoints: " << routing_endpoints_.size();
    for (const auto& [_, ep] : routing_endpoints_) {
        ep->print_status();
    }
    VSOMEIP_INFO << "status pending local routing endpoints: " << pending_routing_endpoints_.size();
}

} // namespace vsomeip_v3

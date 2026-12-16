// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "socket_manager.hpp"

#include "app_connection.hpp"
#include "test_logging.hpp"

std::string connection_name(std::string const& _client, std::string const& _server) {
    return _client + "_to_" + _server;
}

#define LOCAL_LOG TEST_LOG << "[socket-manager] "

namespace vsomeip_v3::testing {
socket_manager::~socket_manager() = default;

void socket_manager::clear_handler(boost::asio::io_context* _io) {
    std::vector<std::shared_ptr<fake_socket_handle>> handle_to_clear;
    std::vector<std::shared_ptr<fake_tcp_acceptor_handle>> acceptor_handle_to_clear;
    {
        auto const lock = std::scoped_lock(mtx_);
        if (auto const it = timers_.find(_io); it != timers_.end()) {
            it->second->cancel();
        }
        timers_.erase(_io);

        auto const it_name = context_to_name_.find(_io);
        if (it_name == context_to_name_.end()) {
            return;
        }
        LOCAL_LOG << "clearing handler for io_context: " << _io;
        if (auto const it_context = name_to_context_.find(it_name->second);
            it_context != name_to_context_.end() && it_context->second == _io) {
            name_to_context_.erase(it_context);
        }
        context_to_name_.erase(it_name);

        auto const it_fds = context_to_fd_.find(_io);
        if (it_fds == context_to_fd_.end()) {
            return;
        }
        for (auto fd : it_fds->second) {
            if (auto const it_handle = fd_to_handle_.find(fd); it_handle != fd_to_handle_.end()) {
                if (auto handle = it_handle->second.lock(); handle) {
                    handle_to_clear.push_back(handle);
                }
            } else if (auto const it_acc = fd_to_acceptor_states_.find(fd); it_acc != fd_to_acceptor_states_.end()) {
                if (auto handle = it_acc->second.lock(); handle) {
                    acceptor_handle_to_clear.push_back(handle);
                }
            }
        }
        context_to_fd_.erase(_io);
    }
    for (auto& handle : handle_to_clear) {
        handle->clear_handler();
    }
    for (auto& handle : acceptor_handle_to_clear) {
        handle->clear_handler();
    }
}

void socket_manager::set_peer_identity(std::string const& _app_name, vsomeip_sec_client_t const& _identity) {
    std::scoped_lock lock{mtx_};
    app_name_to_identity_[_app_name] = _identity;
}

std::optional<vsomeip_sec_client_t> socket_manager::get_peer_identity(std::string const& _app_name) const {
    std::scoped_lock lock{mtx_};
    auto const it = app_name_to_identity_.find(_app_name);
    return it == app_name_to_identity_.end() ? std::nullopt : std::optional<vsomeip_sec_client_t>{it->second};
}

void socket_manager::add_socket(std::weak_ptr<fake_socket_handle> _state, boost::asio::io_context* _io, socket_type _type) {
    if (auto const state = _state.lock(); state) {
        auto fd = next_fd_++;
        if (next_fd_.load() < fd) {
            throw std::runtime_error("Exhausted fake file descriptors");
        }
        state->init(fd, _type, weak_from_this());
        auto app_name = [&]() -> std::string {
            auto const lock = std::scoped_lock(mtx_);
            fd_to_handle_[fd] = _state;
            add_fd(_io, fd, "socket");
            if (auto const it_name = context_to_name_.find(_io); it_name != context_to_name_.end()) {
                return it_name->second;
            }
            return "";
        }();
        state->set_app_name(app_name);
    }
}

void socket_manager::add_netlink_connector(std::weak_ptr<fake_netlink_connector> _connector, boost::asio::io_context* _io) {
    if (auto const connector = _connector.lock(); connector) {
        auto fd = next_fd_++;
        if (next_fd_.load() < fd) {
            throw std::runtime_error("Exhausted fake file descriptors");
        }
        std::scoped_lock lck(mtx_);
        add_fd(_io, fd, "netconn");
        context_to_netlink_conn_[_io] = _connector;
    }
}

void socket_manager::remove(fd_t fd) {
    auto const lock = std::scoped_lock(mtx_);
    fd_to_handle_.erase(fd);

    for (auto it = multicast_to_fds_.begin(); it != multicast_to_fds_.end();) {
        auto& [address, fds] = *it;
        if (auto it_fds = fds.find(fd); it_fds != fds.end()) {
            fds.erase(it_fds);
            if (fds.empty()) {
                it = multicast_to_fds_.erase(it);
                continue;
            }
        }
        ++it;
    }

    for (auto it_apps = binded_multicast_endpoints_.begin(); it_apps != binded_multicast_endpoints_.end();) {
        for (auto it_endpoints = it_apps->second.begin(); it_endpoints != it_apps->second.end();) {
            if (it_endpoints->second == fd) {
                it_endpoints = it_apps->second.erase(it_endpoints);
                continue;
            }
            ++it_endpoints;
        }
        if (it_apps->second.size() == 0) {
            it_apps = binded_multicast_endpoints_.erase(it_apps);
            continue;
        }
        ++it_apps;
    }

    auto it_udp = std::find_if(endpoint_udp_to_fd_.begin(), endpoint_udp_to_fd_.end(), [fd](const auto& _fd) { return _fd.second == fd; });
    if (it_udp != endpoint_udp_to_fd_.end()) {
        endpoint_udp_to_fd_.erase(it_udp);
    }

    auto it_tcp = std::find_if(endpoint_tcp_to_fd_.begin(), endpoint_tcp_to_fd_.end(), [fd](const auto& _fd) { return _fd.second == fd; });
    if (it_tcp != endpoint_tcp_to_fd_.end()) {
        endpoint_tcp_to_fd_.erase(it_tcp);
    }
}

void socket_manager::add_acceptor(std::weak_ptr<fake_tcp_acceptor_handle> _state, boost::asio::io_context* _io, socket_type _type) {
    if (auto const state = _state.lock(); state) {
        auto fd = next_fd_++;
        if (next_fd_.load() < fd) {
            throw std::runtime_error("Exhausted fake file descriptors");
        }
        state->init(fd, _type, weak_from_this());
        auto app_name = [&]() -> std::string {
            auto const lock = std::scoped_lock(mtx_);
            fd_to_acceptor_states_[fd] = _state;
            add_fd(_io, fd, "acceptor");
            if (auto const it_name = context_to_name_.find(_io); it_name != context_to_name_.end()) {
                return it_name->second;
            }
            return "";
        }();
        state->set_app_name(app_name);
    }
}

/**
 * Notice that the d'tor will be called when boost::asio::io_context is destroyed,
 * as a consequence of cleaning up all handlers. Upon destruction of this handler,
 * the d'tor will ensure that the stored handlers are deleted, that would otherwise
 * have been destroyed during the destruction of io_context in the production code.
 * Note that this is necessary as long as the receive sockets/connections are
 * managed by themself.
 */
struct io_stop_spy {
    io_stop_spy(std::weak_ptr<socket_manager> _sm, std::string _app_name, boost::asio::io_context* _io) :
        sm_(std::move(_sm)), app_name_(std::move(_app_name)), io_(_io) { }
    io_stop_spy(io_stop_spy const&) = delete;
    io_stop_spy& operator=(io_stop_spy const&) = delete;

    ~io_stop_spy() {
        if (auto sm = sm_.lock(); sm) {
            LOCAL_LOG << "io_spy deleted, calling clear handler for: " << app_name_;
            sm->clear_handler(io_);
        }
    }
    std::weak_ptr<socket_manager> sm_;
    std::string app_name_;
    boost::asio::io_context* io_;
};

void socket_manager::register_io_context(std::string const& _name, boost::asio::io_context* _io) {
    auto const lock = std::scoped_lock(mtx_);
    LOCAL_LOG << "connected: \"" << _name << "\" with io: " << _io;
    name_to_context_[_name] = _io;
    context_to_name_[_io] = _name;

    auto timer = std::make_unique<boost::asio::steady_timer>(*_io);
    // ensure the timer does not really expire by waiting for the maximum time.
    // This leads to a handler destruction in the clean-up of the io_context, which
    // we need to know about to clean-up the handlers we stored in the fake_sockets,
    // belonging to this very io_context
    timer->expires_at(boost::asio::steady_timer::time_point::max());
    timer->async_wait([spy = std::make_unique<io_stop_spy>(weak_from_this(), _name, _io)](auto ec) {
        LOCAL_LOG << "[ERROR] io_spy timer expired. Reporting ec: " << ec.message() << " for app: " << spy->app_name_;
    });
    timers_[_io] = std::move(timer);
}

void socket_manager::add_fd(boost::asio::io_context* _io, fd_t _fd, char const* _type) {
    context_to_fd_[_io].push_back(_fd);
    auto const it = context_to_name_.find(_io);
    LOCAL_LOG << "added fake fd: " << _fd << " (" << _type << ") to client: " << (it != context_to_name_.end() ? it->second : "<unnamed>")
              << " with context: " << _io;
}

std::shared_ptr<app_connection> socket_manager::get_or_create_connection(std::string const& _client, std::string const& _server) {
    auto const name = connection_name(_client, _server);
    auto const lock = std::scoped_lock(mtx_);
    if (auto it = connections_.find(name); it != connections_.end()) {
        return it->second;
    }
    auto [it, _] = connections_.emplace(name, std::make_shared<app_connection>(name));
    return it->second;
}

std::optional<port_t> socket_manager::server_port(std::string const& _app) {
    auto const lock = std::scoped_lock(mtx_);
    for (auto const& [ep, weak_acceptor] : ep_to_acceptor_states_) {
        if (auto const acceptor = weak_acceptor.lock(); acceptor && acceptor->get_app_name() == _app) {
            return ep.port();
        }
    }
    return std::nullopt;
}

void socket_manager::remove_acceptor(fd_t _fd, boost::asio::ip::tcp::endpoint _ep) {
    auto const lock = std::scoped_lock(mtx_);
    fd_to_acceptor_states_.erase(_fd);
    ep_to_acceptor_states_.erase(_ep);
}
void socket_manager::remove_acceptor(fd_t _fd, uds_endpoint _ep) {
    auto const lock = std::scoped_lock(mtx_);
    fd_to_acceptor_states_.erase(_fd);
    uds_to_acceptor_states_.erase(_ep);
}

[[nodiscard]] bool socket_manager::bind_acceptor(boost::asio::ip::tcp::endpoint const& _ep,
                                                 std::weak_ptr<fake_tcp_acceptor_handle> _state) {
    auto const lock = std::scoped_lock(mtx_);
    if (auto const it = ep_to_acceptor_states_.find(_ep); it != ep_to_acceptor_states_.end()) {
        return false;
    }
    // Allow a test to keep a specific reliable (TCP) server endpoint (identified by its local
    // port) from binding, e.g. the reliable endpoint of a UDP+TCP service, without disturbing
    // UDP or the SD multicast.
    if (fail_on_tcp_port_bind_.count(_ep.port()) != 0) {
        return false;
    }
    ep_to_acceptor_states_[_ep] = _state;
    return true;
}
[[nodiscard]] bool socket_manager::bind_acceptor(uds_endpoint const& _ep, std::weak_ptr<fake_tcp_acceptor_handle> _state) {
    auto const lock = std::scoped_lock(mtx_);
    if (auto const it = uds_to_acceptor_states_.find(_ep); it != uds_to_acceptor_states_.end()) {
        return false;
    }
    // Honour fail_on_uds_bind_ for UDS acceptors — this lets tests simulate
    // /var/run/someip not being ready yet without also blocking TCP socket binds.
    if (auto state = _state.lock(); state && fail_on_uds_bind_.count(state->get_app_name()) != 0) {
        return false;
    }
    uds_to_acceptor_states_[_ep] = _state;
    return true;
}

[[nodiscard]] bool socket_manager::bind_socket(fake_tcp_socket_handle const& _handle, boost::asio::ip::tcp::endpoint const& _ep, fd_t _fd) {
    auto const lock = std::scoped_lock(mtx_);
    if (fail_on_bind_.count(_handle.get_app_name()) == 0) {
        endpoint_tcp_to_fd_[_ep] = _fd;
        return true;
    }

    return false;
}

[[nodiscard]] bool socket_manager::bind_socket(std::shared_ptr<fake_udp_socket_handle> _handle, boost::asio::ip::udp::endpoint const& _ep,
                                               fd_t _fd) {
    bool pending_delay{false};

    {
        auto const lock = std::scoped_lock(mtx_);
        if (!_handle) {
            return false;
        }

        if (fail_on_bind_.count(_handle->get_app_name()) != 0) {
            return false;
        }

        if (_ep.address() == boost::asio::ip::address_v4::any()) {
            // Multicast udp endpoint
            binded_multicast_endpoints_[_handle->get_app_name()].insert({_ep, _fd});
        } else {
            // Unicast udp endpoint — allow a test to keep a specific server endpoint
            // (identified by its local port) from binding, e.g. the unreliable endpoint of a
            // UDP+TCP service, without disturbing TCP or the SD multicast.
            if (fail_on_udp_port_bind_.count(_ep.port()) != 0) {
                return false;
            }
            endpoint_udp_to_fd_[_ep] = _fd;
            if (auto const it = udp_sending_delay_.find(_ep); it != udp_sending_delay_.end()) {
                pending_delay = it->second;
            }
        }
    }

    if (pending_delay) {
        LOCAL_LOG << "applying pending sending delay (" << pending_delay << ") on bind for sender endpoint: " << _ep;
        _handle->delay_message_processing(pending_delay);
    }

    return true;
}

void socket_manager::connect(uds_endpoint const& _ep, fake_tcp_socket_handle& _connecting, connect_handler _handler) {
    // while the acceptor is only assigned when we find the "right" acceptor, scoped_acc will be set
    // as soon as a weak_ptr is promoted to guarantee that the d'tor is only called without locking the mutex
    std::shared_ptr<fake_tcp_acceptor_handle> acceptor, scoped_ac;
    [&]() {
        auto const lock = std::scoped_lock(mtx_);
        auto const it = uds_to_acceptor_states_.find(_ep);
        if (it == uds_to_acceptor_states_.end()) {
            _handler(boost::asio::error::make_error_code(boost::asio::error::host_unreachable));
            return;
        }
        scoped_ac = it->second.lock();
        if (!scoped_ac) {
            _handler(boost::asio::error::make_error_code(boost::asio::error::host_unreachable));
            return;
        }
        auto acc_name = scoped_ac->get_app_name();
        if (auto const it = app_to_next_connection_errors_.find(acc_name); it != app_to_next_connection_errors_.end()) {
            if (auto& err = it->second; !err.empty()) {
                _handler(*err.begin());
                err.erase(err.begin());
                return;
            }
        }
        if (auto const it = app_name_to_ignore_connections_count_.find(acc_name); it != app_name_to_ignore_connections_count_.end()) {
            if (it->second != 0) {
                --(it->second);
                // ignore the handler
                return;
            }
        }
        if (connections_to_ignore_.count(acc_name) > 0) {
            return;
        }
        acceptor = scoped_ac;
    }();
    if (!acceptor) {
        return;
    }

    auto accepting = acceptor->connect(_connecting, std::move(_handler));
    if (!accepting) {
        // handler has been moved out
        return;
    }
    auto c_name = _connecting.get_app_name();
    auto s_name = accepting->get_app_name();
    if (!c_name.empty() && !s_name.empty()) {
        accepting->set_local_endpoint(acceptor->endpoint_);
        _connecting.set_remote_endpoint(acceptor->endpoint_);
        auto cn = connection_name(c_name, s_name);
        auto connection = get_or_create_connection(c_name, s_name);
        connection->set_sockets(std::dynamic_pointer_cast<fake_tcp_socket_handle>(_connecting.shared_from_this()), accepting);

        auto const lock = std::scoped_lock(mtx_);
        LOCAL_LOG << "added: " << cn << " to the known connections";
    } else {
        LOCAL_LOG << "Error: socket encountered without set app name! " << "c_name: " << c_name << ", s_name: " << s_name;
    }
}

void socket_manager::connect(boost::asio::ip::tcp::endpoint const& _ep, fake_tcp_socket_handle& _connecting, connect_handler _handler) {
    // while the acceptor is only assigned when we find the "right" acceptor, scoped_acc will be set
    // as soon as a weak_ptr is promoted to guarantee that the d'tor is only called without locking the mutex
    std::shared_ptr<fake_tcp_acceptor_handle> acceptor, scoped_ac;
    [&]() {
        auto const lock = std::scoped_lock(mtx_);
        auto const it = ep_to_acceptor_states_.find(_ep);
        if (it == ep_to_acceptor_states_.end()) {
            _handler(boost::asio::error::make_error_code(boost::asio::error::host_unreachable));
            return;
        }
        scoped_ac = it->second.lock();
        if (!scoped_ac) {
            _handler(boost::asio::error::make_error_code(boost::asio::error::host_unreachable));
            return;
        }
        auto acc_name = scoped_ac->get_app_name();
        if (auto const it = app_to_next_connection_errors_.find(acc_name); it != app_to_next_connection_errors_.end()) {
            if (auto& err = it->second; !err.empty()) {
                _handler(*err.begin());
                err.erase(err.begin());
                return;
            }
        }
        if (auto const it = app_name_to_ignore_connections_count_.find(acc_name); it != app_name_to_ignore_connections_count_.end()) {
            if (it->second != 0) {
                --(it->second);
                // ignore the handler
                return;
            }
        }
        if (connections_to_ignore_.count(acc_name) > 0) {
            return;
        }
        if (connections_to_hold_.count(_ep) > 0) {
            held_connections_[_ep].push_back({_ep, _connecting.weak_from_this(), std::move(_handler)});
            held_connections_cv_.notify_all();
            return;
        }

        // is external connection
        if (_ep.address() != _connecting.local_endpoint().address()) {
            if (ignored_networks_.count(_ep.address()) > 0) {
                return;
            }
            if (ignored_networks_.count(_connecting.local_endpoint().address()) > 0) {
                return;
            }
        }

        acceptor = scoped_ac;
    }();
    if (!acceptor) {
        return;
    }

    auto accepting = acceptor->connect(_connecting, std::move(_handler));
    if (!accepting) {
        // handler has been moved out
        return;
    }
    auto c_name = _connecting.get_app_name();
    auto s_name = accepting->get_app_name();
    if (!c_name.empty() && !s_name.empty()) {
        accepting->set_local_endpoint(acceptor->endpoint_);
        _connecting.set_remote_endpoint(acceptor->endpoint_);
        auto cn = connection_name(c_name, s_name);
        auto connection = get_or_create_connection(c_name, s_name);
        connection->set_sockets(std::dynamic_pointer_cast<fake_tcp_socket_handle>(_connecting.shared_from_this()), accepting);
        LOCAL_LOG << "added: " << cn << " to the known connections";
    } else {
        LOCAL_LOG << "Error: socket encountered without set app name! " << "c_name: " << c_name << ", s_name: " << s_name;
    }
}

[[nodiscard]] bool socket_manager::disconnect(std::string const& _client_name, std::optional<boost::system::error_code> _client_error,
                                              std::string const& _server_name, std::optional<boost::system::error_code> _server_error,
                                              socket_role _side_to_disconnect) {
    auto connection = get_or_create_connection(_client_name, _server_name);
    return connection->disconnect(_client_error, _server_error, _side_to_disconnect);
}

void socket_manager::fail_on_bind(std::string const& _app, bool fail) {
    auto lock = std::unique_lock(mtx_);
    if (fail) {
        fail_on_bind_.insert(_app);
    } else {
        fail_on_bind_.erase(_app);
    }
}
void socket_manager::fail_on_uds_bind(std::string const& _app, bool fail) {
    auto lock = std::unique_lock(mtx_);
    if (fail) {
        fail_on_uds_bind_.insert(_app);
    } else {
        fail_on_uds_bind_.erase(_app);
    }
}
void socket_manager::fail_on_udp_port_bind(port_t _port, bool fail) {
    auto lock = std::unique_lock(mtx_);
    if (fail) {
        fail_on_udp_port_bind_.insert(_port);
    } else {
        fail_on_udp_port_bind_.erase(_port);
    }
}
void socket_manager::fail_on_tcp_port_bind(port_t _port, bool fail) {
    auto lock = std::unique_lock(mtx_);
    if (fail) {
        fail_on_tcp_port_bind_.insert(_port);
    } else {
        fail_on_tcp_port_bind_.erase(_port);
    }
}

void socket_manager::react_on_unassigned_udp_port(bool _react) {
    auto lock = std::unique_lock(mtx_);
    if (_react != react_on_unassigned_udp_port_) {
        react_on_unassigned_udp_port_ = _react;
        LOCAL_LOG << "setting react_on_unassigned_udp_port_: " << _react;
    }
}

[[nodiscard]] bool socket_manager::await_connectable(std::string const& _app, std::chrono::milliseconds _timeout) {
    // fake_tcp_acceptor_handle need to outlive mtx_ so declare it before
    std::vector<std::shared_ptr<fake_tcp_acceptor_handle>> handles_to_hold;
    auto lock = std::unique_lock(mtx_);
    return connectable_cv_.wait_for(lock, _timeout, [&, this] {
        // tcp endpoints should be sufficient
        // Potential point of problem in mixed mode
        for (auto const& ep_ac : ep_to_acceptor_states_) {
            if (auto const acceptor = ep_ac.second.lock()) {
                handles_to_hold.push_back(acceptor);
                if (acceptor->get_app_name() == _app) {
                    return acceptor->is_awaiting_connection();
                }
            }
        }
        return false;
    });
}

[[nodiscard]] bool socket_manager::await_acceptor(boost::asio::ip::tcp::endpoint const& _ep, std::chrono::milliseconds _timeout) {
    std::shared_ptr<fake_tcp_acceptor_handle> handle_to_hold;
    auto lock = std::unique_lock(mtx_);
    return connectable_cv_.wait_for(lock, _timeout, [&, this] {
        auto const it = ep_to_acceptor_states_.find(_ep);
        if (it == ep_to_acceptor_states_.end()) {
            return false;
        }
        if (auto const acceptor = it->second.lock()) {
            handle_to_hold = acceptor;
            return acceptor->is_awaiting_connection();
        }
        return false;
    });
}

[[nodiscard]] bool socket_manager::await_connection(std::string const& _client, std::string const& _server,
                                                    std::chrono::milliseconds _timeout) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->wait_for_connection(_timeout);
}

void socket_manager::awaiting() {
    connectable_cv_.notify_all();
}

size_t socket_manager::count_established_connections(std::string const& _client, std::string const& _server) {
    return get_or_create_connection(_client, _server)->count();
}

[[nodiscard]] std::optional<socket_type> socket_manager::get_connection_socket_type(std::string const& _client,
                                                                                    std::string const& _server) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->get_socket_type();
}

void socket_manager::report_on_connect(std::string const& _app_name, std::vector<boost::system::error_code> _next_errors) {
    auto const lock = std::scoped_lock(mtx_);
    auto& errors = app_to_next_connection_errors_[_app_name];
    errors.reserve(errors.size() + _next_errors.size());
    std::move(_next_errors.begin(), _next_errors.end(), std::back_inserter(errors));
}

void socket_manager::ignore_connections(std::string const& _app_name, size_t _number_of_ignored_connections) {
    auto const lock = std::scoped_lock(mtx_);
    app_name_to_ignore_connections_count_[_app_name] = _number_of_ignored_connections;
}

void socket_manager::set_ignore_connections(std::string const& _app_name, bool _ignore_connections) {
    auto const lock = std::scoped_lock(mtx_);
    if (_ignore_connections) {
        connections_to_ignore_.insert(_app_name);
    } else {
        connections_to_ignore_.erase(_app_name);
    }
}

void socket_manager::hold_connections(boost::asio::ip::tcp::endpoint const& _ep) {
    auto const lock = std::scoped_lock(mtx_);
    connections_to_hold_.insert(_ep);
}

bool socket_manager::await_held_connection(boost::asio::ip::tcp::endpoint const& _ep, std::chrono::milliseconds _timeout) {
    auto lock = std::unique_lock(mtx_);
    return held_connections_cv_.wait_for(lock, _timeout, [&] {
        auto const it = held_connections_.find(_ep);
        return it != held_connections_.end() && !it->second.empty();
    });
}

void socket_manager::release_held_connections(boost::asio::ip::tcp::endpoint const& _ep, std::optional<boost::system::error_code> _error) {
    std::vector<held_connection> its_held;
    {
        auto const lock = std::scoped_lock(mtx_);
        connections_to_hold_.erase(_ep);
        if (auto const it = held_connections_.find(_ep); it != held_connections_.end()) {
            its_held.swap(it->second);
        }
    }
    for (auto& its_connection : its_held) {
        auto its_socket = std::dynamic_pointer_cast<fake_tcp_socket_handle>(its_connection.socket_.lock());
        if (!its_socket) {
            continue;
        }
        if (_error) {
            its_connection.handler_(*_error);
        } else {
            connect(its_connection.endpoint_, *its_socket, std::move(its_connection.handler_));
        }
    }
}

void socket_manager::set_ignore_ip(boost::asio::ip::address _ip, bool _ignore_connections) {
    std::scoped_lock lock(mtx_);
    if (_ignore_connections) {
        ignored_networks_.insert(_ip);
    } else {
        ignored_networks_.erase(_ip);
    }
}

void socket_manager::set_block_udp_messages(boost::asio::ip::address _ip, bool _block) {
    std::scoped_lock lock(mtx_);
    bool& current = block_udp_messages_[_ip];
    if (current != _block) {
        current = _block;
        LOCAL_LOG << __func__ << ": setting block udp message to/from " << _ip << ": " << _block;
    }
}

[[nodiscard]] bool socket_manager::delay_message_processing(std::string const& _client, std::string const& _server, bool _delay,
                                                            socket_role _role) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->delay_message_processing(_delay, _role);
}
[[nodiscard]] bool socket_manager::delay_boardnet_completion(std::string const& _client, std::string const& _server, bool _delay,
                                                             socket_role _role) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->delay_boardnet_completion(_delay, _role);
}
[[nodiscard]] size_t socket_manager::held_boardnet_completion_count(std::string const& _client, std::string const& _server,
                                                                    socket_role _role) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->held_boardnet_completion_count(_role);
}

[[nodiscard]] bool socket_manager::delay_sending(std::string const& _client, std::string const& _server, bool _delay, socket_role _role) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->delay_sending(_delay, _role);
}

[[nodiscard]] bool socket_manager::delay_boardnet_sending(boost::asio::ip::udp::endpoint const& _ep, bool _delay) {
    std::shared_ptr<fake_udp_socket_handle> udp_handle;
    {
        std::scoped_lock lock(mtx_);
        udp_sending_delay_[_ep] = _delay;
        auto const ep_it = endpoint_udp_to_fd_.find(_ep);
        if (ep_it == endpoint_udp_to_fd_.end()) {
            LOCAL_LOG << "sender endpoint not bound yet, delay will be applied on bind: " << _ep;
            return true;
        }
        auto const h_it = fd_to_handle_.find(ep_it->second);
        if (h_it == fd_to_handle_.end()) {
            return false;
        }
        udp_handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(h_it->second.lock());
    }
    if (!udp_handle) {
        return false;
    }
    LOCAL_LOG << "delaying sending on UDP socket (sender endpoint): " << _ep;
    udp_handle->delay_message_processing(_delay);
    return true;
}

[[nodiscard]] bool socket_manager::set_ignore_inner_close(std::string const& _client, bool _ignore_in_client, std::string const& _server,
                                                          bool _ignore_in_server) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->set_ignore_inner_close(_ignore_in_client, _ignore_in_server);
}

void socket_manager::set_ignore_nothing_to_read_from(std::string const& _client, std::string const& _server, socket_role _role,
                                                     bool _ignore) {
    auto connection = get_or_create_connection(_client, _server);
    connection->set_ignore_nothing_to_read_from(_role, _ignore);
}

[[nodiscard]] bool socket_manager::block_on_close_for(std::string const& _client,
                                                      std::optional<std::chrono::milliseconds> _client_block_time,
                                                      std::string const& _server,
                                                      std::optional<std::chrono::milliseconds> _server_block_time) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->block_on_close_for(_client_block_time, _server_block_time);
}

void socket_manager::clear_command_record(std::string const& _client, std::string const& _server) {
    auto connection = get_or_create_connection(_client, _server);
    connection->clear_command_record();
}

bool socket_manager::setup_data_pipe(std::string const& _client, std::string const& _server, socket_role _applied_on,
                                     std::shared_ptr<data_pipe> const& _pipe) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->setup_data_pipe(_pipe, _applied_on);
}

[[nodiscard]] bool socket_manager::wait_for_command(std::string const& _client, std::string const& _server, protocol::id_e _id,
                                                    socket_role _waiting, std::chrono::milliseconds _timeout) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->wait_for_command(_id, _waiting, _timeout);
}

[[nodiscard]] bool socket_manager::wait_for_last_command(std::string const& _client, std::string const& _server, socket_role _waiting,
                                                         protocol::id_e _id, std::chrono::milliseconds _timeout) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->wait_for_last_command(_id, _waiting, _timeout);
}

connection_drop_watch socket_manager::watch_connection_drop(std::string const& _client, std::string const& _server) {
    auto connection = get_or_create_connection(_client, _server);
    auto const baseline = connection->disconnect_count();
    return connection_drop_watch{connection, baseline};
}

void socket_manager::set_ignore_broken_pipe(std::string const& _app_name, bool _set) {
    auto const lock = std::scoped_lock(mtx_);
    if (_set) {
        ignore_broken_pipe_.insert(_app_name);
    } else {
        ignore_broken_pipe_.erase(_app_name);
    }
}

bool socket_manager::ignore_broken_pipe(fake_tcp_socket_handle const& _handle) {
    auto const lock = std::scoped_lock(mtx_);
    auto app_name = _handle.get_app_name();
    auto const it = ignore_broken_pipe_.find(app_name);
    if (it == ignore_broken_pipe_.end()) {
        return false;
    }

    LOCAL_LOG << "ignoring broken_pipe for app: " << app_name;
    return true;
}

std::future<protocol::id_e> socket_manager::drop_command_once(std::string const& _from, std::string const& _to, protocol::id_e _id) {
    std::shared_ptr<std::promise<protocol::id_e>> blocked_promise{std::make_shared<std::promise<protocol::id_e>>()};
    auto fut = blocked_promise->get_future();
    set_custom_command_handler(_from, _to, [this, blocked_promise, _id, from = _from, to = _to](command_message const& _cmd) {
        if (_cmd.id_ == _id) {
            blocked_promise->set_value(_id);
            // reset handler
            set_custom_command_handler(from, to, nullptr);
            return true;
        }
        return false;
    });

    return fut;
}

bool socket_manager::inject_command_tcp(std::string const& _client, std::string const& _server, std::vector<unsigned char>& _payload,
                                        socket_role _target_role) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->inject_command(_payload, _target_role);
}

bool socket_manager::inject_message_tcp(std::string const& _client, std::string const& _server, std::vector<unsigned char>& _payload) {
    auto connection = get_or_create_connection(_client, _server);
    return connection->inject_message(_payload);
}

bool socket_manager::inject_message_udp(boost::asio::ip::udp::endpoint _src, boost::asio::ip::udp::endpoint _dst,
                                        std::vector<unsigned char>& _payload) {
    auto const lock = std::scoped_lock(mtx_);

    for (auto const& ep_fd : endpoint_udp_to_fd_) {
        auto const& [endpoint, fd] = ep_fd;
        if (endpoint.address() == _dst.address() && endpoint.port() == _dst.port()) {
            if (auto const h_it = fd_to_handle_.find(fd); h_it != fd_to_handle_.end()) {
                if (auto udp_handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(h_it->second.lock()); udp_handle) {
                    udp_handle->consume(_payload, _src, _dst);
                    return true;
                }
            }
        }
    }
    return false;
}

bool socket_manager::inject_message_udp_multicast(boost::asio::ip::udp::endpoint _src, boost::asio::ip::udp::endpoint _dst,
                                                  std::vector<unsigned char>& _payload) {
    std::vector<std::shared_ptr<fake_socket_handle>> multicast_group;
    {
        auto const lock = std::scoped_lock(mtx_);
        if (auto it_multicast = multicast_to_fds_.find(_dst.address()); it_multicast != multicast_to_fds_.end()) {
            for (auto const& fd : it_multicast->second) {
                if (auto handle_it = fd_to_handle_.find(fd); handle_it != fd_to_handle_.end()) {
                    if (auto shared_handle = handle_it->second.lock(); shared_handle) {
                        multicast_group.push_back(shared_handle);
                    }
                }
            }
        }

        if (multicast_group.empty()) {
            LOCAL_LOG << "No receivers found for multicast address: " << _dst.address();
            return false;
        }
    }

    for (auto const& handle : multicast_group) {
        if (auto udp_handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(handle); udp_handle) {
            udp_handle->consume(_payload, _src, _dst);
        }
    }
    return true;
}

void socket_manager::set_custom_command_handler(std::string const& _client, std::string const& _server,
                                                vsomeip_command_handler const& _handler, socket_role _sender) {
    auto connection = get_or_create_connection(_client, _server);
    connection->set_custom_command_handler(_handler, _sender);
}
void socket_manager::on_disconnect(std::string const& _one, std::string const& _two, socket_role _closing) {
    auto connection = _closing == socket_role::server ? get_or_create_connection(_two, _one) : get_or_create_connection(_one, _two);
    // A live socket torn down is a drop edge; record it and wake waiters.
    connection->record_disconnect();
}

void socket_manager::join_multicast_group(boost::asio::ip::address _multicast, fd_t _fd, std::string _app_name) {
    auto const lock = std::scoped_lock(mtx_);
    if (auto it_router = ignore_all_multicast_joins_.find(_app_name); it_router != ignore_all_multicast_joins_.end()) {
        return;
    }

    if (auto it_address = multicast_to_fds_.find(_multicast); it_address != multicast_to_fds_.end()) {
        if (auto handle = it_address->second.find(_fd); handle == it_address->second.end()) {
            it_address->second.insert(_fd);
        }
    } else {
        multicast_to_fds_[_multicast].insert(_fd);
    }

    multicast_join_cv_.notify_all();
}

[[nodiscard]] bool socket_manager::await_multicast_join(boost::asio::ip::address const& _multicast, size_t _min_count,
                                                        std::chrono::milliseconds _timeout) {
    auto lock = std::unique_lock(mtx_);
    return multicast_join_cv_.wait_for(lock, _timeout, [&] {
        auto it = multicast_to_fds_.find(_multicast);
        return it != multicast_to_fds_.end() && it->second.size() >= _min_count;
    });
}

void socket_manager::leave_multicast_group(boost::asio::ip::address _multicast, fd_t _fd) {
    auto const lock = std::scoped_lock(mtx_);
    if (auto it_address = multicast_to_fds_.find(_multicast); it_address != multicast_to_fds_.end()) {
        if (auto handle = it_address->second.find(_fd); handle != it_address->second.end()) {
            it_address->second.erase(_fd);
        }
        if (it_address->second.empty()) {
            multicast_to_fds_.erase(it_address);
        }
    }
    multicast_join_cv_.notify_all();
}

[[nodiscard]] bool socket_manager::await_multicast_leave(boost::asio::ip::address const& _multicast, size_t _max_count,
                                                         std::chrono::milliseconds _timeout) {
    auto lock = std::unique_lock(mtx_);
    return multicast_join_cv_.wait_for(lock, _timeout, [&] {
        auto it = multicast_to_fds_.find(_multicast);
        return it == multicast_to_fds_.end() || it->second.size() <= _max_count;
    });
}

namespace {
bool matches(udp_party const& _party, boost::asio::ip::udp::endpoint const& _ep, std::optional<std::string> const& _app_name) {
    return (!_party.endpoint_ || *_party.endpoint_ == _ep) && (!_party.app_name_ || _party.app_name_ == _app_name);
}
}

std::optional<std::string> socket_manager::resolve_udp_app_unlocked(boost::asio::ip::udp::endpoint const& _ep,
                                                                    std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive) const {
    fd_t fd{0};
    if (auto const it = endpoint_udp_to_fd_.find(_ep); it != endpoint_udp_to_fd_.end()) {
        fd = it->second;
    }
    if (fd == 0) {
        return std::nullopt;
    }
    if (auto const h_it = fd_to_handle_.find(fd); h_it != fd_to_handle_.end()) {
        if (auto handle = h_it->second.lock(); handle) {
            auto its_app_name = handle->get_app_name();
            _keep_alive.push_back(std::move(handle));
            return its_app_name;
        }
    }
    return std::nullopt;
}

std::vector<std::shared_ptr<fake_udp_socket_handle>> socket_manager::resolve_multicast_group(boost::asio::ip::udp::endpoint const& _src,
                                                                                             boost::asio::ip::udp::endpoint const& _dst,
                                                                                             bool& _blocked) {
    std::vector<std::shared_ptr<fake_udp_socket_handle>> group;
    std::vector<std::shared_ptr<fake_socket_handle>> keep_alive; // cannot hold mtx_ while destroying handle!
    std::scoped_lock lock(mtx_);
    _blocked = block_udp_messages_[_src.address()] || block_udp_messages_[_dst.address()];
    if (_blocked) {
        return group;
    }
    if (auto it_multicast = multicast_to_fds_.find(_dst.address()); it_multicast != multicast_to_fds_.end()) {
        for (auto const& fd : it_multicast->second) {
            if (auto handle_it = fd_to_handle_.find(fd); handle_it != fd_to_handle_.end()) {
                auto its_handle = handle_it->second.lock();
                if (!its_handle) {
                    continue;
                }
                if (auto udp_handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(its_handle); udp_handle) {
                    group.push_back(std::move(udp_handle));
                }
                keep_alive.push_back(std::move(its_handle));
            }
        }
    }
    return group;
}

std::vector<std::shared_ptr<fake_udp_socket_handle>>
socket_manager::find_multicast_members(boost::asio::ip::address const& _address,
                                       [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) const {
    std::vector<std::shared_ptr<fake_udp_socket_handle>> members;
    if (auto it = multicast_to_fds_.find(_address); it != multicast_to_fds_.end()) {
        for (auto const& fd : it->second) {
            if (auto h_it = fd_to_handle_.find(fd); h_it != fd_to_handle_.end()) {
                if (auto handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(h_it->second.lock()); handle) {
                    members.push_back(handle);
                }
            }
        }
    }
    return members;
}

std::shared_ptr<fake_udp_socket_handle> socket_manager::find_multicast_member(boost::asio::ip::address const& _address,
                                                                              std::string const& _app_name,
                                                                              std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive,
                                                                              std::scoped_lock<std::mutex> const& _lock) const {
    std::shared_ptr<fake_udp_socket_handle> found;
    for (auto const& member : find_multicast_members(_address, _lock)) {
        if (member->get_app_name() == _app_name) {
            found = member;
        }
        _keep_alive.push_back(member);
    }
    return found;
}

[[nodiscard]] bool socket_manager::set_udp_data_pipe(udp_party _sender, udp_party _receiver, std::shared_ptr<data_pipe> const& _pipe) {
    // Real multicast has no point-to-point channel to narrow: a receiver that unambiguously targets one
    // group member (a literal multicast address + app_name_) can only ever be reached via the per-recipient
    // path, which itself requires an unconstrained sender (see find_member_pipe()) -- a constrained sender
    // here could never match anything there. Note this is *not* about app_name_ alone: a receiver named only
    // by app_name_ (endpoint_ unset) is perfectly valid with a constrained sender too -- it's simply a
    // unicast rule (matched via find_next_pipe()), never reached by the multicast-only per-member lookup,
    // which itself requires an unconstrained sender regardless of receiver shape.
    if (_receiver.app_name_ && _receiver.endpoint_ && _receiver.endpoint_->address().is_multicast()
        && (_sender.endpoint_ || _sender.app_name_)) {
        LOCAL_LOG << "rejecting udp_pipe_rule: a per-recipient multicast receiver cannot be narrowed by sender -- "
                     "use udp_party::any() as sender";
        return false;
    }

    {
        std::scoped_lock lock(mtx_);
        auto const it = std::find_if(udp_pipe_rules_.begin(), udp_pipe_rules_.end(), [&](udp_pipe_rule const& _rule) {
            return (_rule.sender_.endpoint_ == _sender.endpoint_ && _rule.sender_.app_name_ == _sender.app_name_
                    && _rule.receiver_.endpoint_ == _receiver.endpoint_ && _rule.receiver_.app_name_ == _receiver.app_name_)
                    || (_rule.pipe_.get() == _pipe.get());
        });
        if (it != udp_pipe_rules_.end()) {
            LOCAL_LOG << "[ERROR] udp pipe rules are not expected to be removed! Doing so might lead to a circuit in udp delivery";
            return false;
        } else {
            udp_pipe_rules_.push_back({_sender, _receiver, _pipe});
        }
    }

    _pipe->init([weak_self = weak_from_this(), weak_pipe = std::weak_ptr<data_pipe>(_pipe)] {
        auto self = weak_self.lock();
        auto pipe = weak_pipe.lock();
        if (self && pipe) {
            self->flush_pipe(pipe);
        }
    });

    return true;
}

bool socket_manager::send_someip(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                                 boost::asio::ip::udp::endpoint _dst) {
    if (_dst.address().is_multicast()) {
        return send_someip_to_multicast(_buffer, _src, _dst);
    } else {
        return send_someip_to_peer(_buffer, _src, _dst);
    }
}

bool socket_manager::send_someip_to_multicast(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                                              boost::asio::ip::udp::endpoint _dst) {
    std::vector<std::shared_ptr<data_pipe>> pipes;
    std::vector<std::shared_ptr<fake_socket_handle>> keep_alive; // cannot hold mtx_ while destroying handle!
    {
        std::scoped_lock lock(mtx_);
        if (block_udp_messages_[_src.address()] || block_udp_messages_[_dst.address()]) {
            LOCAL_LOG << " message from " << _src << " to " << _dst << " blocked";
            return !react_on_unassigned_udp_port_;
        }
        route_multicast_datagram(nullptr, _buffer, _src, _dst, lock, pipes, keep_alive);
    }
    for (auto const& pipe : pipes) {
        flush_pipe(pipe);
    }
    return true;
}
bool socket_manager::send_someip_to_peer(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                                         boost::asio::ip::udp::endpoint _dst) {
    std::shared_ptr<data_pipe> matched_pipe;
    std::shared_ptr<fake_socket_handle> shared_handle;
    std::vector<std::shared_ptr<fake_socket_handle>> keep_alive; // cannot hold mtx_ while destroying handle!
    {
        std::scoped_lock lock(mtx_);
        if (block_udp_messages_[_src.address()] || block_udp_messages_[_dst.address()]) {
            LOCAL_LOG << " message from " << _src << " to " << _dst << " blocked";
            return !react_on_unassigned_udp_port_;
        }
        if (matched_pipe = find_next_pipe(nullptr, _src, _dst, lock, keep_alive); matched_pipe) {
            control_data_t data{.buffer_ = _buffer, .addresses_ = std::optional<addresses>{{.src_ = _src, .dst_ = _dst}}};
            matched_pipe->add_data(data);
        } else {
            return deliver_udp_to_peer(_buffer, _src, _dst, shared_handle, lock);
        }
    }
    flush_pipe(matched_pipe);
    return true;
}

void socket_manager::flush_pipe(std::shared_ptr<data_pipe> const& _pipe) {
    // lock the drainage of the pipe to avoid parallel flushings to interleave
    std::shared_ptr<fake_socket_handle> shared_handle;
    std::vector<std::shared_ptr<data_pipe>> pipes;
    std::vector<std::shared_ptr<fake_socket_handle>> keep_alive; // cannot hold mtx_ while destroying handle!
    {
        std::scoped_lock lock(mtx_);
        control_data_t forwarded;
        while (_pipe->fetch_data(forwarded)) {
            if (!forwarded.addresses_) {
                LOCAL_LOG << "[WARNING] dropping a gated udp datagram with no addresses: only the tcp pipe stores address-less data, "
                             "so something else is writing into a udp_pipe_rule pipe";
                continue;
            }
            auto const& [src, dst] = *forwarded.addresses_;
            if (block_udp_messages_[src.address()] || block_udp_messages_[dst.address()]) {
                LOCAL_LOG << " message from " << src << " to " << dst << " blocked";
                continue;
            }
            if (dst.address().is_multicast()) {
                route_multicast_datagram(_pipe, forwarded.buffer_, src, dst, lock, pipes, keep_alive);
                continue;
            }
            auto next_pipe = find_next_pipe(_pipe, src, dst, lock, keep_alive);
            if (next_pipe) {
                next_pipe->add_data(forwarded);
                pipes.push_back(next_pipe);
            } else {
                deliver_udp_to_peer(forwarded.buffer_, src, dst, shared_handle, lock);
            }
        }
    }
    for (auto const& pipe : pipes) {
        flush_pipe(pipe);
    }
}

std::shared_ptr<data_pipe> socket_manager::find_next_pipe(std::shared_ptr<data_pipe> const& _last, boost::asio::ip::udp::endpoint _src,
                                                          boost::asio::ip::udp::endpoint _dst,
                                                          [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock,
                                                          std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive) const {
    auto const src_app = resolve_udp_app_unlocked(_src, _keep_alive);
    auto const dst_app = resolve_udp_app_unlocked(_dst, _keep_alive);

    auto itB = _last == nullptr ? udp_pipe_rules_.begin()
                                : std::find_if(udp_pipe_rules_.begin(), udp_pipe_rules_.end(),
                                               [_last](auto const& _rule) { return _last.get() == _rule.pipe_.get(); });
    if (_last != nullptr && itB != udp_pipe_rules_.end()) {
        ++itB;
    }

    if (auto const it = std::find_if(itB, udp_pipe_rules_.end(),
                                     [&](udp_pipe_rule const& _rule) {
                                         return matches(_rule.sender_, _src, src_app) && matches(_rule.receiver_, _dst, dst_app);
                                     });
        it != udp_pipe_rules_.end()) {
        return it->pipe_;
    }

    return nullptr;
}

std::shared_ptr<data_pipe> socket_manager::find_towards_group_pipe(boost::asio::ip::udp::endpoint const& _src,
                                                                   boost::asio::ip::udp::endpoint const& _dst,
                                                                   std::shared_ptr<data_pipe> const& _last,
                                                                   [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock,
                                                                   std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive) const {
    auto const src_app = resolve_udp_app_unlocked(_src, _keep_alive);

    auto itB = _last == nullptr ? udp_pipe_rules_.begin()
                                : std::find_if(udp_pipe_rules_.begin(), udp_pipe_rules_.end(),
                                               [&_last](auto const& _rule) { return _last.get() == _rule.pipe_.get(); });
    if (_last != nullptr && itB != udp_pipe_rules_.end()) {
        ++itB;
    }

    auto const it = std::find_if(itB, udp_pipe_rules_.end(), [&](udp_pipe_rule const& _rule) {
        if (_rule.receiver_.app_name_) {
            return false; // per-member rule, not a towards-the-group rule
        }
        if (_rule.receiver_.endpoint_ && *_rule.receiver_.endpoint_ != _dst) {
            return false; // pinned to an unrelated (unicast) endpoint, not this multicast group
        }
        return matches(_rule.sender_, _src, src_app);
    });
    return it != udp_pipe_rules_.end() ? it->pipe_ : nullptr;
}

std::shared_ptr<data_pipe> socket_manager::find_member_pipe(std::string const& _app_name, boost::asio::ip::udp::endpoint const& _dst,
                                                            std::shared_ptr<data_pipe> const& _last,
                                                            [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) const {
    auto itB = _last == nullptr ? udp_pipe_rules_.begin()
                                : std::find_if(udp_pipe_rules_.begin(), udp_pipe_rules_.end(),
                                               [&_last](auto const& _rule) { return _last.get() == _rule.pipe_.get(); });
    if (_last != nullptr && itB != udp_pipe_rules_.end()) {
        ++itB;
    }

    auto const it = std::find_if(itB, udp_pipe_rules_.end(), [&](udp_pipe_rule const& _rule) {
        return !_rule.sender_.endpoint_ && !_rule.sender_.app_name_ && _rule.receiver_.app_name_ && *_rule.receiver_.app_name_ == _app_name
                && (!_rule.receiver_.endpoint_ || *_rule.receiver_.endpoint_ == _dst);
    });
    return it != udp_pipe_rules_.end() ? it->pipe_ : nullptr;
}

std::optional<std::string> socket_manager::find_rule_receiver_app_name(std::shared_ptr<data_pipe> const& _pipe,
                                                                       [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) const {
    auto const it = std::find_if(udp_pipe_rules_.begin(), udp_pipe_rules_.end(),
                                 [&](udp_pipe_rule const& _rule) { return _rule.pipe_.get() == _pipe.get(); });
    return it != udp_pipe_rules_.end() ? it->receiver_.app_name_ : std::nullopt;
}

void socket_manager::route_multicast_datagram(std::shared_ptr<data_pipe> const& _last, std::vector<unsigned char> const& _buffer,
                                              boost::asio::ip::udp::endpoint const& _src, boost::asio::ip::udp::endpoint const& _dst,
                                              std::scoped_lock<std::mutex> const& _lock,
                                              std::vector<std::shared_ptr<data_pipe>>& _next_pipes,
                                              std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive) {
    // _last's own registered shape tells us, unambiguously, whether it was a towards-the-group rule (any
    // sender constraint) or a per-member rule (receiver_.app_name_ set) -- no separate state needs to be
    // threaded through the recursion.
    auto const member_app_name = _last ? find_rule_receiver_app_name(_last, _lock) : std::nullopt;

    // per-member: keep chaining further rules for the *same* member before delivering for real.
    if (member_app_name) {
        if (auto pipe = find_member_pipe(*member_app_name, _dst, _last, _lock); pipe) {
            control_data_t data{.buffer_ = _buffer, .addresses_ = std::optional<addresses>{{.src_ = _src, .dst_ = _dst}}};
            pipe->add_data(data);
            _next_pipes.push_back(pipe);
            return;
        }
        deliver_to_multicast_member(_buffer, _src, _dst, *member_app_name, _keep_alive, _lock);
        return;
    }

    // towards-the-group: one combined registration-order chain, exactly like find_next_pipe() for unicast --
    // a rule's sender constraint (any() or scoped) plays no part in ordering, only when it was registered.
    if (auto pipe = find_towards_group_pipe(_src, _dst, _last, _lock, _keep_alive); pipe) {
        control_data_t data{.buffer_ = _buffer, .addresses_ = std::optional<addresses>{{.src_ = _src, .dst_ = _dst}}};
        pipe->add_data(data);
        _next_pipes.push_back(pipe);
        return;
    }

    // towards-the-group exhausted -- fan out to the group's *current* members (resolved only now, not up
    // front, so membership changes while the datagram was held are reflected here).
    fan_out_to_multicast_members(_buffer, _src, _dst, _lock, _keep_alive, _next_pipes);
}

void socket_manager::fan_out_to_multicast_members(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint const& _src,
                                                  boost::asio::ip::udp::endpoint const& _dst,
                                                  [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock,
                                                  std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive,
                                                  std::vector<std::shared_ptr<data_pipe>>& _next_pipes) {
    for (auto const& member : find_multicast_members(_dst.address(), _lock)) {
        _keep_alive.push_back(member);
        auto const app_name = member->get_app_name();
        if (auto pipe = find_member_pipe(app_name, _dst, nullptr, _lock); pipe) {
            control_data_t data{.buffer_ = _buffer, .addresses_ = std::optional<addresses>{{.src_ = _src, .dst_ = _dst}}};
            pipe->add_data(data);
            _next_pipes.push_back(pipe);
        } else {
            member->consume(_buffer, _src, _dst);
        }
    }
}

void socket_manager::deliver_to_multicast_member(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint const& _src,
                                                 boost::asio::ip::udp::endpoint const& _dst, std::string const& _app_name,
                                                 std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive,
                                                 std::scoped_lock<std::mutex> const& _lock) {
    if (auto member = find_multicast_member(_dst.address(), _app_name, _keep_alive, _lock); member) {
        member->consume(_buffer, _src, _dst);
    } else {
        LOCAL_LOG << "multicast member " << _app_name << " no longer present for delivery from " << _src << " to " << _dst;
    }
}

bool socket_manager::deliver_udp_to_peer(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                                         boost::asio::ip::udp::endpoint _dst, std::shared_ptr<fake_socket_handle>& _shared_handle,
                                         [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    fd_t fd{0};
    if (auto endpoint_it = endpoint_udp_to_fd_.find(_dst); endpoint_it != endpoint_udp_to_fd_.end()) {
        fd = endpoint_it->second;
    }
    if (auto handle = fd_to_handle_.find(fd); handle != fd_to_handle_.end()) {
        if (_shared_handle = handle->second.lock(); _shared_handle) {
            if (auto udp_handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(_shared_handle); udp_handle) {
                udp_handle->consume(_buffer, _src, _dst);
                return true;
            }
        }
    }
    LOCAL_LOG << "Delivery of UDP from" << _src << " to " << _dst << " failed. Destination not found";
    // if we reach this point -> no corresponding endpoint found -> configuration matters
    return !react_on_unassigned_udp_port_;
}

bool socket_manager::deliver_udp_someip(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                                        boost::asio::ip::udp::endpoint _dst) {
    if (_dst.address().is_multicast()) {
        LOCAL_LOG << " trying to send multicast message from " << _src << " to " << _dst;
        bool blocked{false};
        auto const multicast_group = resolve_multicast_group(_src, _dst, blocked);
        if (blocked) {
            LOCAL_LOG << " message from " << _src << " to " << _dst << " blocked";
            return true;
        }

        for (auto const& handle : multicast_group) {
            handle->consume(_buffer, _src, _dst);
        }
        return true;
    } else {
        LOCAL_LOG << " trying to send unicast message from " << _src << " to " << _dst;
        std::shared_ptr<fake_socket_handle> shared_handle;
        auto lock = std::unique_lock(mtx_);
        if (block_udp_messages_[_src.address()] || block_udp_messages_[_dst.address()]) {
            LOCAL_LOG << " message from " << _src << " to " << _dst << " blocked";
            return !react_on_unassigned_udp_port_;
        }
        fd_t fd{0};
        if (auto endpoint_it = endpoint_udp_to_fd_.find(_dst); endpoint_it != endpoint_udp_to_fd_.end()) {
            fd = endpoint_it->second;
        }
        if (auto handle = fd_to_handle_.find(fd); handle != fd_to_handle_.end()) {
            if (shared_handle = handle->second.lock(); shared_handle) {
                if (auto udp_handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(shared_handle); udp_handle) {
                    udp_handle->consume(_buffer, _src, _dst);
                    return true;
                }
            }
        }
        // if we reach this point -> no corresponding endpoint found -> configuration matters
        return !react_on_unassigned_udp_port_;
    }
}

bool socket_manager::insert_udp_recv_error(const boost::asio::ip::udp::endpoint& _endpoint, boost::system::error_code _ec) {
    std::shared_ptr<fake_udp_socket_handle> handle; // cannot hold mtx_ while destroying handle!
    std::scoped_lock lock(mtx_);
    if (auto fd_it = endpoint_udp_to_fd_.find(_endpoint); fd_it != endpoint_udp_to_fd_.end()) {
        auto& [endpoint, fd] = *fd_it;
        if (auto handle_it = fd_to_handle_.find(fd); handle_it != fd_to_handle_.end()) {
            auto [fd, weak_handle] = *handle_it;
            handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(weak_handle.lock());
            if (handle) {
                handle->stash_recv_ec(_ec);
                return true;
            }
        }
    }
    return false;
}

bool socket_manager::insert_udp_send_error(const boost::asio::ip::udp::endpoint& _endpoint, boost::system::error_code _ec) {
    std::shared_ptr<fake_udp_socket_handle> handle; // cannot hold mtx_ while destroying handle!
    std::scoped_lock lock(mtx_);
    if (auto fd_it = endpoint_udp_to_fd_.find(_endpoint); fd_it != endpoint_udp_to_fd_.end()) {
        auto& [endpoint, fd] = *fd_it;
        if (auto handle_it = fd_to_handle_.find(fd); handle_it != fd_to_handle_.end()) {
            auto [fd, weak_handle] = *handle_it;
            handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(weak_handle.lock());
            if (handle) {
                handle->stash_send_ec(_ec);
                return true;
            }
        }
    }
    return false;
}

void socket_manager::ignore_router_all_multicast_joins(std::string _router, bool _ignore) {
    auto const lock = std::scoped_lock(mtx_);
    auto router_it = ignore_all_multicast_joins_.find(_router);
    if (router_it != ignore_all_multicast_joins_.end() && !_ignore) {
        ignore_all_multicast_joins_.erase(_router);
    } else if (_ignore) {
        ignore_all_multicast_joins_.insert(_router);
    }
}

void socket_manager::set_netlink_connector_state(std::string const& _client, fake_netlink_connector::state_e _state) {
    std::scoped_lock lock(mtx_);
    auto const it_context = name_to_context_.find(_client);
    if (it_context == name_to_context_.end()) {
        LOCAL_LOG << "[Warning] No context for application: " << _client << " yet, stashing state";
        stashed_netconn_states_[_client] = _state;
        return;
    }
    auto netlink_connector = context_to_netlink_conn_.find(it_context->second);
    if (netlink_connector == context_to_netlink_conn_.end()) {
        LOCAL_LOG << "[Warning] application " << _client << " does not (yet) have a netlink connector associated. Stashing state";
        stashed_netconn_states_[_client] = _state;
        return;
    }
    if (auto netconn_lock = netlink_connector->second.lock(); netconn_lock) {
        netconn_lock->set_state(_state);
    }
}

void socket_manager::allow_ip_address_to_external(boost::asio::ip::address _ip, bool _allow) {
    // The connections promote their socket handles while being blocked/disconnected, so they are
    // only used after mtx_ is released: cannot hold mtx_ while destroying handle.
    std::vector<std::shared_ptr<app_connection>> its_connections;
    std::vector<std::shared_ptr<fake_socket_handle>> its_handles;
    {
        std::scoped_lock lock(mtx_);
        for (auto const& [app_name, conn] : connections_) {
            its_connections.push_back(conn);
        }
        for (auto const& [ep, fd] : endpoint_udp_to_fd_) {
            if (ep.address() == _ip) {
                if (auto it = fd_to_handle_.find(fd); it != fd_to_handle_.end()) {
                    if (auto handle = it->second.lock(); handle) {
                        its_handles.push_back(std::move(handle));
                    }
                }
            }
        }
    }
    for (auto const& conn : its_connections) {
        conn->block_reconnect_to_ip(_ip, !_allow);
        if (!_allow) {
            conn->disconnect_from(_ip);
        }
    }
    for (auto const& handle : its_handles) {
        if (auto udp_handle = std::dynamic_pointer_cast<fake_udp_socket_handle>(handle); udp_handle) {
            udp_handle->set_block_communication(!_allow);
        }
    }
}

void socket_manager::report_spinning_timer(boost::asio::io_context* _io) {
    std::scoped_lock lck(mtx_);
    auto const its_name = context_to_name_.find(_io);
    std::string const its_app = its_name != context_to_name_.end() ? its_name->second : "an unidentified application";
    LOCAL_LOG << "[ERROR] " << its_app << " keeps re-arming a timer at a deadline that had already passed";
    spinning_timer_apps_.insert(its_app);
}

std::set<std::string> socket_manager::spinning_timer_apps() const {
    std::scoped_lock lck(mtx_);
    return spinning_timer_apps_;
}

std::optional<fake_netlink_connector::state_e> socket_manager::extract_state(boost::asio::io_context* _io) {
    std::scoped_lock lck(mtx_);
    if (auto client = context_to_name_.find(_io); client != context_to_name_.end()) {
        if (auto state = stashed_netconn_states_.find(client->second); state != stashed_netconn_states_.end()) {
            auto owned_state = std::move(state->second);
            stashed_netconn_states_.erase(client->second);
            return owned_state;
        }
    }
    return std::nullopt;
}
}

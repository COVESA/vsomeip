// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "base_fake_socket_fixture.hpp"
#include "test_logging.hpp"

#include "../../../../implementation/configuration/include/configuration_plugin_impl.hpp"

#include "internal.hpp"

#include <filesystem>
#include <memory>

#define LOCAL_LOG TEST_LOG << "[fixture] "
namespace vsomeip_v3::testing {
std::shared_ptr<fake_socket_factory> base_fake_socket_fixture::factory_ = std::make_shared<fake_socket_factory>();

void base_fake_socket_fixture::SetUpTestSuite() {
    vsomeip_v3::set_abstract_factory(factory_);
}

base_fake_socket_fixture::base_fake_socket_fixture() {
    factory_->set_manager(socket_manager_);
}

base_fake_socket_fixture::~base_fake_socket_fixture() {
    // stop normal applications first, let them deregister
    for (auto& name_to_client : name_to_client_) {
        if (!name_to_client.second->is_router()) {
            name_to_client.second->stop();
        }
    }
    // stop routing applications
    for (auto& name_to_client : name_to_client_) {
        if (name_to_client.second->is_router()) {
            name_to_client.second->stop();
        }
    }
    name_to_client_.clear();
    reset_configuration_cache();
    factory_->set_manager(nullptr);
}

void base_fake_socket_fixture::TearDown() {
    if (!socket_manager_) {
        return;
    }
    for (auto const& its_app : socket_manager_->spinning_timer_apps()) {
        ADD_FAILURE() << its_app << " kept re-arming a timer at a deadline that had already passed, so it fired back to back.";
    }
}

void base_fake_socket_fixture::reset_socket_manager() {
    reset_configuration_cache();
    socket_manager_ = std::make_shared<socket_manager>();
    factory_->set_manager(socket_manager_);
}

void base_fake_socket_fixture::reset_configuration_cache() {
    configuration_plugin_impl::get().clear_configurations();
}

std::string base_fake_socket_fixture::config_path(std::string const& _file_name) {
    std::filesystem::path const its_path{_file_name};
    if (its_path.is_absolute()) {
        return _file_name;
    }
    auto const its_candidate = std::filesystem::path{FAKE_SOCKET_CONFIG_DIR} / its_path;
    std::error_code its_error;
    return std::filesystem::exists(its_candidate, its_error) ? its_candidate.string() : _file_name;
}

void base_fake_socket_fixture::use_configuration(std::string const& file_name) {
    ::setenv("VSOMEIP_CONFIGURATION", config_path(file_name).c_str(), 1);
}

void base_fake_socket_fixture::create_app(std::string const& _name) {
    name_to_client_[_name] = std::make_unique<app>(_name);
    LOCAL_LOG << "Application: " << _name << " is created";
}

app* base_fake_socket_fixture::start_client(std::string const& _name) {
    LOCAL_LOG << "Application: " << _name << " will be started";
    auto const it = name_to_client_.find(_name);
    if (it == name_to_client_.end()) {
        LOCAL_LOG << "no app created with this name";
        return nullptr;
    }
    if (!it->second->start()) {
        LOCAL_LOG << "Application: " << _name << " could not be started";
        name_to_client_.erase(_name);
    }
    LOCAL_LOG << "Application: " << _name << " is considered started";
    return it->second.get();
}

app* base_fake_socket_fixture::get_client(std::string const& _name) {
    auto const it = name_to_client_.find(_name);
    if (it == name_to_client_.end()) {
        LOCAL_LOG << "no app created with this name";
        return nullptr;
    }
    return it->second.get();
}

void base_fake_socket_fixture::stop_client(std::string const _name) {
    auto it = name_to_client_.find(_name);
    if (it == name_to_client_.end()) {
        return;
    }
    it->second->stop();
    name_to_client_.erase(_name);
}

[[nodiscard]] bool base_fake_socket_fixture::await_connectable(std::string const& _name, std::chrono::milliseconds _timeout) {
    auto const it = name_to_client_.find(_name);
    if (it == name_to_client_.end()) {
        LOCAL_LOG << "Application: " << _name << " was not created. It can not be awaited to be connectable for other clients.";
        return false;
    }
    return socket_manager_->await_connectable(_name, _timeout);
}

[[nodiscard]] bool base_fake_socket_fixture::await_multicast_join(boost::asio::ip::address const& _multicast, size_t _min_count,
                                                                  std::chrono::milliseconds _timeout) {
    return socket_manager_->await_multicast_join(_multicast, _min_count, _timeout);
}

[[nodiscard]] bool base_fake_socket_fixture::await_multicast_leave(boost::asio::ip::address const& _multicast, size_t _max_count,
                                                                   std::chrono::milliseconds _timeout) {
    return socket_manager_->await_multicast_leave(_multicast, _max_count, _timeout);
}

[[nodiscard]] bool base_fake_socket_fixture::await_connection(std::string const& _client, std::string const& _server,
                                                              std::chrono::milliseconds _timeout) {
    return socket_manager_->await_connection(_client, _server, _timeout);
}

[[nodiscard]] bool base_fake_socket_fixture::disconnect(std::string const& _client_name,
                                                        std::optional<boost::system::error_code> _client_error,
                                                        std::string const& _server_name,
                                                        std::optional<boost::system::error_code> _server_error,
                                                        socket_role _side_to_disconnect) {
    return socket_manager_->disconnect(_client_name, _client_error, _server_name, _server_error, _side_to_disconnect);
}

size_t base_fake_socket_fixture::connection_count(std::string const& _client, std::string const& _server) {
    return socket_manager_->count_established_connections(_client, _server);
}

std::optional<port_t> base_fake_socket_fixture::server_port(std::string const& _app) {
    return socket_manager_->server_port(_app);
}

void base_fake_socket_fixture::report_on_connect(std::string const& _app_name, std::vector<boost::system::error_code> _next_errors) {
    socket_manager_->report_on_connect(_app_name, std::move(_next_errors));
}

void base_fake_socket_fixture::ignore_connections(std::string const& _app_name, size_t _number_of_ignored_connections) {
    socket_manager_->ignore_connections(_app_name, _number_of_ignored_connections);
}

void base_fake_socket_fixture::set_ignore_connections(std::string const& _app_name, bool _ignore_connections) {
    socket_manager_->set_ignore_connections(_app_name, _ignore_connections);
}

void base_fake_socket_fixture::hold_connections(boost::asio::ip::tcp::endpoint const& _ep) {
    socket_manager_->hold_connections(_ep);
}

bool base_fake_socket_fixture::await_held_connection(boost::asio::ip::tcp::endpoint const& _ep, std::chrono::milliseconds _timeout) {
    return socket_manager_->await_held_connection(_ep, _timeout);
}

void base_fake_socket_fixture::release_held_connections(boost::asio::ip::tcp::endpoint const& _ep,
                                                        std::optional<boost::system::error_code> _error) {
    socket_manager_->release_held_connections(_ep, _error);
}

[[nodiscard]] bool base_fake_socket_fixture::delay_message_processing(std::string const& _client, std::string const& _server, bool _delay,
                                                                      socket_role _role) {
    return socket_manager_->delay_message_processing(_client, _server, _delay, _role);
}

[[nodiscard]] bool base_fake_socket_fixture::delay_boardnet_completion(std::string const& _client, std::string const& _server, bool _delay,
                                                                       socket_role _role) {
    return socket_manager_->delay_boardnet_completion(_client, _server, _delay, _role);
}

[[nodiscard]] size_t base_fake_socket_fixture::held_boardnet_completion_count(std::string const& _client, std::string const& _server,
                                                                              socket_role _role) {
    return socket_manager_->held_boardnet_completion_count(_client, _server, _role);
}

[[nodiscard]] bool base_fake_socket_fixture::delay_sending(std::string const& _client, std::string const& _server, bool _delay,
                                                           socket_role _role) {
    return socket_manager_->delay_sending(_client, _server, _delay, _role);
}

[[nodiscard]] bool base_fake_socket_fixture::delay_boardnet_sending(boost::asio::ip::udp::endpoint const& _ep, bool _delay) {
    return socket_manager_->delay_boardnet_sending(_ep, _delay);
}

[[nodiscard]] bool base_fake_socket_fixture::set_ignore_inner_close(std::string const& _client, bool _ignore_in_client,
                                                                    std::string const& _server, bool _ignore_in_server) {
    return socket_manager_->set_ignore_inner_close(_client, _ignore_in_client, _server, _ignore_in_server);
}

void base_fake_socket_fixture::set_ignore_nothing_to_read_from(std::string const& _client, std::string const& _server, socket_role _role,
                                                               bool _ignore) {
    return socket_manager_->set_ignore_nothing_to_read_from(_client, _server, _role, _ignore);
}

[[nodiscard]] bool base_fake_socket_fixture::block_on_close_for(std::string const& _client,
                                                                std::optional<std::chrono::milliseconds> _client_block_time,
                                                                std::string const& _server,
                                                                std::optional<std::chrono::milliseconds> _server_block_time) {
    return socket_manager_->block_on_close_for(_client, _client_block_time, _server, _server_block_time);
}

void base_fake_socket_fixture::clear_command_record(std::string const& _client, std::string const& _server) {
    socket_manager_->clear_command_record(_client, _server);
}

bool base_fake_socket_fixture::setup_data_pipe(std::string const& _client, std::string const& _server, socket_role _applied_on,
                                               std::shared_ptr<data_pipe> const& _pipe) {
    return socket_manager_->setup_data_pipe(_client, _server, _applied_on, _pipe);
}

bool base_fake_socket_fixture::set_udp_data_pipe(udp_party _sender, udp_party _receiver, std::shared_ptr<data_pipe> const& _pipe) {
    return socket_manager_->set_udp_data_pipe(std::move(_sender), std::move(_receiver), _pipe);
}

[[nodiscard]] bool base_fake_socket_fixture::wait_for_command(std::string const& _client, std::string const& _server, protocol::id_e _id,
                                                              socket_role _waiting, std::chrono::milliseconds _timeout) {
    return socket_manager_->wait_for_command(_client, _server, _id, _waiting, _timeout);
}

[[nodiscard]] bool base_fake_socket_fixture::wait_for_last_command(std::string const& _client, std::string const& _server,
                                                                   socket_role _waiting, protocol::id_e _id,
                                                                   std::chrono::milliseconds _timeout) {
    return socket_manager_->wait_for_last_command(_client, _server, _waiting, _id, _timeout);
}

[[nodiscard]] connection_drop_watch base_fake_socket_fixture::watch_connection_drop(std::string const& _client,
                                                                                    std::string const& _server) {
    return socket_manager_->watch_connection_drop(_client, _server);
}

void base_fake_socket_fixture::fail_on_bind(std::string const& _app, bool _fail) {
    socket_manager_->fail_on_bind(_app, _fail);
}
void base_fake_socket_fixture::fail_on_uds_bind(std::string const& _app, bool _fail) {
    socket_manager_->fail_on_uds_bind(_app, _fail);
}
void base_fake_socket_fixture::fail_on_udp_port_bind(port_t _port, bool _fail) {
    socket_manager_->fail_on_udp_port_bind(_port, _fail);
}
void base_fake_socket_fixture::fail_on_tcp_port_bind(port_t _port, bool _fail) {
    socket_manager_->fail_on_tcp_port_bind(_port, _fail);
}

void base_fake_socket_fixture::react_on_unassigned_udp_port(bool _react) {
    socket_manager_->react_on_unassigned_udp_port(_react);
}

void base_fake_socket_fixture::set_ignore_broken_pipe(std::string const& _app_name, bool _set) {
    socket_manager_->set_ignore_broken_pipe(_app_name, _set);
}
std::future<protocol::id_e> base_fake_socket_fixture::drop_command_once(std::string const& _from, std::string const& _to,
                                                                        protocol::id_e _id) {
    return socket_manager_->drop_command_once(_from, _to, _id);
}

void base_fake_socket_fixture::set_custom_command_handler(std::string const& _client, std::string const& _server,
                                                          vsomeip_command_handler const& _handler, socket_role _sender) {
    socket_manager_->set_custom_command_handler(_client, _server, _handler, _sender);
}

bool base_fake_socket_fixture::inject_command_tcp(std::string const& _client, std::string const& _server,
                                                  std::vector<unsigned char>& _payload, socket_role _target_role) {
    return socket_manager_->inject_command_tcp(_client, _server, _payload, _target_role);
}

bool base_fake_socket_fixture::inject_message_tcp(std::string const& _client, std::string const& _server,
                                                  std::vector<unsigned char>& _payload) {
    return socket_manager_->inject_message_tcp(_client, _server, _payload);
}

bool base_fake_socket_fixture::inject_message_udp(boost::asio::ip::udp::endpoint _src, boost::asio::ip::udp::endpoint _dst,
                                                  std::vector<unsigned char>& _payload) {
    return socket_manager_->inject_message_udp(_src, _dst, _payload);
}

bool base_fake_socket_fixture::inject_message_udp_multicast(boost::asio::ip::udp::endpoint _src, boost::asio::ip::udp::endpoint _dst,
                                                            std::vector<unsigned char>& _payload) {
    return socket_manager_->inject_message_udp_multicast(_src, _dst, _payload);
}

bool base_fake_socket_fixture::insert_udp_recv_error(const boost::asio::ip::udp::endpoint& _endpoint, boost::system::error_code _ec) {
    return socket_manager_->insert_udp_recv_error(_endpoint, _ec);
}

bool base_fake_socket_fixture::insert_udp_send_error(const boost::asio::ip::udp::endpoint& _endpoint, boost::system::error_code _ec) {
    return socket_manager_->insert_udp_send_error(_endpoint, _ec);
}

[[nodiscard]] std::optional<socket_type> base_fake_socket_fixture::get_connection_socket_type(std::string const& _client,
                                                                                              std::string const& _server) {
    return socket_manager_->get_connection_socket_type(_client, _server);
}

void base_fake_socket_fixture::ignore_router_all_multicast_joins(std::string _router, bool _ignore) {
    socket_manager_->ignore_router_all_multicast_joins(_router, _ignore);
}

void base_fake_socket_fixture::send_someip_sd_message(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint const& _src,
                                                      boost::asio::ip::udp::endpoint const& _dst) {
    // Bypasses udp_pipe_rules_ deliberately -- this injects synthetic traffic on a (possibly
    // spoofed) sender endpoint, which must land regardless of any gate a test registered on that
    // endpoint for the real application's own sends.
    socket_manager_->deliver_udp_someip(_buffer, _src, _dst);
}
}

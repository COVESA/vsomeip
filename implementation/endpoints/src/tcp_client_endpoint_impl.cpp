// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <atomic>
#include <iomanip>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/write.hpp>

#include <vsomeip/constants.hpp>
#include <vsomeip/defines.hpp>

#include "logger_ext.hpp"
#include "../include/tcp_socket.hpp"
#include "../include/boardnet_endpoint_host.hpp"
#include "../../routing/include/boardnet_routing_host.hpp"
#include "../include/tcp_client_endpoint_impl.hpp"
#include "../../utility/include/utility.hpp"
#include "../../utility/include/bithelper.hpp"

#define VSOMEIP_LOG_PREFIX "tcei"

namespace vsomeip_v3 {

tcp_client_endpoint_impl::tcp_client_endpoint_impl(const std::shared_ptr<boardnet_endpoint_host>& _boardnet_endpoint_host,
                                                   const std::shared_ptr<boardnet_routing_host>& _routing_host, const endpoint_type& _local,
                                                   const endpoint_type& _remote, boost::asio::io_context& _io,
                                                   const std::shared_ptr<configuration>& _configuration, bool _use_magic_cookies) :
    tcp_client_endpoint_base_impl(_boardnet_endpoint_host, _routing_host, _local, _remote, _io, _configuration),
    use_magic_cookies_(_use_magic_cookies), last_cookie_sent_(std::chrono::steady_clock::now() - std::chrono::seconds(11)),
    recv_buffer_size_initial_(VSOMEIP_SOMEIP_HEADER_SIZE), recv_buffer_(std::make_shared<message_buffer_t>(recv_buffer_size_initial_, 0)),
    shrink_count_(0), buffer_shrink_threshold_(configuration_->get_buffer_shrink_threshold()), remote_address_(_remote.address()),
    remote_port_(_remote.port()),
    // send timeout after 2/3 of configured ttl, warning after 1/3
    send_timeout_(configuration_->get_sd_ttl() * 666), send_timeout_warning_(send_timeout_ / 2),
    tcp_restart_aborts_max_(configuration_->get_max_tcp_restart_aborts()),
    tcp_connect_time_max_(configuration_->get_max_tcp_connect_time()), aborted_restart_count_(0), sent_timer_(_io) {

    this->max_message_size_ = _configuration->get_max_message_size_reliable(_remote.address().to_string(), _remote.port());
    this->queue_limit_ = _configuration->get_endpoint_queue_limit(_remote.address().to_string(), _remote.port());
}

tcp_client_endpoint_impl::~tcp_client_endpoint_impl() {
    // ensure socket close() before boost destructor
    // otherwise boost asio removes linger, which may leave connection in TIME_WAIT
    VSOMEIP_INFO_P << "~endpoint > " << this << " state_ > " << to_string(state_.load());
    close_socket(false, true);
}

bool tcp_client_endpoint_impl::is_local() const {
    return false;
}

void tcp_client_endpoint_impl::start() {
    boost::asio::dispatch(strand_, std::bind(&client_endpoint_impl::connect, this->shared_from_this()));
}

void tcp_client_endpoint_impl::restart(bool _force) {
    restart(_force, std::nullopt);
}

void tcp_client_endpoint_impl::restart_and_notify(disconnect_reason_e _reason) {
    restart(false, _reason);
}

void tcp_client_endpoint_impl::restart(bool _force, std::optional<disconnect_reason_e> _reason) {
    auto self = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this());
    auto restart_func = [self, _force, _reason] {
        if (self->sending_blocked_) {
            VSOMEIP_INFO << VSOMEIP_LOG_PREFIX << "::restart: Not restarting stopped endpoint, remote: " << self->get_address_port_remote()
                         << ", endpoint > " << self.get();
            return;
        }
        if (!_force && self->state_ == cei_state_e::CONNECTING) {
            std::chrono::steady_clock::time_point its_current = std::chrono::steady_clock::now();
            std::int64_t its_connect_duration =
                    std::chrono::duration_cast<std::chrono::milliseconds>(its_current - self->connect_timepoint_).count();
            if (self->aborted_restart_count_ < self->tcp_restart_aborts_max_ && its_connect_duration < self->tcp_connect_time_max_) {
                self->aborted_restart_count_++;
                return;
            } else {
                VSOMEIP_WARNING << "Maximum number of aborted restarts [" << self->tcp_restart_aborts_max_
                                << "] reached! its_connect_duration: " << its_connect_duration;
            }
        }
        // Only a working connection has something to report: a connecting endpoint was either never
        // established or already reported its disconnect.
        if (_reason && (self->state_ == cei_state_e::CONNECTED || self->state_ == cei_state_e::ESTABLISHED)) {
            self->notify_disconnect(*_reason);
        }
        std::string address_port_local;
        {
            std::scoped_lock its_lock{self->socket_mutex_};
            address_port_local = self->get_address_port_local();
            self->close_socket_unlocked(true);
            self->recv_buffer_ = std::make_shared<message_buffer_t>(self->recv_buffer_size_initial_, 0);
        }
        self->state_ = cei_state_e::CONNECTING;
        self->was_not_connected_ = true;
        self->reconnect_counter_ = 0;
        {
            std::scoped_lock its_lock(self->mutex_);
            for (const auto& q : self->queue_) {
                const service_t its_service = bithelper::read_uint16_be(&(*q.first)[VSOMEIP_SERVICE_POS_MIN]);
                const method_t its_method = bithelper::read_uint16_be(&(*q.first)[VSOMEIP_METHOD_POS_MIN]);
                const client_t its_client = bithelper::read_uint16_be(&(*q.first)[VSOMEIP_CLIENT_POS_MIN]);
                const session_t its_session = bithelper::read_uint16_be(&(*q.first)[VSOMEIP_SESSION_POS_MIN]);
                VSOMEIP_WARNING << VSOMEIP_LOG_PREFIX << "::restart: Dropping message: remote:" << self->get_address_port_remote() << " ("
                                << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_method) << "." << hex4(its_session)
                                << "]  size: " << q.first->size();
            }
            self->queue_.clear();
            self->queue_size_ = 0;
            self->is_sending_ = false;
        }
        VSOMEIP_WARNING << VSOMEIP_LOG_PREFIX << "::restart: Restarted endpoint, local: " << address_port_local
                        << " remote: " << self->get_address_port_remote();
        self->start_connect_timer();
    };
    // bind to strand_ to avoid socket closure if
    // parallel socket operation is currently active
    boost::asio::dispatch(strand_, restart_func);
}

void tcp_client_endpoint_impl::connect() {
    start_connecting_timer();
    std::unique_lock its_lock(socket_mutex_);
    boost::system::error_code its_error;
    socket_->open(remote_.protocol(), its_error);

    if (!its_error || its_error == boost::asio::error::already_open) {
        // Nagle algorithm off
        socket_->set_option(boost::asio::ip::tcp::no_delay(true), its_error);
        if (its_error) {
            VSOMEIP_WARNING_P << "Couldn't disable Nagle algorithm: " << its_error.message() << " remote:" << get_address_port_remote();
        }

        socket_->set_option(boost::asio::socket_base::keep_alive(true), its_error);
        if (its_error) {
            VSOMEIP_WARNING_P << "Couldn't enable keep_alive: " << its_error.message() << " remote:" << get_address_port_remote();
        }

        // Enable SO_REUSEADDR to avoid bind problems with services going offline
        // and coming online again and the user has specified only a small number
        // of ports in the clients section for one service instance
        socket_->set_option(boost::asio::socket_base::reuse_address(true), its_error);
        if (its_error) {
            VSOMEIP_WARNING_P << "Couldn't enable SO_REUSEADDR: " << its_error.message() << " remote:" << get_address_port_remote();
        }

        // force always TCP RST on close/shutdown, in order to:
        // 1) avoid issues with TIME_WAIT, which otherwise lasts for 120 secs with a
        // non-responding endpoint (see also 4396812d2)
        // 2) handle by default what needs to happen at suspend/shutdown
        socket_->set_option(boost::asio::socket_base::linger(true, 0), its_error);
        if (its_error) {
            VSOMEIP_WARNING_P << "Couldn't enable SO_LINGER: " << its_error.message() << " remote:" << get_address_port_remote();
        }

#if defined(__linux__)
        // set a user timeout
        // along the keep alives, this ensures connection closes if endpoint is unreachable
        if (!(socket_->set_user_timeout(VSOMEIP_TCP_USER_TIMEOUT))) {
            VSOMEIP_WARNING_P << "Could not setsockopt(TCP_USER_TIMEOUT), errno " << errno;
        }

        // override kernel settings
        // unfortunate, but there are plenty of custom keep-alive settings, and need to
        // enforce some sanity here
        if (!(socket_->set_keepidle(configuration_->get_external_tcp_keepidle()))) {
            VSOMEIP_WARNING_P << "Could not setsockopt(TCP_KEEPIDLE), errno " << errno;
        }

        if (!(socket_->set_keepintvl(configuration_->get_external_tcp_keepintvl()))) {
            VSOMEIP_WARNING_P << "Could not setsockopt(TCP_KEEPINTVL), errno " << errno;
        }

        if (!(socket_->set_keepcnt(configuration_->get_external_tcp_keepcnt()))) {
            VSOMEIP_WARNING_P << "Could not setsockopt(TCP_KEEPCNT), errno " << errno;
        }
#endif

        if (local_.port() == ILLEGAL_PORT) {
            // Let the OS assign the port
            local_.port(0);
        }

#if defined(__linux__) || defined(__QNX__)
        // If specified, bind to device
        std::string its_device(configuration_->get_device());
        if (its_device != "" && socket_->bind_to_device(its_device)) {
            VSOMEIP_WARNING_P << "Could not bind to device \"" << its_device << "\"";
        }
#endif

        // In case a client endpoint port was configured,
        // bind to it before connecting
        if (local_.port() != ILLEGAL_PORT) {
            boost::system::error_code its_bind_error;
            socket_->bind(local_, its_bind_error);
            if (its_bind_error) {
                VSOMEIP_WARNING_P << "Error binding socket: " << its_bind_error.message() << " local: " << get_address_port_local()
                                  << " remote:" << get_address_port_remote();

                its_lock.unlock();

                if (std::shared_ptr<boardnet_endpoint_host> its_host = endpoint_host_.lock(); its_host) {
                    uint16_t local_port = ILLEGAL_PORT;
                    // set new client port depending on service / instance / remote port
                    if (!its_host->on_bind_error(shared_from_this(), remote_address_, remote_port_, local_port)) {
                        VSOMEIP_WARNING_P << "Failed to set new local port for tce: local: " << local_.address().to_string() << ":"
                                          << local_.port() << " remote:" << get_address_port_remote() << " endpoint: " << this;
                    } else {
                        local_.port(local_port);
                        VSOMEIP_INFO_P << "Using new local port for tce: local: " << local_.address().to_string() << ":" << local_.port()
                                       << " remote:" << get_address_port_remote();
                    }
                }
                size_t operations_cancelled;
                {
                    std::scoped_lock its_lock_inner{connecting_timer_mutex_};
                    operations_cancelled = connecting_timer_.cancel();
                }
                if (operations_cancelled != 0) {
                    try {
                        VSOMEIP_INFO_P << "Connecting to: local:" << this->get_address_port_local()
                                       << " remote: " << this->get_address_port_remote();
                        // don't connect on bind error to avoid using a random port
                        boost::asio::post(strand_, std::bind(&client_endpoint_impl::connect_cbk, shared_from_this(), its_bind_error));
                    } catch (const std::exception& e) {
                        VSOMEIP_ERROR_P << e.what() << "local: " << get_address_port_local() << " remote:" << get_address_port_remote();
                    }
                }
                return;
            }
        }

        // update port, in case of random port allocation
        {
            boost::system::error_code err;
            endpoint_type local = socket_->local_endpoint(err);
            if (!err) {
                local_.port(local.port());
            } else {
                VSOMEIP_WARNING_P << "Could not get local port due to err (" << its_error.value() << "): " << its_error.message();
            }
        }

        state_ = cei_state_e::CONNECTING;
        connect_timepoint_ = std::chrono::steady_clock::now();
        aborted_restart_count_ = 0;
        VSOMEIP_INFO_P << "Connecting to: local:" << this->get_address_port_local() << " remote: " << this->get_address_port_remote();
        auto self = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this());
        socket_->async_connect(remote_,
                               boost::asio::bind_executor(strand_, [self](const auto& _error) { self->cancel_and_connect_cbk(_error); }));
    } else {
        VSOMEIP_WARNING_P << "Could not connect (" << its_error.value() << "): " << its_error.message();
        size_t operations_cancelled;
        {
            std::scoped_lock its_lock_inner{connecting_timer_mutex_};
            operations_cancelled = connecting_timer_.cancel();
        }
        if (operations_cancelled != 0) {
            VSOMEIP_WARNING_P << "Error opening socket: (" << its_error.message()
                              << "): conneting to local:" << this->get_address_port_local()
                              << " remote: " << this->get_address_port_remote();
            boost::asio::post(strand_, std::bind(&tcp_client_endpoint_base_impl::connect_cbk, shared_from_this(), its_error));
        }
    }
}

void tcp_client_endpoint_impl::receive() {
    message_buffer_ptr_t its_recv_buffer;
    {
        std::scoped_lock its_lock{socket_mutex_};
        its_recv_buffer = recv_buffer_;
    }
    auto self = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this());
    boost::asio::dispatch(strand_, [self, its_recv_buffer]() { self->receive(its_recv_buffer, 0, 0); });
}

void tcp_client_endpoint_impl::receive(message_buffer_ptr_t _recv_buffer, size_t _recv_buffer_size, size_t _missing_capacity) {
    std::unique_lock its_lock{socket_mutex_};
    if (socket_->is_open()) {
        const size_t its_capacity(_recv_buffer->capacity());
        size_t buffer_size = its_capacity - _recv_buffer_size;
        try {
            if (_missing_capacity) {
                if (_missing_capacity > max_message_size_) {
                    VSOMEIP_ERROR << "Missing receive buffer capacity exceeds allowed maximum: " << _missing_capacity
                                  << " local: " << get_address_port_local() << " remote: " << get_address_port_remote();
                    its_lock.unlock();
                    wait_until_sent(boost::asio::error::operation_aborted, disconnect_reason_e::RESTART);
                    return;
                }
                const size_t its_required_capacity(_recv_buffer_size + _missing_capacity);
                if (its_capacity < its_required_capacity) {
                    _recv_buffer->reserve(its_required_capacity);
                    _recv_buffer->resize(its_required_capacity, 0x0);
                    if (_recv_buffer->size() > 1048576) {
                        VSOMEIP_INFO_P << "Size is: " << _recv_buffer->size() << " local: " << get_address_port_local()
                                       << " remote: " << get_address_port_remote();
                    }
                }
                buffer_size = _missing_capacity;
            } else if (buffer_shrink_threshold_ && shrink_count_ > buffer_shrink_threshold_ && _recv_buffer_size == 0) {
                _recv_buffer->resize(recv_buffer_size_initial_, 0x0);
                _recv_buffer->shrink_to_fit();
                buffer_size = recv_buffer_size_initial_;
                shrink_count_ = 0;
            }
        } catch (const std::exception& e) {
            handle_recv_buffer_exception(e, _recv_buffer, _recv_buffer_size);
            its_lock.unlock();
            wait_until_sent(boost::asio::error::operation_aborted, disconnect_reason_e::RESTART);
            return;
        }
        auto self = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this());
        socket_->async_receive(
                boost::asio::buffer(&(*_recv_buffer)[_recv_buffer_size], buffer_size),
                boost::asio::bind_executor(strand_, [self, _recv_buffer, _recv_buffer_size](const auto& _error, auto _bytes) {
                    self->receive_cbk(_error, _bytes, _recv_buffer, _recv_buffer_size);
                }));
    }
}

void tcp_client_endpoint_impl::send_queued(std::pair<message_buffer_ptr_t, uint32_t>& _entry) {
    std::scoped_lock its_lock{socket_mutex_};

    const service_t its_service = bithelper::read_uint16_be(&(*_entry.first)[VSOMEIP_SERVICE_POS_MIN]);
    const method_t its_method = bithelper::read_uint16_be(&(*_entry.first)[VSOMEIP_METHOD_POS_MIN]);
    const client_t its_client = bithelper::read_uint16_be(&(*_entry.first)[VSOMEIP_CLIENT_POS_MIN]);
    const session_t its_session = bithelper::read_uint16_be(&(*_entry.first)[VSOMEIP_SESSION_POS_MIN]);
    if (use_magic_cookies_) {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_cookie_sent_) > std::chrono::milliseconds(10000)) {
            send_magic_cookie(_entry.first);
            last_cookie_sent_ = now;
        }
    }

    {
        if (socket_->is_open()) {
            socket_->async_write(
                    boost::asio::buffer(*_entry.first),
                    [this, self = shared_from_this(), to_be_send_length = _entry.first->size(), when = std::chrono::steady_clock::now(),
                     its_service, its_method, its_client, its_session](auto ec, auto size) {
                        // do not use self, as the shared_from_this is pointing to the base class
                        return write_completion_condition(ec, size, to_be_send_length, its_service, its_method, its_client, its_session,
                                                          when);
                    },
                    boost::asio::bind_executor(
                            strand_,
                            // copy the buffer into the callback to keep the buffer itself alive
                            [this, self = shared_from_this(), buffer = _entry.first](auto ec, auto size) { send_cbk(ec, size, buffer); }));
        } else {
            VSOMEIP_WARNING_P << "Try to send while socket was not open | endpoint > " << this;
            was_not_connected_ = true;
            is_sending_ = false;
        }
    }
}

void tcp_client_endpoint_impl::get_configured_times_from_endpoint(service_t _service, major_version_t _major, method_t _method,
                                                                  std::chrono::nanoseconds* _debouncing,
                                                                  std::chrono::nanoseconds* _maximum_retention) const {
    configuration_->get_configured_timing_requests(_service, remote_address_.to_string(), remote_port_, _major, _method, _debouncing,
                                                   _maximum_retention);
}

bool tcp_client_endpoint_impl::get_remote_address(boost::asio::ip::address& _address) const {
    if (remote_address_.is_unspecified()) {
        return false;
    }
    _address = remote_address_;
    return true;
}

uint16_t tcp_client_endpoint_impl::get_local_port() const {
    std::scoped_lock its_lock(socket_mutex_);

    return local_.port();
}

size_t tcp_client_endpoint_impl::write_completion_condition(const boost::system::error_code& _error, size_t _bytes_transferred,
                                                            size_t _bytes_to_send, service_t _service, method_t _method, client_t _client,
                                                            session_t _session, const std::chrono::steady_clock::time_point _start) {

    if (_error) {
        VSOMEIP_ERROR_P << _error.message() << "(" << _error.value() << ") bytes transferred: " << _bytes_transferred
                        << " bytes to sent: " << _bytes_to_send << " " << "remote:" << get_address_port_remote() << " (" << hex4(_client)
                        << "): [" << hex4(_service) << "." << hex4(_method) << "." << hex4(_session) << "]";
        return 0;
    }

    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    const std::chrono::milliseconds passed = std::chrono::duration_cast<std::chrono::milliseconds>(now - _start);
    if (passed > send_timeout_warning_) {
        if (passed > send_timeout_) {
            VSOMEIP_ERROR_P << _error.message() << "(" << _error.value() << ") took longer than " << send_timeout_.count()
                            << "ms bytes transferred: " << _bytes_transferred << " bytes to sent: " << _bytes_to_send
                            << " remote:" << get_address_port_remote() << " (" << hex4(_client) << "): [" << hex4(_service) << "."
                            << hex4(_method) << "." << hex4(_session) << "]";
        } else {
            VSOMEIP_WARNING_P << _error.message() << "(" << _error.value() << ") took longer than " << send_timeout_warning_.count()
                              << "ms bytes transferred: " << _bytes_transferred << " bytes to sent: " << _bytes_to_send
                              << " remote:" << get_address_port_remote() << " (" << hex4(_client) << "): [" << hex4(_service) << "."
                              << hex4(_method) << "." << hex4(_session) << "]";
        }
    }
    return _bytes_to_send - _bytes_transferred;
}

uint16_t tcp_client_endpoint_impl::get_remote_port() const {
    return remote_port_;
}

bool tcp_client_endpoint_impl::is_reliable() const {
    return true;
}

bool tcp_client_endpoint_impl::is_magic_cookie(const message_buffer_ptr_t& _recv_buffer, size_t _offset) const {
    return (0 == std::memcmp(SERVICE_COOKIE, &(*_recv_buffer)[_offset], sizeof(SERVICE_COOKIE)));
}

void tcp_client_endpoint_impl::send_magic_cookie(message_buffer_ptr_t& _buffer) {
    if (_buffer->size() <= max_message_size_
        && max_message_size_ - _buffer->size() >= VSOMEIP_SOMEIP_HEADER_SIZE + VSOMEIP_SOMEIP_MAGIC_COOKIE_SIZE) {
        _buffer->insert(_buffer->begin(), CLIENT_COOKIE, CLIENT_COOKIE + sizeof(CLIENT_COOKIE));
        queue_size_ += sizeof(CLIENT_COOKIE);
    } else {
        VSOMEIP_WARNING << "Packet full. Cannot insert magic cookie!";
    }
}

void tcp_client_endpoint_impl::receive_cbk(boost::system::error_code const& _error, size_t _bytes, const message_buffer_ptr_t& _recv_buffer,
                                           size_t _recv_buffer_size) {
    if (_error == boost::asio::error::operation_aborted) {
        // endpoint was stopped
        return;
    }
    if (stop_mode_ != stop_mode_e::RUNNING) {
        VSOMEIP_INFO_P << "Endpoint stopped, dropping " << _bytes << " received bytes, remote: " << get_address_port_remote()
                       << ", endpoint > " << this;
        return;
    }

    std::unique_lock its_lock(socket_mutex_);

    if (std::shared_ptr<boardnet_routing_host> its_host = routing_host_.lock(); its_host) {
        uint32_t its_missing_capacity(0);
        if (!_error && 0 < _bytes) {
            if (_recv_buffer_size + _bytes > _recv_buffer->size()) {
                VSOMEIP_ERROR << "receive buffer overflow in tcp client endpoint ~> abort!";
                return;
            }
            _recv_buffer_size += _bytes;

            size_t its_iteration_gap = 0;
            bool has_full_message(false);
            do {
                uint32_t current_message_size = utility::get_message_size(&(*_recv_buffer)[its_iteration_gap], _recv_buffer_size);
                if (current_message_size > max_message_size_) {
                    VSOMEIP_ERROR_P << "Message size exceeds allowed maximum: " << current_message_size
                                    << make_buffer_dump(get_address_port_local(), get_address_port_remote(), its_iteration_gap,
                                                        current_message_size, _recv_buffer_size, &(*_recv_buffer)[its_iteration_gap],
                                                        _recv_buffer_size);
                    its_lock.unlock();
                    wait_until_sent(boost::asio::error::operation_aborted, disconnect_reason_e::RESTART);
                    return;
                }
                has_full_message = (current_message_size > VSOMEIP_RETURN_CODE_POS && current_message_size <= _recv_buffer_size);
                if (has_full_message) {
                    bool needs_forwarding(true);
                    if (is_magic_cookie(_recv_buffer, its_iteration_gap)) {
                        use_magic_cookies_ = true;
                    } else {
                        if (use_magic_cookies_) {
                            uint32_t its_offset =
                                    find_magic_cookie(&(*_recv_buffer)[its_iteration_gap], static_cast<uint32_t>(_recv_buffer_size));
                            if (its_offset < current_message_size) {
                                VSOMEIP_ERROR << "Message includes Magic Cookie. Ignoring it.";
                                current_message_size = its_offset;
                                needs_forwarding = false;
                            }
                        }
                    }
                    if (needs_forwarding) {
                        if (!use_magic_cookies_) {
                            its_lock.unlock();
                            its_host->on_message(&(*_recv_buffer)[its_iteration_gap], current_message_size, this, remote_address_,
                                                 remote_port_, false);
                            its_lock.lock();
                        } else {
                            // Only call on_message without a magic cookie in front of the buffer!
                            if (!is_magic_cookie(_recv_buffer, its_iteration_gap)) {
                                its_lock.unlock();
                                its_host->on_message(&(*_recv_buffer)[its_iteration_gap], current_message_size, this, remote_address_,
                                                     remote_port_, false);
                                its_lock.lock();
                            }
                        }
                    }
                    calculate_shrink_count(_recv_buffer, _recv_buffer_size);
                    _recv_buffer_size -= current_message_size;
                    its_iteration_gap += current_message_size;
                    its_missing_capacity = 0;
                } else if (use_magic_cookies_ && _recv_buffer_size > 0) {
                    const uint32_t its_offset = find_magic_cookie(&(*_recv_buffer)[its_iteration_gap], _recv_buffer_size);
                    if (its_offset < _recv_buffer_size) {
                        _recv_buffer_size -= its_offset;
                        its_iteration_gap += its_offset;
                        has_full_message = true; // trigger next loop
                        VSOMEIP_ERROR << "Detected Magic Cookie within message data.  Resyncing. local: " << get_address_port_local()
                                      << " remote: " << get_address_port_remote();
                    }
                }

                if (!has_full_message) {
                    if (_recv_buffer_size > VSOMEIP_RETURN_CODE_POS) {
                        bool invalid_parameter_detected{false};
                        if (recv_buffer_->size() <= (its_iteration_gap + VSOMEIP_RETURN_CODE_POS)) {
                            VSOMEIP_ERROR_P << "is trying to access invalid vector position.  Actual: " << recv_buffer_->size()
                                            << " Received: " << _recv_buffer->size() << " Current: " << current_message_size
                                            << " Indicated: " << _recv_buffer_size << " Bytes: " << _bytes
                                            << " Iteration_gap: " << its_iteration_gap << " Is_full_message: " << has_full_message;
                            return;
                        } else if ((*recv_buffer_)[its_iteration_gap + VSOMEIP_PROTOCOL_VERSION_POS] != VSOMEIP_PROTOCOL_VERSION) {
                            invalid_parameter_detected = true;
                            VSOMEIP_ERROR_P << "Wrong protocol version: 0x"
                                            << hex2((*recv_buffer_)[its_iteration_gap + VSOMEIP_PROTOCOL_VERSION_POS])
                                            << make_buffer_dump(get_address_port_local(), get_address_port_remote(), its_iteration_gap,
                                                                current_message_size, _recv_buffer_size,
                                                                &(*_recv_buffer)[its_iteration_gap], _recv_buffer_size);
                            // ensure to send back a message w/ wrong protocol version
                            its_lock.unlock();
                            its_host->on_message(&(*_recv_buffer)[its_iteration_gap], VSOMEIP_SOMEIP_HEADER_SIZE + 8, this, remote_address_,
                                                 remote_port_, false);
                            its_lock.lock();
                        } else if (!utility::is_valid_message_type(
                                           static_cast<message_type_e>((*recv_buffer_)[its_iteration_gap + VSOMEIP_MESSAGE_TYPE_POS]))) {
                            invalid_parameter_detected = true;
                            VSOMEIP_ERROR_P << "Invalid message type: 0x"
                                            << hex2((*recv_buffer_)[its_iteration_gap + VSOMEIP_MESSAGE_TYPE_POS])
                                            << make_buffer_dump(get_address_port_local(), get_address_port_remote(), its_iteration_gap,
                                                                current_message_size, _recv_buffer_size,
                                                                &(*_recv_buffer)[its_iteration_gap], _recv_buffer_size);
                        } else if (!utility::is_valid_return_code(
                                           static_cast<return_code_e>((*recv_buffer_)[its_iteration_gap + VSOMEIP_RETURN_CODE_POS]))) {
                            invalid_parameter_detected = true;
                            VSOMEIP_ERROR_P << "Invalid return code: 0x"
                                            << hex2((*recv_buffer_)[its_iteration_gap + VSOMEIP_RETURN_CODE_POS])
                                            << make_buffer_dump(get_address_port_local(), get_address_port_remote(), its_iteration_gap,
                                                                current_message_size, _recv_buffer_size,
                                                                &(*_recv_buffer)[its_iteration_gap], _recv_buffer_size);
                        }

                        if (invalid_parameter_detected) {
                            its_lock.unlock();

                            // wait_until_sent interprets "no error" as timeout.
                            // Therefore call it with an error.
                            wait_until_sent(boost::asio::error::operation_aborted, disconnect_reason_e::RESTART);
                            return;
                        }
                    }
                    if (current_message_size > max_message_size_) {
                        _recv_buffer_size = 0;
                        _recv_buffer->resize(recv_buffer_size_initial_, 0x0);
                        _recv_buffer->shrink_to_fit();
                        if (use_magic_cookies_) {
                            VSOMEIP_ERROR << "Received a TCP message which exceeds maximum message size (" << current_message_size
                                          << "). Magic Cookies are enabled: " << "Resetting receiver. local: " << get_address_port_local()
                                          << " remote: " << get_address_port_remote();
                        } else {
                            VSOMEIP_ERROR << "Received a TCP message which exceeds maximum message size (" << current_message_size
                                          << ") Magic cookies are disabled. Restarting connection. "
                                          << "local: " << get_address_port_local() << " remote: " << get_address_port_remote();

                            its_lock.unlock();

                            // wait_until_sent interprets "no error" as timeout.
                            // Therefore call it with an error.
                            wait_until_sent(boost::asio::error::operation_aborted, disconnect_reason_e::RESTART);
                            return;
                        }
                    } else if (current_message_size > _recv_buffer_size) {
                        its_missing_capacity = current_message_size - static_cast<uint32_t>(_recv_buffer_size);
                    } else if (VSOMEIP_SOMEIP_HEADER_SIZE > _recv_buffer_size) {
                        its_missing_capacity = VSOMEIP_SOMEIP_HEADER_SIZE - static_cast<uint32_t>(_recv_buffer_size);
                    } else if (use_magic_cookies_ && _recv_buffer_size > 0) {
                        // no need to check for magic cookie here again: has_full_message
                        // would have been set to true if there was one present in the data
                        _recv_buffer_size = 0;
                        _recv_buffer->resize(recv_buffer_size_initial_, 0x0);
                        _recv_buffer->shrink_to_fit();
                        its_missing_capacity = 0;
                        VSOMEIP_ERROR_P << "c<" << this << ">rcb: recv_buffer_capacity: " << _recv_buffer->capacity()
                                        << " local: " << get_address_port_local() << " remote: " << get_address_port_remote()
                                        << ". Didn't find magic cookie in broken data, trying to resync.";
                    } else {
                        VSOMEIP_ERROR_P << "c<" << this << ">rcb: recv_buffer_size is: " << _recv_buffer_size
                                        << " but couldn't read out message_size. recv_buffer_capacity: " << _recv_buffer->capacity()
                                        << " its_iteration_gap: " << its_iteration_gap << " local: " << get_address_port_local()
                                        << " remote: " << get_address_port_remote()
                                        << ". Restarting connection due to missing/broken data TCP stream.";

                        its_lock.unlock();

                        // wait_until_sent interprets "no error" as timeout.
                        // Therefore call it with an error.
                        wait_until_sent(boost::asio::error::operation_aborted, disconnect_reason_e::RESTART);
                        return;
                    }
                }
            } while (has_full_message && _recv_buffer_size);
            if (its_iteration_gap) {
                // Copy incomplete message to front for next receive_cbk iteration
                for (size_t i = 0; i < _recv_buffer_size; ++i) {
                    (*_recv_buffer)[i] = (*_recv_buffer)[i + its_iteration_gap];
                }
                // Still more capacity needed after shifting everything to front?
                if (its_missing_capacity && its_missing_capacity <= _recv_buffer->capacity() - _recv_buffer_size) {
                    its_missing_capacity = 0;
                }
            }
            its_lock.unlock();
            auto self = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this());
            boost::asio::dispatch(strand_, [self, _recv_buffer, _recv_buffer_size, its_missing_capacity]() {
                self->receive(_recv_buffer, _recv_buffer_size, its_missing_capacity);
            });
        } else {
            VSOMEIP_WARNING_P << _error.message() << "(" << _error.value() << ") local: " << get_address_port_local()
                              << " remote: " << get_address_port_remote();
            if (_error == boost::asio::error::eof || _error == boost::asio::error::timed_out || _error == boost::asio::error::bad_descriptor
                || _error == boost::asio::error::connection_reset) {
                if (state_ == cei_state_e::CONNECTING) {
                    VSOMEIP_WARNING_P << "Already restarting" << get_remote_information();
                } else {
                    VSOMEIP_WARNING_P << "Restarting.";

                    its_lock.unlock();

                    // wait_until_sent interprets "no error" as timeout.
                    // Therefore call it with an error.
                    wait_until_sent(boost::asio::error::operation_aborted, disconnect_reason_e::CONNECTION_LOST);
                }
            } else {
                its_lock.unlock();
                auto self = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this());
                boost::asio::dispatch(strand_, [self, _recv_buffer, _recv_buffer_size, its_missing_capacity]() {
                    self->receive(_recv_buffer, _recv_buffer_size, its_missing_capacity);
                });
            }
        }
    }
}

void tcp_client_endpoint_impl::calculate_shrink_count(const message_buffer_ptr_t& _recv_buffer, size_t _recv_buffer_size) {
    if (buffer_shrink_threshold_) {
        if (_recv_buffer->capacity() != recv_buffer_size_initial_) {
            if (_recv_buffer_size < (_recv_buffer->capacity() >> 1)) {
                shrink_count_++;
            } else {
                shrink_count_ = 0;
            }
        }
    }
}

std::string tcp_client_endpoint_impl::get_address_port_remote() const {
    std::string its_address_port;
    its_address_port.reserve(21);
    boost::asio::ip::address its_address;
    if (get_remote_address(its_address)) {
        its_address_port += its_address.to_string();
    }
    its_address_port += ":";
    its_address_port += std::to_string(remote_port_);
    return its_address_port;
}

std::string tcp_client_endpoint_impl::get_address_port_local() const {
    std::stringstream its_address_port;
    boost::system::error_code ec;
    if (socket_->is_open()) {
        endpoint_type its_local_endpoint = socket_->local_endpoint(ec);
        if (!ec) {
            its_address_port << its_local_endpoint.address().to_string();
            its_address_port << ":";
            its_address_port << (std::to_string(its_local_endpoint.port()));
            its_address_port << ", " << socket_.get();
        } else {
            VSOMEIP_WARNING_P << "Coudn't get local endpoint: (" << ec.value() << "): " << ec.message();
        }
    }
    return its_address_port.str();
}

void tcp_client_endpoint_impl::handle_recv_buffer_exception(const std::exception& _e, const message_buffer_ptr_t& _recv_buffer,
                                                            size_t _recv_buffer_size) {

    std::stringstream its_message;
    its_message << "Caught exception" << _e.what() << " local: " << get_address_port_local() << " remote: " << get_address_port_remote()
                << " shutting down connection. Start of buffer: ";

    for (size_t i = 0; i < _recv_buffer_size && i < 16; i++) {
        its_message << hex2((*_recv_buffer)[i]) << " ";
    }

    its_message << " Last 16 Bytes captured: ";
    for (int i = 15; _recv_buffer_size > 15 && i >= 0; i--) {
        its_message << hex2((*_recv_buffer)[static_cast<size_t>(i)]) << " ";
    }
    VSOMEIP_ERROR_P << its_message.str();
    _recv_buffer->clear();
}

void tcp_client_endpoint_impl::print_status() {
    size_t its_data_size(0);
    size_t its_queue_size(0);
    size_t its_receive_buffer_capacity(0);
    {
        std::scoped_lock its_lock(mutex_);
        its_queue_size = queue_.size();
        its_data_size = queue_size_;
    }
    std::string local;
    {
        std::scoped_lock its_lock{socket_mutex_};
        local = get_address_port_local();
        its_receive_buffer_capacity = recv_buffer_->capacity();
    }

    VSOMEIP_INFO_P << local << " -> " << get_address_port_remote() << " queue: " << its_queue_size << " data: " << its_data_size
                   << " recv_buffer: " << its_receive_buffer_capacity;
}

std::string tcp_client_endpoint_impl::get_remote_information() const {
    return remote_.address().to_string() + ":" + std::to_string(remote_.port());
}

void tcp_client_endpoint_impl::send_cbk(boost::system::error_code const& _error, size_t _bytes, const message_buffer_ptr_t& _sent_msg) {
    (void)_bytes;

    std::unique_lock<std::recursive_mutex> its_lock(mutex_);
    sent_timer_.cancel();

    if (!_error) {
        if (queue_.size() > 0) {
            queue_size_ -= queue_.front().first->size();
            queue_.pop_front();

            update_last_departure();

            if (queue_.empty()) {
                on_queue_drained_unlocked();
            } else {
                auto its_entry = get_front();
                if (its_entry.first) {
                    auto self = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this());
                    boost::asio::dispatch(strand_, [self, its_entry]() mutable { self->send_queued(its_entry); });
                }
            }
        }
        return;
    } else {
        is_sending_ = false;

        if (abort_drain_unlocked()) {
            VSOMEIP_WARNING_P << "Send error while draining stopped endpoint (" << _error.value() << "): " << _error.message()
                              << ", remote: " << get_remote_information() << ", endpoint > " << this;
            close_socket(false, true);
        } else if (_error == boost::asio::error::operation_aborted) {
            // endpoint was stopped
            close_socket(false, false);
        } else {
            service_t its_service(0);
            method_t its_method(0);
            client_t its_client(0);
            session_t its_session(0);
            if (_sent_msg && _sent_msg->size() > VSOMEIP_SESSION_POS_MAX) {
                its_service = bithelper::read_uint16_be(&(*_sent_msg)[VSOMEIP_SERVICE_POS_MIN]);
                its_method = bithelper::read_uint16_be(&(*_sent_msg)[VSOMEIP_METHOD_POS_MIN]);
                its_client = bithelper::read_uint16_be(&(*_sent_msg)[VSOMEIP_CLIENT_POS_MIN]);
                its_session = bithelper::read_uint16_be(&(*_sent_msg)[VSOMEIP_SESSION_POS_MIN]);
            }
            // Capture queue statistics for the log below before releasing mutex_.
            const size_t its_queue_size = queue_.size();
            const size_t its_queue_data_size = queue_size_;
            if (state_ == cei_state_e::CONNECTING) {
                VSOMEIP_WARNING_P << "Already restarting" << get_remote_information();
            } else {
                // Release mutex_ before notify_disconnect() to avoid lock-order-inversion
                its_lock.unlock();
                notify_disconnect(disconnect_reason_e::CONNECTION_LOST);
                restart(true);
            }
            VSOMEIP_WARNING_P << "Received error: " << _error.message() << " (" << _error.value() << ") " << get_remote_information() << " "
                              << its_queue_size << " " << its_queue_data_size << " (" << hex4(its_client) << "): [" << hex4(its_service)
                              << "." << hex4(its_method) << "." << hex4(its_session) << "]";
        }
    }
}

uint32_t tcp_client_endpoint_impl::get_max_allowed_reconnects() const {
    return MAX_RECONNECTS_UNLIMITED;
}

void tcp_client_endpoint_impl::max_allowed_reconnects_reached() {
    return;
}

void tcp_client_endpoint_impl::wait_until_sent(const boost::system::error_code& _error, disconnect_reason_e _reason) {
    if (_error && _error != boost::asio::error::operation_aborted) {
        // This Function is usually called with boost::asio::error::operation_aborted
        // and therefore its part of its normal execution path.
        VSOMEIP_WARNING_P << _error.value() << ", message: " << _error.message();
    }
    std::unique_lock<std::recursive_mutex> its_lock(mutex_);
    if (!is_sending_ || !_error) {
        its_lock.unlock();
        if (!_error) {
            VSOMEIP_WARNING_P << "Maximum wait time for send operation exceeded for tce.";
        }

        // A send that never completes means the remote is gone, whatever brought us here.
        notify_disconnect(!_error ? disconnect_reason_e::CONNECTION_LOST : _reason);
        restart(true);
    } else {
        std::chrono::milliseconds its_timeout(VSOMEIP_MAX_TCP_SENT_WAIT_TIME);
        sent_timer_.expires_after(its_timeout);
        sent_timer_.async_wait(std::bind(&tcp_client_endpoint_impl::wait_until_sent,
                                         std::dynamic_pointer_cast<tcp_client_endpoint_impl>(shared_from_this()), std::placeholders::_1,
                                         _reason));
    }
}

} // namespace vsomeip_v3

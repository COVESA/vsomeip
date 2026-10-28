// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "../include/local_endpoint.hpp"
#include "../include/local_socket.hpp"

#include "../../configuration/include/configuration.hpp"
#include "../../routing/include/routing_host.hpp"
#include "../../security/include/policy_manager_impl.hpp"
#include "../../security/include/security.hpp"
#include "../../utility/include/is_value.hpp"
#include "../../utility/include/utility.hpp"
#include "../../protocol/include/command_types.hpp"
#include "../../protocol/include/serialize.hpp"
#include "../../protocol/include/deserialize.hpp"
#include "../../protocol/include/logging.hpp"
#include "../../tracing/include/header.hpp"
#include "../../tracing/include/connector_impl.hpp"
#include "logger_ext.hpp"

#include <boost/asio/deadline_timer.hpp>
#include <boost/asio/error.hpp>
#include <vsomeip/defines.hpp>
#include <vsomeip/vsomeip_sec.h>

#include <sstream>
#include <iomanip>

#define VSOMEIP_LOG_PREFIX "le"

namespace vsomeip_v3 {

char const* local_endpoint::to_string(local_endpoint::state_e _state) {
    switch (_state) {
    case state_e::INIT:
        return "INIT";
    case state_e::CONNECTING:
        return "CONNECTING";
    case state_e::CONNECTED:
        return "CONNECTED";
    case state_e::STOPPED:
        return "STOPPED";
    case state_e::FAILED:
        return "FAILED";
    }
    return "UNKNOWN";
}
std::ostream& operator<<(std::ostream& _out, local_endpoint::state_e _state) {
    return _out << local_endpoint::to_string(_state);
}

std::shared_ptr<local_endpoint> local_endpoint::create_server_ep(local_endpoint_context const& _context, local_endpoint_params _params,
                                                                 std::shared_ptr<local_receive_buffer> _receive_buffer) {
    auto p = std::make_shared<local_endpoint>(hidden{}, _context, std::move(_params), std::move(_receive_buffer), state_e::CONNECTED);
    if (!p->is_allowed()) {
        p->stop(false);
        return nullptr;
    }
    return p;
}

std::shared_ptr<local_endpoint> local_endpoint::create_client_ep(local_endpoint_context const& _context, local_endpoint_params _params) {
    auto buffer = std::make_shared<local_receive_buffer>(_context.configuration_->get_max_message_size_local(),
                                                         _context.configuration_->get_buffer_shrink_threshold());
    auto p = std::make_shared<local_endpoint>(hidden{}, _context, std::move(_params), std::move(buffer), state_e::INIT);
    return p;
}

local_endpoint::local_endpoint([[maybe_unused]] hidden, local_endpoint_context const& _context, local_endpoint_params _params,
                               std::shared_ptr<local_receive_buffer> _receive_buffer, state_e _initial_state) :
    state_(_initial_state), own_(_params.own_), peer_data_({.id_ = _params.peer_,
                                                            .lc_token_ = 0,
                                                            .env_ = std::move(_params.env_),
                                                            .sec_client_ = {},
                                                            .routing_address_ = std::move(_params.routing_address_),
                                                            .routing_port_ = _params.routing_port_}),
    expected_sec_client_(_params.expected_sec_client_), max_connection_attempts_(MAX_RECONNECTS_LOCAL),
    max_message_size_(_context.configuration_->get_max_message_size_local()),
    queue_limit_(_context.configuration_->get_endpoint_queue_limit_local()), receive_buffer_(std::move(_receive_buffer)), io_(_context.io_),
    socket_(std::move(_params.socket_)), configuration_(_context.configuration_), routing_host_(_context.routing_host_) { }

local_endpoint::~local_endpoint() {
    if (state_ != state_e::STOPPED) {
        // should have been stopped gracefully before
        VSOMEIP_ERROR_P << "Enforcing stop on object clean-up, socket: " << socket_->to_string();
        // stop is a virtual function, explain sonarQube that we would really like to call it from this very class.
        local_endpoint::stop(true);
    }
}

void local_endpoint::start(uint32_t _lc_token) {
    std::unique_lock lock{mutex_};
    peer_data_.lc_token_ = _lc_token;
    is_started_ = true;
    if (state_ == state_e::INIT) {
        connect_unlock();
    } else if (state_ == state_e::CONNECTED) {
        // Posting the actual start action here ensures that
        // every public method can be called without re-entering any other callback.
        boost::asio::post(io_, [this, weak_self = weak_from_this()] {
            if (auto self = weak_self.lock(); self) {
                std::unique_lock inner_lock{mutex_};
                // ensure that we weren't stopped in between
                if (state_ != state_e::CONNECTED) {
                    VSOMEIP_INFO << VSOMEIP_LOG_PREFIX << "::start(post): Not starting to process due to state: " << status_unlock();
                    return;
                }
                if (!process(0, inner_lock)) {
                    escalate_internal(inner_lock);
                    return;
                }
                // only now we allow sending
                send_unlock();
            }
        });
    } else {
        VSOMEIP_ERROR_P << "Unexpected state when trying to start: " << status_unlock();
    }
}

void local_endpoint::stop(bool _due_to_error) {
    std::unique_lock lock{mutex_};
    stop_internal(lock, _due_to_error);
}

void local_endpoint::escalate() {
    std::unique_lock lock{mutex_};
    escalate_internal(lock);
}

void local_endpoint::escalate_internal(std::unique_lock<std::mutex>& _lock, bool _due_to_error) {
    if (is_value(state_).any_of(state_e::FAILED, state_e::STOPPED)) {
        return;
    }
    set_state_unlocked(state_e::FAILED);

    // The handler must not be invoked with mutex_ held: it calls back into its owner, which locks in
    // the opposite order. It must also not run concurrently with a dispatch this endpoint is
    // driving, so while one is in flight it is parked for process() to drain as soon as on_message()
    // returns - which also covers escalating from within that very dispatch.
    if (!cleanup_handler_) {
        return;
    }
    if (dispatching_) {
        pending_cleanup_due_to_error_ = _due_to_error;
        return;
    }
    cleanup_handler_t h = std::move(cleanup_handler_);
    _lock.unlock();
    h(_due_to_error);
    _lock.lock();
}

bool local_endpoint::send(byte_t const* _data, uint32_t _size) {
    std::scoped_lock const lock{mutex_};
    if (is_flushing_) {
        VSOMEIP_WARNING_P << "Dropping message " << protocol::read_command_header(_data, _size) << " and size: " << _size
                          << ", due to the current state: " << status_unlock();
        return false;
    }
    if (std::numeric_limits<size_t>::max() - _size < send_queue_.size()) {
        VSOMEIP_ERROR_P << "Dropping message " << protocol::read_command_header(_data, _size) << " and size: " << _size
                        << ", to avoid buffer overflow, " << status_unlock();
        return false;
    }
    // Note: _size + send_queue_.size() could oveflow,
    // Note 2:
    // 1. Assume: If send_queue_ is not greater then the queue_limit_ after the n-th call,
    // then the next check ensures that the send_queue_.size() will be not greater then the queue_limit_
    // after the n+1-th call
    // 2. send_queue_.size() starts with 0 -> queue_limit_ is not smaller then send_queue_.size() after n = 0
    // 1. + 2. => the next line can never cause trouble
    if (queue_limit_ != QUEUE_SIZE_UNLIMITED && queue_limit_ - send_queue_.size() < _size) {
        VSOMEIP_ERROR_P << "Dropping message " << protocol::read_command_header(_data, _size) << ", because the queue limit ("
                        << queue_limit_ << ") would be exceeded with the message size: " << _size << ", " << status_unlock();
        return false;
    }
    if (max_message_size_ < _size) {
        VSOMEIP_ERROR_P << "Dropping message " << protocol::read_command_header(_data, _size) << " because the message size (" << _size
                        << ") exceeded the limit (" << max_message_size_ << "), " << status_unlock();
        return false;
    }
    send_queue_.insert(send_queue_.end(), _data, _data + _size);
    send_unlock();
    return true;
}

template<typename T>
bool local_endpoint::send(T const& _in, [[maybe_unused]] std::shared_ptr<trace::connector_impl> const& _tc) {
    std::scoped_lock const lock{mutex_};
    auto const wire_size = protocol::wire_size(_in);

    if (is_flushing_) {
        VSOMEIP_WARNING_P << "Dropping message " << _in.header_ << " and size: " << wire_size
                          << ", due to the current state: " << status_unlock();
        return false;
    }
    if (std::numeric_limits<size_t>::max() - wire_size < send_queue_.size()) {
        VSOMEIP_ERROR_P << "Dropping message " << _in.header_ << " and size: " << wire_size
                        << ", to avoid buffer overflow, state: " << status_unlock();
        return false;
    }
    if (queue_limit_ != QUEUE_SIZE_UNLIMITED && queue_limit_ - send_queue_.size() < wire_size) {
        VSOMEIP_ERROR_P << "Dropping message " << _in.header_ << ", because the queue limit (" << queue_limit_
                        << ") would be exceeded with the message size: " << wire_size << ", state: " << status_unlock();
        return false;
    }
    if (max_message_size_ < wire_size) {
        VSOMEIP_ERROR_P << "Dropping message " << _in.header_ << " because the message size (" << wire_size << ") exceeded the limit ("
                        << max_message_size_ << "), state: " << status_unlock();
        return false;
    }
    auto former_size = send_queue_.size();
    send_queue_.resize(former_size + wire_size);

    protocol::serialize(_in, send_queue_.data() + former_size);
    if constexpr (std::is_same_v<T, protocol::send_command_data>) {
        if (_tc) {
            trace::header its_header;
            if (its_header.prepare(this, true, _in.payload_.auxiliary_header_.instance_)) {
                uint32_t offset = protocol::wire_size(_in.header_) + protocol::ipc_message_header::wire_size_;
                if (offset < wire_size) {
                    _tc->trace(its_header.data_, VSOMEIP_TRACE_HEADER_SIZE, send_queue_.data() + former_size + offset, wire_size - offset);
                }
            }
        }
    }
    send_unlock();
    return true;
}

bool local_endpoint::send(command_batch const& _batch) {
    if (_batch.buffer_.empty()) {
        return true;
    }
    std::scoped_lock const lock{mutex_};
    auto const wire_size = _batch.buffer_.size();
    if (is_flushing_) {
        VSOMEIP_WARNING_P << "Dropping command batch of size: " << wire_size << ", due to the current state: " << status_unlock();
        return false;
    }
    if (std::numeric_limits<size_t>::max() - wire_size < send_queue_.size()) {
        VSOMEIP_ERROR_P << "Dropping command batch of size: " << wire_size << ", to avoid buffer overflow, state: " << status_unlock();
        return false;
    }
    if (queue_limit_ != QUEUE_SIZE_UNLIMITED && queue_limit_ - send_queue_.size() < wire_size) {
        VSOMEIP_ERROR_P << "Dropping command batch of size: " << wire_size << ", because the queue limit (" << queue_limit_
                        << ") would be exceeded, state: " << status_unlock();
        return false;
    }
    if (max_message_size_ < _batch.largest_command_) {
        VSOMEIP_ERROR_P << "Dropping command batch because a command size (" << _batch.largest_command_ << ") exceeded the limit ("
                        << max_message_size_ << "), state: " << status_unlock();
        return false;
    }
    send_queue_.insert(send_queue_.end(), _batch.buffer_.begin(), _batch.buffer_.end());
    send_unlock();
    return true;
}

void local_endpoint::connect_unlock() {
    if (state_ != state_e::INIT) {
        return;
    }
    auto config = configuration_.lock();
    if (!config) {
        return;
    }
    set_state_unlocked(state_e::CONNECTING);
    boost::system::error_code ec;
    socket_->prepare_connect(*config, ec);
    if (ec) {
        VSOMEIP_WARNING_P << "Handling error: " << ec.message() << ", " << socket_->to_string();
        // post to ensure same call semantics as if enqueued as a reaction. This avoids unlocking the mutex (as connect_cbk needs to be able
        // to call escalate)
        boost::asio::post(io_, [weak_self = weak_from_this(), ec] {
            if (auto self = weak_self.lock(); self) {
                self->connect_cbk(ec);
            }
        });
        return;
    }
    if (!connecting_timebox_) {
        connecting_timebox_ =
                timer::create(io_, std::chrono::milliseconds(VSOMEIP_DEFAULT_CONNECTING_TIMEOUT), [weak_self = weak_from_this()] {
                    if (auto self = weak_self.lock(); self) {
                        self->connect_cbk(boost::asio::error::timed_out);
                    }
                    return false;
                });
    }
    connecting_timebox_->start();
    socket_->async_connect([weak_self = weak_from_this()](auto const& _ec) {
        if (auto self = weak_self.lock(); self) {
            self->connect_cbk(_ec);
        }
    });
}

void local_endpoint::stop_internal(std::unique_lock<std::mutex>& lock, bool _due_to_error) {
    if (state_ == state_e::STOPPED) {
        return;
    }
    assert(!cleanup_handler_);
    if (cleanup_handler_) {
        VSOMEIP_ERROR_P << "Local endpoint was stopped outside its cleanup handler";
    }
    if (connect_debounce_) {
        connect_debounce_->stop();
    }
    if (connecting_timebox_) {
        connecting_timebox_->stop();
    }
    if (partial_message_timebox_) {
        partial_message_timebox_->stop();
    }

    uint32_t retry_count(0);
    while (true) {
        if (is_sending_) {
            if (_due_to_error || state_ == state_e::FAILED) {
                VSOMEIP_WARNING_P << "Stop due to error, will lose data, " << status_unlock();
                break;
            } else {
                VSOMEIP_WARNING_P << "Waiting [" << retry_count << "] to complete send, " << status_unlock();

                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(VSOMEIP_LOCAL_CLOSE_SEND_BUFFER_CHECK_PERIOD));
                lock.lock();
            }
        } else {
            break;
        }
        ++retry_count;
        if (retry_count > VSOMEIP_LOCAL_CLOSE_SEND_BUFFER_RETRIES) {
            VSOMEIP_WARNING_P << "Max retries reached to send! will lose data, " << status_unlock();
            break;
        }
    }

    socket_->stop(state_ == state_e::FAILED || _due_to_error);
    set_state_unlocked(state_e::STOPPED);
}

void local_endpoint::set_state_unlocked(state_e _state) {
    if (state_ == _state) {
        return;
    }
    VSOMEIP_INFO_P << "change state: " << state_ << " -> " << _state << ", " << status_unlock();
    state_ = _state;
}

void local_endpoint::receive_unlock() {
    socket_->async_receive(
            receive_buffer_->buffer(),
            [weak_self = weak_from_this(),
             buffer_cp = receive_buffer_ /*ensure memory remains alive until the cbk is invoked*/](auto const& _ec, size_t _bytes) {
                if (auto self = weak_self.lock(); self) {
                    self->receive_cbk(_ec, _bytes);
                }
            });
}
void local_endpoint::send_unlock() {
    if (is_started_ && state_ == state_e::CONNECTED && !is_sending_) {
        send_buffer_unlock();
    } else if (state_ == state_e::STOPPED || state_ == state_e::FAILED) {
        // any `send` in this state is "interesting", so log it
        VSOMEIP_WARNING_P << "Cannot send, " << status_unlock();
    }
}

void local_endpoint::send_buffer_unlock() {
    if (send_queue_.empty()) {
        is_sending_ = false;
        if (is_flushing_) {
            if (cleanup_handler_) {
                // Note that even though we "post" the no-error case here,
                // it "only" means that we receive a "stop" due to no error (and do not attempt to restart the routing connection)
                // If we would internally encounter some error this would still be captured in our internal state,
                // so that we will then close the socket due to our internal error anyhow
                // -> there should be no error-handling race by moving the cleanup_handler out
                // (and thereby guaranteeing that the cleanup code of this endpoint is executed exactly once)
                if (dispatching_) {
                    // Same ordering as an escalation: send_cbk can complete the drain on one io
                    // thread while another is still inside on_message(), so hand the cleanup to
                    // process() rather than letting the two run against each other.
                    pending_cleanup_due_to_error_ = false;
                } else {
                    boost::asio::post(io_, [handler = std::move(cleanup_handler_)] { handler(false); });
                }
            }
        }
        return;
    }
    is_sending_ = true;
    socket_->async_send(std::move(send_queue_), [weak_self = weak_from_this()](auto const& _ec, size_t _bytes, auto _buffer) {
        if (auto self = weak_self.lock(); self) {
            self->send_cbk(_ec, _bytes, std::move(_buffer));
        }
    });
    send_queue_ = {};
}

void local_endpoint::connect_cbk(boost::system::error_code const& _ec) {
    // first lock to ensure that if there is a close race with the timer
    // that the successful connect is not enqueued after the timer due to waiting
    // for the timer lock
    std::unique_lock lock{mutex_};
    if (connecting_timebox_) {
        connecting_timebox_->stop();
    }
    if (state_ != state_e::CONNECTING) {
        return;
    }
    if (!_ec) {
        if (peer_data_.id_ == VSOMEIP_ROUTING_CLIENT) {
            set_state_unlocked(state_e::CONNECTED);
            if (!assignment_timebox_) {
                assignment_timebox_ = timer::create(io_, std::chrono::seconds(3), [weak_self = weak_from_this()] {
                    if (auto self = weak_self.lock(); self) {
                        self->assignment_timeout();
                    }
                    return false;
                });
            }
            assignment_timebox_->start();
        } else {
            if (!is_allowed()) {
                escalate_internal(lock);
                return;
            }
            // Only the uid is comparable across both local transports: a local TCP connection
            // carries no gid. A uid mismatch is not necessarily an attack. We may simply be
            // connecting late to a client id that has meanwhile been re-used by a different
            // process. Either way the peer is not the one we were told about, so the connection
            // must not be used.
            if (auto const its_configuration = configuration_.lock(); its_configuration && its_configuration->is_security_enabled()
                && expected_sec_client_ && expected_sec_client_->user != peer_data_.sec_client_.user) {
                VSOMEIP_WARNING_P << "vSomeIP Security: local connection to client 0x" << hex4(peer_data_.id_)
                                  << " has uid=" << peer_data_.sec_client_.user << " instead of the reported " << expected_sec_client_->user
                                  << " (client id re-used?)";
                escalate_internal(lock);
                return;
            }
            set_state_unlocked(state_e::CONNECTED);
        }
        send_unlock();
        receive_unlock();
        return;
    }
    if (_ec == boost::asio::error::operation_aborted) {
        VSOMEIP_WARNING_P << "error: " << _ec.message() << ", socket stopped, state: " << status_unlock();
        escalate_internal(lock);
        return;
    }
    VSOMEIP_WARNING_P << "Error: " << _ec.message() << ", " << status_unlock();
    if (is_flushing_) {
        VSOMEIP_WARNING_P << "Interrupting connection attempts, state: " << status_unlock();
        escalate_internal(lock);
        return;
    }
    socket_->stop(true);
    if (max_connection_attempts_ == MAX_RECONNECTS_UNLIMITED || max_connection_attempts_ >= ++reconnect_counter_) {
        set_state_unlocked(state_e::INIT);
        if (!connect_debounce_) {
            connect_debounce_ =
                    timer::create(io_, std::chrono::milliseconds(VSOMEIP_DEFAULT_CONNECT_TIMEOUT), [weak_self = weak_from_this()] {
                        if (auto self = weak_self.lock(); self) {
                            std::scoped_lock const inner_lock{self->mutex_};
                            self->connect_unlock();
                        }
                        return false;
                    });
        }
        connect_debounce_->start();
    } else {
        VSOMEIP_WARNING_P << "Escalating the error: " << _ec.message() << ", " << status_unlock();
        escalate_internal(lock);
    }
}

std::string local_endpoint::status() const {
    std::scoped_lock const lock{mutex_};
    return status_unlock();
}
std::string local_endpoint::status_unlock() const {
    std::stringstream s;
    s << "Client: " << hex4(peer_data_.id_) << " (" << peer_data_.lc_token_ << "), connection : " << socket_->to_string() << ", "
      << socket_.get() << ", send_queue: " << send_queue_.size() << ", receive_buffer: " << *receive_buffer_
      << ", is_sending: " << std::boolalpha << is_sending_ << ", is_flushing: " << is_flushing_ << ", state: " << state_;
    return s.str();
}

void local_endpoint::send_cbk(boost::system::error_code const& _ec, [[maybe_unused]] size_t _bytes, std::vector<uint8_t> _send_buffer) {
    if (!_ec) {
        std::scoped_lock const lock{mutex_};
        if (state_ == state_e::CONNECTED) {
            send_buffer_unlock();
        } else {
            VSOMEIP_WARNING_P << "Unexpected state " << status_unlock();
        }

        return;
    }
    if (_send_buffer.size() > 0) {
        VSOMEIP_WARNING_P << "Error: " << _ec.message() << ", " << _send_buffer.size() << " bytes are dropped, " << status();
    }

    if (_ec != boost::asio::error::operation_aborted) {
        VSOMEIP_WARNING_P << "Escalating the error: " << _ec.message() << ", " << status();
        escalate();
        return;
    }
    VSOMEIP_WARNING_P << "Not dealing with the error: " << _ec.message() << ", " << status();
}

[[nodiscard]] bool local_endpoint::process(size_t _new_bytes, std::unique_lock<std::mutex>& _lock) {
    if (_new_bytes > 0 && !receive_buffer_->bump_end(_new_bytes)) {
        VSOMEIP_ERROR_P << "Inconsistent buffer handling, trying add the read of: " << _new_bytes << " bytes, escalating on "
                        << status_unlock();
        return false;
    }
    next_message_result result;
    auto routing = routing_host_.lock();
    if (!routing) {
        return false;
    }

    auto const check_stop_processing = [this]() {
        if (is_value(state_).any_of(state_e::FAILED, state_e::STOPPED)) {
            VSOMEIP_WARNING_P << "Stopping message processing, endpoint is terminated. Dropping any remaining buffered data, "
                              << status_unlock();
            return std::optional<bool>{false};
        }
        if (is_flushing_) {
            VSOMEIP_WARNING_P << "Stopping message processing, endpoint is flushing. Dropping any remaining buffered data, "
                              << status_unlock();
            if (partial_message_timebox_) {
                partial_message_timebox_->stop();
            }
            return std::optional<bool>{true};
        }
        return std::optional<bool>{};
    };

    if (auto const its_stop = check_stop_processing(); its_stop.has_value()) {
        return its_stop.value();
    }

    // avoid checking every incoming messages, if a client id was already received
    if (own_ == VSOMEIP_CLIENT_UNSET) {
        while (receive_buffer_->next_message(result)) {
            protocol::command_header cmd_header{};
            auto const header_bytes = protocol::deserialize(cmd_header, result.message_data_, result.message_size_);
            if (!header_bytes) {
                VSOMEIP_ERROR_P << "Received parsing error, socket > " << status_unlock();
            } else {
                if (cmd_header.id_ == protocol::id_e::ASSIGN_CLIENT_ACK_ID) {
                    if (client_t its_client;
                        protocol::deserialize(its_client, result.message_data_ + header_bytes, result.message_size_ - header_bytes)) {
                        own_ = its_client;
                        if (assignment_timebox_) {
                            assignment_timebox_->stop();
                        }
                    } else {
                        VSOMEIP_ERROR_P << "Received parsing error for ASSIGN_CLIENT_ACK, memory dump: "
                                        << utility::dump(result.message_data_, result.message_size_) << ", socket > " << status_unlock();
                    }
                }
            }
            dispatching_ = true;
            _lock.unlock(); // fine to unlock, because the caller needs to return, before we would schedule another read
            routing->on_message(result.message_data_, result.message_size_, peer_data_);
            _lock.lock(); // because next_message changes internal state -> lock
            dispatching_ = false;
            if (cleanup_handler_ && pending_cleanup_due_to_error_.has_value()) {
                cleanup_handler_t its_handler = std::move(cleanup_handler_);
                bool const its_due_to_error = pending_cleanup_due_to_error_.value();
                pending_cleanup_due_to_error_.reset();
                _lock.unlock();
                its_handler(its_due_to_error);
                _lock.lock();
            }
            if (auto const its_stop = check_stop_processing(); its_stop.has_value()) {
                return its_stop.value();
            }
        }
    } else {
        while (receive_buffer_->next_message(result)) {
            dispatching_ = true;
            _lock.unlock(); // fine to unlock, because the caller needs to return, before we would schedule another read
            routing->on_message(result.message_data_, result.message_size_, peer_data_);
            _lock.lock(); // because next_message changes internal state -> lock
            dispatching_ = false;
            if (cleanup_handler_ && pending_cleanup_due_to_error_.has_value()) {
                cleanup_handler_t its_handler = std::move(cleanup_handler_);
                bool const its_due_to_error = pending_cleanup_due_to_error_.value();
                pending_cleanup_due_to_error_.reset();
                _lock.unlock();
                its_handler(its_due_to_error);
                _lock.lock();
            }
            if (auto const its_stop = check_stop_processing(); its_stop.has_value()) {
                return its_stop.value();
            }
        }
    }

    if (result.error_) {
        VSOMEIP_ERROR_P << "Received parsing error, socket > " << status_unlock();
        return false;
    }
    if (result.incomplete_read_) {
        if (!partial_message_timebox_) {
            partial_message_timebox_ = timer::create(io_, std::chrono::seconds(5), [weak_self = weak_from_this()] {
                if (auto self = weak_self.lock(); self) {
                    self->partial_message_timeout();
                }
                return false;
            });
        }
        VSOMEIP_INFO_P << "Partial message received. Starting sanity timer: " << status_unlock();
        partial_message_timebox_->start(); // also restarts an already running timer
    } else {
        if (partial_message_timebox_) {
            if (partial_message_timebox_->is_running()) {
                VSOMEIP_INFO_P << "Stopping sanity timer: " << status_unlock();
            }
            partial_message_timebox_->stop();
        }
    }
    receive_buffer_->shift_front();
    receive_unlock();
    return true;
}

void local_endpoint::assignment_timeout() {
    std::unique_lock lock{mutex_};
    if (own_ == VSOMEIP_CLIENT_UNSET) {
        VSOMEIP_ERROR_P << " ";
        escalate_internal(lock);
        return;
    }
}

void local_endpoint::receive_cbk(boost::system::error_code const& _ec, size_t _bytes) {
    if (_ec) {
        VSOMEIP_WARNING_P << "Escalating the error: " << _ec.message() << " socket > " << status();
        if (_ec != boost::asio::error::operation_aborted) {
            escalate();
        }
        return;
    }
    if (std::unique_lock lock{mutex_}; !process(_bytes, lock)) {
        escalate_internal(lock);
    }
}

bool local_endpoint::is_allowed() {
    auto end = [&] {
        socket_->stop(true);
        return false;
    };
    auto config = configuration_.lock();
    if (!config) {
        VSOMEIP_WARNING_P << "Configuration unavailable, rejecting " << status_unlock();
        return end();
    }
    auto routing = routing_host_.lock();
    if (!routing) {
        VSOMEIP_ERROR_P << "Routing host unavailable, rejecting " << status_unlock();
        return end();
    }
    auto its_pm = routing->get_policy_manager();
    auto its_sec = routing->get_security();

    if (!socket_->update(peer_data_.sec_client_, *config, its_sec.get())) {
        VSOMEIP_WARNING_P << "Escalating after a failed sec_client update, socket > " << status_unlock();
        return end();
    }
    if (config->is_security_enabled()) {
        if (const bool is_routing_host = (peer_data_.id_ == config->get_id(config->get_routing_host_name()));
            !config->check_routing_credentials(peer_data_.id_, peer_data_.sec_client_)
            || (is_routing_host && its_sec && VSOMEIP_SEC_OK != its_sec->authenticate_router(&peer_data_.sec_client_))) {
            VSOMEIP_ERROR_P << "vSomeIP Security: Rejecting new connection with routing manager client ID 0x" << hex4(peer_data_.id_)
                            << " uid/gid= " << peer_data_.sec_client_.user << "/" << peer_data_.sec_client_.group
                            << " because passed credentials do not match with routing manager credentials! " << status_unlock();
            return end();
        }

        if (!its_pm->check_credentials(peer_data_.id_, &peer_data_.sec_client_)) {
            VSOMEIP_ERROR_P << "vSomeIP Security: Client 0x" << hex4(own_) << " received client credentials from client 0x"
                            << hex4(peer_data_.id_) << " which violates the security policy : uid/gid=" << peer_data_.sec_client_.user
                            << "/" << peer_data_.sec_client_.group;
            return end();
        }
    }
    // For UDS clients that advertised a routing address/port in assign_client_command,
    // verify the claimed port falls within the range configured for their uid/gid.
    // Without this check, any local process could claim an arbitrary TCP endpoint
    // and have the routing manager treat it as authoritative.
    if (config->is_uds_preferred() && socket_->own_port() == VSOMEIP_SEC_PORT_UNUSED && peer_data_.id_ == VSOMEIP_ROUTING_CLIENT) {
        auto const allowed_ranges = config->get_routing_guest_ports(peer_data_.sec_client_.user, peer_data_.sec_client_.group);
        auto const its_port = peer_endpoint().port();
        bool const port_allowed = std::any_of(allowed_ranges.begin(), allowed_ranges.end(),
                                              [&](auto const& r) { return its_port >= r.first && its_port <= r.second; });
        if (!port_allowed) {
            VSOMEIP_ERROR_P << "vSomeIP Security: Rejecting claimed routing port " << its_port
                            << " from uid/gid=" << peer_data_.sec_client_.user << "/" << peer_data_.sec_client_.group
                            << " (not in allowed range for this uid/gid), client: " << hex4(peer_data_.id_);
            return false;
        }
    }
    return true;
}

void local_endpoint::start_flushing() {

    std::scoped_lock const lock{mutex_};
    if (!is_started_) {
        VSOMEIP_ERROR_P << "Trying to flush a non-started endpoint: " << status_unlock();
        return;
    }
    if (is_value(state_).any_of(state_e::FAILED, state_e::STOPPED)) {
        return;
    }
    is_flushing_ = true;
    if (state_ == state_e::INIT && cleanup_handler_) {
        // we are currently waiting for another connection attempt
        boost::asio::post(io_, [f = std::move(cleanup_handler_)] { f(true); });
        return;
    }
    send_unlock();
}

void local_endpoint::request_cleanup(bool _due_to_error) {
    // post to uphold the interface contract of the local_endpoint:
    // No public API call will lead to a callback invocation
    boost::asio::post(io_, [weak_self = weak_from_this(), _due_to_error] {
        if (auto self = weak_self.lock(); self) {
            std::unique_lock lock{self->mutex_};
            self->escalate_internal(lock, _due_to_error);
        }
    });
}

void local_endpoint::register_cleanup_handler(const cleanup_handler_t& _handler) {
    std::scoped_lock const lock{mutex_};
    cleanup_handler_ = _handler;
}

void local_endpoint::print_status() {
    VSOMEIP_INFO_P << status();
}

size_t local_endpoint::get_queue_size() const {
    std::scoped_lock const lock{mutex_};
    return send_queue_.size();
}

std::string local_endpoint::get_env() const {
    return peer_data_.env_;
}

vsomeip_sec_client_t local_endpoint::get_sec_client() const {
    return peer_data_.sec_client_;
}

uint16_t local_endpoint::get_local_port() const {
    return socket_->own_port();
}
boost::asio::ip::tcp::endpoint local_endpoint::peer_endpoint() const {
    if (!peer_data_.routing_address_.is_unspecified()) {
        return {peer_data_.routing_address_, peer_data_.routing_port_};
    }
    return socket_->peer_endpoint();
}

client_t local_endpoint::connected_client() const {
    return peer_data_.id_;
}

std::string local_endpoint::name() const {
    return socket_->to_string();
}

void local_endpoint::partial_message_timeout() {
    std::unique_lock lock{mutex_};
    VSOMEIP_ERROR_P << status_unlock();
    receive_buffer_->print_dump();
    escalate_internal(lock);
}

template bool local_endpoint::send<protocol::subscribe_command_data>(protocol::subscribe_command_data const&,
                                                                     std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::unsubscribe_command_data>(protocol::unsubscribe_command_data const&,
                                                                       std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::send_command_data>(protocol::send_command_data const&,
                                                                std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::send_command_raw>(protocol::send_command_raw const&,
                                                               std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::service_command_data>(protocol::service_command_data const&,
                                                                   std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::multiple_service_command_data>(protocol::multiple_service_command_data const&,
                                                                            std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::simple_command_data>(protocol::simple_command_data const&,
                                                                  std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::release_service_command_data>(protocol::release_service_command_data const&,
                                                                           std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::subscribe_answer_command_data>(protocol::subscribe_answer_command_data const&,
                                                                            std::shared_ptr<trace::connector_impl> const&);
template bool
local_endpoint::send<protocol::single_field_command_data<offer_type_e>>(protocol::single_field_command_data<offer_type_e> const&,
                                                                        std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::assign_client_ack_command_data>(protocol::assign_client_ack_command_data const&,
                                                                             std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::single_field_command_data<uint32_t>>(protocol::single_field_command_data<uint32_t> const&,
                                                                                  std::shared_ptr<trace::connector_impl> const&);

template bool local_endpoint::send<protocol::register_events_command_data>(protocol::register_events_command_data const&,
                                                                           std::shared_ptr<trace::connector_impl> const&);

template bool local_endpoint::send<protocol::unregister_event_command_data>(protocol::unregister_event_command_data const&,
                                                                            std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::unsubscribe_ack_command_data>(protocol::unsubscribe_ack_command_data const&,
                                                                           std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::remove_security_policy_command_data>(protocol::remove_security_policy_command_data const&,
                                                                                  std::shared_ptr<trace::connector_impl> const&);
template bool
local_endpoint::send<protocol::update_security_credentials_command_data>(protocol::update_security_credentials_command_data const&,
                                                                         std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::update_security_policy_command_data>(protocol::update_security_policy_command_data const&,
                                                                                  std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::distribute_security_policies_data>(protocol::distribute_security_policies_data const&,
                                                                                std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::routing_info_command_data>(protocol::routing_info_command_data const&,
                                                                        std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::config_command_data>(protocol::config_command_data const&,
                                                                  std::shared_ptr<trace::connector_impl> const&);
template bool local_endpoint::send<protocol::assign_client_command_data>(protocol::assign_client_command_data const&,
                                                                         std::shared_ptr<trace::connector_impl> const&);
}

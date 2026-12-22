// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <vector>
#include <chrono>
#include <thread>

#include <boost/array.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/ip/udp.hpp>
#include <boost/utility.hpp>
#include <vsomeip/constants.hpp>
#include "../../utility/include/service_instance_map.hpp"

#include "boardnet_endpoint_host.hpp"
#include "buffer.hpp"
#include "endpoint_impl.hpp"
#include "client_endpoint.hpp"
#include "tp.hpp"

namespace boost::asio::ip {
class tcp;
}

namespace vsomeip_v3 {

class endpoint;
class boardnet_endpoint_host;
class tcp_socket;
class udp_socket;

template<typename Protocol>
class client_endpoint_impl : public endpoint_impl<Protocol>,
                             public client_endpoint,
                             public std::enable_shared_from_this<client_endpoint_impl<Protocol>> {
public:
    typedef typename Protocol::endpoint endpoint_type;
    using socket_type = std::conditional_t<std::is_same_v<Protocol, boost::asio::ip::tcp>, tcp_socket, udp_socket>;

    client_endpoint_impl(const std::shared_ptr<boardnet_endpoint_host>& _boardnet_endpoint_host,
                         const std::shared_ptr<boardnet_routing_host>& _routing_host, const endpoint_type& _local,
                         const endpoint_type& _remote, boost::asio::io_context& _io, const std::shared_ptr<configuration>& _configuration);
    virtual ~client_endpoint_impl();

    bool send(const uint8_t* _data, uint32_t _size);
    bool send(const std::vector<byte_t>& _cmd_header, const byte_t* _data, uint32_t _size);
    bool send_to(const std::shared_ptr<endpoint_definition> _target, const byte_t* _data, uint32_t _size);
    bool send_error(const std::shared_ptr<endpoint_definition> _target, const byte_t* _data, uint32_t _size);
    bool flush();

    virtual void stop(bool _due_to_error);
    async::hook stop_after_drain() override;
    virtual void restart(bool _force = false) = 0;

    bool is_client() const;

    bool is_closed() const override;
    void start_if_closed() override;
    bool is_established() const;
    bool is_established_or_connected() const;
    void set_established(bool _established);
    void set_connected(bool _connected);
    virtual bool get_remote_address(boost::asio::ip::address& _address) const;
    virtual uint16_t get_remote_port() const;

    uint16_t get_local_port() const;
    virtual bool is_reliable() const = 0;

    size_t get_queue_size() const;

public:
    void cancel_and_connect_cbk(boost::system::error_code const& _error);
    void connect_cbk(boost::system::error_code const& _error);
    void wait_connect_cbk(boost::system::error_code const& _error);
    void wait_connecting_cbk(boost::system::error_code const& _error);
    void flush_cbk(boost::system::error_code const& _error);

public:
    virtual void connect() = 0;
    virtual void receive() = 0;
    virtual void print_status() = 0;

protected:
    enum class cei_state_e : uint8_t { CLOSED, CONNECTING, CONNECTED, ESTABLISHED };
    // lifecycle on top of the connection state: DRAINING sends what was accepted before stop, then closes
    enum class stop_mode_e : uint8_t { RUNNING, DRAINING, STOPPED };

    enum class connecting_timer_state_e : uint8_t { IN_PROGRESS, FINISH_SUCCESS, FINISH_ERROR };

    std::pair<message_buffer_ptr_t, uint32_t> get_front();
    virtual void send_queued(std::pair<message_buffer_ptr_t, uint32_t>& _entry) = 0;
    virtual void get_configured_times_from_endpoint(service_t _service, major_version_t _major, method_t _method,
                                                    std::chrono::nanoseconds* _debouncing,
                                                    std::chrono::nanoseconds* _maximum_retention) const = 0;
    void close_socket(bool _recreate_socket, bool _due_to_error);
    void close_socket_unlocked(bool _recreate_socket);
    void on_queue_drained_unlocked();
    bool abort_drain_unlocked();
    void notify_disconnect(disconnect_reason_e _reason);
    void start_connect_timer();
    void start_connecting_timer();
    bool check_message_size(uint32_t _size) const;
    typename endpoint_impl<Protocol>::cms_ret_e segment_message(const uint8_t* const _data, uint32_t _size);
    bool check_queue_limit(const uint8_t* _data, uint32_t _size) const;
    // Bytes held in the batching stage (the current train_ plus all trains
    // parked in dispatched_trains_) that have not yet been moved to queue_.
    // Computed on demand and counted against queue_limit_ so pending trains
    // cannot grow memory unbounded during high-frequency sending.
    size_t get_pending_train_size() const;
    void queue_train(const std::shared_ptr<train>& _train);
    void update_last_departure();
    bool ensure_connected(const boost::system::error_code& _error);
    const char* to_string(cei_state_e state);

protected:
    mutable std::mutex socket_mutex_;
    std::unique_ptr<socket_type> socket_;
    const endpoint_type remote_;

    boost::asio::steady_timer flush_timer_;

    std::mutex connect_timer_mutex_;
    boost::asio::steady_timer connect_timer_;
    std::atomic<uint32_t> connect_timeout_;
    std::atomic<cei_state_e> state_;
    std::atomic<uint32_t> reconnect_counter_;
    std::chrono::steady_clock::time_point reconnect_start_time_;

    std::mutex connecting_timer_mutex_;
    boost::asio::steady_timer connecting_timer_;
    std::condition_variable connecting_timer_condition_;
    std::atomic<connecting_timer_state_e> connecting_timer_state_;
    std::atomic<uint32_t> connecting_timeout_;

    // send data
    std::shared_ptr<train> train_;
    std::map<std::chrono::steady_clock::time_point, std::deque<std::shared_ptr<train>>> dispatched_trains_;
    boost::asio::steady_timer dispatch_timer_;
    std::chrono::steady_clock::time_point last_departure_;
    std::atomic<bool> has_last_departure_;

    std::deque<std::pair<message_buffer_ptr_t, uint32_t>> queue_;
    size_t queue_size_;

    mutable std::recursive_mutex mutex_;

    std::atomic<bool> was_not_connected_;

    std::atomic<bool> is_sending_;

    // changed under mutex_; read without it to drop incoming data once stopped
    std::atomic<stop_mode_e> stop_mode_;
    // guarded by mutex_; set by stop_internal() when draining, fired once by notify_closed()
    async::trigger on_closed_;

    boost::asio::io_context::strand strand_;

private:
    virtual std::string get_remote_information() const = 0;
    virtual bool tp_segmentation_enabled(service_instance_t _si, method_t _method) const;
    virtual uint32_t get_max_allowed_reconnects() const = 0;
    virtual void max_allowed_reconnects_reached() = 0;
    void send_segments(const tp::tp_split_messages_t& _segments, uint32_t _separation_time);

    void schedule_train();

    void start_dispatch_timer(const std::chrono::steady_clock::time_point& _now);
    void cancel_dispatch_timer();
    void move_trains_to_queue();
    async::hook stop_internal(bool _due_to_error, bool _drain);
    void discard_queue_unlocked();
    void notify_closed();
    void recreate_socket();
};

} // namespace vsomeip_v3

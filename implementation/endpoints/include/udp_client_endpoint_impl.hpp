// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <memory>

#include <boost/asio/strand.hpp>
#include <boost/asio/ip/udp.hpp>

#include <vsomeip/defines.hpp>

#include "client_endpoint_impl.hpp"
#include "tp_reassembler.hpp"

namespace vsomeip_v3 {

class endpoint_adapter;

typedef client_endpoint_impl<boost::asio::ip::udp> udp_client_endpoint_base_impl;

class udp_client_endpoint_impl : public udp_client_endpoint_base_impl {

public:
    udp_client_endpoint_impl(const std::shared_ptr<boardnet_endpoint_host>& _boardnet_endpoint_host,
                             const std::shared_ptr<boardnet_routing_host>& _routing_host, const endpoint_type& _local,
                             const endpoint_type& _remote, boost::asio::io_context& _io,
                             const std::shared_ptr<configuration>& _configuration);
    virtual ~udp_client_endpoint_impl();

    void start();
    void restart(bool _force);

    void receive_cbk(boost::system::error_code const& _error, size_t _bytes, std::shared_ptr<message_buffer_t> _recv_buffer);

    uint16_t get_local_port() const;

    bool get_remote_address(boost::asio::ip::address& _address) const;
    uint16_t get_remote_port() const;
    bool is_local() const;

    void print_status();
    bool is_reliable() const;

    void send_cbk(boost::system::error_code const& _error, size_t _bytes, const message_buffer_ptr_t& _sent_msg);

private:
    void send_queued(std::pair<message_buffer_ptr_t, uint32_t>& _entry);
    void get_configured_times_from_endpoint(service_t _service, major_version_t _major, method_t _method,
                                            std::chrono::nanoseconds* _debouncing, std::chrono::nanoseconds* _maximum_retention) const;
    void connect();
    void receive() override;
    void receive(std::shared_ptr<message_buffer_t> _recv_buffer);
    std::string get_address_port_remote() const;
    std::string get_address_port_local() const;
    std::string get_remote_information() const;
    bool tp_segmentation_enabled(service_instance_t _si, method_t _method) const;
    uint32_t get_max_allowed_reconnects() const;
    void max_allowed_reconnects_reached();

private:
    const boost::asio::ip::address remote_address_;
    const uint16_t remote_port_;
    const int udp_receive_buffer_size_;
    std::shared_ptr<tp::tp_reassembler> tp_reassembler_;
    std::chrono::steady_clock::time_point last_sent_;
};

} // namespace vsomeip_v3

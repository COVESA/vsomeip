// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include "abstract_socket_factory.hpp"

namespace vsomeip_v3 {

class asio_socket_factory final : public abstract_socket_factory {
public:
    ~asio_socket_factory() override = default;

    std::unique_ptr<boost::asio::io_context> create_io_context(std::string const& _name) override;

#if defined(__linux__)
    std::shared_ptr<abstract_netlink_connector> create_netlink_connector(boost::asio::io_context& _io,
                                                                         const boost::asio::ip::address& _address,
                                                                         const boost::asio::ip::address& _multicast_address,
                                                                         bool _is_requiring_link) override;
#endif

    std::unique_ptr<tcp_socket> create_tcp_socket(boost::asio::io_context& _io) override;
    std::unique_ptr<tcp_acceptor> create_tcp_acceptor(boost::asio::io_context& _io) override;
    std::unique_ptr<udp_socket> create_udp_socket(boost::asio::io_context& _io) override;

#if defined(__linux__) || defined(__QNX__)
    std::unique_ptr<uds_socket> create_uds_socket(boost::asio::io_context& _io) override;
    std::unique_ptr<uds_acceptor> create_uds_acceptor(boost::asio::io_context& _io) override;
#endif

    std::unique_ptr<abstract_timer> create_timer(boost::asio::io_context& _io) override;

    std::shared_ptr<abstract_clock> get_clock() override;
};

}

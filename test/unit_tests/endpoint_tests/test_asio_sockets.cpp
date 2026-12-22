// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include "../../../implementation/endpoints/include/asio_tcp_socket.hpp"
#include "../../../implementation/endpoints/include/asio_uds_acceptor.hpp"
#include "../../../implementation/endpoints/include/asio_uds_socket.hpp"

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/system/error_code.hpp>

#include <unistd.h>

#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <string>

namespace vsomeip_v3::testing {

struct test_asio_wrapper_destruction : ::testing::Test {
    void SetUp() override { ::unlink(uds_endpoint_.path().c_str()); }
    void TearDown() override { ::unlink(uds_endpoint_.path().c_str()); }

    auto record() {
        return [this](boost::system::error_code const& _ec, auto...) { result_ = _ec; };
    }

    void await_result() {
        auto const its_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!result_ && io_.run_one_until(its_deadline) > 0) { }
        ASSERT_TRUE(result_.has_value());
        ASSERT_FALSE(*result_) << result_->message();
        result_.reset();
    }

    void expect_aborted() {
        io_.poll();
        ASSERT_TRUE(result_.has_value()) << "the pending operation outlived the wrapper";
        EXPECT_EQ(*result_, boost::asio::error::operation_aborted);
    }

    boost::asio::io_context io_;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_{io_.get_executor()};
    boost::asio::local::stream_protocol::endpoint uds_endpoint_{"/tmp/vsomeip-asio-wrapper-" + std::to_string(::getpid())};
    std::array<char, 1> buffer_{};
    std::optional<boost::system::error_code> result_;
};

TEST_F(test_asio_wrapper_destruction, a_destroyed_tcp_acceptor_aborts_its_pending_accept) {
    std::unique_ptr<tcp_acceptor> acceptor = std::make_unique<asio_tcp_acceptor>(io_);
    std::unique_ptr<tcp_socket> peer = std::make_unique<asio_tcp_socket>(io_);
    boost::asio::ip::tcp::endpoint const local{boost::asio::ip::address_v4::loopback(), 0};
    boost::asio::ip::tcp::endpoint peer_endpoint;

    boost::system::error_code ec;
    acceptor->open(local.protocol(), ec);
    ASSERT_FALSE(ec);
    acceptor->bind(local, ec);
    ASSERT_FALSE(ec);
    acceptor->listen(tcp_acceptor::max_connection, ec);
    ASSERT_FALSE(ec);
    acceptor->async_accept(*peer, peer_endpoint, record());

    acceptor.reset();
    expect_aborted();
}

TEST_F(test_asio_wrapper_destruction, a_destroyed_tcp_socket_aborts_its_pending_receive) {
    boost::asio::ip::tcp::acceptor listener{io_, {boost::asio::ip::address_v4::loopback(), 0}};
    std::unique_ptr<tcp_socket> socket = std::make_unique<asio_tcp_socket>(io_);

    socket->async_connect(listener.local_endpoint(), record());
    await_result();
    socket->async_receive(boost::asio::buffer(buffer_), record());

    socket.reset();
    expect_aborted();
}

TEST_F(test_asio_wrapper_destruction, a_destroyed_uds_acceptor_aborts_its_pending_accept) {
    std::unique_ptr<uds_acceptor> acceptor = std::make_unique<asio_uds_acceptor>(io_);
    std::unique_ptr<uds_socket> peer = std::make_unique<asio_uds_socket>(io_);
    uds_acceptor::endpoint peer_endpoint;

    boost::system::error_code ec;
    acceptor->open(uds_endpoint_.protocol(), ec);
    ASSERT_FALSE(ec);
    acceptor->bind(uds_endpoint_, ec);
    ASSERT_FALSE(ec);
    acceptor->listen(boost::asio::socket_base::max_listen_connections, ec);
    ASSERT_FALSE(ec);
    acceptor->async_accept(*peer, peer_endpoint, record());

    acceptor.reset();
    expect_aborted();
}

TEST_F(test_asio_wrapper_destruction, a_destroyed_uds_socket_aborts_its_pending_receive) {
    boost::asio::local::stream_protocol::acceptor listener{io_, uds_endpoint_};
    std::unique_ptr<uds_socket> socket = std::make_unique<asio_uds_socket>(io_);

    socket->async_connect(uds_endpoint_, record());
    await_result();
    socket->async_receive(boost::asio::buffer(buffer_), record());

    socket.reset();
    expect_aborted();
}
}

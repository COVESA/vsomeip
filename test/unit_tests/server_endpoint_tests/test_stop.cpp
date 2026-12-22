// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <chrono>
#include <memory>
#include <mutex>
#include <optional>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>

#include "fake_server_endpoint.hpp"

using namespace vsomeip_v3;
using namespace std::chrono_literals;

using ::testing::_;
using ::testing::NiceMock;

namespace {

struct server_endpoint_stop_test : public ::testing::Test {
    boost::asio::io_context io_;
    std::shared_ptr<fake_server_endpoint> endpoint_ = std::make_shared<NiceMock<fake_server_endpoint>>(io_);
    boost::asio::ip::udp::endpoint target_{boost::asio::ip::make_address("127.0.0.1"), 30510};

    [[nodiscard]] bool send(message_buffer_t const& _message) {
        std::scoped_lock lock{endpoint_->mutex_};
        return endpoint_->send_intern(target_, _message.data(), static_cast<uint32_t>(_message.size()));
    }

    [[nodiscard]] uint32_t token() const {
        std::scoped_lock lock{endpoint_->mutex_};
        return endpoint_->targets_token_;
    }

    struct target_state {
        size_t queued_;
        bool is_sending_;
        size_t train_bytes_;
    };
    [[nodiscard]] std::optional<target_state> state() const {
        std::scoped_lock lock{endpoint_->mutex_};
        auto const it = endpoint_->targets_.find(target_);
        if (it == endpoint_->targets_.end()) {
            return std::nullopt;
        }
        return target_state{it->second.queue_.size(), it->second.is_sending_, it->second.train_->buffer_->size()};
    }
};

} // namespace

TEST_F(server_endpoint_stop_test, stop_drops_queued_buffers_and_client_targets) {
    /**
     * 1. a message cannot depart and stays queued for the target (e.g. no socket during suspend)
     * 2. a request of a client was received from the target
     * 3. the endpoint is stopped
     * 4. a new message is sent to the same address
     * -> the message of 4. departs alone, and no response route of 2. survives
     **/

    // 1.
    EXPECT_CALL(*endpoint_, send_queued(_)).WillOnce([](target_data_iterator_type const) { return false; });
    ASSERT_TRUE(send(make_message(0x1234, 0x5678, 0x0001)));
    {
        std::scoped_lock lock{endpoint_->mutex_};
        ASSERT_EQ(endpoint_->targets_.at(target_).queue_.size(), 1u);
    }

    // 2.
    auto const client = fake_server_endpoint::to_clients_key(0x1234, 0x5678, 0x0001);
    endpoint_->set_client_target(client, target_);

    // 3.
    endpoint_->stop(false);

    // 4.
    message_buffer_ptr_t departed;
    EXPECT_CALL(*endpoint_, send_queued(_)).WillOnce([&departed](target_data_iterator_type const _it) {
        return drain_queue(_it, &departed);
    });
    auto const message = make_message(0x1234, 0x5678, 0x0002);
    ASSERT_TRUE(send(message));

    ASSERT_NE(departed, nullptr);
    EXPECT_EQ(*departed, message);
    EXPECT_FALSE(endpoint_->get_client_target(client).has_value());
}

TEST_F(server_endpoint_stop_test, stop_drops_pending_trains) {
    /**
     * 1. a message waits in a train for its retention time
     * 2. the endpoint is stopped before the train departs
     * -> the train never departs
     **/

    auto const retention = 10ms;
    endpoint_->set_configured_times(0x1234, 0x5678, 0ns, retention);
    EXPECT_CALL(*endpoint_, send_queued(_)).Times(0);

    // 1.
    ASSERT_TRUE(send(make_message(0x1234, 0x5678)));
    {
        std::scoped_lock lock{endpoint_->mutex_};
        ASSERT_FALSE(endpoint_->targets_.at(target_).train_->buffer_->empty());
    }

    // 2.
    endpoint_->stop(false);

    // a surviving train would depart after its retention time
    io_.run_for(5 * retention);

    std::scoped_lock lock{endpoint_->mutex_};
    EXPECT_TRUE(endpoint_->targets_.empty());
}

TEST_F(server_endpoint_stop_test, send_completion_of_dropped_target_does_not_touch_new_target) {
    /**
     * 1. a message is in flight to the target
     * 2. the endpoint is stopped
     * 3. a new message to the same address is in flight
     * 4. the completion of 1. arrives late
     * -> the message of 3. is still in flight
     * 5. the completion of 3. arrives
     * -> the message of 3. is done
     **/

    EXPECT_CALL(*endpoint_, send_queued(_)).Times(2).WillRepeatedly([](target_data_iterator_type const _it) {
        _it->second.is_sending_ = true;
        return false;
    });
    auto const message = make_message(0x1234, 0x5678);
    auto const size = message.size();

    // 1.
    ASSERT_TRUE(send(message));
    auto const first = token();

    // 2.
    endpoint_->stop(false);

    // 3.
    ASSERT_TRUE(send(message));
    auto const second = token();
    ASSERT_NE(first, second);

    // 4.
    endpoint_->send_cbk(target_, first, {}, size);
    auto const after_stale = state();
    ASSERT_TRUE(after_stale.has_value());
    EXPECT_EQ(after_stale->queued_, 1u);
    EXPECT_TRUE(after_stale->is_sending_);

    // 5.
    endpoint_->send_cbk(target_, second, {}, size);
    auto const after_own = state();
    ASSERT_TRUE(after_own.has_value());
    EXPECT_EQ(after_own->queued_, 0u);
    EXPECT_FALSE(after_own->is_sending_);
}

TEST_F(server_endpoint_stop_test, expired_dispatch_timer_of_dropped_target_does_not_flush_new_target) {
    /**
     * 1. a message waits in a train
     * 2. its dispatch timer expires, but the endpoint is stopped before the handler runs
     * 3. a new message to the same address waits in a train
     * 4. the handler of 2. runs
     * -> the train of 3. keeps waiting for its own retention time
     **/

    endpoint_->set_configured_times(0x1234, 0x5678, 0ns, 1h);
    EXPECT_CALL(*endpoint_, send_queued(_)).Times(0);
    auto const message = make_message(0x1234, 0x5678);

    // 1.
    ASSERT_TRUE(send(message));
    auto const expired = token();

    // 2.
    endpoint_->stop(false);

    // 3.
    ASSERT_TRUE(send(message));

    // 4.
    endpoint_->flush_cbk(target_, expired, {});

    auto const after = state();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->train_bytes_, message.size());
}

// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include <gmock/gmock.h>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/udp.hpp>

#include "../../../implementation/endpoints/include/server_endpoint_impl.hpp"
#include "../../../implementation/endpoints/include/endpoint_definition.hpp"
#include "../../../implementation/service_discovery/include/defines.hpp"

namespace vsomeip_v3 {

using target_data_iterator_type = server_endpoint_impl<boost::asio::ip::udp>::target_data_iterator_type;

// Mimics the production send_queued() behavior closely enough for the tests:
// drains whatever ended up in the target's queue (optionally handing the
// single buffer it contained back to the caller) and resets queue_size_.
inline bool drain_queue(const target_data_iterator_type _it, message_buffer_ptr_t* _captured_buffer = nullptr) {
    auto& its_queue = _it->second.queue_;
    if (_captured_buffer != nullptr && !its_queue.empty()) {
        *_captured_buffer = its_queue.front().first;
    }
    while (!its_queue.empty()) {
        its_queue.pop_front();
    }
    _it->second.queue_size_ = 0;
    return false;
}

class fake_server_endpoint : public server_endpoint_impl<boost::asio::ip::udp> {
public:
    explicit fake_server_endpoint(boost::asio::io_context& _io) :
        server_endpoint_impl<boost::asio::ip::udp>(nullptr, nullptr, _io, nullptr) {
        queue_limit_ = QUEUE_SIZE_UNLIMITED;
        max_message_size_ = VSOMEIP_MAX_UDP_MESSAGE_SIZE;

        // Defaults so that tests which don't care about a particular
        // (service, method) pair - or about send_queued() at all - still get
        // sane behavior without having to set up their own actions.
        ON_CALL(*this, get_configured_times_from_endpoint(::testing::_, ::testing::_, ::testing::_, ::testing::_))
                .WillByDefault(::testing::DoAll(::testing::SetArgPointee<2>(std::chrono::nanoseconds::zero()),
                                                ::testing::SetArgPointee<3>(std::chrono::nanoseconds::zero())));
        ON_CALL(*this, send_queued(::testing::_)).WillByDefault([](const target_data_iterator_type _it) { return drain_queue(_it); });
    }

    using server_endpoint_impl<boost::asio::ip::udp>::send_intern;
    using server_endpoint_impl<boost::asio::ip::udp>::targets_;
    using server_endpoint_impl<boost::asio::ip::udp>::mutex_;
    using server_endpoint_impl<boost::asio::ip::udp>::targets_token_;
    using server_endpoint_impl<boost::asio::ip::udp>::to_clients_key;
    using server_endpoint_impl<boost::asio::ip::udp>::set_client_target;
    using server_endpoint_impl<boost::asio::ip::udp>::get_client_target;

    // Configures the debounce/retention values get_configured_times_from_endpoint()
    // reports for a given (service, method), the same way the real
    // configuration lookup would. Kept as a thin helper over ON_CALL so that
    // test bodies don't need to know about gmock actions/matchers.
    void set_configured_times(service_t _service, method_t _method, std::chrono::nanoseconds _debouncing,
                              std::chrono::nanoseconds _retention) {
        ON_CALL(*this, get_configured_times_from_endpoint(_service, _method, ::testing::_, ::testing::_))
                .WillByDefault(::testing::DoAll(::testing::SetArgPointee<2>(_debouncing), ::testing::SetArgPointee<3>(_retention)));
    }

    void set_max_message_size(uint32_t _size) { max_message_size_ = _size; }

    void set_queue_limit(configuration::endpoint_queue_limit_t _limit) { queue_limit_ = _limit; }

    void init(const endpoint_type&, boost::system::error_code&) override { }

    MOCK_METHOD(bool, send_queued, (const target_data_iterator_type), (override));
    MOCK_METHOD(void, get_configured_times_from_endpoint, (service_t, method_t, std::chrono::nanoseconds*, std::chrono::nanoseconds*),
                (const, override));

    bool get_default_target(service_t, endpoint_type&) const override { return false; }
    void print_status() override { }
    bool is_reliable() const override { return false; }
    uint16_t get_local_port() const override { return 30509; }

    void start() override { }
    void receive() override { }
    bool is_local() const override { return false; }
    bool send_to(const std::shared_ptr<endpoint_definition>, const byte_t*, uint32_t) override { return true; }
    bool send_error(const std::shared_ptr<endpoint_definition>, const byte_t*, uint32_t) override { return true; }

private:
    std::string get_remote_information(const target_data_iterator_type) const override { return "test"; }
    std::string get_remote_information(const endpoint_type&) const override { return "test"; }
    bool tp_segmentation_enabled(service_instance_t, method_t) const override { return false; }
};

inline message_buffer_t make_message(service_t _service, method_t _method, session_t _session = 0x0001) {
    message_buffer_t its_message{
            static_cast<byte_t>((_service >> 8) & 0xFF),
            static_cast<byte_t>(_service & 0xFF),
            static_cast<byte_t>((_method >> 8) & 0xFF),
            static_cast<byte_t>(_method & 0xFF),
            0x00,
            0x00,
            0x00,
            0x08,
            0x00,
            0x00,
            static_cast<byte_t>((_session >> 8) & 0xFF),
            static_cast<byte_t>(_session & 0xFF),
            0x01,
            0x01,
            0x00,
            0x00,
    };
    return its_message;
}

} // namespace vsomeip_v3

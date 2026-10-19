// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <iomanip>

#include "../include/tp_reassembler.hpp"

#include <vsomeip/defines.hpp>
#include <vsomeip/enumeration_types.hpp>

#include "logger_ext.hpp"
#include "../include/tp.hpp"
#include "../../utility/include/bithelper.hpp"
#include "../../utility/include/utility.hpp"

#include "internal.hpp"

#define VSOMEIP_LOG_PREFIX "tp_reassembler"

namespace vsomeip_v3 {
namespace tp {

tp_reassembler::tp_reassembler(uint32_t _max_message_size, boost::asio::io_context& _io) :
    max_message_size_(_max_message_size), cleanup_timer_running_(false), cleanup_timer_(_io) { }

std::pair<bool, message_buffer_t> tp_reassembler::process_tp_message(const byte_t* const _data, uint32_t _data_size,
                                                                     const boost::asio::ip::address& _address, uint16_t _port) {
    std::pair<bool, message_buffer_t> ret;
    // a SOME/IP-TP datagram must at least carry the SOME/IP header and the TP header
    if (_data_size < VSOMEIP_FULL_HEADER_SIZE + VSOMEIP_TP_HEADER_SIZE) {
        return std::make_pair(false, message_buffer_t());
    }

    cleanup_timer_start(false);

    const service_t its_service = bithelper::read_uint16_be(&_data[VSOMEIP_SERVICE_POS_MIN]);
    const method_t its_method = bithelper::read_uint16_be(&_data[VSOMEIP_METHOD_POS_MIN]);
    const client_t its_client = bithelper::read_uint16_be(&_data[VSOMEIP_CLIENT_POS_MIN]);
    const session_t its_session = bithelper::read_uint16_be(&_data[VSOMEIP_SESSION_POS_MIN]);
    const interface_version_t its_interface_version = _data[VSOMEIP_INTERFACE_VERSION_POS];
    const message_type_e its_msg_type = tp::tp_flag_unset(_data[VSOMEIP_MESSAGE_TYPE_POS]);

    const uint64_t its_tp_message_id = ((static_cast<uint64_t>(its_service) << 48) | (static_cast<uint64_t>(its_method) << 32)
                                        | (static_cast<uint64_t>(its_client) << 16) | (static_cast<uint64_t>(its_interface_version) << 8)
                                        | (static_cast<uint64_t>(its_msg_type)));

    std::scoped_lock its_lock(mutex_);
    ret.first = false;
    const auto its_key = std::make_tuple(_address, _port, its_tp_message_id);
    if (auto found_tp_msg = tp_messages_.find(its_key); found_tp_msg != tp_messages_.end()) {
        if (found_tp_msg->second.first == its_session) {
            // received additional segment for already known message
            if (found_tp_msg->second.second.add_segment(_data, _data_size)) {
                // message is complete
                ret.first = true;
                ret.second = found_tp_msg->second.second.get_message();
                // cleanup tp_message as message was moved
                tp_messages_.erase(found_tp_msg);
            }
        } else {
            VSOMEIP_WARNING_P << "Received new segment although old one is not finished yet. Dropping old. (" << hex4(its_client) << ") ["
                              << hex4(its_service) << "." << hex4(its_method) << "." << hex2(its_interface_version) << "."
                              << hex2(static_cast<uint8_t>(its_msg_type)) << "] Old: 0x" << hex4(found_tp_msg->second.first) << ", new: 0x"
                              << hex4(its_session);
            // new segment with different session id -> throw away current
            found_tp_msg->second.first = its_session;
            found_tp_msg->second.second = tp_message(_data, _data_size, max_message_size_);
        }
    } else {
        tp_messages_.emplace(its_key, std::make_pair(its_session, tp_message(_data, _data_size, max_message_size_)));
    }
    return ret;
}

bool tp_reassembler::cleanup_unfinished_messages() {
    std::scoped_lock its_lock(mutex_);
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    for (auto tp_iter = tp_messages_.begin(); tp_iter != tp_messages_.end();) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - tp_iter->second.second.get_creation_time()).count() > 5000) {
            // message is older than 5 seconds delete it
            const auto& [its_address, its_port, its_tp_message_id] = tp_iter->first;
            const auto its_service = static_cast<service_t>(its_tp_message_id >> 48);
            const auto its_method = static_cast<method_t>(its_tp_message_id >> 32);
            const auto its_client = static_cast<client_t>(its_tp_message_id >> 16);
            const auto its_interface_version = static_cast<interface_version_t>(its_tp_message_id >> 8);
            const auto its_msg_type = static_cast<message_type_e>(its_tp_message_id >> 0);
            VSOMEIP_WARNING_P << "Deleting unfinished SOME/IP-TP message from: " << its_address.to_string() << ":" << its_port << " ("
                              << hex4(its_client) << ") [" << hex4(its_service) << "." << hex4(its_method) << "."
                              << hex2(its_interface_version) << "." << hex2(static_cast<uint8_t>(its_msg_type)) << "."
                              << hex4(tp_iter->second.first) << "]";
            tp_iter = tp_messages_.erase(tp_iter);
        } else {
            tp_iter++;
        }
    }
    return !tp_messages_.empty();
}

void tp_reassembler::stop() {
    std::scoped_lock its_lock(cleanup_timer_mutex_);
    cleanup_timer_.cancel();
}

void tp_reassembler::cleanup_timer_start(bool _force) {
    std::scoped_lock its_lock(cleanup_timer_mutex_);
    cleanup_timer_start_unlocked(_force);
}

void tp_reassembler::cleanup_timer_start_unlocked(bool _force) {
    if (!cleanup_timer_running_ || _force) {
        cleanup_timer_.expires_after(std::chrono::seconds(5));
        cleanup_timer_running_ = true;
        cleanup_timer_.async_wait(std::bind(&tp_reassembler::cleanup_timer_cbk, shared_from_this(), std::placeholders::_1));
    }
}

void tp_reassembler::cleanup_timer_cbk(const boost::system::error_code _error) {
    if (!_error) {
        std::scoped_lock its_lock(cleanup_timer_mutex_);
        if (cleanup_unfinished_messages()) {
            cleanup_timer_start_unlocked(true);
        } else {
            // don't start timer again as there are no more segmented messages present
            cleanup_timer_running_ = false;
        }
    }
}

} // namespace tp
} // namespace vsomeip_v3

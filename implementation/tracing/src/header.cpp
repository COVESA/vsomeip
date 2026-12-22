// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <algorithm>
#include <cstring>
#include <limits>

#include "../include/header.hpp"
#include "../../endpoints/include/boardnet_endpoint.hpp"
#include "../../endpoints/include/client_endpoint.hpp"
#include "../../endpoints/include/endpoint_definition.hpp"
#include "../../endpoints/include/local_endpoint.hpp"
#include "../../utility/include/bithelper.hpp"

namespace vsomeip_v3 {
namespace trace {

void header::prepare(const boardnet_endpoint& _endpoint, instance_t _instance) {
    boost::asio::ip::address its_address;
    unsigned short its_port(0);

    if (const auto* its_client_endpoint = dynamic_cast<const client_endpoint*>(&_endpoint)) {
        its_client_endpoint->get_remote_address(its_address);
        its_port = its_client_endpoint->get_remote_port();
    }
    prepare(its_address, its_port, _endpoint.is_reliable() ? protocol_e::tcp : protocol_e::udp, 1, _instance);
}

void header::prepare(const endpoint_definition& _target, instance_t _instance) {
    prepare(_target.get_address(), _target.get_port(), _target.is_reliable() ? protocol_e::tcp : protocol_e::udp, 1, _instance);
}

void header::prepare(const local_endpoint& _endpoint, client_t _sending_client, instance_t _instance) {
    prepare_local(_sending_client, _endpoint.connected_client(), _endpoint.peer_endpoint().port(), _instance);
}

void header::prepare(const boost::asio::ip::address& _address, uint16_t _port, protocol_e _protocol, std::size_t _subscriber_count,
                     instance_t _instance) {
    const boost::asio::ip::address_v4 its_address = _address.is_v4() ? _address.to_v4() : boost::asio::ip::make_address_v4("6.6.6.6");

    bithelper::write_uint32_be(its_address.to_uint(), data_); // [0-3] Address
    bithelper::write_uint16_be(_port, &data_[4]); // [4-5] Port
    data_[6] = static_cast<byte_t>(_protocol); // [6] Protocol
    data_[7] = static_cast<byte_t>(std::min<std::size_t>(_subscriber_count, std::numeric_limits<byte_t>::max())); // [7] Subscriber Count
    bithelper::write_uint16_be(_instance, &data_[8]); // [8-9] Instance
}

void header::prepare_local(client_t _sending_client, client_t _receiving_client, uint16_t _port, instance_t _instance) {

    bithelper::write_uint16_be(_sending_client, data_); // [0-1] Sending Client
    bithelper::write_uint16_be(_receiving_client, &data_[2]); // [2-3] Receiving Client
    bithelper::write_uint16_be(_port, &data_[4]); // [4-5] Port
    data_[6] = static_cast<byte_t>(protocol_e::local); // [6] Protocol
    data_[7] = 1; // [7] Subscriber Count
    bithelper::write_uint16_be(_instance, &data_[8]); // [8-9] Instance
}

} // namespace trace
} // namespace vsomeip_v3

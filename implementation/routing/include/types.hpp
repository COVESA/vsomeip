// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <forward_list>
#include <map>
#include <memory>
#include <tuple>
#include <boost/asio/ip/address.hpp>

#include <vsomeip/primitive_types.hpp>
#include <vsomeip/constants.hpp>

#include "../../utility/include/common_types.hpp"

namespace vsomeip_v3 {

class serviceinfo;
class endpoint_definition;

typedef std::map<versioned_service_instance_t, std::shared_ptr<serviceinfo>> versioned_services_t;

// Offers the routing manager stub released from its pending offers (client, service, instance, major, minor), to be executed by
// the routing manager.
using pending_offers_to_execute_t = std::forward_list<std::tuple<client_t, service_t, instance_t, major_version_t, minor_version_t>>;

class eventgroupinfo;

enum class remote_subscription_state_e : uint8_t { SUBSCRIPTION_PENDING, SUBSCRIPTION_ACKED, SUBSCRIPTION_NACKED };

typedef uint16_t remote_subscription_id_t;

// NOTE: this is a user-visible value, see `application::register_subscription_status_handler`
// TODO: ideally would be in the API, but it is incoherent to do so without also changing `register_subscription_status_handler` to a saner
// definition
enum class subscription_outcome_e : uint16_t {
    OK = 0x00, // same as CommonAPI::CallStatus::SUCCESS
    REJECTED = 0x07, // same as CommonAPI::CallStatus::SUBSCRIPTION_REFUSED
};

struct msg_statistic_t {
    uint32_t counter_;
    uint32_t forwarded_counter_;
    length_t avg_length_;
};

enum class pending_request_removal_type_e : uint8_t { OFFERING_ONLY = 0x00, REQUESTING_ONLY = 0x01, BOTH = 0x02 };

// Describes how a routing participant communicates with the routing manager.
enum class routing_mode_e : uint8_t {
    UDS_ONLY, //< is_local_routing(): UDS-only, no TCP receiver
    TCP_ONLY, //< default remote mode: TCP receiver and sender, no UDS
    UDS_AND_TCP, //< is_uds_preferred(): dual UDS + TCP receivers, UDS sender when on the same machine
};
}
// namespace vsomeip_v3

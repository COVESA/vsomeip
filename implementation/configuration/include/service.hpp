// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <memory>

#include <vsomeip/primitive_types.hpp>
#include "../../utility/include/service_instance_map.hpp"

namespace vsomeip_v3 {
namespace cfg {

struct event;
struct eventgroup;

struct service {
    explicit service() : service_instance_{0x0000, 0x0000, ANY_MAJOR} { }
    explicit service(service_t _service, instance_t _instance) : service_instance_{_service, _instance, ANY_MAJOR} { }

    // ANY_MAJOR configures all major versions without a configuration of their own
    versioned_service_instance_t service_instance_;

    std::string unicast_address_;

    uint16_t reliable_ = ILLEGAL_PORT;
    uint16_t unreliable_ = ILLEGAL_PORT;

    bool is_someip_ = true;

    // [0] = debounce_time
    // [1] = retention_time
    typedef std::map<method_t, std::array<std::chrono::nanoseconds, 2>> npdu_time_configuration_t;
    npdu_time_configuration_t debounce_times_requests_;
    npdu_time_configuration_t debounce_times_responses_;

    std::map<event_t, std::shared_ptr<event>> events_;
    std::map<eventgroup_t, std::shared_ptr<eventgroup>> eventgroups_;

    // SOME/IP-TP
    std::map<method_t, std::pair<uint16_t, uint32_t>> tp_client_config_;
    std::map<method_t, std::pair<uint16_t, uint32_t>> tp_service_config_;
};

} // namespace cfg
} // namespace vsomeip_v3

// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "../../../../include/crc/crc.hpp"
#include "../../../../include/e2e/profile/profile04/profile_04.hpp"

namespace vsomeip_v3 {
namespace e2e {
namespace profile04 {

uint32_t profile_04::compute_crc(const profile_config& _config, const e2e_buffer& _buffer) {

    buffer_view its_before(_buffer, _config.offset_ + 8);
    uint32_t computed_crc = e2e_crc::calculate_profile_04(its_before);

    if (_config.offset_ + 12 < _buffer.size()) {
        buffer_view its_after(_buffer, _config.offset_ + 12, _buffer.size());
        computed_crc = e2e_crc::calculate_profile_04(its_after, computed_crc);
    }

    return computed_crc;
}

bool profile_04::is_buffer_length_valid(const profile_config& _config, const e2e_buffer& _buffer) {

    const auto its_length = _buffer.size();
    return its_length >= _config.min_data_length_ && its_length <= _config.max_data_length_ && its_length >= PROFILE_04_HEADER_SIZE
            && _config.offset_ <= its_length - PROFILE_04_HEADER_SIZE;
}

} // namespace profile04
} // namespace e2e
} // namespace vsomeip_v3

// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <gtest/gtest.h>

#include "../../../implementation/e2e_protection/include/e2e/profile/profile04/checker.hpp"
#include "../../../implementation/e2e_protection/include/e2e/profile/profile04/protector.hpp"
#include "../../../implementation/e2e_protection/include/e2e/profile/profile07/checker.hpp"
#include "../../../implementation/e2e_protection/include/e2e/profile/profile07/protector.hpp"

using namespace vsomeip_v3;
using status = e2e::profile_interface::generic_check_status;

namespace {

constexpr size_t OFFSET = 8;
constexpr instance_t INSTANCE = 1;

// The header fits only if the buffer has at least OFFSET + _header_size bytes,
// even though the configured length limits accept every buffer used here.
template<class Protector, class Checker, class Config>
void test_lengths(const Config& _config, size_t _header_size) {
    for (size_t its_size = 0; its_size < OFFSET + _header_size; ++its_size) {
        const e2e_buffer its_original(its_size, 0xAA);
        e2e_buffer its_buffer(its_original);
        its_buffer.shrink_to_fit();

        Protector(_config).protect(its_buffer, INSTANCE);
        EXPECT_EQ(its_buffer, its_original) << "size " << its_size;

        e2e::profile_interface::check_status_t its_status{status::E2E_OK};
        Checker(_config).check(its_buffer, INSTANCE, its_status);
        EXPECT_EQ(its_status, status::E2E_ERROR) << "size " << its_size;
    }

    for (size_t its_size : {OFFSET + _header_size, OFFSET + _header_size + 5}) {
        e2e_buffer its_buffer(its_size, 0xAA);
        Protector(_config).protect(its_buffer, INSTANCE);

        e2e::profile_interface::check_status_t its_status{status::E2E_ERROR};
        Checker(_config).check(its_buffer, INSTANCE, its_status);
        EXPECT_EQ(its_status, status::E2E_OK) << "size " << its_size;
    }
}

} // namespace

TEST(e2e_buffer_length, profile_04) {
    test_lengths<e2e::profile04::protector, e2e::profile04::profile_04_checker>(e2e::profile04::profile_config(0x1234, OFFSET, 0, 4096, 1),
                                                                                12);
}

TEST(e2e_buffer_length, profile_07) {
    test_lengths<e2e::profile07::protector, e2e::profile07::profile_07_checker>(e2e::profile07::profile_config(0x1234, OFFSET, 0, 4096, 1),
                                                                                20);
}

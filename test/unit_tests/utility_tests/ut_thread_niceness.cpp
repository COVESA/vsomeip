// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#if defined(__linux__)

#include <gtest/gtest.h>

#include <cerrno>
#include <thread>

#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "../../../implementation/configuration/include/defs.hpp"
#include "../../../implementation/utility/include/utility.hpp"

using vsomeip_v3::utility;

namespace {

id_t get_tid() {
    return static_cast<id_t>(syscall(SYS_gettid));
}

int get_thread_nice() {
    errno = 0;
    return getpriority(PRIO_PROCESS, get_tid());
}

bool set_thread_nice(int _nice) {
    return setpriority(PRIO_PROCESS, get_tid(), _nice) == 0;
}

// Raising the nice value is always permitted, so the tests never need privileges.
// Each test changes niceness only on worker threads, as an unprivileged thread cannot lower it back.
class utility_thread_niceness_test : public ::testing::Test {
protected:
    void SetUp() override {
        base_ = get_thread_nice();
        ASSERT_EQ(errno, 0);
        target_ = base_ + 3;
        if (target_ > 19 || target_ == VSOMEIP_DEFAULT_IO_THREAD_NICE_LEVEL) {
            GTEST_SKIP() << "Test process nice value " << base_ << " leaves no room to raise it";
        }
    }

    int base_{0};
    int target_{0};
};

} // namespace

// Worker threads only record values: this suite throws on failure, which would abort outside the test thread.
TEST_F(utility_thread_niceness_test, sets_absolute_value) {
    int its_first{0}, its_second{0};
    std::thread([&] {
        utility::set_thread_niceness(target_);
        its_first = get_thread_nice();
        utility::set_thread_niceness(target_);
        its_second = get_thread_nice();
    }).join();

    EXPECT_EQ(its_first, target_);
    // nice() would have added the value again.
    EXPECT_EQ(its_second, target_);
}

TEST_F(utility_thread_niceness_test, inherited_value_is_not_compounded) {
    int its_parent{0}, its_inherited{0}, its_child{0};
    std::thread([&] {
        utility::set_thread_niceness(target_);
        its_parent = get_thread_nice();
        std::thread([&] {
            its_inherited = get_thread_nice();
            utility::set_thread_niceness(target_);
            its_child = get_thread_nice();
        }).join();
    }).join();

    EXPECT_EQ(its_parent, target_);
    EXPECT_EQ(its_inherited, target_);
    EXPECT_EQ(its_child, target_);
}

TEST_F(utility_thread_niceness_test, only_affects_calling_thread) {
    std::thread([&] { utility::set_thread_niceness(target_); }).join();
    EXPECT_EQ(get_thread_nice(), base_);
}

TEST_F(utility_thread_niceness_test, default_level_keeps_current_value) {
    bool is_set{false};
    int its_nice{0};
    std::thread([&] {
        is_set = set_thread_nice(target_);
        utility::set_thread_niceness(VSOMEIP_DEFAULT_IO_THREAD_NICE_LEVEL);
        its_nice = get_thread_nice();
    }).join();

    ASSERT_TRUE(is_set);
    EXPECT_EQ(its_nice, target_);
}

TEST_F(utility_thread_niceness_test, failure_keeps_current_value) {
    const int its_requested = target_ - 1;

    // Lowering the nice value needs CAP_SYS_NICE or a sufficient RLIMIT_NICE.
    bool is_permitted{false};
    std::thread([&] { is_permitted = set_thread_nice(target_) && set_thread_nice(its_requested); }).join();
    if (is_permitted || its_requested == VSOMEIP_DEFAULT_IO_THREAD_NICE_LEVEL) {
        GTEST_SKIP() << "Threads of this process may lower their nice value";
    }

    bool is_set{false};
    int its_nice{0};
    std::thread([&] {
        is_set = set_thread_nice(target_);
        utility::set_thread_niceness(its_requested);
        its_nice = get_thread_nice();
    }).join();

    ASSERT_TRUE(is_set);
    EXPECT_EQ(its_nice, target_);
}

#endif

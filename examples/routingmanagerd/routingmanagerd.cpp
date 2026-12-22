// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <sys/types.h>
#include <sys/stat.h>
#include <signal.h>
#include <unistd.h>
#include <thread>
#include <condition_variable>
#include <mutex>
#include <iostream>

#include <vsomeip/vsomeip.hpp>
#include <vsomeip/internal/logger.hpp>

#ifdef USE_DLT
#include <dlt/dlt.h>
#endif

static std::shared_ptr<vsomeip::application> its_application;

/*
 * Create a vsomeip application object and start it.
 */
int routingmanagerd_process(bool _is_quiet) {
#ifdef USE_DLT
    if (!_is_quiet) {
        DLT_REGISTER_APP(VSOMEIP_LOG_DEFAULT_APPLICATION_ID, VSOMEIP_LOG_DEFAULT_APPLICATION_NAME);
    }
#else
    (void)_is_quiet;
#endif

    std::shared_ptr<vsomeip::runtime> its_runtime = vsomeip::runtime::get();

    if (!its_runtime) {
        return -1;
    }

    // Create the application object, and initialize it before sighandler thread starts
    its_application = its_runtime->create_application("routingmanagerd");
    if (!its_application->init()) {
        its_application.reset();
        return -1;
    }

    auto signal_worker_fn = []() {
#if defined(__linux__) || defined(__QNX__)
        pthread_setname_np(pthread_self(), "signal_w");
#endif

        // Unblock signals for this thread only
        sigset_t handler_mask;
        sigemptyset(&handler_mask);
        sigaddset(&handler_mask, SIGUSR1);
        sigaddset(&handler_mask, SIGUSR2);
        sigaddset(&handler_mask, SIGTERM);
        sigaddset(&handler_mask, SIGINT);
        sigaddset(&handler_mask, SIGSEGV);
        sigaddset(&handler_mask, SIGABRT);

        while (true) {
            int its_signal = 0;
            sigwait(&handler_mask, &its_signal);

            if (its_signal == SIGTERM || its_signal == SIGINT) {
                its_application->stop();
                return;
            } else if (its_signal == SIGUSR1) {
                its_application->set_routing_state(vsomeip::routing_state_e::RS_SUSPENDED);
            } else if (its_signal == SIGUSR2) {
                its_application->set_routing_state(vsomeip::routing_state_e::RS_RESUMED);
            }
        }
    };

    std::thread sighandler_thread(signal_worker_fn);

    if (its_application->is_routing()) {
        its_application->start();
        if (std::this_thread::get_id() != sighandler_thread.get_id()) {
            if (sighandler_thread.joinable()) {
                sighandler_thread.join();
            }
        } else {
            sighandler_thread.detach();
        }
        its_application.reset();
        return 0;
    }
    VSOMEIP_ERROR << "routingmanagerd has not been configured as routing - abort";

    if (std::this_thread::get_id() != sighandler_thread.get_id()) {
        if (sighandler_thread.joinable()) {
            sighandler_thread.join();
        }
    } else {
        sighandler_thread.detach();
    }
    its_application.reset();
    return -1;
}

/*
 * Parse command line options
 * -h | --help          print usage information
 * -d | --daemonize     start background processing by forking the process
 * -q | --quiet         do _not_ use dlt logging
 *
 * and start processing.
 */
int main(int argc, char** argv) {
    // Block all signals
    sigset_t mask;
    sigfillset(&mask);
    sigprocmask(SIG_SETMASK, &mask, nullptr);
    bool must_daemonize(false);
    bool is_quiet(false);
    if (argc > 1) {
        for (int i = 0; i < argc; i++) {
            std::string its_argument(argv[i]);
            if (its_argument == "-d" || its_argument == "--daemonize") {
                must_daemonize = true;
            } else if (its_argument == "-q" || its_argument == "--quiet") {
                is_quiet = true;
            } else if (its_argument == "-h" || its_argument == "--help") {
                std::cout << "usage: " << argv[0] << " [-h|--help][-d|--daemonize][-q|--quiet]" << std::endl;
                return 0;
            }
        }
    }

    /* Fork the process if processing shall be done in the background */
    if (must_daemonize) {
        pid_t its_process = fork();
        if (its_process < 0) {
            fprintf(stderr, "Could not fork(), errno %d\n", errno);
            return EXIT_FAILURE;
        }

        if (its_process > 0) {
            return EXIT_SUCCESS;
        }

        pid_t its_session = setsid();
        if (its_session < 0) {
            fprintf(stderr, "Could not setsid(), errno %d\n", errno);
            return EXIT_FAILURE;
        }
    }

    return routingmanagerd_process(is_quiet);
}

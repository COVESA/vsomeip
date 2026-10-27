// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include "defs.hpp"

#define VSOMEIP_DEFAULT_CONFIGURATION_FILE              "/vendor/run/etc/vsomeip.json"
#define VSOMEIP_DEFAULT_CONFIGURATION_FOLDER            "/vendor/run/etc/vsomeip"

// VSOMEIP_BASE_PATH should be specified in Android.bp or/and Android.mk file via c/c++ compiler
// flags. #define VSOMEIP_BASE_PATH                       "/storage/"
#ifdef ANDROID_CI_BUILD
#define VSOMEIP_BASE_PATH                               "/tmp/"
#endif

#define VSOMEIP_UNICAST_ADDRESS                         "127.0.0.1"

#define VSOMEIP_DIAGNOSIS_ADDRESS                       0x01

#define VSOMEIP_EXTERNAL_ROUTING_READY_MESSAGE          "SOME/IP routing ready."
#define VSOMEIP_INTERNAL_ROUTING_READY_MESSAGE          "vSomeIP routing ready."

#ifndef VSOMEIP_VERSION
#define VSOMEIP_VERSION "unknown version"
#endif

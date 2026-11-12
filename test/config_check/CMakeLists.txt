# Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

project(vsomeip_config_check LANGUAGES CXX)

# Checks with libvsomeip's own code whether configuration files can be parsed, e.g. in CI
add_executable(vsomeip_config_check vsomeip_config_check.cpp)
target_compile_definitions(vsomeip_config_check PRIVATE
    VSOMEIP_CONFIG_CHECK_LOGGING_CONFIGURATION="${CMAKE_CURRENT_SOURCE_DIR}/logging.json"
)
target_link_libraries(vsomeip_config_check
    ${VSOMEIP_NAME}-test
    ${Boost_LIBRARIES}
    ${DLT_LIBRARIES}
)

# The tool configures the logger with setenv(), which MSVC does not have
if (NOT WIN32)
    add_dependencies(build_tests vsomeip_config_check)

    # The configurations of this repository, including the test configurations generated from templates
    add_test(
        NAME config_check
        COMMAND vsomeip_config_check config examples test ${CMAKE_BINARY_DIR}/test
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    )
endif()

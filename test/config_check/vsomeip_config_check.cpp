// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

// Checks with libvsomeip's own code whether vsomeip configuration files can be parsed, i.e. whether they are valid JSON
// without duplicate keys. Their content is not interpreted.
//
// Usage: vsomeip_config_check <file or directory>...
//
// Directories are searched recursively for *.json files, except for CMakeFiles directories, which hold CMake's own
// files. Each path is printed with the number of files found there before they are checked, followed by the invalid
// ones; the problems found are logged to the console.
// Exits with 0 if all files are valid, with 1 if any file is invalid, and with 2 on usage errors.

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <vsomeip/internal/logger.hpp>

#ifdef USE_DLT
#include <dlt/dlt.h>
#endif

#include "../../implementation/configuration/include/configuration_impl.hpp"

namespace {

constexpr int EXIT_INVALID_FILES = 1;
constexpr int EXIT_USAGE_ERROR = 2;

// The logger is a process-wide singleton that is configured once, from the global configuration, which may be
// any configuration on this machine. Configure it explicitly instead, so that the problems found are logged to the
// console.
void configure_logger() {
    setenv("VSOMEIP_CONFIGURATION", VSOMEIP_CONFIG_CHECK_LOGGING_CONFIGURATION, 1);
    VSOMEIP_DEBUG << "vsomeip_config_check: Logger configured from " << VSOMEIP_CONFIG_CHECK_LOGGING_CONFIGURATION;
    unsetenv("VSOMEIP_CONFIGURATION");
}

// Adds the files to check: the path itself if it is a file, or the *.json files below it if it is a directory
bool add_files(const std::filesystem::path& _path, std::vector<std::filesystem::path>& _files) {
    std::error_code error;
    if (std::filesystem::is_regular_file(_path, error)) {
        _files.push_back(_path);
        return true;
    }
    if (!std::filesystem::is_directory(_path, error)) {
        std::cerr << "No such file or directory: " << _path.string() << '\n';
        return false;
    }

    std::vector<std::filesystem::path> found;
    for (auto entry = std::filesystem::recursive_directory_iterator(_path); entry != std::filesystem::recursive_directory_iterator();
         ++entry) {
        if (entry->is_directory() && entry->path().filename() == "CMakeFiles") {
            entry.disable_recursion_pending();
        } else if (entry->is_regular_file() && entry->path().extension() == ".json") {
            found.push_back(entry->path());
        }
    }
    if (found.empty()) {
        std::cerr << "No configuration files found in " << _path.string() << '\n';
        return false;
    }
    // The order of directory entries is unspecified
    std::sort(found.begin(), found.end());
    _files.insert(_files.end(), found.begin(), found.end());
    return true;
}

// E.g. "1 file" or "2 files"
std::string count(std::size_t _number, const std::string& _noun) {
    return std::to_string(_number) + ' ' + _noun + (_number == 1 ? "" : "s");
}

int check_files(const std::vector<std::string>& _paths) {
    std::vector<std::pair<std::filesystem::path, std::vector<std::filesystem::path>>> files_per_path;
    std::size_t file_count{0};
    for (const auto& path : _paths) {
        std::vector<std::filesystem::path> files;
        if (!add_files(path, files)) {
            return EXIT_USAGE_ERROR;
        }
        file_count += files.size();
        files_per_path.emplace_back(path, std::move(files));
    }

    std::cout << "Checking whether libvsomeip " << VSOMEIP_VERSION << " can parse the configuration files" << std::endl;
    configure_logger();
    std::size_t invalid_files{0};
    for (const auto& [path, files] : files_per_path) {
        std::cout << "Checking " << path.string() << " (" << count(files.size(), "file") << ")" << std::endl;
        for (const auto& file : files) {
            if (!vsomeip_v3::cfg::configuration_impl::check_file(file.string())) {
                std::cout << "Invalid configuration file: " << file.string() << std::endl;
                ++invalid_files;
            }
        }
    }
    std::cout << "Checked " << count(file_count, "configuration file") << ", " << invalid_files << " invalid." << std::endl;
    return invalid_files == 0 ? EXIT_SUCCESS : EXIT_INVALID_FILES;
}

} // namespace

int main(int _argc, char** _argv) {
#ifdef USE_DLT
    dlt_set_resend_timeout_atexit(0);
#endif
    if (_argc < 2) {
        std::cerr << "Usage: " << _argv[0] << " <file or directory>...\n";
        return EXIT_USAGE_ERROR;
    }
    try {
        return check_files({_argv + 1, _argv + _argc});
    } catch (const std::exception& e) {
        std::cerr << "Checking configuration files failed: " << e.what() << '\n';
        return EXIT_USAGE_ERROR;
    }
}

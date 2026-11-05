// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <iomanip>
#include <limits>

#ifdef _WIN32
#define NOMINMAX
#include <iostream>
#include <tchar.h>
#include <intrin.h>
#else
#include <dlfcn.h>
#include <cerrno>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <thread>
#include <fstream>
#include <sstream>
#endif

#include <sys/stat.h>

#include <vsomeip/constants.hpp>
#include <vsomeip/defines.hpp>

#include "logger_ext.hpp"
#include "../include/bithelper.hpp"
#include "../include/utility.hpp"
#include "../../configuration/include/configuration.hpp"

#define VSOMEIP_LOG_PREFIX "util"

static std::string base_path() {
    static std::string* path = []() {
        std::string* p;
        if (const char* e = VSOMEIP_GETENV(VSOMEIP_ENV_BASE_PATH); e != nullptr && e[0] != '\0') {
            p = new std::string(e);
        } else {
            p = new std::string(VSOMEIP_BASE_PATH);
        }

        if (p->empty() || p->back() != '/') {
            p->push_back('/');
        }

        return p;
    }();

    return *path;
}

namespace vsomeip_v3 {

std::mutex& utility::get_utility_mutex() {
    static std::mutex* mutex_ptr = new std::mutex();
    return *mutex_ptr;
}

std::map<std::string, utility::data_t>& utility::get_utility_data() {
    static std::map<std::string, utility::data_t>* data_ptr = new std::map<std::string, utility::data_t>();
    return *data_ptr;
}

utility::data_t::data_t() :
    next_client_(VSOMEIP_CLIENT_UNSET),
#ifdef _WIN32
    lock_handle_(INVALID_HANDLE_VALUE)
#else
    lock_fd_(-1)
#endif
{
}

uint32_t utility::get_message_size(const byte_t* _data, size_t _size) {
    uint32_t its_size(0);
    if (VSOMEIP_SOMEIP_HEADER_SIZE <= _size) {
        its_size = bithelper::read_uint32_be(&_data[4]);
        if (its_size > (std::numeric_limits<uint32_t>::max() - VSOMEIP_SOMEIP_HEADER_SIZE)) {
            its_size = std::numeric_limits<uint32_t>::max();
        } else {
            its_size += VSOMEIP_SOMEIP_HEADER_SIZE;
        }
    }
    return its_size;
}

uint32_t utility::get_payload_size(const byte_t* _data, uint32_t _size) {
    if (_size <= VSOMEIP_FULL_HEADER_SIZE) {
        return 0;
    }

    uint32_t length_ = bithelper::read_uint32_be(&_data[4]);

    if (length_ <= VSOMEIP_SOMEIP_HEADER_SIZE) {
        return 0;
    }

    if (_size != (VSOMEIP_SOMEIP_HEADER_SIZE + length_)) {
        return 0;
    }

    return length_ - VSOMEIP_SOMEIP_HEADER_SIZE;
}

bool utility::is_routing_manager(const std::string& _network) {
    // Only the first caller can become routing manager.
    // Therefore, subsequent calls can be immediately answered...

    std::scoped_lock its_lock(get_utility_mutex());
    auto& data = get_utility_data();
    if (data.count(_network) > 0) {
        return false;
    }

    auto r = data.insert(std::make_pair(_network, data_t()));
    if (!r.second) {
        return false;
    }

#ifdef _WIN32
    wchar_t its_tmp_folder[MAX_PATH];
    if (GetTempPathW(MAX_PATH, its_tmp_folder)) {
        std::wstring its_lockfile(its_tmp_folder);
        std::string its_network(_network + ".lck");
        its_lockfile.append(its_network.begin(), its_network.end());
        r.first->second.lock_handle_ = CreateFileW(its_lockfile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);

        if (r.first->second.lock_handle_ == INVALID_HANDLE_VALUE) {
            DWORD error = GetLastError();
            if (error == ERROR_FILE_EXISTS) {
                // Check if the process that created the lock file is still running
                HANDLE existing_file = CreateFileW(its_lockfile.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                if (existing_file != INVALID_HANDLE_VALUE) {
                    DWORD pid = 0;
                    DWORD bytes_read = 0;
                    bool process_active = false;

                    if (ReadFile(existing_file, &pid, sizeof(pid), &bytes_read, nullptr) && bytes_read == sizeof(pid)) {
                        // Check if process is still running
                        HANDLE process_handle = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pid);
                        if (process_handle != nullptr) {
                            DWORD exit_code;
                            if (GetExitCodeProcess(process_handle, &exit_code) && exit_code == STILL_ACTIVE) {
                                process_active = true;
                            }
                            CloseHandle(process_handle);
                        }

                        if (!process_active) {
                            // Process doesn't exist, remove stale lock file and try again
                            VSOMEIP_DEBUG_P << "Removing stale lock file (PID " << pid << " no longer exists)";
                            CloseHandle(existing_file);
                            if (DeleteFileW(its_lockfile.c_str()) != 0) {
                                r.first->second.lock_handle_ =
                                        CreateFileW(its_lockfile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
                            }
                        } else {
                            // Process still active - cannot become HOST
                            VSOMEIP_DEBUG_P << "Another process (" << pid << ") is already routing manager";
                            CloseHandle(existing_file);
                            r.first->second.lock_handle_ = INVALID_HANDLE_VALUE;
                        }
                    } else {
                        // Corrupted file - try to remove it
                        CloseHandle(existing_file);
                        if (DeleteFileW(its_lockfile.c_str()) != 0) {
                            r.first->second.lock_handle_ =
                                    CreateFileW(its_lockfile.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
                        }
                    }
                } else {
                    // Cannot open existing file - might be in use
                    VSOMEIP_ERROR_P << "Cannot access existing lock file";
                    r.first->second.lock_handle_ = INVALID_HANDLE_VALUE;
                }
            } else {
                // Other error creating file
                VSOMEIP_ERROR_P << "CreateFileW failed: " << std::hex << error;
                r.first->second.lock_handle_ = INVALID_HANDLE_VALUE;
            }
        }

        // Write current PID to the lock file
        if (r.first->second.lock_handle_ != INVALID_HANDLE_VALUE) {
            DWORD current_pid = GetCurrentProcessId();
            DWORD bytes_written = 0;
            WriteFile(r.first->second.lock_handle_, &current_pid, sizeof(current_pid), &bytes_written, nullptr);
        } else {
            // Failed to create lock file
            r.first->second.lock_handle_ = INVALID_HANDLE_VALUE;
        }
    } else {
        VSOMEIP_ERROR_P << "Could not get temp folder: " << std::hex << GetLastError();
        r.first->second.lock_handle_ = INVALID_HANDLE_VALUE;
    }

    return (r.first->second.lock_handle_ != INVALID_HANDLE_VALUE);
#else
    std::string its_base_path(base_path() + _network);
    std::string its_lockfile(its_base_path + ".lck");
    int its_lock_ctrl(-1);

    struct flock its_lock_data = {F_WRLCK, SEEK_SET, 0, 0, 0};

    r.first->second.lock_fd_ = open(its_lockfile.c_str(), O_WRONLY | O_CREAT, S_IWUSR | S_IWGRP);
    if (-1 != r.first->second.lock_fd_) {
        its_lock_data.l_pid = getpid();
        its_lock_ctrl = fcntl(r.first->second.lock_fd_, F_SETLK, &its_lock_data);
    } else {
        VSOMEIP_ERROR_P << "Could not open " << its_lockfile << ": errno " << errno;
    }

    return (its_lock_ctrl != -1);
#endif
}

void utility::remove_lockfile(const std::string& _network) {
    std::scoped_lock its_lock(get_utility_mutex());
    auto& data = get_utility_data();

    auto r = data.find(_network);
    if (r == data.end()) { // No need to do anything as automatic
        return;
    }

#ifdef _WIN32
    if (r->second.lock_handle_ != INVALID_HANDLE_VALUE) {
        if (CloseHandle(r->second.lock_handle_) == 0) {
            VSOMEIP_ERROR_P << "CloseHandle failed." << std::hex << GetLastError();
        }
        wchar_t its_tmp_folder[MAX_PATH];
        if (GetTempPathW(MAX_PATH, its_tmp_folder)) {
            std::wstring its_lockfile(its_tmp_folder);
            std::string its_network(_network + ".lck");
            its_lockfile.append(its_network.begin(), its_network.end());
            if (DeleteFileW(its_lockfile.c_str()) == 0) {
                VSOMEIP_ERROR_P << "DeleteFileW failed: " << std::hex << GetLastError();
            }
        } else {
            VSOMEIP_ERROR_P << "Could not get temp folder." << std::hex << GetLastError();
        }
    }
#else
    std::string its_base_path(base_path() + _network);
    std::string its_lockfile(its_base_path + ".lck");

    if (r->second.lock_fd_ != -1) {
        if (close(r->second.lock_fd_) == -1) {
            VSOMEIP_ERROR_P << "Could not close lock_fd_: errno " << errno;
        }
    }
    if (remove(its_lockfile.c_str()) == -1) {
        VSOMEIP_ERROR_P << "Could not remove " << its_lockfile << ": errno " << errno;
    }
#endif
    data.erase(_network);
}

bool utility::exists(const std::string& _path) {
    struct stat its_stat;
    return (stat(_path.c_str(), &its_stat) == 0);
}

bool utility::is_file(const std::string& _path) {
    struct stat its_stat;
    if (stat(_path.c_str(), &its_stat) == 0) {
        if (its_stat.st_mode & S_IFREG) {
            return true;
        }
    }
    return false;
}

bool utility::is_folder(const std::string& _path) {
    struct stat its_stat;
    if (stat(_path.c_str(), &its_stat) == 0) {
        if (its_stat.st_mode & S_IFDIR) {
            return true;
        }
    }
    return false;
}

std::string utility::get_base_path(const std::string& _network) {
    return base_path() + _network + "-";
}

client_t utility::get_client_id_base(diagnosis_t _diagnosis, diagnosis_t _mask) {
    return static_cast<client_t>((_diagnosis << 8) & _mask);
}

bool utility::is_client_id_in_range(client_t _client, diagnosis_t _diagnosis, diagnosis_t _mask) {
    return static_cast<client_t>(_client & _mask) == get_client_id_base(_diagnosis, _mask);
}

bool utility::is_valid_client_id(client_t _client, diagnosis_t _diagnosis, diagnosis_t _mask, message_type_e _type) {
    const bool its_own_id = is_client_id_in_range(_client, _diagnosis, _mask);

    // We only expect responses to requests sent by this host.
    if (_type == message_type_e::MT_RESPONSE) {
        return its_own_id;
    }

    // We only expect requests from other hosts.
    if (_type == message_type_e::MT_REQUEST) {
        return !its_own_id;
    }

    // Any id is valid or can be ignored in every other situation.
    return true;
}

client_t utility::request_client_id(const std::shared_ptr<configuration>& _config, std::string_view _name, client_t _client) {
    std::scoped_lock its_lock(get_utility_mutex());
    auto& data = get_utility_data();
    const uint16_t its_max_num_clients = get_max_client_number(_config);

    const uint16_t its_diagnosis_mask = _config->get_diagnosis_mask();
    const uint16_t its_client_mask = static_cast<uint16_t>(~its_diagnosis_mask);
    const client_t its_smallest_client = get_client_id_base(_config->get_diagnosis_address(), its_diagnosis_mask);

    auto r = data.find(_config->get_network());
    if (r == data.end()) {
        return VSOMEIP_CLIENT_UNSET;
    }

    if (r->second.next_client_ == VSOMEIP_CLIENT_UNSET) {
        r->second.next_client_ = its_smallest_client;
    }

    if (_client != VSOMEIP_CLIENT_UNSET) { // predefined client identifier
        const auto its_iterator = r->second.used_clients_.find(_client);
        if (its_iterator == r->second.used_clients_.end()) { // unused identifier
            r->second.used_clients_[_client] = _name;
            return _client;
        } else { // already in use
            // We cannot check if name is the same as there are SEVERAL apps
            // that do not specify the vsomeip application name

            // check if app name is configured
            if (auto config_id = _config->get_id(std::string(_name)); config_id != VSOMEIP_CLIENT_UNSET) {
                if (config_id == _client) {
                    return _client;
                } else {
                    VSOMEIP_ERROR << "Configured client requested different client-id (" << hex4(_client)
                                  << "), assigning configured client-id: " << hex4(config_id);
                    return config_id;
                }
            }
            if (auto routing_name = _config->get_routing_host_name(); !routing_name.empty() && routing_name == _name) {
                return _client;
            }

            VSOMEIP_WARNING << "Requested client identifier " << hex4(_client) << " is already used by application \""
                            << its_iterator->second << "\".";
            // intentionally fall through
        }
    }

    // restart at beginning of client range
    r->second.next_client_ = its_smallest_client;

    uint16_t increase_count = 0;
    do {
        r->second.next_client_ = (r->second.next_client_ & static_cast<uint16_t>(~its_client_mask)) // save diagnosis address bits
                | (static_cast<uint16_t>((r->second.next_client_ // set all diagnosis address bits to one
                                          | static_cast<uint16_t>(~its_client_mask))
                                         + 1u) //  and add one to the result
                   & its_client_mask); // set the diagnosis address bits to zero again
        if (increase_count++ == its_max_num_clients) {
            VSOMEIP_ERROR_P << "No free client IDs left! Max amount of possible concurrent active vsomeip " << "applications reached ("
                            << r->second.used_clients_.size() << ").";
            return VSOMEIP_CLIENT_UNSET;
        }
    } while (r->second.used_clients_.count(r->second.next_client_) > 0 || _config->is_configured_client_id(r->second.next_client_));

    r->second.used_clients_[r->second.next_client_] = _name;
    return r->second.next_client_;
}

std::string utility::get_client_name(const std::shared_ptr<configuration>& _config, client_t _client) {
    std::scoped_lock its_lock(get_utility_mutex());
    auto& data = get_utility_data();
    auto r = data.find(_config->get_network());
    if (r == data.end()) {
        return "";
    }
    auto name = r->second.used_clients_.find(_client);
    if (name != r->second.used_clients_.end()) {
        return name->second;
    } else {
        return "";
    }
}

void utility::release_client_id(const std::string& _network, client_t _client) {
    std::scoped_lock its_lock(get_utility_mutex());
    auto& data = get_utility_data();
    auto r = data.find(_network);
    if (r != data.end()) {
        r->second.used_clients_.erase(_client);
    }
}

std::set<client_t> utility::get_used_client_ids(const std::string& _network) {
    std::scoped_lock its_lock(get_utility_mutex());
    auto& data = get_utility_data();
    std::set<client_t> its_used_clients;
    auto r = data.find(_network);
    if (r != data.end()) {
        for (const auto& c : r->second.used_clients_) {
            its_used_clients.insert(c.first);
        }
    }
    return its_used_clients;
}

void utility::reset_client_ids(const std::string& _network) {
    std::scoped_lock its_lock(get_utility_mutex());
    auto& data = get_utility_data();
    auto r = data.find(_network);
    if (r != data.end()) {
        r->second.used_clients_.clear();
        r->second.next_client_ = VSOMEIP_CLIENT_UNSET;
    }
}

void utility::set_thread_niceness(int _nice) noexcept {
#if defined(__linux__)
    // nice(0) cannot change the priority, but glibc still implements it as
    // getpriority()+setpriority(), which a seccomp allow-list may reject with SIGSYS.
    if (_nice == VSOMEIP_DEFAULT_IO_THREAD_NICE_LEVEL) {
        return;
    }

    errno = 0;
    if ((nice(_nice) == -1) && (errno != 0)) {
        VSOMEIP_WARNING << "Failed to set niceness for thread " << std::this_thread::get_id() << ", errno: " << errno;
        return;
    }
#else
    (void)_nice;
#endif
}

uint16_t utility::get_max_client_number(const std::shared_ptr<configuration>& _config) {
    uint16_t its_max_clients(0);
    const int bits_for_clients =
#ifdef _WIN32
            __popcnt(
#else
            __builtin_popcount(
#endif
                    static_cast<uint16_t>(~_config->get_diagnosis_mask()));
    for (int var = 0; var < bits_for_clients; ++var) {
        its_max_clients = static_cast<uint16_t>(its_max_clients | (1 << var));
    }
    return its_max_clients;
}

void utility::log_network_state(const std::shared_ptr<configuration>& _configuration, bool _tcp, bool _only_external) {
#if !defined(__linux__)
    (void)_tcp;
    (void)_only_external;
#else
    const std::string filename = _tcp ? "/proc/net/tcp" : "/proc/net/udp";

    std::ifstream file(filename);
    if (!file.is_open()) {
        VSOMEIP_ERROR_P << "Could not open " << filename << " for reading";
        return;
    }

    std::string line;
    // skip header line
    if (!std::getline(file, line)) {
        VSOMEIP_ERROR_P << "Failed to read header from " << filename;
        return;
    }

    if (file.peek() == std::ifstream::traits_type::eof()) {
        return;
    }

    // compute external address in hex, same format as /proc/net/tcp
    // e.g., 127.0.0.1 => 0100007F
    auto external_addr = _configuration->get_unicast_address();
    std::ostringstream external_addr_stream;
    external_addr_stream << std::uppercase << std::hex << std::setfill('0') << std::setw(8)
                         << (external_addr.is_v4() ? htonl(external_addr.to_v4().to_uint()) : 0);
    std::string external_addr_hex = external_addr_stream.str();

    VSOMEIP_INFO_P << (_tcp ? "TCP" : "UDP") << " connections";
    VSOMEIP_INFO << "idx, local_addr, remote_addr, state, tx_queue:rx_queue, timer_active:tm_when, retrnsmt, uid, unanswered, inode";
    while (std::getline(file, line)) {
        std::istringstream iss(line);
        std::string idx, local_addr, remote_addr, state, tx_rx_queue, timer, retrnsmt, uid, unanswered, inode;

        // see https://www.kernel.org/doc/Documentation/networking/proc_net_tcp.txt
        // NOTE: there are more fields (especially in /proc/net/udp), but we do not care about these
        if (!(iss >> idx >> local_addr >> remote_addr >> state >> tx_rx_queue >> timer >> retrnsmt >> uid >> unanswered >> inode)) {
            VSOMEIP_ERROR_P << "Failed to parse line: " << line;
            continue;
        }

        // sockets bound to 0.0.0.0 (e.g. multicast-receiving server endpoints) are always
        // included, since they are not tied to a specific local/remote peer
        if (_only_external && !local_addr.starts_with("00000000") && !local_addr.starts_with(external_addr_hex)) {
            continue;
        }

        // parse local_addr/remote_addr, e.g., 0100007F:7424 to 127.0.0.1:29732
        try {
            std::string local_ip = local_addr.substr(0, 8);
            std::string local_port = local_addr.substr(9, 4);
            std::string remote_ip = remote_addr.substr(0, 8);
            std::string remote_port = remote_addr.substr(9, 4);

            // convert hex to decimal
            unsigned int local_ip_int = htonl(static_cast<unsigned int>(std::stoul(local_ip, nullptr, 16)));
            unsigned int remote_ip_int = htonl(static_cast<unsigned int>(std::stoul(remote_ip, nullptr, 16)));
            auto local_port_int = static_cast<unsigned int>(std::stoul(local_port, nullptr, 16));
            auto remote_port_int = static_cast<unsigned int>(std::stoul(remote_port, nullptr, 16));

            // convert to dotted-decimal notation
            local_addr = boost::asio::ip::address_v4(local_ip_int).to_string() + ":" + std::to_string(local_port_int);
            remote_addr = boost::asio::ip::address_v4(remote_ip_int).to_string() + ":" + std::to_string(remote_port_int);
        } catch (...) {
            // leave the old local_addr/remote_addr
        }

        // use the same format as /proc/net/tcp
        // especially with local TCP communication, there will be *MANY* connections, and the hex encoding does make the logs smaller
        VSOMEIP_INFO << idx << " " << local_addr << " " << remote_addr << " " << state << " " << tx_rx_queue << " " << timer << " "
                     << retrnsmt << " " << uid << " " << unanswered << " " << inode;
    }
#endif
}

} // namespace vsomeip_v3

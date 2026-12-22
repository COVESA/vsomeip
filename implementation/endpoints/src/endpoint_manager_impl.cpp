// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "../include/endpoint_manager_impl.hpp"

#include "logger_ext.hpp"
#include "../include/abstract_socket_factory.hpp"
#include "../include/udp_client_endpoint_impl.hpp"
#include "../include/udp_server_endpoint_impl.hpp"
#include "../include/tcp_client_endpoint_impl.hpp"
#include "../include/tcp_server_endpoint_impl.hpp"
#include "../include/boardnet_endpoint.hpp"
#include "../include/virtual_server_endpoint_impl.hpp"
#include "../include/endpoint_definition.hpp"
#include "../../protocol/include/logging.hpp"
#include "../../protocol/include/command_types.hpp"
#include "../../routing/include/routing_manager_impl.hpp"
#include "../../utility/include/utility.hpp"
#include "../../utility/include/bithelper.hpp"
#include "vsomeip/primitive_types.hpp"

#include <algorithm>
#include <forward_list>
#include <iomanip>

#define VSOMEIP_LOG_PREFIX "emi"

namespace vsomeip_v3 {

endpoint_manager_impl::endpoint_manager_impl(routing_manager_impl* const _rm, boost::asio::io_context& _io,
                                             const std::shared_ptr<configuration>& _configuration) :
    io_(_io), configuration_(_configuration), router_(_rm),
    auxiliary_context_(abstract_socket_factory::get()->create_io_context(router_->get_name() + "_auxiliary_context"),
                       configuration_->get_io_thread_nice_level(router_->get_name())) { }

endpoint_manager_impl::~endpoint_manager_impl() { }

void endpoint_manager_impl::start() {
    auxiliary_context_.start();
}

void endpoint_manager_impl::stop() {
    VSOMEIP_INFO_P << "called";

    // stop boardnet endpoints
    std::vector<std::shared_ptr<boardnet_endpoint>> endpoints;

    {
        std::scoped_lock its_lock{endpoint_mutex_};

        for (const auto& [its_key, its_endpoint] : client_endpoints_) {
            endpoints.push_back(its_endpoint);
        }

        for (const auto& [its_key, its_endpoint] : server_endpoints_) {
            endpoints.push_back(its_endpoint);
        }
    }

    for (std::shared_ptr<boardnet_endpoint>& endpoint : endpoints) {
        endpoint->stop(false);
    }
    // released endpoints that are still draining: close right away, the shutdown does not wait for them
    close_draining_client_endpoints();

    // clear endpoints (and related state)
    {
        std::scoped_lock its_lock{endpoint_mutex_};

        client_endpoints_.clear();
        draining_client_endpoints_.clear();
        server_endpoints_.clear();
        service_instances_.clear();
        service_instances_multicast_.clear();
        used_client_ports_.clear();
        remote_services_.clear();
    }

    endpoints.clear();

    auxiliary_context_.stop();
}

std::shared_ptr<boardnet_endpoint> endpoint_manager_impl::find_or_create_remote_client(service_t _service, instance_t _instance,
                                                                                       major_version_t _major, bool _reliable) {
    std::shared_ptr<boardnet_endpoint> its_endpoint;
    bool start_endpoint(false);
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        its_endpoint = find_remote_client(_service, _instance, _major, _reliable);
        if (!its_endpoint) {
            its_endpoint = create_remote_client(_service, _instance, _major, _reliable);
            start_endpoint = true;
        }
    }
    if (start_endpoint && its_endpoint && configuration_->is_someip(_service, _instance) && !router_->is_suspended()) {
        its_endpoint->start_if_closed();
    }
    return its_endpoint;
}

void endpoint_manager_impl::find_or_create_remote_client(service_t _service, instance_t _instance, major_version_t _major) {
    std::shared_ptr<boardnet_endpoint> its_reliable_endpoint;
    std::shared_ptr<boardnet_endpoint> its_unreliable_endpoint;
    bool start_reliable_endpoint(false);
    bool start_unreliable_endpoint(false);

    {
        std::scoped_lock its_lock(endpoint_mutex_);
        its_reliable_endpoint = find_remote_client(_service, _instance, _major, true);
        if (!its_reliable_endpoint) {
            its_reliable_endpoint = create_remote_client(_service, _instance, _major, true);
            start_reliable_endpoint = true;
        }
        its_unreliable_endpoint = find_remote_client(_service, _instance, _major, false);
        if (!its_unreliable_endpoint) {
            its_unreliable_endpoint = create_remote_client(_service, _instance, _major, false);
            start_unreliable_endpoint = true;
        }
    }

    const bool is_someip{configuration_->is_someip(_service, _instance)};
    const bool is_suspended{router_->is_suspended()};

    if (start_reliable_endpoint && its_reliable_endpoint && is_someip && !is_suspended) {
        its_reliable_endpoint->start_if_closed();
    }
    if (start_unreliable_endpoint && its_unreliable_endpoint && is_someip && !is_suspended) {
        its_unreliable_endpoint->start_if_closed();
    }
}

void endpoint_manager_impl::is_remote_service_known(service_t _service, instance_t _instance, major_version_t _major,
                                                    minor_version_t _minor, const boost::asio::ip::address& _reliable_address,
                                                    uint16_t _reliable_port, const boost::asio::ip::address& _unreliable_address,
                                                    uint16_t _unreliable_port, remote_offer_state& _state) const {

    std::scoped_lock its_lock(endpoint_mutex_);
    if (auto found_si = remote_service_info_.find({_service, _instance, _major}); found_si != remote_service_info_.end()) {
        // Check the address of the already existing offer
        boost::asio::ip::address its_known_address;
        if (auto found_reliable = found_si->second.find(true); found_reliable != found_si->second.end()) {
            its_known_address = found_reliable->second->get_address();
        } else if (auto found_unreliable = found_si->second.find(false); found_unreliable != found_si->second.end()) {
            its_known_address = found_unreliable->second->get_address();
        }

        for (const bool its_reliable : {true, false}) {
            const auto its_address = (its_reliable ? _reliable_address : _unreliable_address);
            const auto its_port = (its_reliable ? _reliable_port : _unreliable_port);
            bool& its_known = (its_reliable ? _state.reliable_known : _state.unreliable_known);
            bool& its_removed = (its_reliable ? _state.reliable_removed : _state.unreliable_removed);

            if (its_port != ILLEGAL_PORT) {
                if (auto found_reliability = found_si->second.find(its_reliable); found_reliability != found_si->second.end()) {
                    const auto& its_definition = found_reliability->second;
                    if (its_definition->get_address() == its_address && its_definition->get_port() == its_port) {
                        // Received an offer with the same endpoint as the previous one
                        its_known = true;
                    } else if (its_definition->get_address() == its_address) {
                        // Received an offer from the same address and (un)reliability as the previous one but with different port
                        VSOMEIP_WARNING_P << "Received offer for [" << hex4(_service) << "." << hex4(_instance) << "."
                                          << static_cast<uint32_t>(_major) << "." << _minor
                                          << "] with a different port: " << its_address.to_string() << ":" << its_port << ":"
                                          << std::boolalpha << its_reliable;
                        _state.endpoints_changed = true;
                        its_removed = true;
                    } else {
                        // Received an offer from a different address while having a valid endpoint
                        VSOMEIP_ERROR_P << "Received offer for [" << hex4(_service) << "." << hex4(_instance) << "."
                                        << static_cast<uint32_t>(_major) << "." << _minor
                                        << "] from a different address: " << its_address.to_string() << ":" << its_port << ":"
                                        << std::boolalpha << its_reliable << ", dropping the offer";
                        _state.drop_offer = true;
                        return;
                    }
                } else if (its_known_address == its_address) {
                    // Received an offer from the same address as the previous one with an added endpoint
                    VSOMEIP_WARNING_P << "Received offer for [" << hex4(_service) << "." << hex4(_instance) << "."
                                      << static_cast<uint32_t>(_major) << "." << _minor
                                      << "] with an added port: " << its_address.to_string() << ":" << its_port << ":" << std::boolalpha
                                      << its_reliable;
                    _state.endpoints_changed = true;
                } else {
                    // Received an offer from a different address without having a valid endpoint
                    VSOMEIP_ERROR_P << "Received offer for [" << hex4(_service) << "." << hex4(_instance) << "."
                                    << static_cast<uint32_t>(_major) << "." << _minor
                                    << "] from a different address: " << its_address.to_string() << ":" << its_port << ":" << std::boolalpha
                                    << its_reliable << ", dropping the offer";
                    _state.drop_offer = true;
                    return;
                }
            } else if (auto found_reliability = found_si->second.find(its_reliable); found_reliability != found_si->second.end()) {
                const auto its_offered_address = (_reliable_port != ILLEGAL_PORT ? _reliable_address : _unreliable_address);
                if (its_known_address == its_offered_address) {
                    // Received an offer from the same address as the previous one without a previously existing endpoint
                    VSOMEIP_WARNING_P << "Received offer for [" << hex4(_service) << "." << hex4(_instance) << "."
                                      << static_cast<uint32_t>(_major) << "." << _minor << "] without the previously existing endpoint: "
                                      << found_reliability->second->get_address().to_string() << ":"
                                      << found_reliability->second->get_port() << ":" << std::boolalpha << its_reliable;
                    _state.endpoints_changed = true;
                    its_removed = true;
                } else {
                    // Received an offer from a different address without a previously existing endpoint
                    VSOMEIP_ERROR_P << "Received offer for [" << hex4(_service) << "." << hex4(_instance) << "."
                                    << static_cast<uint32_t>(_major) << "." << _minor
                                    << "] from a different address: " << its_offered_address.to_string() << ", dropping the offer";
                    _state.drop_offer = true;
                    return;
                }
            }
        }
    }
}

void endpoint_manager_impl::add_remote_service_info(service_t _service, instance_t _instance, major_version_t _major,
                                                    const std::shared_ptr<endpoint_definition>& _ep_definition) {

    std::shared_ptr<serviceinfo> its_info;
    std::shared_ptr<boardnet_endpoint> its_endpoint;
    bool must_report(false);
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        remote_service_info_[{_service, _instance, _major}][_ep_definition->is_reliable()] = _ep_definition;

        its_endpoint = find_remote_client(_service, _instance, _major, _ep_definition->is_reliable());
        must_report = (its_endpoint && its_endpoint->is_established_or_connected());
        if (must_report) {
            its_info = router_->find_service(_service, _instance, _major);
        }
    }

    if (must_report && its_info) {
        router_->service_endpoint_connected(_service, _instance, its_info->get_major(), its_info->get_minor(), its_endpoint);
    }
}

void endpoint_manager_impl::add_remote_service_info(service_t _service, instance_t _instance, major_version_t _major,
                                                    const std::shared_ptr<endpoint_definition>& _ep_definition_reliable,
                                                    const std::shared_ptr<endpoint_definition>& _ep_definition_unreliable) {

    std::shared_ptr<serviceinfo> its_info;
    std::shared_ptr<boardnet_endpoint> its_reliable, its_unreliable;
    bool must_report(false);
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        remote_service_info_[{_service, _instance, _major}][false] = _ep_definition_unreliable;
        remote_service_info_[{_service, _instance, _major}][true] = _ep_definition_reliable;

        its_unreliable = find_remote_client(_service, _instance, _major, false);
        its_reliable = find_remote_client(_service, _instance, _major, true);

        must_report = (its_unreliable && its_unreliable->is_established_or_connected() && its_reliable
                       && its_reliable->is_established_or_connected());

        if (must_report) {
            its_info = router_->find_service(_service, _instance, _major);
        }
    }

    if (must_report && its_info) {
        router_->service_endpoint_connected(_service, _instance, its_info->get_major(), its_info->get_minor(), its_unreliable);
        router_->service_endpoint_connected(_service, _instance, its_info->get_major(), its_info->get_minor(), its_reliable);
    }
}

void endpoint_manager_impl::clear_remote_service_info(service_t _service, instance_t _instance, major_version_t _major, bool _reliable) {
    std::scoped_lock its_lock(endpoint_mutex_);
    clear_remote_service_info_unlocked(_service, _instance, _major, _reliable);
}

void endpoint_manager_impl::clear_remote_service_info_unlocked(service_t _service, instance_t _instance, major_version_t _major,
                                                               bool _reliable) {
    auto found = remote_service_info_.find({_service, _instance, _major});
    if (found != remote_service_info_.end()) {
        if (found->second.erase(_reliable) && found->second.empty()) {
            remote_service_info_.erase(found);
        }
    }
}

std::shared_ptr<boardnet_endpoint> endpoint_manager_impl::create_server_endpoint(uint16_t _port, bool _reliable, bool _start) {
    std::shared_ptr<boardnet_endpoint> its_server_endpoint;
    boost::system::error_code its_error;
    boost::asio::ip::address its_unicast{configuration_->get_unicast_address()};
    const std::string its_unicast_str{its_unicast.to_string()};

    std::scoped_lock its_lock(endpoint_mutex_);
    if (_start) {
        if (_reliable) {
            bool its_magic_cookies_enabled = configuration_->has_enabled_magic_cookies(its_unicast_str, _port)
                    || configuration_->has_enabled_magic_cookies("local", _port);
            auto its_tmp{std::make_shared<tcp_server_endpoint_impl>(shared_from_this(), router_->shared_from_this(), io_, configuration_,
                                                                    auxiliary_context_, its_magic_cookies_enabled)};
            if (its_tmp) {
                boost::asio::ip::tcp::endpoint its_reliable(its_unicast, _port);
                its_tmp->init(its_reliable, its_error);
                if (!its_error) {
                    its_server_endpoint = its_tmp;
                }
            }
        } else {
            auto its_tmp{std::make_shared<udp_server_endpoint_impl>(shared_from_this(), router_->shared_from_this(), io_, configuration_)};
            if (its_tmp) {
                boost::asio::ip::udp::endpoint its_unreliable(its_unicast, _port);
                its_tmp->init(its_unreliable, its_error);
                if (!its_error) {
                    its_server_endpoint = its_tmp;
                }
            }
        }
    } else {
        its_server_endpoint = std::make_shared<virtual_server_endpoint_impl>(its_unicast_str, _port, _reliable, io_);
    }

    if (its_server_endpoint) {
        server_endpoints_[{_port, _reliable}] = its_server_endpoint;
        if (!router_->is_suspended()) {
            its_server_endpoint->start();
        }
    } else {
        VSOMEIP_ERROR_P << "Server endpoint creation failed. Reason: " << its_error.message() << " Port: " << _port << " (" << _reliable
                        << ")";
    }

    return its_server_endpoint;
}

std::shared_ptr<boardnet_endpoint> endpoint_manager_impl::find_server_endpoint(uint16_t _port, bool _reliable) const {
    std::shared_ptr<boardnet_endpoint> its_endpoint;
    std::scoped_lock its_lock(endpoint_mutex_);
    if (auto found_endpoint = server_endpoints_.find({_port, _reliable}); found_endpoint != server_endpoints_.end()) {
        its_endpoint = found_endpoint->second;
    }
    return its_endpoint;
}

std::shared_ptr<boardnet_endpoint> endpoint_manager_impl::find_or_create_server_endpoint(uint16_t _port, bool _reliable, bool _start,
                                                                                         service_t _service, instance_t _instance,
                                                                                         major_version_t _major, bool _is_multicast) {
    auto its_endpoint = find_server_endpoint(_port, _reliable);
    if (!its_endpoint) {
        its_endpoint = create_server_endpoint(_port, _reliable, _start);
    }

    if (its_endpoint) {
        std::scoped_lock its_lock(endpoint_mutex_);
        if (!_is_multicast) {
            service_instances_[{_service, _major}][its_endpoint.get()] = _instance;
        }
    }
    return its_endpoint;
}

bool endpoint_manager_impl::remove_server_endpoint(uint16_t _port, bool _reliable) {

    std::shared_ptr<boardnet_endpoint> its_endpoint;
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        if (auto found_endpoint = server_endpoints_.find({_port, _reliable}); found_endpoint != server_endpoints_.end()) {
            its_endpoint = found_endpoint->second;
        }
    }

    if (!is_used_endpoint(its_endpoint.get())) {
        std::scoped_lock its_lock(endpoint_mutex_);
        // true if the port has any endpoint, even when none matched _reliable
        if (server_endpoints_.count({_port, false}) > 0 || server_endpoints_.count({_port, true}) > 0) {
            server_endpoints_.erase({_port, _reliable});
            return true;
        }
    }

    return false;
}

void endpoint_manager_impl::clear_client_endpoints(service_t _service, instance_t _instance, major_version_t _major, bool _reliable,
                                                   std::optional<disconnect_reason_e> _disconnect) {
    removed_client_endpoint_t its_removed;
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        its_removed = remove_client_endpoint_unlocked(_service, _instance, _major, _reliable);
    }
    // released by its last requester: send what it already accepted before closing
    stop_client_endpoint(its_removed, _reliable, _disconnect, true);
}

void endpoint_manager_impl::clear_remote_service(service_t _service, instance_t _instance, major_version_t _major, bool _reliable,
                                                 std::optional<disconnect_reason_e> _disconnect, bool _drain) {
    removed_client_endpoint_t its_removed;
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        clear_remote_service_info_unlocked(_service, _instance, _major, _reliable);
        its_removed = remove_client_endpoint_unlocked(_service, _instance, _major, _reliable);
    }
    stop_client_endpoint(its_removed, _reliable, _disconnect, _drain);
}

endpoint_manager_impl::removed_client_endpoint_t
endpoint_manager_impl::remove_client_endpoint_unlocked(service_t _service, instance_t _instance, major_version_t _major, bool _reliable) {
    assert(_major != ANY_MAJOR); // see comment below
    std::shared_ptr<boardnet_endpoint> its_endpoint;

    boost::asio::ip::address its_remote_address;
    port_t its_local_port(0);
    port_t its_remote_port(0);

    bool other_services_reachable_through_endpoint(false);

    // Major-scoped: only the exact (service, instance, major) entry is matched, so expiring
    // one major of a (service, instance) never touches a different, still-alive major's
    // client endpoint bookkeeping.
    auto found_si = remote_services_.find({_service, _instance, _major});
    // All known callers now resolve to a concrete major before reaching here (see
    // routing_manager_impl::request_service()/release_service(), which resolve via
    // find_service() -- the same one-major-per-(service,instance) resolution used
    // everywhere else -- rather than forwarding a possibly-ANY_MAJOR value). remote_services_
    // should therefore never actually be keyed by ANY_MAJOR. Kept as a defensive fallback with
    // an error log: if this is ever hit, some caller has regressed back to passing ANY_MAJOR.
    if (found_si == remote_services_.end() && _major == ANY_MAJOR) {
        VSOMEIP_ERROR_P << "called with ANY_MAJOR for [" << hex4(_service) << "." << hex4(_instance)
                        << "] -- falling back to an arbitrary concrete-major match; this should be unreachable";
        found_si = std::find_if(remote_services_.begin(), remote_services_.end(), [&_service, &_instance](auto const& kv) {
            return kv.first.service == _service && kv.first.instance == _instance;
        });
    }
    if (found_si != remote_services_.end()) {
        if (const auto found_reliability = found_si->second.find(_reliable); found_reliability != found_si->second.end()) {
            service_instances_[{_service, _major}].erase(found_reliability->second.get());
            its_endpoint = found_reliability->second;
            found_si->second.erase(found_reliability);
            if (found_si->second.empty()) {
                remote_services_.erase(found_si);
            }
        }
    }

    // Only stop and delete the endpoint if none of the services
    // reachable through it is online anymore.
    if (its_endpoint) {
        for (const auto& [its_si, its_reliability_map] : remote_services_) {
            if (const auto found_reliability = its_reliability_map.find(_reliable);
                found_reliability != its_reliability_map.end() && found_reliability->second == its_endpoint) {
                other_services_reachable_through_endpoint = true;
                break;
            }
        }

        if (!other_services_reachable_through_endpoint) {
            partition_id_t its_partition;

            its_partition = configuration_->get_partition_id(_service, _instance);

            if (_reliable) {
                std::shared_ptr<tcp_client_endpoint_impl> its_tcp_client_endpoint =
                        std::dynamic_pointer_cast<tcp_client_endpoint_impl>(its_endpoint);
                if (its_tcp_client_endpoint) {
                    its_local_port = its_tcp_client_endpoint->get_local_port();
                    its_remote_port = its_tcp_client_endpoint->get_remote_port();
                    its_tcp_client_endpoint->get_remote_address(its_remote_address);
                }
            } else {
                std::shared_ptr<udp_client_endpoint_impl> its_udp_client_endpoint =
                        std::dynamic_pointer_cast<udp_client_endpoint_impl>(its_endpoint);
                if (its_udp_client_endpoint) {
                    its_local_port = its_udp_client_endpoint->get_local_port();
                    its_remote_port = its_udp_client_endpoint->get_remote_port();
                    its_udp_client_endpoint->get_remote_address(its_remote_address);
                }
            }
            if (const auto found_endpoint = client_endpoints_.find({its_remote_address, its_remote_port, _reliable, its_partition});
                found_endpoint != client_endpoints_.end() && found_endpoint->second == its_endpoint) {
                client_endpoints_.erase(found_endpoint);
            }
        }
    }
    if (other_services_reachable_through_endpoint || !its_endpoint) {
        return {};
    }
    return {its_endpoint, its_remote_address, its_remote_port, its_local_port};
}

void endpoint_manager_impl::stop_client_endpoint(const removed_client_endpoint_t& _removed, bool _reliable,
                                                 std::optional<disconnect_reason_e> _disconnect, bool _drain) {
    if (!_removed.endpoint_) {
        return;
    }
    if (_drain && _disconnect != disconnect_reason_e::CONNECTION_LOST) {
        {
            std::scoped_lock its_lock(endpoint_mutex_);
            draining_client_endpoints_.insert(_removed.endpoint_);
        }
        auto its_on_closed = _removed.endpoint_->stop_after_drain();
        // not drained in time: force-close, which still completes its_on_closed
        its_on_closed
                .when_not_within(std::chrono::milliseconds(VSOMEIP_CLIENT_STOP_DRAIN_TIMEOUT),
                                 [weak_endpoint = std::weak_ptr<boardnet_endpoint>(_removed.endpoint_),
                                  its_remote_address = _removed.remote_address_, its_remote_port = _removed.remote_port_,
                                  its_local_port = _removed.local_port_, _reliable] {
                                     if (auto its_endpoint = weak_endpoint.lock(); its_endpoint) {
                                         VSOMEIP_WARNING_P << "Client endpoint not drained within " << VSOMEIP_CLIENT_STOP_DRAIN_TIMEOUT
                                                           << "ms, closing it, remote: " << its_remote_address.to_string() << ":"
                                                           << its_remote_port << ", local port: " << its_local_port
                                                           << ", reliable: " << std::boolalpha << _reliable;
                                         its_endpoint->stop(true);
                                     }
                                 })
                .then([weak_self = weak_from_this(), weak_endpoint = std::weak_ptr<boardnet_endpoint>(_removed.endpoint_),
                       its_remote_address = _removed.remote_address_, its_remote_port = _removed.remote_port_,
                       its_local_port = _removed.local_port_, _reliable] {
                    if (auto self = weak_self.lock(); self) {
                        // expired: destroyed, so no longer in the draining set
                        if (auto its_endpoint = weak_endpoint.lock(); its_endpoint) {
                            std::scoped_lock its_lock(self->endpoint_mutex_);
                            self->draining_client_endpoints_.erase(its_endpoint);
                        }
                        // released only once closed: a new endpoint on the same port would hit the same 5-tuple
                        self->release_used_client_port(its_remote_address, its_remote_port, _reliable, its_local_port);
                    }
                });
    } else {
        _removed.endpoint_->stop(_disconnect == disconnect_reason_e::CONNECTION_LOST);
        release_used_client_port(_removed.remote_address_, _removed.remote_port_, _reliable, _removed.local_port_);
    }
}

void endpoint_manager_impl::find_or_create_multicast_endpoint(service_t _service, instance_t _instance, major_version_t _major,
                                                              const boost::asio::ip::address& _sender,
                                                              const boost::asio::ip::address& _address, uint16_t _port) {
    const bool is_someip = configuration_->is_someip(_service, _instance);
    // Create multicast endpoint & join multicase group
    auto its_endpoint = find_or_create_server_endpoint(_port, false, is_someip, _service, _instance, _major, true);
    if (!its_endpoint) {
        VSOMEIP_ERROR << "Could not find/create multicast endpoint!";
        return;
    }
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        multicast_info_[{_service, _instance, _major}] = {endpoint_definition::get(_address, _port, false, _service, _instance), _sender};
        service_instances_multicast_[{_service, _sender}] = _instance;
    }
    if (auto its_udp_server_endpoint = std::dynamic_pointer_cast<udp_server_endpoint_impl>(its_endpoint)) {
        its_udp_server_endpoint->join(_address.to_string());
    }
}

void endpoint_manager_impl::clear_multicast_endpoints(service_t _service, instance_t _instance, major_version_t _major) {
    std::shared_ptr<boardnet_endpoint> its_endpoint;
    multicast_info_t its_info;
    bool is_group_used(false);
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        const auto found_si = multicast_info_.find({_service, _instance, _major});
        if (found_si == multicast_info_.end()) {
            return;
        }
        its_info = found_si->second;
        multicast_info_.erase(found_si);

        // Another major (or service) may still receive on the same group or from the same sender.
        bool is_sender_used(false);
        for (const auto& [its_si, its_other] : multicast_info_) {
            is_group_used = is_group_used
                    || (its_other.definition_->get_port() == its_info.definition_->get_port()
                        && its_other.definition_->get_address() == its_info.definition_->get_address());
            is_sender_used = is_sender_used || (its_si.service == _service && its_other.sender_ == its_info.sender_);
        }
        if (!is_sender_used) {
            service_instances_multicast_.erase({_service, its_info.sender_});
        }
        if (auto found_endpoint = server_endpoints_.find({its_info.definition_->get_port(), false});
            found_endpoint != server_endpoints_.end()) {
            its_endpoint = found_endpoint->second;
        }
    }
    if (!its_endpoint) {
        return;
    }
    if (!is_group_used) {
        if (auto its_udp_server_endpoint = std::dynamic_pointer_cast<udp_server_endpoint_impl>(its_endpoint)) {
            its_udp_server_endpoint->leave(its_info.definition_->get_address().to_string());
        }
    }
    // Kept while it serves a local offer or another joined group.
    if (is_used_endpoint(its_endpoint.get())) {
        return;
    }
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        const uint16_t its_port = its_info.definition_->get_port();
        // A SubscribeAck may have joined this port again since the check above.
        if (std::any_of(multicast_info_.begin(), multicast_info_.end(),
                        [its_port](const auto& _entry) { return _entry.second.definition_->get_port() == its_port; })) {
            return;
        }
        if (auto found_endpoint = server_endpoints_.find({its_port, false});
            found_endpoint != server_endpoints_.end() && found_endpoint->second == its_endpoint) {
            server_endpoints_.erase(found_endpoint);
        }
    }
    its_endpoint->stop(false);
}

void endpoint_manager_impl::print_status() const {
    // udp and tcp client endpoints
    {
        client_endpoints_t its_client_endpoints;
        server_endpoints_t its_server_endpoints;
        {
            std::scoped_lock its_lock(endpoint_mutex_);
            its_client_endpoints = client_endpoints_;
            its_server_endpoints = server_endpoints_;
        }
        VSOMEIP_INFO << "status start remote client endpoints:";
        uint32_t num_remote_client_endpoints(0);
        // normal endpoints
        for (const auto& [its_key, its_endpoint] : its_client_endpoints) {
            its_endpoint->print_status();
            num_remote_client_endpoints++;
        }
        VSOMEIP_INFO << "status end remote client endpoints: " << num_remote_client_endpoints;

        VSOMEIP_INFO << "status start server endpoints:";
        uint32_t num_server_endpoints(1);

        // server endpoints
        for (const auto& [its_key, its_endpoint] : its_server_endpoints) {
            its_endpoint->print_status();
            num_server_endpoints++;
        }
        VSOMEIP_INFO << "status end server endpoints:" << num_server_endpoints;
    }
}

bool endpoint_manager_impl::is_service_known(service_t _service) const {
    std::scoped_lock its_lock(endpoint_mutex_);
    const auto its_lowest = service_instances_.lower_bound({_service, 0});
    return its_lowest != service_instances_.end() && its_lowest->first.first == _service;
}

instance_t endpoint_manager_impl::find_instance(service_t _service, major_version_t _major, boardnet_endpoint* const _endpoint) const {
    instance_t its_instance = ANY_INSTANCE;
    std::scoped_lock its_lock(endpoint_mutex_);
    if (auto found_major = service_instances_.find({_service, _major}); found_major != service_instances_.end()) {
        if (auto found_endpoint = found_major->second.find(_endpoint); found_endpoint != found_major->second.end()) {
            its_instance = found_endpoint->second;
        }
    }
    return its_instance;
}

instance_t endpoint_manager_impl::find_instance_multicast(service_t _service, const boost::asio::ip::address& _sender) const {
    instance_t its_instance = ANY_INSTANCE;
    std::scoped_lock its_lock(endpoint_mutex_);
    if (auto found_instance = service_instances_multicast_.find({_service, _sender});
        found_instance != service_instances_multicast_.end()) {
        its_instance = found_instance->second;
    }
    return its_instance;
}

bool endpoint_manager_impl::remove_instance(service_t _service, major_version_t _major, boardnet_endpoint* const _endpoint) {
    {
        std::scoped_lock its_lock(endpoint_mutex_);
        if (auto found_major = service_instances_.find({_service, _major}); found_major != service_instances_.end()) {
            if (found_major->second.erase(_endpoint) && found_major->second.empty()) {
                service_instances_.erase(found_major);
            }
        } else if (_major == ANY_MAJOR) {
            auto major_it = service_instances_.lower_bound({_service, 0});
            if (major_it != service_instances_.end() && major_it->first.first == _service) {
                VSOMEIP_ERROR_P << "removing endpoints for ANY_MAJOR for the service: " << hex4(_service);
            }
            while (major_it != service_instances_.end() && major_it->first.first == _service) {
                if (major_it->second.erase(_endpoint) && major_it->second.empty()) {
                    major_it = service_instances_.erase(major_it);
                } else {
                    ++major_it;
                }
            }
        }
    }
    return !is_used_endpoint(_endpoint);
}

void endpoint_manager_impl::on_connect(std::shared_ptr<boardnet_endpoint> _endpoint) {
    // Is called when endpoint->connect succeeded!

    // Set to state CONNECTED as connection is not yet fully established in remote side POV
    // but endpoint is ready to send / receive. Set to ESTABLISHED after timer expires
    // to prevent inserting subscriptions twice or send out subscription before remote side
    // is finished with TCP 3 way handshake
    _endpoint->set_connected(true);

    std::vector<serviceinfo> services_to_report_;
    {
        const bool endpoint_is_reliable = _endpoint->is_reliable();
        std::scoped_lock its_lock(endpoint_mutex_);
        for (auto& [its_si, its_reliability_map] : remote_services_) {
            if (auto found_endpoint = its_reliability_map.find(endpoint_is_reliable); found_endpoint != its_reliability_map.end()) {
                if (found_endpoint->second == _endpoint) {
                    std::shared_ptr<serviceinfo> its_info(router_->find_service(its_si.service, its_si.instance, its_si.major));
                    if (!its_info) {
                        _endpoint->set_established(true);
                        return;
                    }
                    // only report services offered via TCP+UDP when both
                    // endpoints are connected
                    const auto its_other_endpoint = its_info->get_endpoint(!endpoint_is_reliable);

                    if (!its_other_endpoint || (its_other_endpoint && its_other_endpoint->is_established_or_connected())) {
                        services_to_report_.push_back({its_si.service, its_si.instance, its_info->get_major(), its_info->get_minor(), 0,
                                                       true}); // the last 2 parameters will not be used
                        services_to_report_.back().set_endpoint(_endpoint,
                                                                true); // In this case, we don't care if the endpoint is reliable or not
                    }
                }
            }
        }
    }
    for (const auto& s : services_to_report_) {
        router_->service_endpoint_connected(s.get_service(), s.get_instance(), s.get_major(), s.get_minor(), s.get_endpoint(true));
    }
    if (services_to_report_.empty()) {
        _endpoint->set_established(true);
    }
}

void endpoint_manager_impl::on_disconnect(std::shared_ptr<boardnet_endpoint> _endpoint, disconnect_reason_e _reason) {
    // Called when a remote connection is lost (connect failure, or send/sent-wait failure).
    std::vector<serviceinfo> services_to_report_;

    {
        std::scoped_lock its_lock(endpoint_mutex_);
        for (auto& [its_si, its_reliability_map] : remote_services_) {
            const bool is_reliable = _endpoint->is_reliable();
            if (auto found_endpoint = its_reliability_map.find(is_reliable); found_endpoint != its_reliability_map.end()) {
                if (found_endpoint->second == _endpoint) {
                    std::shared_ptr<serviceinfo> its_info(router_->find_service(its_si.service, its_si.instance, its_si.major));
                    if (!its_info) {
                        return;
                    }
                    services_to_report_.push_back({its_si.service, its_si.instance, its_info->get_major(), its_info->get_minor(), 0,
                                                   true}); // the last 2 parameters will not be used
                }
            }
        }
    }
    for (const auto& s : services_to_report_) {
        router_->service_endpoint_disconnected(s.get_service(), s.get_instance(), s.get_major(), s.get_minor(), _endpoint, _reason);
    }
}

bool endpoint_manager_impl::on_bind_error(std::shared_ptr<boardnet_endpoint> _endpoint, const boost::asio::ip::address& _remote_address,
                                          uint16_t _remote_port, uint16_t& _local_port) {

    std::scoped_lock its_ep_lock{endpoint_mutex_};
    for (auto& [its_si, its_reliability_map] : remote_services_) {
        const bool is_reliable = _endpoint->is_reliable();
        if (auto found_endpoint = its_reliability_map.find(is_reliable); found_endpoint != its_reliability_map.end()) {
            if (found_endpoint->second == _endpoint) {
                // get a new client port using service / instance / remote port
                uint16_t its_old_local_port = _endpoint->get_local_port();
                _local_port = ILLEGAL_PORT; // will be given as a new local port

                std::map<bool, std::set<port_t>> its_used_client_ports;
                get_used_client_ports(_remote_address, _remote_port, its_used_client_ports);
                if (configuration_->get_client_port(its_si.service, its_si.instance, _remote_port, is_reliable, its_used_client_ports,
                                                    _local_port)) {
                    release_used_client_port(_remote_address, _remote_port, _endpoint->is_reliable(), its_old_local_port);
                    return true;
                }
            }
        }
    }
    return false;
}

void endpoint_manager_impl::get_used_client_ports(const boost::asio::ip::address& _remote_address, port_t _remote_port,
                                                  std::map<bool, std::set<port_t>>& _used_ports) {
    if (auto found_ports = used_client_ports_.find({_remote_address, _remote_port}); found_ports != used_client_ports_.end()) {
        _used_ports = found_ports->second;
    }
}

void endpoint_manager_impl::request_used_client_port(const boost::asio::ip::address& _remote_address, port_t _remote_port, bool _reliable,
                                                     port_t _local_port) {

    std::scoped_lock its_lock(endpoint_mutex_);
    used_client_ports_[{_remote_address, _remote_port}][_reliable].insert(_local_port);
}

void endpoint_manager_impl::release_used_client_port(const boost::asio::ip::address& _remote_address, port_t _remote_port, bool _reliable,
                                                     port_t _local_port) {

    std::scoped_lock its_lock(endpoint_mutex_);
    if (auto found_ports = used_client_ports_.find({_remote_address, _remote_port}); found_ports != used_client_ports_.end()) {
        if (auto found_reliable = found_ports->second.find(_reliable); found_reliable != found_ports->second.end()) {
            found_reliable->second.erase(_local_port);
        }
    }
}

std::shared_ptr<boardnet_endpoint> endpoint_manager_impl::find_remote_client(service_t _service, instance_t _instance,
                                                                             major_version_t _major, bool _reliable) {

    std::shared_ptr<boardnet_endpoint> its_endpoint;
    if (_major == ANY_MAJOR) {

        VSOMEIP_ERROR_P << "called with ANY_MAJOR for [" << hex4(_service) << "." << hex4(_instance) << "] -- returning nullptr";
        return nullptr;
    }
    if (auto found_si = remote_services_.find({_service, _instance, _major}); found_si != remote_services_.end()) {
        if (auto found_reliability = found_si->second.find(_reliable); found_reliability != found_si->second.end()) {
            its_endpoint = found_reliability->second;
        }
    }
    if (its_endpoint) {
        return its_endpoint;
    }

    // Endpoint did not yet exist. Get the partition id to check
    // whether the client endpoint for the partition does exist.
    partition_id_t its_partition_id = configuration_->get_partition_id(_service, _instance);

    // If another service within the same partition is hosted on the
    // same server_endpoint reuse the existing client_endpoint.
    std::shared_ptr<endpoint_definition> its_ep_def;
    if (auto found_si_info = remote_service_info_.find({_service, _instance, _major}); found_si_info != remote_service_info_.end()) {
        if (auto found_reliable = found_si_info->second.find(_reliable); found_reliable != found_si_info->second.end()) {
            its_ep_def = found_reliable->second;
        }
    }
    if (its_ep_def) {
        if (auto found_endpoint =
                    client_endpoints_.find({its_ep_def->get_address(), its_ep_def->get_remote_port(), _reliable, its_partition_id});
            found_endpoint != client_endpoints_.end()) {
            its_endpoint = found_endpoint->second;

            // store the endpoint under this service/instance/major id
            // as well - needed for later cleanup
            remote_services_[{_service, _instance, _major}][_reliable] = its_endpoint;
            service_instances_[{_service, _major}][its_endpoint.get()] = _instance;

            // add endpoint to serviceinfo object
            if (auto found_service_info_inner = router_->find_service(_service, _instance, _major); found_service_info_inner) {
                found_service_info_inner->set_endpoint(its_endpoint, _reliable);
            }
        }
    }

    return its_endpoint;
}

std::shared_ptr<boardnet_endpoint> endpoint_manager_impl::create_remote_client(service_t _service, instance_t _instance,
                                                                               major_version_t _major, bool _reliable) {
    std::shared_ptr<boardnet_endpoint> its_endpoint;
    std::shared_ptr<endpoint_definition> its_endpoint_def;
    uint16_t its_local_port;

    boost::asio::ip::address its_remote_address;
    uint16_t its_remote_port = ILLEGAL_PORT;

    if (_major == ANY_MAJOR) {
        VSOMEIP_ERROR_P << "called with ANY_MAJOR for [" << hex4(_service) << "." << hex4(_instance) << "] -- this should be unreachable";
        return nullptr;
    }
    if (auto found_si = remote_service_info_.find({_service, _instance, _major}); found_si != remote_service_info_.end()) {
        if (auto found_reliability = found_si->second.find(_reliable); found_reliability != found_si->second.end()) {
            its_endpoint_def = found_reliability->second;
        }
    }
    if (its_endpoint_def) {
        its_remote_address = its_endpoint_def->get_address();
        its_remote_port = its_endpoint_def->get_port();
    }

    if (its_remote_port != ILLEGAL_PORT) {
        // if client port range for remote service port range is configured
        // and remote port is in range, determine unused client port
        std::map<bool, std::set<port_t>> its_used_client_ports;
        get_used_client_ports(its_remote_address, its_remote_port, its_used_client_ports);
        if (configuration_->get_client_port(_service, _instance, its_remote_port, _reliable, its_used_client_ports, its_local_port)) {
            if (its_endpoint_def) {
                its_endpoint = create_client_endpoint(its_remote_address, its_local_port, its_remote_port, _reliable);
            }

            if (its_endpoint) {
                request_used_client_port(its_remote_address, its_remote_port, _reliable, its_local_port);

                service_instances_[{_service, _major}][its_endpoint.get()] = _instance;
                remote_services_[{_service, _instance, _major}][_reliable] = its_endpoint;

                partition_id_t its_partition = configuration_->get_partition_id(_service, _instance);
                client_endpoints_[{its_endpoint_def->get_address(), its_endpoint_def->get_port(), _reliable, its_partition}] = its_endpoint;
                // Set the basic route to the service in the service info
                auto found_service_info = router_->find_service(_service, _instance, _major);
                if (found_service_info) {
                    found_service_info->set_endpoint(its_endpoint, _reliable);
                }
                VSOMEIP_INFO_P << its_endpoint_def->get_address().to_string() << ":" << its_endpoint_def->get_port()
                               << " reliable: " << _reliable << " using local port: " << its_local_port;
            }
        }
    }
    return its_endpoint;
}

std::shared_ptr<boardnet_endpoint> endpoint_manager_impl::create_client_endpoint(const boost::asio::ip::address& _address,
                                                                                 uint16_t _local_port, uint16_t _remote_port,
                                                                                 bool _reliable) {

    std::shared_ptr<boardnet_endpoint> its_endpoint;
    boost::asio::ip::address its_unicast = configuration_->get_unicast_address();

    try {
        if (_reliable) {
            bool its_use_magic_cookies = configuration_->has_enabled_magic_cookies(_address.to_string(), _remote_port);
            its_endpoint = std::make_shared<tcp_client_endpoint_impl>(
                    shared_from_this(), router_->shared_from_this(), boost::asio::ip::tcp::endpoint(its_unicast, _local_port),
                    boost::asio::ip::tcp::endpoint(_address, _remote_port), io_, configuration_, its_use_magic_cookies);
        } else {
            its_endpoint = std::make_shared<udp_client_endpoint_impl>(
                    shared_from_this(), router_->shared_from_this(), boost::asio::ip::udp::endpoint(its_unicast, _local_port),
                    boost::asio::ip::udp::endpoint(_address, _remote_port), io_, configuration_);
        }
    } catch (...) {
        VSOMEIP_ERROR_P << "Client endpoint creation failed";
    }

    return its_endpoint;
}

void endpoint_manager_impl::log_client_states() const {
    std::stringstream its_log;
    client_endpoints_t its_client_endpoints;
    std::vector<std::pair<std::tuple<boost::asio::ip::address, uint16_t, bool>, size_t>> its_client_queue_sizes;

    {
        std::scoped_lock its_lock(endpoint_mutex_);
        its_client_endpoints = client_endpoints_;
    }

    for (const auto& [its_key, its_endpoint] : its_client_endpoints) {
        const auto& [its_address, its_port, its_reliable, its_partition] = its_key;
        size_t its_queue_size = its_endpoint->get_queue_size();
        if (its_queue_size > VSOMEIP_DEFAULT_QUEUE_WARN_SIZE) {
            its_client_queue_sizes.push_back(std::make_pair(std::make_tuple(its_address, its_port, its_reliable), its_queue_size));
        }
    }

    std::sort(its_client_queue_sizes.begin(), its_client_queue_sizes.end(),
              [](const std::pair<std::tuple<boost::asio::ip::address, uint16_t, bool>, size_t>& _a,
                 const std::pair<std::tuple<boost::asio::ip::address, uint16_t, bool>, size_t>& _b) { return (_a.second > _b.second); });

    // NOTE: limit is important, do *NOT* want an arbitrarily big string!
    size_t its_max(std::min(size_t(5), its_client_queue_sizes.size()));
    for (size_t i = 0; i < its_max; i++) {
        its_log << std::get<0>(its_client_queue_sizes[i].first).to_string() << ":" << std::get<1>(its_client_queue_sizes[i].first) << "("
                << (std::get<2>(its_client_queue_sizes[i].first) ? "tcp" : "udp") << "):" << its_client_queue_sizes[i].second;
        if (i < its_max - 1) {
            its_log << ", ";
        }
    }

    if (its_log.str().length() > 0) {
        VSOMEIP_INFO << "ECQ: " << its_client_queue_sizes.size() << " [" << its_log.str() << "]";
    }
}

void endpoint_manager_impl::log_server_states() const {
    std::stringstream its_log;
    server_endpoints_t its_server_endpoints;
    std::vector<std::pair<std::pair<uint16_t, bool>, size_t>> its_client_queue_sizes;

    {
        std::scoped_lock its_lock(endpoint_mutex_);
        its_server_endpoints = server_endpoints_;
    }

    for (const auto& [its_key, its_endpoint] : its_server_endpoints) {
        size_t its_queue_size = its_endpoint->get_queue_size();
        if (its_queue_size > VSOMEIP_DEFAULT_QUEUE_WARN_SIZE) {
            its_client_queue_sizes.push_back(std::make_pair(its_key, its_queue_size));
        }
    }

    std::sort(its_client_queue_sizes.begin(), its_client_queue_sizes.end(),
              [](const std::pair<std::pair<uint16_t, bool>, size_t>& _a, const std::pair<std::pair<uint16_t, bool>, size_t>& _b) {
                  return (_a.second > _b.second);
              });

    // NOTE: limit is important, do *NOT* want an arbitrarily big string!
    size_t its_max(std::min(size_t(5), its_client_queue_sizes.size()));
    for (size_t i = 0; i < its_max; i++) {
        its_log << its_client_queue_sizes[i].first.first << "(" << (its_client_queue_sizes[i].first.second ? "tcp" : "udp")
                << "):" << its_client_queue_sizes[i].second;
        if (i < its_max - 1) {
            its_log << ", ";
        }
    }

    if (its_log.str().length() > 0) {
        VSOMEIP_INFO << "ESQ: " << its_client_queue_sizes.size() << " [" << its_log.str() << "]";
    }
}

bool endpoint_manager_impl::is_used_endpoint(boardnet_endpoint* const _endpoint) const {

    {
        std::scoped_lock its_lock(endpoint_mutex_);
        // Do we still use the endpoint to offer a service instance?
        for (const auto& [its_service_major, its_instances] : service_instances_) {
            if (its_instances.count(_endpoint) > 0) {
                return true;
            }
        }
    }

    // Do we still use the endpoint to join a multicast address=
    auto its_udp_server_endpoint = dynamic_cast<udp_server_endpoint_impl*>(_endpoint);
    if (its_udp_server_endpoint) {
        return its_udp_server_endpoint->is_joining();
    }

    return false;
}

bool endpoint_manager_impl::is_sd_endpoint(uint16_t _port, bool _reliable) const {
    return configuration_->is_sd_enabled() && _port == configuration_->get_sd_port()
            && _reliable == (configuration_->get_sd_protocol() == "tcp");
}

void endpoint_manager_impl::suspend() {
    std::vector<std::weak_ptr<boardnet_endpoint>> weak_endpoints;

    {
        std::scoped_lock its_lock{endpoint_mutex_};

        for (const auto& [its_key, its_endpoint] : server_endpoints_) {
            const auto& [its_port, its_reliable] = its_key;
            // the SD endpoint is suspended by the service discovery
            if (is_sd_endpoint(its_port, its_reliable)) {
                continue;
            }
            weak_endpoints.push_back(its_endpoint);
        }
    }

    for (const auto& its_weak : weak_endpoints) {
        if (auto its_endpoint = its_weak.lock()) {
            its_endpoint->stop(false);
        }
    }

    // released endpoints that are still draining must not send into the suspend
    close_draining_client_endpoints();
}

void endpoint_manager_impl::close_draining_client_endpoints() {
    std::vector<std::shared_ptr<boardnet_endpoint>> its_draining;
    {
        std::scoped_lock its_lock{endpoint_mutex_};
        its_draining.assign(draining_client_endpoints_.begin(), draining_client_endpoints_.end());
    }
    for (const auto& its_endpoint : its_draining) {
        its_endpoint->stop(true);
    }
}

void endpoint_manager_impl::resume() {
    std::vector<client_endpoint_key_t> clients;
    std::vector<server_endpoint_key_t> servers;

    {
        std::scoped_lock its_lock(endpoint_mutex_);

        // restart client endpoints

        for (const auto& [its_key, its_endpoint] : client_endpoints_) {
            clients.push_back(its_key);
        }

        // restart server endpoints

        for (const auto& [its_key, its_endpoint] : server_endpoints_) {
            // the SD endpoint is resumed by the service discovery when it is started
            const auto& [its_port, its_reliable] = its_key;
            if (is_sd_endpoint(its_port, its_reliable)) {
                continue;
            }
            servers.push_back(its_key);
        }
    }

    for (const auto& its_key : clients) {
        std::shared_ptr<boardnet_endpoint> its_endpoint;

        {
            std::scoped_lock its_lock(endpoint_mutex_);

            const auto found_endpoint = client_endpoints_.find(its_key);
            if (found_endpoint == client_endpoints_.end()) {
                continue;
            }

            its_endpoint = found_endpoint->second;
        }

        // From here, there is the risk that this endpoint will be removed from
        // the client list because we don't have the lock on endpoint_mutex_.
        // The consequence is that the old client is restarted and will occupy
        // the endpoint used by another client.

        its_endpoint->restart();
    }

    for (const auto& its_key : servers) {
        std::shared_ptr<boardnet_endpoint> its_endpoint;

        {
            std::scoped_lock its_lock(endpoint_mutex_);

            const auto found_endpoint = server_endpoints_.find(its_key);
            if (found_endpoint == server_endpoints_.end()) {
                continue;
            }

            its_endpoint = found_endpoint->second;
        }

        // Restart the server and then check that it is
        // still in the active list of servers.

        its_endpoint->restart();

        std::shared_ptr<boardnet_endpoint> its_check_endpoint;

        {
            std::scoped_lock its_lock(endpoint_mutex_);

            if (const auto found_endpoint = server_endpoints_.find(its_key); found_endpoint != server_endpoints_.end()) {
                its_check_endpoint = found_endpoint->second;
            }
        }

        if (its_check_endpoint != its_endpoint) {
            VSOMEIP_ERROR_P << "server has been removed from active list, stop it";
            its_endpoint->stop(true);
        }
    }
}

} // namespace vsomeip_v3

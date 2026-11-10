// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <chrono>
#include <functional>
#include <forward_list>
#include <set>
#include <sstream>
#include <string_view>

#include <boost/system/error_code.hpp>

#include <vsomeip/constants.hpp>
#include <vsomeip/payload.hpp>
#include <vsomeip/primitive_types.hpp>
#include <vsomeip/runtime.hpp>
#include <vsomeip/structured_types.hpp>

#include "logger_ext.hpp"
#include "../include/local_service_table.hpp"
#include "../include/routing_manager_stub.hpp"
#include "../include/routing_manager_stub_host.hpp"
#include "../../configuration/include/configuration.hpp"
#include "../../endpoints/include/boardnet_endpoint.hpp"
#include "../../endpoints/include/local_endpoint.hpp"
#include "../../endpoints/include/local_server.hpp"
#include "../../protocol/include/logging.hpp"
#include "../../protocol/include/deserialize.hpp"
#include "../../protocol/include/command_types.hpp"
#include "../../security/include/policy_manager_impl.hpp"
#include "../../security/include/security.hpp"
#include "../../utility/include/bithelper.hpp"
#include "../../utility/include/utility.hpp"

namespace vsomeip_v3 {

#define VSOMEIP_LOG_PREFIX "rms"

routing_manager_stub::routing_manager_stub(routing_manager_stub_host* _host, const std::shared_ptr<configuration>& _configuration,
                                           const std::string& _env) :
    host_(_host), io_(_host->get_io()), env_(_env), configuration_(_configuration), is_socket_activated_(false),
    routing_mode_(configuration_->is_local_routing()           ? routing_mode_e::UDS_ONLY
                          : configuration_->is_uds_preferred() ? routing_mode_e::UDS_AND_TCP
                                                               : routing_mode_e::TCP_ONLY),
    routing_endpoint_manager_(_host->get_io(), _configuration,
                              [_host](client_t _client, std::shared_ptr<local_endpoint> const& _ep) {
                                  _ep->register_cleanup_handler([_host, _client](bool) { _host->cleanup_client(_client); });
                              }),
    pinged_clients_timer_(io_), pending_security_update_id_(0) { }

routing_manager_stub::~routing_manager_stub() { }

std::string routing_manager_stub::get_client_info(client_t _client) const {
    std::stringstream its_info;
    its_info << "[" << hex4(_client) << ", '" << utility::get_client_name(configuration_, _client) << "'";
    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {
        if (auto const its_sec_client = its_endpoint->get_sec_client(); its_sec_client.port == VSOMEIP_SEC_PORT_UNUSED) {
            its_info << ", uid " << its_sec_client.user;
        } else {
            its_info << ", " << its_endpoint->peer_endpoint();
        }
    }
    its_info << "]";
    return its_info.str();
}

void routing_manager_stub::init() {
    init_routing_endpoint();
}

void routing_manager_stub::start() {

    auto start_root = [this](auto& root) {
        if (root) {
            root->set_id(VSOMEIP_ROUTING_CLIENT);
            root->start([weak_self = weak_from_this(), token = lc_token_.load()](auto ep) {
                if (auto const self = weak_self.lock(); self) {
                    if (self->lc_token_ == token) {
                        self->add_local_routing_endpoint(ep);
                    } else {
                        ep->stop(true);
                    }
                }
            });
        }
    };

    // Re-initialize only the roots required for the current mode (e.g. after stop/restart).
    if ((routing_mode_ != routing_mode_e::TCP_ONLY && !uds_root_) || (routing_mode_ != routing_mode_e::UDS_ONLY && !tcp_root_)) {
        init_routing_endpoint();
    }

    start_root(uds_root_);
    start_root(tcp_root_);
}

async::hook routing_manager_stub::stop() {
    auto stop_local_server = [](auto& local_server) {
        if (local_server) {
            local_server->stop();
            local_server = nullptr;
        }
    };
    ++lc_token_;
    // Stop routing roots
    if (!is_socket_activated_) {
        stop_local_server(uds_root_);
        stop_local_server(tcp_root_);
    }

    auto when_flushed = flush_routing_endpoints();
    // When the flush does not finish within 500ms, request the cleanup of the routing endpoints
    return when_flushed.when_not_within(std::chrono::milliseconds(500), [weak_self = weak_from_this()] {
        VSOMEIP_WARNING << "rms::stop: Routing endpoints were not flushed within time. Requesting their cleanup";
        if (auto self = weak_self.lock(); self) {
            std::scoped_lock const lock{self->routing_endpoint_mtx_};
            self->routing_endpoint_manager_.request_cleanup_of_all();
        }
    });
}

connection_control_response_e routing_manager_stub::change_connection_control(connection_control_request_e _control,
                                                                              const boost::asio::ip::address& _guest_address) {

    // Only tcp matters here, as makes no sense to block UDS connections
    // therefore, uds_root does not need to be handled here
    if (_control == connection_control_request_e::CCR_ACCEPT) {
        if (tcp_root_) {
            tcp_root_->allow_from(_guest_address);
        } else {
            VSOMEIP_ERROR_P << "change_connection_control(ACCEPT) called for " << _guest_address.to_string()
                            << " but tcp_root_ is not available";
        }
        return connection_control_response_e::CCR_OK;
    }

    // BLOCK case
    if (tcp_root_) {
        tcp_root_->block_from(_guest_address);
    } else {
        VSOMEIP_ERROR_P << "change_connection_control(BLOCK) called for " << _guest_address.to_string()
                        << " but tcp_root_ is not available";
    }

    // Due to the single lock in the local_server it is guaranteed that after
    // returning from the next line, no endpoint is in a transient state into
    // the routing endpoint manager
    {
        std::scoped_lock const its_endpoint_lock{routing_endpoint_mtx_};
        routing_endpoint_manager_.drop_from(_guest_address);
    }
    return connection_control_response_e::CCR_OK;
}

bool routing_manager_stub::check_local_offer_conflict(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                                      minor_version_t _minor) {
    std::scoped_lock its_lock{offerings_mutex_};
    if (auto const prior_entry = offered_services_.find_entry(_service, _instance, _major); prior_entry) {
        auto const& [its_service, its_instance, its_stored_major, its_stored_minor, its_stored_client] = *prior_entry;

        if (its_stored_client == VSOMEIP_ROUTING_CLIENT) {
            // Remote offer: rmi::offer_service() rejects it with "already offered remotely by <ip:port>".
            return true;
        }

        if (its_stored_minor == _minor && its_stored_client == _client) {
            VSOMEIP_ERROR_P << "Application " << get_client_info(_client) << " is offering: [" << hex4(_service) << "." << hex4(_instance)
                            << "." << static_cast<uint32_t>(_major) << "." << _minor << "] offered previously by itself.";
            return false;
        } else if (its_stored_minor == _minor && its_stored_client != _client) {
            // check if previous offering application is still alive
            bool already_pinged(false);
            {
                if (auto found_pending = pending_offers_.find({_service, _instance, _major}); found_pending != pending_offers_.end()) {
                    if (std::get<1>(found_pending->second) == _client) {
                        already_pinged = true;
                    } else {
                        VSOMEIP_ERROR_P << "Rejecting service registration. Application " << get_client_info(_client)
                                        << " is trying to offer [" << hex4(_service) << "." << hex4(_instance) << "."
                                        << static_cast<uint32_t>(_major) << "." << _minor << "] current pending offer by application "
                                        << get_client_info(its_stored_client) << ": [" << hex4(_service) << "." << hex4(_instance) << "."
                                        << static_cast<uint32_t>(its_stored_major) << "." << its_stored_minor << "]";
                        return false;
                    }
                }
            }
            if (!already_pinged) {
                // find out endpoint of previously offering application
                if (auto its_old_endpoint = find_local_routing_endpoint(its_stored_client); its_old_endpoint) {
                    if (send_ping(its_stored_client, its_lock)) {
                        pending_offers_[{_service, _instance, _major}] = std::make_tuple(_minor, _client, its_stored_client);
                        VSOMEIP_WARNING << "OFFER(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << ":"
                                        << int(_major) << "." << _minor
                                        << "] is now pending. Waiting for pong from application: " << hex4(its_stored_client);
                        return false;
                    }
                }
            } else {
                VSOMEIP_INFO_P << "(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << ":" << int(_major) << "."
                               << _minor << "] client already pinged!";
                return false;
            }
        } else {
            VSOMEIP_ERROR_P << "Rejecting service registration. Application " << get_client_info(_client) << " is trying to offer ["
                            << hex4(_service) << "." << hex4(_instance) << "." << static_cast<uint32_t>(_major) << "." << _minor
                            << "] offered previously by application " << get_client_info(its_stored_client) << ": [" << hex4(_service)
                            << "." << hex4(_instance) << "." << static_cast<uint32_t>(its_stored_major) << "." << its_stored_minor << "]";
            return false;
        }
    }
    return true;
}

client_t routing_manager_stub::find_local_provider(service_t _service, instance_t _instance, major_version_t _major,
                                                   [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock) const {
    return offered_services_.find_client(_service, _instance, _major);
}

client_t routing_manager_stub::find_local_provider(service_t _service, instance_t _instance, major_version_t _major) const {
    std::scoped_lock const guard{offerings_mutex_};
    return find_local_provider(_service, _instance, _major, guard);
}

bool routing_manager_stub::is_locally_available(service_t _service, instance_t _instance, major_version_t _major) const {
    std::scoped_lock const guard{offerings_mutex_};
    return find_local_provider(_service, _instance, _major, guard) != VSOMEIP_ROUTING_CLIENT;
}

bool routing_manager_stub::handle_service_rerequest(client_t _client, service_t _service, instance_t _instance, major_version_t _major) {

    bool already_pinged = false;
    client_t offering_client{VSOMEIP_CLIENT_UNSET};

    {
        std::scoped_lock its_lock{offerings_mutex_};
        offering_client = find_local_provider(_service, _instance, _major, its_lock);

        // Service is not being offered locally -> process the request anyway
        if (offering_client == VSOMEIP_ROUTING_CLIENT) {
            return true;
        }

        auto its_key = versioned_service_instance_t{_service, _instance, _major};
        if (auto found_pending = pending_requests_.find(its_key); found_pending != pending_requests_.end()) {
            auto& [pending_offering_client, requesting_clients] = found_pending->second;

            if (pending_offering_client == offering_client) {
                already_pinged = true;
                requesting_clients.insert(_client);
            } else {
                VSOMEIP_WARNING_P << "Offering client mismatch, currently offering client 0x" << hex4(offering_client)
                                  << " previously pinged client 0x" << hex4(pending_offering_client);
            }
        }

        if (!already_pinged) {
            // find out endpoint of previously offering application
            auto its_old_endpoint = find_local_routing_endpoint(offering_client);
            if (its_old_endpoint) {
                if (send_ping(offering_client, its_lock)) {
                    // Add to pending requests
                    pending_requests_[its_key] = std::pair(offering_client, std::set<client_t>{_client});
                    VSOMEIP_WARNING << "REQUEST(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << "."
                                    << static_cast<int>(_major) << "] pending.";
                    return false;
                }
            }
        } else {
            VSOMEIP_INFO_P << "Offering client: " << hex4(offering_client) << " already pinged for service: [" << hex4(_service) << "."
                           << hex4(_instance) << "]";
            return false;
        }
    }

    return true;
}

void routing_manager_stub::remove_pending_requests(pending_request_removal_type_e _removal_type, client_t _client, service_t _service,
                                                   instance_t _instance) {
    std::scoped_lock its_lock{offerings_mutex_};
    remove_pending_requests_unlocked(_removal_type, _client, _service, _instance);
}

void routing_manager_stub::remove_pending_requests_unlocked(pending_request_removal_type_e _removal_type, client_t _client,
                                                            service_t _service, instance_t _instance) {
    // TODO major version - single app offering (if app stops offering v2, but not v1 it would be wrongfully removed here)
    bool _remove_offering =
            (_removal_type == pending_request_removal_type_e::OFFERING_ONLY || _removal_type == pending_request_removal_type_e::BOTH);
    bool _remove_requesting =
            (_removal_type == pending_request_removal_type_e::REQUESTING_ONLY || _removal_type == pending_request_removal_type_e::BOTH);

    for (auto iter = pending_requests_.begin(); iter != pending_requests_.end();) {
        const auto& its_key = iter->first;
        auto its_service = its_key.service;
        auto its_instance = its_key.instance;

        // Skip if we're filtering by service and this isn't the one
        if (_service != ANY_SERVICE && its_service != _service) {
            ++iter;
            continue;
        }

        // Skip if we're filtering by instance and this isn't the one
        if (_instance != ANY_INSTANCE && its_instance != _instance) {
            ++iter;
            continue;
        }

        auto& [offering_client, requesting_clients] = iter->second;

        bool should_erase = false;

        // Check if the client is the offering client and we should remove it
        if (_remove_offering && offering_client == _client) {
            // Remove the entire entry since the offering client is gone
            should_erase = true;
        } else if (_remove_requesting && requesting_clients.erase(_client)) {
            // If no more requesting clients, remove the entry
            if (requesting_clients.empty()) {
                should_erase = true;
            }
        }

        if (should_erase) {
            iter = pending_requests_.erase(iter);
        } else {
            ++iter;
        }
    }
}

void routing_manager_stub::on_message(const byte_t* _data, length_t _size, const local_client_data& _peer_data) {
    protocol::command_header its_header{};
    uint32_t parsed_hdr_bytes = 0;
    if (parsed_hdr_bytes = protocol::deserialize(its_header, _data, _size); !parsed_hdr_bytes) {
        VSOMEIP_ERROR_P << "Deserialization of command header failed, memory: " << utility::dump(_data, _size);
        return;
    }

    client_t its_client = its_header.client_;
    protocol::id_e its_id = its_header.id_;

    if (_peer_data.id_ != its_client) {
        VSOMEIP_ERROR << "vSomeIP Security: routing_manager_stub::on_message: " << "Routing Manager received a message from client "
                      << hex4(its_client) << " with command " << its_id << " which doesn't match the bound client " << hex4(_peer_data.id_)
                      << " ~> skip message!";
        return;
    }

    switch (its_id) {

    case protocol::id_e::PING_ID: {
        on_ping(its_client);
        VSOMEIP_INFO << "PING(" << hex4(its_client) << ")";
        break;
    }

    case protocol::id_e::PONG_ID: {
        on_pong(its_client);
        VSOMEIP_INFO << "PONG(" << hex4(its_client) << ")";
        break;
    }

    case protocol::id_e::OFFER_SERVICE_ID:
    case protocol::id_e::STOP_OFFER_SERVICE_ID: {
        if (protocol::service_data its_service_data;
            protocol::deserialize(its_service_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            auto its_service = its_service_data.key_.service;
            auto its_instance = its_service_data.key_.instance;
            auto its_major = its_service_data.key_.major;
            auto its_minor = its_service_data.minor_version_;

            if (its_id == protocol::id_e::OFFER_SERVICE_ID) {
                if (VSOMEIP_SEC_OK == get_security()->is_client_allowed_to_offer(&_peer_data.sec_client_, its_service, its_instance)) {
                    host_->offer_service(its_client, its_service, its_instance, its_major, its_minor);
                } else {
                    VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_client)
                                  << " : routing_manager_stub::on_message: isn't allowed to offer the following service / instance "
                                  << hex4(its_service) << " / " << hex4(its_instance) << " ~ > Skip offer !";
                }
            } else {
                host_->stop_offer_service(its_client, its_service, its_instance, its_major, its_minor);
            }
        } else {
            VSOMEIP_ERROR_P << "Deserializing offer/stop offer service command failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::SUBSCRIBE_ID: {
        if (protocol::subscribe_with_filter_data its_data;
            protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            auto its_service = its_data.data_.service_key_.service;
            auto its_instance = its_data.data_.service_key_.instance;
            auto its_eventgroup = its_data.data_.eventgroup_;
            auto its_major = its_data.data_.service_key_.major;
            auto its_notifier = its_data.data_.event_;
            auto its_filter = its_data.filter_;

            if (its_notifier == ANY_EVENT) {
                if (host_->is_subscribe_to_any_event_allowed(&_peer_data.sec_client_, its_client, its_service, its_instance, its_major,
                                                             its_eventgroup)) {
                    host_->on_outbound_subscribe(its_client, &_peer_data.sec_client_, its_service, its_instance, its_eventgroup, its_major,
                                                 its_notifier, its_filter);
                } else {
                    VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_client)
                                  << " :  routing_manager_stub::on_message: " << " subscribes to service/instance/event "
                                  << hex4(its_service) << "/" << hex4(its_instance)
                                  << "/ANY_EVENT which violates the security policy ~> Skip subscribe!";
                }
            } else {
                if (VSOMEIP_SEC_OK
                    == get_security()->is_client_allowed_to_access_member(&_peer_data.sec_client_, its_service, its_instance,
                                                                          its_notifier)) {
                    host_->on_outbound_subscribe(its_client, &_peer_data.sec_client_, its_service, its_instance, its_eventgroup, its_major,
                                                 its_notifier, its_filter);
                } else {
                    VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_client)
                                  << " :  routing_manager_stub::on_message: " << " subscribes to service/instance/event "
                                  << hex4(its_service) << "/" << hex4(its_instance) << "/" << hex4(its_notifier)
                                  << " which violates the security policy ~> Skip subscribe!";
                }
            }
        } else {
            VSOMEIP_ERROR_P << "Deserializing subscribe failed: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::UNSUBSCRIBE_ID: {
        if (protocol::subscribe_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            host_->on_outbound_unsubscribe(its_client, its_data.service_key_.service, its_data.service_key_.instance,
                                           its_data.service_key_.major, its_data.eventgroup_, its_data.event_);
        } else {
            VSOMEIP_ERROR_P << "Deserializing unsubscribe failed: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::SUBSCRIBE_ACK_ID: {
        if (protocol::subscribe_answer_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            host_->on_ack_inbound_subscribe(its_data.subscriber_, its_data.service_key_.service, its_data.service_key_.instance,
                                            its_data.service_key_.major, its_data.eventgroup_, its_data.pending_id_);

            VSOMEIP_INFO << "SUBSCRIBE ACK(" << hex4(its_client) << "): [" << its_data.service_key_ << "." << hex4(its_data.eventgroup_)
                         << "." << hex4(its_data.event_) << "] id=" << hex4(its_data.pending_id_);
        } else {
            VSOMEIP_ERROR_P << "Deserializing subscribe ack failed: " << utility::dump(_data, _size);
        }

        break;
    }

    case protocol::id_e::SUBSCRIBE_NACK_ID: {
        if (protocol::subscribe_answer_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            host_->on_nack_inbound_subscribe(its_data.subscriber_, its_data.service_key_.service, its_data.service_key_.instance,
                                             its_data.service_key_.major, its_data.eventgroup_, false, its_data.pending_id_);

            VSOMEIP_INFO << "SUBSCRIBE NACK(" << hex4(its_client) << "): [" << its_data.service_key_ << "." << hex4(its_data.eventgroup_)
                         << "." << hex4(its_data.event_) << "] id=" << hex4(its_data.pending_id_);
        } else {
            VSOMEIP_ERROR_P << "Deserializing subscribe nack failed :" << utility::dump(_data, _size);
        }

        break;
    }

    case protocol::id_e::UNSUBSCRIBE_ACK_ID: {
        if (protocol::unsubscribe_ack_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            auto its_service = its_data.service_key_.service;
            auto its_instance = its_data.service_key_.instance;
            auto its_major = its_data.service_key_.major;
            auto its_eventgroup = its_data.eventgroup_;
            auto its_subscription_id = its_data.pending_id_;

            host_->on_ack_inbound_unsubscribe(its_client, its_service, its_instance, its_major, its_eventgroup, its_subscription_id);

            VSOMEIP_INFO << "UNSUBSCRIBE ACK(" << hex4(its_client) << "): [" << its_data.service_key_ << "." << hex4(its_eventgroup)
                         << "] id=" << hex4(its_subscription_id);
        } else {
            VSOMEIP_ERROR_P << "Deserializing unsubscribe ack failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::SEND_ID: {
        protocol::ipc_message_header its_ipc{};
        if (auto const ipc_bytes = protocol::deserialize(its_ipc, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            auto const* its_message_data = _data + parsed_hdr_bytes + ipc_bytes;
            auto const its_message_size = _size - parsed_hdr_bytes - ipc_bytes;

            if (its_message_size > VSOMEIP_MESSAGE_TYPE_POS) {

                auto its_service = bithelper::read_uint16_be(&its_message_data[VSOMEIP_SERVICE_POS_MIN]);
                auto its_method = bithelper::read_uint16_be(&its_message_data[VSOMEIP_METHOD_POS_MIN]);
                auto its_sender = bithelper::read_uint16_be(&its_message_data[VSOMEIP_CLIENT_POS_MIN]);
                auto its_session = bithelper::read_uint16_be(&its_message_data[VSOMEIP_SESSION_POS_MIN]);

                auto its_instance = its_ipc.instance_;
                bool is_reliable = its_ipc.reliable_;
                uint8_t its_check_status = its_ipc.status_;

                // Allow response messages from local proxies as answer to remote requests
                // but check requests sent by local proxies to remote against policy.
                if (utility::is_request(its_message_data[VSOMEIP_MESSAGE_TYPE_POS])) {
                    if (VSOMEIP_SEC_OK
                        != get_security()->is_client_allowed_to_access_member(&_peer_data.sec_client_, its_service, its_instance,
                                                                              its_method)) {
                        VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_sender)
                                      << " : routing_manager_stub::on_message: isn't allowed to send a request to service/instance/method "
                                      << hex4(its_service) << "/" << hex4(its_instance) << "/" << hex4(its_method) << " ~> Skip message!";
                        return;
                    }
                    if (its_session != 0) {
                        // Update the latest session id used by the client.
                        sessions_.update(its_sender, its_session);
                    }
                }
                uint32_t its_contained_size = bithelper::read_uint32_be(&its_message_data[VSOMEIP_LENGTH_POS_MIN]);
                if (its_message_size != its_contained_size + VSOMEIP_SOMEIP_HEADER_SIZE) {
                    VSOMEIP_WARNING_P << "Received a SEND command containing message with invalid size -> skip!";
                    break;
                }
                host_->on_message(its_service, its_instance, its_message_data[VSOMEIP_INTERFACE_VERSION_POS], its_message_data,
                                  length_t(its_message_size), is_reliable, _peer_data.id_, &_peer_data.sec_client_, its_check_status,
                                  false);
            }
        } else {
            VSOMEIP_ERROR_P << "SEND_ID deserialization failed: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::NOTIFY_ID:
    case protocol::id_e::NOTIFY_ONE_ID: {
        protocol::ipc_message_header its_ipc{};
        if (auto const ipc_bytes = protocol::deserialize(its_ipc, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            auto const* its_message_data = _data + parsed_hdr_bytes + ipc_bytes;
            auto const its_message_size = _size - parsed_hdr_bytes - ipc_bytes;

            if (its_message_size > VSOMEIP_MESSAGE_TYPE_POS) {

                auto its_target = its_ipc.target_;
                auto its_service = bithelper::read_uint16_be(&its_message_data[VSOMEIP_SERVICE_POS_MIN]);
                auto its_instance = its_ipc.instance_;

                uint32_t its_contained_size = bithelper::read_uint32_be(&its_message_data[VSOMEIP_LENGTH_POS_MIN]);

                if (its_message_size != its_contained_size + VSOMEIP_SOMEIP_HEADER_SIZE) {
                    VSOMEIP_WARNING_P << "Received a NOTIFY command containing message with invalid size -> skip!";
                    break;
                }

                host_->on_notification(its_target, its_service, its_instance, its_message_data[VSOMEIP_INTERFACE_VERSION_POS],
                                       its_message_data, length_t(its_message_size), its_id == protocol::id_e::NOTIFY_ONE_ID);
                break;
            }
        } else {
            VSOMEIP_ERROR_P << "NOTIFY deserialization failed: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::REQUEST_SERVICE_ID: {
        if (std::vector<protocol::service_data> its_services;
            protocol::deserialize(its_services, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            std::set<protocol::service> its_allowed_requests;
            for (const auto& r : its_services) {
                if (VSOMEIP_SEC_OK
                    == get_security()->is_client_allowed_to_request(&_peer_data.sec_client_, r.key_.service, r.key_.instance)) {
                    if (host_->has_client_requested(its_client, r.key_.service, r.key_.instance)) {
                        VSOMEIP_WARNING_P << " Client 0x" << hex4(its_client) << " has already requested service [" << r.key_ << "]";
                        if (!handle_service_rerequest(its_client, r.key_.service, r.key_.instance, r.key_.major)) {
                            continue;
                        }
                    }
                    host_->request_service(its_client, r.key_.service, r.key_.instance, r.key_.major, r.minor_version_);
                    its_allowed_requests.insert(protocol::service(r.key_.service, r.key_.instance, r.key_.major, r.minor_version_));
                } else {
                    VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(VSOMEIP_ROUTING_CLIENT) << " received a request from client 0x"
                                  << hex4(its_client) << " to service/instance " << hex4(r.key_.service) << "/" << hex4(r.key_.instance)
                                  << " ~> skip message!";
                }
            }
            handle_requests(its_client, its_allowed_requests);
        } else {
            VSOMEIP_ERROR_P << "Request service deserialization failed, memory: " << utility::dump(_data, _size);
        }

        break;
    }

    case protocol::id_e::RELEASE_SERVICE_ID: {
        if (protocol::service_key service; protocol::deserialize(service, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            host_->release_service(its_client, service);
        } else {
            VSOMEIP_ERROR_P << "Release service deserialization failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::REGISTER_EVENT_ID: {
        if (std::vector<protocol::register_event_data> its_registrations;
            protocol::deserialize(its_registrations, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            for (auto const& reg : its_registrations) {
                auto its_service = reg.service_key_.service;
                auto its_instance = reg.service_key_.instance;

                if (reg.is_provided_ && !configuration_->is_offered_remote(reg.service_key_)) {
                    continue;
                }

                host_->register_shadow_event(its_client, its_service, its_instance, reg.service_key_.major, reg.event_,
                                             std::set<eventgroup_t>{reg.eventgroups_.begin(), reg.eventgroups_.end()}, reg.event_type_,
                                             reg.reliability_, reg.is_provided_, reg.is_cyclic_);

                VSOMEIP_INFO << "REGISTER EVENT(" << hex4(its_client) << "): [" << event_key{reg.service_key_, reg.event_}
                             << ":eventtype=" << static_cast<int>(reg.event_type_) << ":is_provided=" << std::boolalpha << reg.is_provided_
                             << ":reliable=" << static_cast<int>(reg.reliability_) << ":eventgroups={" << hex4_list(reg.eventgroups_)
                             << "}]";
            }

        } else {
            VSOMEIP_ERROR_P << "Register event deserialization failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::UNREGISTER_EVENT_ID: {
        if (protocol::unregister_event_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            host_->unregister_shadow_event(its_client, its_data.service_key_.service, its_data.service_key_.instance,
                                           its_data.service_key_.major, its_data.event_, its_data.is_provided_);

            VSOMEIP_INFO << "UNREGISTER EVENT(" << hex4(its_client) << "): [" << event_key{its_data.service_key_, its_data.event_}
                         << ":is_provider=" << std::boolalpha << its_data.is_provided_ << "]";
        } else {
            VSOMEIP_ERROR_P << "Unregister event deserialization failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::OFFERED_SERVICES_REQUEST_ID: {
        if (offer_type_e its_offer_type; protocol::deserialize(its_offer_type, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            on_offered_service_request(its_client, its_offer_type);
        } else {
            VSOMEIP_ERROR_P << "Deserialization of offered services request command failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::UPDATE_SECURITY_POLICY_RESPONSE_ID: {
        if (uint32_t its_update_id; protocol::deserialize(its_update_id, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            on_security_update_response(its_update_id, its_client);
        } else {
            VSOMEIP_ERROR_P << "Update security policy deserialization failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }

    case protocol::id_e::REMOVE_SECURITY_POLICY_RESPONSE_ID: {
        if (uint32_t its_update_id; protocol::deserialize(its_update_id, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            on_security_update_response(its_update_id, its_client);
        } else {
            VSOMEIP_ERROR_P << "Remove security policy deserialization failed, memory: " << utility::dump(_data, _size);
        }
        break;
    }
    default:
        VSOMEIP_ERROR_P << "Received an unhandled command (" << static_cast<int>(its_id) << ")";
    }
}

void routing_manager_stub::lazy_load(const std::string& _client_host) {
#if defined(__linux__)
    std::scoped_lock lock{lazy_load_mtx_};
    if (configuration_->is_security_enabled() && !configuration_->is_security_external()) {
        auto& pm = *get_policy_manager();
        configuration_->lazy_load_security(_client_host, pm);
        configuration_->lazy_load_security(env_, pm); // necessary for lazy loading from inside android container
    }
#else
    (void)_client_host;
#endif
}

std::shared_ptr<policy_manager_impl> routing_manager_stub::get_policy_manager() const {
    return host_->get_policy_manager();
}

std::shared_ptr<security> routing_manager_stub::get_security() const {
    return host_->get_security();
}

pending_offers_to_execute_t routing_manager_stub::on_deregister_application(client_t _client) {
    pending_offers_to_execute_t its_pending_offers_to_execute;
    std::vector<local_offering_table::entry> services_to_report;
    {
        std::scoped_lock const guard{offerings_mutex_};
        services_to_report = offered_services_.remove_all_for_client(_client);
        remove_pending_requests_unlocked(pending_request_removal_type_e::BOTH, _client);
        remove_from_pinged_clients(_client, guard);
        its_pending_offers_to_execute = remove_pending_offers_for_client(_client, guard);
    }

    for (const auto& s : services_to_report) {
        host_->on_stop_offer_service_unlocked(_client, s.service, s.instance, s.major, s.minor);
        // The routing manager only tears its own state down there; remove_all_for_client() above already removed these entries
        // from offered_services_, so inform the requesters directly.
        inform_requesters(_client, s.service, s.instance, s.major, s.minor,
                          protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE);
    }
    return its_pending_offers_to_execute;
}

void routing_manager_stub::on_offered_service_request(client_t _client, offer_type_e _offer_type) {

    local_service_table table;

    std::scoped_lock const guard{offerings_mutex_};
    offered_services_.for_each_available(ANY_SERVICE, ANY_INSTANCE, ANY_MAJOR, ANY_MINOR, [&](const local_offering_table::entry& _entry) {
        // skip services which are offered on remote hosts
        if (_entry.client != VSOMEIP_ROUTING_CLIENT) {
            uint16_t its_reliable_port = configuration_->get_reliable_port(_entry.service, _entry.instance, _entry.major);
            uint16_t its_unreliable_port = configuration_->get_unreliable_port(_entry.service, _entry.instance, _entry.major);
            bool has_port = (its_reliable_port != ILLEGAL_PORT || its_unreliable_port != ILLEGAL_PORT);

            if (_offer_type == offer_type_e::OT_ALL || (_offer_type == offer_type_e::OT_LOCAL && !has_port)
                || (_offer_type == offer_type_e::OT_REMOTE && has_port)) {
                table.insert(protocol::service_data{.key_ = {.service = _entry.service, .instance = _entry.instance, .major = _entry.major},
                                                    .minor_version_ = _entry.minor});
            }
        }
        return true;
    });
    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {
        its_endpoint->send(protocol::create_offered_services_response_cmd(_client, table.view()));
    } else {
        VSOMEIP_ERROR_P << "Failed for client " << get_client_info(_client) << ", as no routing connection was given";
    }
}

void routing_manager_stub::on_register_application(client_t _client, const boost::asio::ip::address& _address, port_t _port) {
    std::stringstream its_address;

    if (_port > 0 && _port < ILLEGAL_PORT) {
        its_address << " @ " << _address.to_string() << ":" << _port;
    }

    VSOMEIP_INFO << "Application/Client " << hex4(_client) << " is registering" << its_address.str();

    std::vector<protocol::update_security_policy_view> its_requester_policy_updates;
    // distribute updated security config to new clients
    send_cached_security_policies(_client);

    // Serialized policy buffers backing its_requester_policy_updates: kept alive (and never
    // reallocated, see the reserve() below) until the ack referencing their spans is sent.
    std::vector<std::vector<byte_t>> its_requester_policy_buffers;
    if (configuration_->is_local_routing()) {
        std::set<std::shared_ptr<policy>> its_policies;
        if (auto const its_sec_client = find_sec_client(_client); its_sec_client) {
            if (its_sec_client->port == VSOMEIP_SEC_PORT_UNUSED) {
                get_requester_policies(its_sec_client->user, its_sec_client->group, its_policies);
            }
        }

        its_requester_policy_buffers.reserve(its_policies.size());
        for (auto const& p : its_policies) {
            std::vector<byte_t> its_policy_data;
            if (p->serialize(its_policy_data)) {
                // No need for pending_security_update_add(), policies are bundled into the ASSIGN_CLIENT without requiring separate
                // tracking.
                its_requester_policy_buffers.push_back(std::move(its_policy_data));
                its_requester_policy_updates.push_back({.update_id_ = 0, .policy_ = its_requester_policy_buffers.back()});
            }
        }
    }

    // Get this clients starting session id.
    auto session = sessions_.track(_client);

    // Requester policies are bundled with the ack (instead of being sent beforehand via
    // UPDATE_SECURITY_POLICY_INT_ID) so the client's id is already assigned
    auto its_ack_command =
            protocol::create_assign_client_ack_cmd(VSOMEIP_ROUTING_CLIENT, _client, session, std::move(its_requester_policy_updates));
    if (auto ep = find_local_routing_endpoint(_client); ep) {
        if (!ep->send(its_ack_command)) {
            // send() already logged why (queue full, oversized message, ...). It can drop the ack
            // without the connection itself failing, leaving the client waiting forever with no
            // id and no trigger to retry, so force the connection down here instead.
            ep->request_cleanup(true);
        }
    } else {
        VSOMEIP_ERROR_P << "Failed to send ASSIGN_CLIENT_ACK to client 0x" << hex4(_client) << ", as no routing connection was given";
    }
}

void routing_manager_stub::remove_client_connections(client_t client_id) {
    host_->remove_local(client_id);
}

void routing_manager_stub::init_routing_endpoint() {
    bool is_successful{true};

    auto create_root = [&](auto& _root, transport_protocol_e _protocol) {
        if (_root) {
            return; // already initialised, skip
        }
        if (!routing_endpoint_manager_.create_routing_root(_root, _protocol, is_socket_activated_, shared_from_this(), env_)) {
            is_successful = false;
        }
    };

    if (routing_mode_ != routing_mode_e::TCP_ONLY) {
        create_root(uds_root_, transport_protocol_e::UDS);
    }
    if (routing_mode_ != routing_mode_e::UDS_ONLY) {
        create_root(tcp_root_, transport_protocol_e::TCP);
    }

    if (!is_successful) {
        VSOMEIP_WARNING_P << "Routing root creating (partially) failed. Please check your configuration.";
    }
}
void routing_manager_stub::on_offer_service(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                            minor_version_t _minor) {
    std::scoped_lock const guard{offerings_mutex_};
    on_offer_service_unlocked(_client, _service, _instance, _major, _minor);
}

void routing_manager_stub::on_offer_service_unlocked(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                                     minor_version_t _minor) {

    VSOMEIP_INFO << "ON_OFFER_SERVICE(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << ":"
                 << static_cast<int>(_major) << "." << _minor << "]";

    offered_services_.add(_service, _instance, _major, _minor, _client);
    inform_requesters(_client, _service, _instance, _major, _minor, protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE);
}

bool routing_manager_stub::offer_service_if_established(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                                        minor_version_t _minor, const std::shared_ptr<boardnet_endpoint>& _endpoint) {
    std::scoped_lock const guard{offerings_mutex_};
    if (!_endpoint || !_endpoint->is_established() || contained_in_routing_info_unlocked(_client, _service, _instance, _major, _minor)) {
        return false;
    }

    on_offer_service_unlocked(_client, _service, _instance, _major, _minor);
    return true;
}

namespace {
// Drops the pending offer if _client is its new client, queues it into _offers if _client is its old client.
// Returns true in both cases, so the caller erases it.
bool resolve_pending_offer(versioned_service_instance_t const& _key, std::tuple<minor_version_t, client_t, client_t> const& _pending,
                           client_t _client, std::string_view _reason, pending_offers_to_execute_t& _offers) {
    auto const& [minor, new_client, old_client] = _pending;
    if (new_client == _client) {
        VSOMEIP_WARNING << "OFFER(" << hex4(new_client) << "): [" << _key << "." << minor
                        << "] is not pending anymore as application: " << hex4(new_client) << " " << _reason
                        << ". Dropping it! Still waiting for pong from application: " << hex4(old_client);
        return true;
    }
    if (old_client == _client) {
        VSOMEIP_WARNING << "OFFER(" << hex4(new_client) << "): [" << _key << "." << minor
                        << "] is not pending anymore as application: " << hex4(old_client) << " " << _reason << ". Offering again!";
        _offers.emplace_front(new_client, _key.service, _key.instance, _key.major, minor);
        return true;
    }
    return false;
}
}

pending_offers_to_execute_t routing_manager_stub::on_stop_offer_service(client_t _client, service_t _service, instance_t _instance,
                                                                        major_version_t _major, minor_version_t _minor) {
    std::scoped_lock its_lock{offerings_mutex_};

    VSOMEIP_INFO << "ON_STOP_OFFER_SERVICE(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << ":"
                 << static_cast<int>(_major) << "." << _minor << "]";

    // Resolved under the same lock that removes the offer, so pending_offers_ and offered_services_ never disagree on the provider.
    pending_offers_to_execute_t its_offers;
    if (auto const found_pending = pending_offers_.find({_service, _instance, _major}); found_pending != pending_offers_.end()
        && resolve_pending_offer(found_pending->first, found_pending->second, _client, "stopped offering it", its_offers)) {
        pending_offers_.erase(found_pending);
    }

    // A stop offer of another local client is reported by the routing manager, which does not tear the service down for it.
    if (auto found = offered_services_.find_entry(_service, _instance, _major); found && found->client == _client) {
        auto [stored_service, stored_instance, stored_major, stored_minor, stored_client] = *found;
        if (stored_major != _major || stored_minor != _minor) {
            VSOMEIP_WARNING_P << "Trying to delete service not matching exactly the one offered previously: [" << hex4(_service) << "."
                              << hex4(_instance) << "." << static_cast<uint32_t>(_major) << "." << _minor
                              << "] by application: " << hex4(_client) << ". Stored: [" << hex4(_service) << "." << hex4(_instance) << "."
                              << static_cast<uint32_t>(stored_major) << "." << stored_minor << "]";
        }
        offered_services_.remove(_service, _instance, _major);
        // Report the stored minor: clients only notify availability handlers registered for a minor <= the reported one.
        inform_requesters(_client, _service, _instance, _major, stored_minor,
                          protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE);
    }
    return its_offers;
}

void routing_manager_stub::send_client_credentials(const client_t _target, const std::set<std::pair<uid_t, gid_t>>& _credentials) const {

    if (auto its_endpoint = find_local_routing_endpoint(_target); its_endpoint) {
        its_endpoint->send(protocol::create_update_security_credentials_cmd(_target, _credentials));
    } else {
        VSOMEIP_ERROR_P << "Sending credentials to client " << get_client_info(_target) << " failed";
    }
}

void routing_manager_stub::send_client_routing_info(const client_t _target, protocol::routing_info_entry_data _entry) const {

    std::vector<protocol::routing_info_entry_data> its_entries;
    its_entries.emplace_back(std::move(_entry));
    send_client_routing_info(_target, std::move(its_entries));
}

void routing_manager_stub::send_client_routing_info(const client_t _target,
                                                    std::vector<protocol::routing_info_entry_data>&& _entries) const {

    if (auto its_target_endpoint = find_local_routing_endpoint(_target); its_target_endpoint) {
        its_target_endpoint->send(protocol::create_routing_info_cmd(VSOMEIP_ROUTING_CLIENT, std::move(_entries)));
    } else {
        VSOMEIP_ERROR_P << "Sending routing info to client " << get_client_info(_target) << " failed";
    }
}

bool routing_manager_stub::is_credentials_needed(const std::optional<vsomeip_sec_client_t>& _provider, client_t _requester) const {
    // Only a local (UDS) provider is checked against the credentials when the requester connects to it.
    if (!configuration_->is_security_enabled() || !_provider || _provider->port != VSOMEIP_SEC_PORT_UNUSED) {
        return false;
    }
    auto const its_requester = find_sec_client(_requester);
    return its_requester && !utility::compare(*_provider, *its_requester);
}

void routing_manager_stub::inform_requesters(client_t _hoster, service_t _service, instance_t _instance, major_version_t _major,
                                             minor_version_t _minor, protocol::routing_info_entry_type_e _type) {

    boost::asio::ip::address its_address;
    port_t its_port{0};
    bool has_guest_address{false};
    std::optional<vsomeip_sec_client_t> its_sec_client;
    if (_type == protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE) {
        has_guest_address = get_guest(_hoster, its_address, its_port);
        its_sec_client = find_sec_client(_hoster);
    }

    for (const client_t its_requester : host_->collect_requesters(_service, _instance, _major)) {
        if (its_requester == VSOMEIP_ROUTING_CLIENT) {
            continue;
        }
        protocol::routing_info_entry_data its_entry;
        its_entry.type_ = _type;
        its_entry.client_ = _hoster;
        if (has_guest_address) {
            its_entry.address_ = its_address.to_v4();
            its_entry.port_ = its_port;
        }
        if (its_sec_client) {
            its_entry.uid_ = its_sec_client->user;
            its_entry.gid_ = its_sec_client->group;
        }
        its_entry.services_.push_back({.key_ = {_service, _instance, _major}, .minor_version_ = _minor});
        if (is_credentials_needed(its_sec_client, its_requester)) {
            std::set<std::pair<uid_t, gid_t>> its_credentials{{its_sec_client->user, its_sec_client->group}};
            send_client_credentials(its_requester, its_credentials);
        }
        send_client_routing_info(its_requester, std::move(its_entry));
    }
}

void routing_manager_stub::send_subscribe_ack(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                              eventgroup_t _eventgroup, event_t _event) {

    if (auto its_target = find_local_routing_endpoint(_client); its_target) {
        its_target->send(protocol::create_subscribe_ack_cmd(
                VSOMEIP_ROUTING_CLIENT,
                protocol::subscribe_answer_data{.service_key_ = {.service = _service, .instance = _instance, .major = _major},
                                                .eventgroup_ = _eventgroup,
                                                .subscriber_ = _client,
                                                .event_ = _event,
                                                .pending_id_ = 0x0}));
    }
}

bool routing_manager_stub::contained_in_routing_info(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                                     minor_version_t _minor) const {
    std::scoped_lock const guard{offerings_mutex_};
    return contained_in_routing_info_unlocked(_client, _service, _instance, _major, _minor);
}

bool routing_manager_stub::contained_in_routing_info_unlocked(client_t _client, service_t _service, instance_t _instance,
                                                              major_version_t _major, minor_version_t _minor) const {
    auto found = offered_services_.find_entry(_service, _instance, _major);
    return found && found->client == _client && found->minor == _minor;
}

void routing_manager_stub::on_ping(client_t _client) {

    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {
        its_endpoint->send(protocol::create_pong_cmd(VSOMEIP_ROUTING_CLIENT));
    } else {
        VSOMEIP_WARNING_P << "Couldn't find endpoint for client " << hex4(_client);
    }
}

void routing_manager_stub::on_pong(client_t _client) {
    std::vector<std::pair<versioned_service_instance_t, std::set<client_t>>> requests_to_process;
    {
        std::scoped_lock its_lock{offerings_mutex_};
        remove_from_pinged_clients(_client, its_lock);

        std::erase_if(pending_offers_, [this, _client](const auto& service_iter) {
            auto [minor, new_client, old_client] = service_iter.second;
            if (old_client == _client) {
                // received pong from an application were another application wants
                // to offer its service, delete the other applications offer as
                // the current offering application is still alive
                VSOMEIP_ERROR << "OFFER(client " << get_client_info(new_client) << "): [" << service_iter.first << "." << minor
                              << "] was rejected as application " << get_client_info(_client) << " is still alive";
                return true;
            }
            return false;
        });

        std::erase_if(pending_requests_, [&requests_to_process, _client](auto& pending_request) {
            auto& [its_key, its_value] = pending_request;
            auto& [offering_client, requesting_clients] = its_value;
            if (offering_client != _client) {
                return false;
            }
            // Received pong from an application where another application wants to request its service. Defer request processing until
            // after offerings_mutex_ is released to avoid lock-order inversion with rmi::mutex_ via host_ calls.
            requests_to_process.emplace_back(its_key, std::move(requesting_clients));
            return true;
        });
    }

    for (const auto& [key, requesting_clients] : requests_to_process) {
        auto [service_id, instance_id, major] = key;
        protocol::service its_request(service_id, instance_id, major, ANY_MINOR);
        std::set<protocol::service> requests;
        requests.insert(its_request);

        for (auto client_id : requesting_clients) {
            host_->request_service(client_id, service_id, instance_id, major, ANY_MINOR);
            handle_requests(client_id, requests);
            VSOMEIP_INFO << "REQUEST(" << hex4(client_id) << "): [" << hex4(service_id) << "." << hex4(instance_id) << "."
                         << static_cast<int>(major) << "] processed";
        }
    }
}

bool routing_manager_stub::send_ping(client_t _client, [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock) {

    bool has_sent(false);

    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {

        if (pinged_clients_.count(_client) > 0) {
            // client was already pinged: don't ping again and wait for answer
            // or timeout of previous ping.
            has_sent = true;
        } else {
            pinged_clients_timer_.cancel();
            const std::chrono::steady_clock::time_point now(std::chrono::steady_clock::now());

            std::chrono::milliseconds next_timeout(VSOMEIP_DEFAULT_PING_TIMEOUT);
            for (const auto& tp : pinged_clients_) {
                const std::chrono::milliseconds its_clients_timeout =
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - tp.second);
                if (next_timeout > its_clients_timeout) {
                    next_timeout = its_clients_timeout;
                }
            }

            pinged_clients_[_client] = now;

            pinged_clients_timer_.expires_after(next_timeout);
            pinged_clients_timer_.async_wait(std::bind(&routing_manager_stub::on_ping_timer_expired, this, std::placeholders::_1));

            has_sent = its_endpoint->send(protocol::create_ping_cmd(VSOMEIP_ROUTING_CLIENT));
        }
    }

    return has_sent;
}

void routing_manager_stub::on_ping_timer_expired(boost::system::error_code const& _error) {
    if (_error) {
        return;
    }
    std::forward_list<client_t> timed_out_clients;
    std::chrono::milliseconds next_timeout(VSOMEIP_DEFAULT_PING_TIMEOUT);
    bool pinged_clients_remaining(false);

    {
        // remove timed out clients
        std::scoped_lock its_lock{offerings_mutex_};
        const std::chrono::steady_clock::time_point now(std::chrono::steady_clock::now());

        std::erase_if(pinged_clients_, [&now, this](const auto& _entry) {
            if ((now - _entry.second) >= std::chrono::milliseconds(VSOMEIP_DEFAULT_PING_TIMEOUT)) {
                // Trigger the error under the offerings_mutex_, to ensure that a concurrent clean-up of the client is not racing with this
                // timer.
                if (auto ep = find_local_routing_endpoint(_entry.first); ep) {
                    VSOMEIP_WARNING << VSOMEIP_LOG_PREFIX << "::on_ping_timer_expired: Triggering a client error"
                                    << "for: " << hex4(_entry.first);
                    ep->request_cleanup(true);
                }
                return true;
            }
            return false;
        });
        pinged_clients_remaining = (pinged_clients_.size() > 0);

        if (pinged_clients_remaining) {
            // find out next timeout
            for (const auto& tp : pinged_clients_) {
                const std::chrono::milliseconds its_clients_timeout =
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - tp.second);
                if (next_timeout > its_clients_timeout) {
                    next_timeout = its_clients_timeout;
                }
            }
        }
        if (pinged_clients_remaining) {
            pinged_clients_timer_.expires_after(next_timeout);
            pinged_clients_timer_.async_wait(std::bind(&routing_manager_stub::on_ping_timer_expired, this, std::placeholders::_1));
        }
    }
}

void routing_manager_stub::remove_from_pinged_clients(client_t _client,
                                                      [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock) {
    if (!pinged_clients_.size()) {
        return;
    }
    pinged_clients_timer_.cancel();
    pinged_clients_.erase(_client);

    if (!pinged_clients_.size()) {
        return;
    }
    const std::chrono::steady_clock::time_point now(std::chrono::steady_clock::now());
    std::chrono::milliseconds next_timeout(VSOMEIP_DEFAULT_PING_TIMEOUT);
    // find out next timeout
    for (const auto& tp : pinged_clients_) {
        const std::chrono::milliseconds its_clients_timeout = std::chrono::duration_cast<std::chrono::milliseconds>(now - tp.second);
        if (next_timeout > its_clients_timeout) {
            next_timeout = its_clients_timeout;
        }
    }
    pinged_clients_timer_.expires_after(next_timeout);
    pinged_clients_timer_.async_wait(std::bind(&routing_manager_stub::on_ping_timer_expired, this, std::placeholders::_1));
}

pending_offers_to_execute_t
routing_manager_stub::remove_pending_offers_for_client(client_t _client,
                                                       [[maybe_unused]] std::scoped_lock<std::mutex> const& _offerings_lock) {
    pending_offers_to_execute_t its_offers;
    if (pending_offers_.size() == 0) {
        return {};
    }

    std::erase_if(pending_offers_, [&its_offers, _client](auto const& pending_offer) {
        auto const& [key, offer_info] = pending_offer;
        return resolve_pending_offer(key, offer_info, _client, "is dead", its_offers);
    });

    return its_offers;
}

pending_offers_to_execute_t routing_manager_stub::deregister_client(client_t _client) {
    VSOMEIP_INFO << "Application/Client " << hex4(_client) << " is deregistering";

    auto its_pending_offers_to_execute = on_deregister_application(_client);

    // Following must not be called with offerings_mutex_ held to avoid lock-order inversion with rmi::mutex_ via host_ calls.
    remove_client_connections(_client);

    utility::release_client_id(configuration_->get_network(), _client);
    return its_pending_offers_to_execute;
}

void routing_manager_stub::handle_requests(const client_t _client, const std::set<protocol::service>& _requests) const {

    if (_requests.empty()) {
        return;
    }

    std::vector<protocol::routing_info_entry_data> its_entries;
    std::set<std::pair<uid_t, gid_t>> its_credentials;
    // Credentials and routing info are built from the same offered_services_ snapshot and sent within the same
    // critical section, so they always describe the same providers.
    std::scoped_lock const guard{offerings_mutex_};

    for (auto const& request : _requests) {
        if (_client == VSOMEIP_ROUTING_CLIENT) {
            continue;
        }
        // Matches every offering of request.service_ against its (possibly wildcarded) instance/major --
        // e.g. an ANY_MAJOR request reports every major currently offered for that (service, instance),
        // since there may be more than one. offered_services_ already holds the current owner (local
        // or remote, via the VSOMEIP_ROUTING_CLIENT sentinel) of every (service, instance, major), so no
        // separate candidate-client lookup is needed.
        offered_services_.for_each_available(
                request.service_, ANY_INSTANCE, ANY_MAJOR, ANY_MINOR, [&](const local_offering_table::entry& e) {
                    if ((request.instance_ != ANY_INSTANCE && e.instance != request.instance_)
                        || (request.major_ != ANY_MAJOR && e.major != request.major_)) {
                        return true;
                    }
                    boost::asio::ip::address its_address;
                    port_t its_port{0};
                    bool const has_guest_address = get_guest(e.client, its_address, its_port);
                    auto const its_sec_client = find_sec_client(e.client);
                    protocol::routing_info_entry_data its_entry;
                    its_entry.type_ = protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE;
                    its_entry.client_ = e.client;
                    if (has_guest_address) {
                        its_entry.address_ = its_address.to_v4();
                        its_entry.port_ = its_port;
                    }
                    if (its_sec_client) {
                        its_entry.uid_ = its_sec_client->user;
                        its_entry.gid_ = its_sec_client->group;
                    }
                    if (is_credentials_needed(its_sec_client, _client)) {
                        its_credentials.emplace(its_sec_client->user, its_sec_client->group);
                    }
                    its_entry.services_.push_back({.key_ = {request.service_, e.instance, e.major}, .minor_version_ = e.minor});
                    its_entries.emplace_back(std::move(its_entry));
                    return true;
                });
    }

    if (!its_credentials.empty()) {
        send_client_credentials(_client, its_credentials);
    }
    if (!its_entries.empty()) {
        send_client_routing_info(_client, std::move(its_entries));
    }
}

bool routing_manager_stub::is_policy_cached(uid_t _uid) const {
    {
        std::scoped_lock its_lock{updated_security_policies_mutex_};
        if (updated_security_policies_.count(_uid) > 0) {
            VSOMEIP_INFO_P << "Policy for UID: " << _uid << " was already updated before!";
            return true;
        } else {
            return false;
        }
    }
}

void routing_manager_stub::policy_cache_add(uid_t _uid, const std::shared_ptr<payload>& _payload) {
    // cache security policy payload for later distribution to new registering clients
    {
        std::scoped_lock its_lock{updated_security_policies_mutex_};
        updated_security_policies_[_uid] = _payload;
    }
}

void routing_manager_stub::policy_cache_remove(uid_t _uid) {
    {
        std::scoped_lock its_lock{updated_security_policies_mutex_};
        updated_security_policies_.erase(_uid);
    }
}

bool routing_manager_stub::send_update_security_policy_request(client_t _client, pending_security_update_id_t _update_id, uid_t _uid,
                                                               const std::shared_ptr<payload>& _payload) {
    (void)_uid;

    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {
        return its_endpoint->send(protocol::create_update_security_policy_cmd(
                _client, _update_id, std::span<unsigned char>(_payload->get_data(), _payload->get_length())));
    } else {
        return false;
    }
}

bool routing_manager_stub::send_cached_security_policies(client_t _client) {

    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {

        std::scoped_lock its_lock{updated_security_policies_mutex_};
        if (!updated_security_policies_.empty()) {

            VSOMEIP_INFO_P << "Distributing " << updated_security_policies_.size()
                           << " security policy updates to registering client: " << hex4(_client);
            std::vector<std::span<byte_t const>> data;
            data.reserve(updated_security_policies_.size());
            for (auto const& [_, payload] : updated_security_policies_) {
                data.emplace_back(payload->get_data(), static_cast<size_t>(payload->get_length()));
            }
            its_endpoint->send(protocol::create_distribute_security_policy_cmd(VSOMEIP_ROUTING_CLIENT, data));
        }
    } else {
        VSOMEIP_WARNING_P << "Could not send cached security policies to registering client: 0x" << hex4(_client);
    }

    return false;
}

bool routing_manager_stub::send_remove_security_policy_request(client_t _client, pending_security_update_id_t _update_id, uid_t _uid,
                                                               gid_t _gid) {

    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {
        return its_endpoint->send(protocol::create_remove_security_policy_cmd(_client, _update_id, _uid, _gid));
    } else {
        VSOMEIP_ERROR_P << "Cannot find local client endpoint for client " << get_client_info(_client);
    }

    return false;
}

bool routing_manager_stub::add_requester_policies(uid_t _uid, gid_t _gid, const std::set<std::shared_ptr<policy>>& _policies) {

    std::scoped_lock its_lock{requester_policies_mutex_};
    if (auto found_policies = requester_policies_.find({_uid, _gid}); found_policies != requester_policies_.end()) {
        found_policies->second.insert(_policies.begin(), _policies.end());
    } else {
        requester_policies_[{_uid, _gid}] = _policies;
    }

    // Check whether clients with uid/gid are already connected.
    // If yes, update their policy
    std::unordered_set<client_t> its_clients;
    for (auto const& [its_client, its_sec_client] : get_connected_clients()) {
        if (its_sec_client.port == VSOMEIP_SEC_PORT_UNUSED && its_sec_client.user == _uid && its_sec_client.group == _gid) {
            its_clients.insert(its_client);
        }
    }
    if (!its_clients.empty()) {
        return send_requester_policies(its_clients, _policies);
    }

    return true;
}

void routing_manager_stub::get_requester_policies(uid_t _uid, gid_t _gid, std::set<std::shared_ptr<policy>>& _policies) const {

    std::scoped_lock its_lock{requester_policies_mutex_};
    if (auto found_policies = requester_policies_.find({_uid, _gid}); found_policies != requester_policies_.end()) {
        _policies = found_policies->second;
    }
}

void routing_manager_stub::add_pending_security_update_handler(pending_security_update_id_t _id,
                                                               const security_update_handler_t& _handler) {

    std::scoped_lock its_lock(security_update_handlers_mutex_);
    security_update_handlers_[_id] = _handler;
}

void routing_manager_stub::add_pending_security_update_timer(pending_security_update_id_t _id) {

    std::shared_ptr<boost::asio::steady_timer> its_timer = std::make_shared<boost::asio::steady_timer>(io_);
    its_timer->expires_after(std::chrono::milliseconds(3000));

    auto its_me{shared_from_this()};
    its_timer->async_wait([its_me, _id, its_timer](const boost::system::error_code& _error) {
        its_me->on_security_update_timeout(_error, _id, its_timer);
    });

    std::scoped_lock its_lock{security_update_timers_mutex_};
    security_update_timers_[_id] = its_timer;
}

bool routing_manager_stub::send_requester_policies(const std::unordered_set<client_t>& _clients,
                                                   const std::set<std::shared_ptr<policy>>& _policies) {

    pending_security_update_id_t its_policy_id;

    // serialize the policies and send them...
    for (const auto& p : _policies) {
        std::vector<byte_t> its_policy_data;
        if (p->serialize(its_policy_data)) {
            std::vector<byte_t> its_message;
            its_message.push_back(byte_t(protocol::id_e::UPDATE_SECURITY_POLICY_INT_ID));

            // version
            its_message.push_back(0);
            its_message.push_back(0);

            // client identifier
            its_message.push_back(0);
            its_message.push_back(0);

            uint32_t its_policy_size = static_cast<uint32_t>(its_policy_data.size() + sizeof(uint32_t));

            uint8_t new_its_policy_size[4] = {0};
            bithelper::write_uint32_le(its_policy_size, new_its_policy_size);
            its_message.insert(its_message.end(), new_its_policy_size, new_its_policy_size + sizeof(new_its_policy_size));

            its_policy_id = pending_security_update_add(_clients);
            // A client is expected to respond here, add a timer waiting for a response
            // protecting against a client that disconnects before acking.
            add_pending_security_update_timer(its_policy_id);
            uint8_t new_its_policy_id[4] = {0};
            bithelper::write_uint32_le(its_policy_id, new_its_policy_id);
            its_message.insert(its_message.end(), new_its_policy_id, new_its_policy_id + sizeof(new_its_policy_id));
            its_message.insert(its_message.end(), its_policy_data.begin(), its_policy_data.end());

            for (const auto c : _clients) {
                if (auto its_endpoint = find_local_routing_endpoint(c); its_endpoint) {
                    send_local(its_endpoint, its_message);
                }
            }
        }
    }

    return true;
}

void routing_manager_stub::on_security_update_timeout(const boost::system::error_code& _error, pending_security_update_id_t _id,
                                                      std::shared_ptr<boost::asio::steady_timer> _timer) {
    (void)_timer;
    if (_error) {
        // timer was cancelled
        return;
    }
    security_update_state_e its_state = security_update_state_e::SU_UNKNOWN_USER_ID;
    std::unordered_set<client_t> its_missing_clients = pending_security_update_get(_id);
    {
        // erase timer
        std::scoped_lock its_lock{security_update_timers_mutex_};
        security_update_timers_.erase(_id);
    }
    {
        //  print missing responses and check if some clients did not respond because they already
        //  disconnected
        if (!its_missing_clients.empty()) {
            for (auto its_client : its_missing_clients) {
                VSOMEIP_INFO_P << "Client 0x" << hex4(its_client) << " did not respond to the policy update/removal with ID: 0x"
                               << hex8(_id);
                if (!find_local_routing_endpoint(its_client)) {
                    VSOMEIP_INFO_P << "Client 0x" << hex4(its_client)
                                   << " is not connected anymore, do not expect answer for policy update/removal with ID: 0x" << hex8(_id);
                    pending_security_update_remove(_id, its_client);
                }
            }
        }

        its_missing_clients = pending_security_update_get(_id);
        if (its_missing_clients.empty()) {
            VSOMEIP_INFO_P << "Received all responses for security update/removal ID: 0x" << hex8(_id);
            its_state = security_update_state_e::SU_SUCCESS;
        }
        {
            // erase pending security update
            std::scoped_lock its_lock{pending_security_updates_mutex_};
            pending_security_updates_.erase(_id);
        }

        // call handler with error on timeout or with SUCCESS if missing clients are not connected
        std::scoped_lock its_lock(security_update_handlers_mutex_);
        const auto found_handler = security_update_handlers_.find(_id);
        if (found_handler != security_update_handlers_.end()) {
            found_handler->second(its_state);
            security_update_handlers_.erase(found_handler);
        } else {
            VSOMEIP_WARNING_P << "Callback not found for security update/removal with ID: 0x" << hex8(_id);
        }
    }
}

bool routing_manager_stub::update_security_policy_configuration(uid_t _uid, gid_t _gid, const std::shared_ptr<policy>& _policy,
                                                                const std::shared_ptr<payload>& _payload,
                                                                const security_update_handler_t& _handler) {

    bool ret(true);

    // cache security policy payload for later distribution to new registering clients
    policy_cache_add(_uid, _payload);

    // update security policy from configuration
    get_policy_manager()->update_security_policy(_uid, _gid, _policy);

    // Build requester policies for the services offered by the new policy
    std::set<std::shared_ptr<policy>> its_requesters;
    get_policy_manager()->get_requester_policies(_policy, its_requesters);

    // and add them to the requester policy cache
    add_requester_policies(_uid, _gid, its_requesters);

    // determine currently connected clients
    std::unordered_set<client_t> its_clients_to_inform;
    for (auto const& [its_client, _] : get_connected_clients()) {
        its_clients_to_inform.insert(its_client);
    }

    // add handler
    pending_security_update_id_t its_id;
    if (!its_clients_to_inform.empty()) {
        its_id = pending_security_update_add(its_clients_to_inform);

        add_pending_security_update_handler(its_id, _handler);
        add_pending_security_update_timer(its_id);

        // trigger all currently connected clients to update the security policy
        uint32_t sent_counter(0);
        uint32_t its_tranche = uint32_t(its_clients_to_inform.size() >= 10 ? (its_clients_to_inform.size() / 10) : 1);
        VSOMEIP_INFO_P << "Informing [" << its_clients_to_inform.size()
                       << "] currently connected clients about policy update for UID: " << _uid << " with update ID: 0x" << hex8(its_id);
        for (auto its_client : its_clients_to_inform) {
            if (!send_update_security_policy_request(its_client, its_id, _uid, _payload)) {
                VSOMEIP_INFO_P << "Couldn't send update security policy request to client 0x" << hex4(its_client) << " policy UID: " << _uid
                               << " GID: " << _gid << " with update ID: 0x" << its_id << " as client already disconnected";
                // remove client from expected answer list
                pending_security_update_remove(its_id, its_client);
            }
            sent_counter++;
            // Prevent burst
            if (sent_counter % its_tranche == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    } else {
        // if routing manager has no client call the handler directly
        _handler(security_update_state_e::SU_SUCCESS);
    }

    return ret;
}

bool routing_manager_stub::remove_security_policy_configuration(uid_t _uid, gid_t _gid, const security_update_handler_t& _handler) {

    bool ret(true);

    // remove security policy from configuration (only if there was a updateACL call before)
    if (is_policy_cached(_uid)) {
        if (!get_policy_manager()->remove_security_policy(_uid, _gid)) {
            _handler(security_update_state_e::SU_UNKNOWN_USER_ID);
            ret = false;
        } else {
            // remove policy from cache to prevent sending it to registering clients
            policy_cache_remove(_uid);

            // add handler
            pending_security_update_id_t its_id;

            // determine currently connected clients
            std::unordered_set<client_t> its_clients_to_inform;
            for (auto const& [its_client, _] : get_connected_clients()) {
                its_clients_to_inform.insert(its_client);
            }

            if (!its_clients_to_inform.empty()) {
                its_id = pending_security_update_add(its_clients_to_inform);

                add_pending_security_update_handler(its_id, _handler);
                add_pending_security_update_timer(its_id);

                // trigger all clients to remove the security policy
                uint32_t sent_counter(0);
                uint32_t its_tranche = uint32_t(its_clients_to_inform.size() >= 10 ? (its_clients_to_inform.size() / 10) : 1);
                VSOMEIP_INFO_P << "Informing [" << its_clients_to_inform.size()
                               << "] currently connected clients about policy removal for UID: " << _uid << " with update ID: " << its_id;
                for (auto its_client : its_clients_to_inform) {
                    if (!send_remove_security_policy_request(its_client, its_id, _uid, _gid)) {
                        VSOMEIP_INFO_P << "Couldn't send remove security policyrequest to client 0x" << hex4(its_client)
                                       << " policy UID: " << _uid << " GID: " << _gid << " with update ID: 0x" << its_id
                                       << " as client already disconnected";
                        // remove client from expected answer list
                        pending_security_update_remove(its_id, its_client);
                    }
                    sent_counter++;
                    // Prevent burst
                    if (sent_counter % its_tranche == 0) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
            } else {
                // if routing manager has no client call the handler directly
                _handler(security_update_state_e::SU_SUCCESS);
            }
        }
    } else {
        _handler(security_update_state_e::SU_UNKNOWN_USER_ID);
        ret = false;
    }
    return ret;
}

pending_security_update_id_t routing_manager_stub::pending_security_update_add(const std::unordered_set<client_t>& _clients) {
    std::scoped_lock its_lock{pending_security_updates_mutex_};
    if (++pending_security_update_id_ == 0) {
        pending_security_update_id_++;
    }
    pending_security_updates_[pending_security_update_id_] = _clients;

    return pending_security_update_id_;
}

std::unordered_set<client_t> routing_manager_stub::pending_security_update_get(pending_security_update_id_t _id) {
    std::scoped_lock its_lock{pending_security_updates_mutex_};
    std::unordered_set<client_t> its_missing_clients;
    auto found_si = pending_security_updates_.find(_id);
    if (found_si != pending_security_updates_.end()) {
        its_missing_clients = pending_security_updates_[_id];
    }
    return its_missing_clients;
}

bool routing_manager_stub::pending_security_update_remove(pending_security_update_id_t _id, client_t _client) {
    std::scoped_lock its_lock{pending_security_updates_mutex_};
    auto found_si = pending_security_updates_.find(_id);
    if (found_si != pending_security_updates_.end()) {
        if (found_si->second.erase(_client)) {
            return true;
        }
    }
    return false;
}

bool routing_manager_stub::is_pending_security_update_finished(pending_security_update_id_t _id) {
    std::scoped_lock its_lock{pending_security_updates_mutex_};
    bool ret(false);
    auto found_si = pending_security_updates_.find(_id);
    if (found_si != pending_security_updates_.end()) {
        if (!found_si->second.size()) {
            ret = true;
        }
    }
    if (ret) {
        pending_security_updates_.erase(_id);
    }
    return ret;
}

void routing_manager_stub::on_security_update_response(pending_security_update_id_t _id, client_t _client) {
    if (pending_security_update_remove(_id, _client)) {
        if (is_pending_security_update_finished(_id)) {
            // cancel timeout timer
            {
                std::scoped_lock its_lock{security_update_timers_mutex_};
                auto found_timer = security_update_timers_.find(_id);
                if (found_timer != security_update_timers_.end()) {
                    found_timer->second->cancel();
                    security_update_timers_.erase(found_timer);
                } else {
                    VSOMEIP_WARNING_P << "Received all responses for security update/removal ID: 0x" << hex8(_id)
                                      << " but timeout already happened";
                }
            }

            // call handler
            {
                std::scoped_lock its_lock(security_update_handlers_mutex_);
                auto found_handler = security_update_handlers_.find(_id);
                if (found_handler != security_update_handlers_.end()) {
                    found_handler->second(security_update_state_e::SU_SUCCESS);
                    security_update_handlers_.erase(found_handler);
                    VSOMEIP_INFO_P << "Received all responses for security update/removal ID: 0x" << hex8(_id);
                } else {
                    VSOMEIP_WARNING_P << "Received all responses for security update/removal ID: 0x" << hex8(_id)
                                      << " but didn't find handler";
                }
            }
        }
    }
}

std::shared_ptr<local_endpoint> routing_manager_stub::find_local_routing_endpoint(client_t _client) const {
    std::scoped_lock const lock{routing_endpoint_mtx_};
    return routing_endpoint_manager_.find(_client);
}

void routing_manager_stub::add_local_routing_endpoint(std::shared_ptr<local_endpoint> _ep) {
    auto const client = _ep->connected_client();
    bool installed;
    {
        std::scoped_lock const its_endpoint_lock{routing_endpoint_mtx_};
        installed = routing_endpoint_manager_.add(client, _ep);
    }

    // If _ep was only queued as pending (an old endpoint for this client is still being cleaned
    // up), it is not yet the live routing endpoint: on_register_application must not run against
    // it now. It is called once the pending endpoint is actually promoted, see
    // remove_routing_endpoint.
    if (installed) {
        // _ep->peer_endpoint().port() - 1 because we need to pass the server port
        on_register_application(client, _ep->peer_endpoint().address(), _ep->peer_endpoint().port() - 1);
    }
}

void routing_manager_stub::remove_routing_endpoint(client_t _client) {
    VSOMEIP_INFO_P << "client 0x" << hex4(_client);
    std::shared_ptr<local_endpoint> promoted;
    {
        std::scoped_lock its_lock{routing_endpoint_mtx_};
        promoted = routing_endpoint_manager_.remove(_client);
    }

    // on_register_application must run for the now-installed endpoint, mirroring add_local_routing_endpoint. Must happen outside the
    // lock: it re-enters via find_local_routing_endpoint, which re-acquires routing_endpoint_mtx_.
    if (promoted) {
        on_register_application(_client, promoted->peer_endpoint().address(), promoted->peer_endpoint().port() - 1);
    }
}

std::unordered_map<client_t, vsomeip_sec_client_t> routing_manager_stub::get_connected_clients() const {
    std::scoped_lock its_lock(routing_endpoint_mtx_);
    return routing_endpoint_manager_.get_connected_clients();
}

async::hook routing_manager_stub::flush_routing_endpoints() {
    std::scoped_lock const lock{routing_endpoint_mtx_};
    return routing_endpoint_manager_.flush();
}

bool routing_manager_stub::get_guest(client_t _client, boost::asio::ip::address& _address, port_t& _port) const {
    std::scoped_lock const lock{routing_endpoint_mtx_};
    return routing_endpoint_manager_.get_guest(_client, _address, _port);
}

void routing_manager_stub::print_status() const {
    std::scoped_lock const its_lock{routing_endpoint_mtx_};
    routing_endpoint_manager_.print_status();
}

std::optional<vsomeip_sec_client_t> routing_manager_stub::find_sec_client(client_t _client) const {
    if (auto its_endpoint = find_local_routing_endpoint(_client); its_endpoint) {
        return its_endpoint->get_sec_client();
    }
    return std::nullopt;
}

bool routing_manager_stub::send_local(std::shared_ptr<local_endpoint> const& _ep, std::vector<byte_t> const& _data) {
    if (std::numeric_limits<uint32_t>::max() < (_data.size())) {
        VSOMEIP_ERROR_P << "Failed for client: 0x" << hex4(_ep->connected_client())
                        << ", command: " << protocol::read_command_id(_data.data(), _data.size())
                        << ", as the message exceeded the max length";
        return false;
    }
    return _ep->send(&_data[0], static_cast<uint32_t>(_data.size()));
}

} // namespace vsomeip_v3

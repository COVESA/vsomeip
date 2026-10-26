// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#if __GNUC__ > 11
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif

#if defined(__linux__) || defined(__QNX__)
#include <unistd.h>
#endif

#include <algorithm>
#include <climits>
#include <forward_list>
#include <future>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_set>

#include <boost/asio/post.hpp>

#include <vsomeip/constants.hpp>
#include <vsomeip/runtime.hpp>
#include <vsomeip/vsomeip_sec.h>

#include "logger_ext.hpp"
#include "../include/event.hpp"
#include "../include/routing_manager_host.hpp"
#include "../include/routing_manager_client.hpp"
#include "../include/routing_client_state_machine.hpp"
#include "../../configuration/include/configuration.hpp"
#include "../../endpoints/include/local_server.hpp"
#include "../../endpoints/include/local_endpoint.hpp"
#include "../../message/include/message_impl.hpp"
#include "../../protocol/include/deserialize.hpp"
#include "../../protocol/include/command_types.hpp"
#include "../../protocol/include/logging.hpp"
#include "../../security/include/policy.hpp"
#include "../../security/include/policy_manager_impl.hpp"
#include "../../security/include/security.hpp"
#include "../../utility/include/is_value.hpp"
#include "../../utility/include/service_instance_map.hpp"
#include "../../utility/include/utility.hpp"
#include "../../tracing/include/connector_impl.hpp"
#include "../../tracing/include/header.hpp"

#if defined(__QNX__)
#define HAVE_INET_PTON 1
#include <boost/icl/concept/interval_associator.hpp>
#endif
namespace vsomeip_v3 {

static constexpr uint32_t invalid_client_token_ = std::numeric_limits<uint32_t>::max();
static void bump_token(uint32_t& _in) {
    ++_in;
    if (_in == invalid_client_token_) {
        ++_in;
    }
}

#define VSOMEIP_LOG_PREFIX "rmc"

routing_manager_client::routing_manager_client(routing_manager_host* _host, bool _client_side_logging,
                                               const std::set<std::tuple<service_t, instance_t>>& _client_side_logging_filter,
                                               std::shared_ptr<trace::connector_impl> _trace_connector) :
    host_(_host), io_(host_->get_io()), configuration_(host_->get_configuration()), env_([] {
        char h[1024];
        return gethostname(h, sizeof(h)) == 0 ? std::string(h) : std::string{};
    }()),
    tc_(std::move(_trace_connector)), sender_(nullptr), tcp_receiver_(nullptr), uds_receiver_(nullptr),
    client_side_logging_(_client_side_logging), client_side_logging_filter_(_client_side_logging_filter),
    routing_mode_(configuration_->is_local_routing()           ? routing_mode_e::UDS_ONLY
                          : configuration_->is_uds_preferred() ? routing_mode_e::UDS_AND_TCP
                                                               : routing_mode_e::TCP_ONLY),
    request_debounce_timer_running_(false), request_debounce_timer_(io_) {

    ep_mgr_ = std::make_shared<endpoint_manager_base>(*this, io_, configuration_, get_name(), env_);
}

routing_manager_client::~routing_manager_client() { }

void routing_manager_client::init() {
    ep_mgr_->init(shared_from_this());
    sender_debounce_ = timer::create(io_, std::chrono::milliseconds(100), [this, weak_self = weak_from_this()] {
        if (auto self = weak_self.lock(); self) {
            debounce_create_sender_done();
        }
        return false;
    });

    if (std::scoped_lock lock{mutex_}; !state_machine_) {
        state_machine_ = std::make_unique<routing_client_state_machine>();
    }

    if (uint32_t const its_interval = configuration_->get_version_log_interval(host_->get_name(), false); its_interval > 0) {
        version_logger_ = timer::create(io_, std::chrono::milliseconds(its_interval), [weak_self = weak_from_this()] {
            if (auto self = weak_self.lock(); self) {
                self->log_version();
                return true; // repeat
            }
            return false;
        });
    }
    if (uint32_t const its_interval = configuration_->get_status_log_interval(host_->get_name(), false); its_interval > 0) {
        status_logger_ = timer::create(io_, std::chrono::milliseconds(its_interval), [weak_self = weak_from_this()] {
            if (auto self = weak_self.lock(); self) {
                self->log_status();
                return true;
            }
            return false;
        });
    }
}

void routing_manager_client::start() {
    {
        std::scoped_lock lock{mutex_};
        state_machine_->target_running();

        // NOTE: order matters, `create_local_server` must done first
        // with TCP, following `create_local_client` will use whatever port is established there
        if (routing_mode_ != routing_mode_e::UDS_ONLY && !tcp_receiver_) {
            tcp_receiver_ = ep_mgr_->create_local_server(transport_protocol_e::TCP);
            VSOMEIP_INFO << "Created local TCP server for routing manager client";
        }

        assert(!on_sender_stopped_);
        on_sender_stopped_ = {};
        // A fresh start discards the deadline of any outage of a previous lifecycle;
        // create_sender arms the watchdog for the connect attempt it is about to make.
        connect_timeout_ = std::chrono::steady_clock::time_point::max();
        create_sender(lock);
    }

    if (status_logger_) {
        status_logger_->start();
        log_status();
    }
    if (version_logger_) {
        version_logger_->start();
        log_version();
    }
}

void routing_manager_client::log_status() {
    VSOMEIP_INFO_P << " ";
    {
        std::scoped_lock provider_lock{provider_mutex_};
        for (const auto& [client, data] : provider_endpoints_) {
            if (data.active_) {
                data.active_->print_status();
            }
        }
    }
    {
        std::scoped_lock its_lock{consumer_mutex_};
        VSOMEIP_INFO_P << "status local consumer endpoints: " << consumer_.size();
        for (const auto& [client, data] : consumer_) {
            if (data.ep_) {
                data.ep_->print_status();
            } else {
                VSOMEIP_INFO_P << "No consumer connection to client 0x" << hex4(client);
            }
        }
    }
}

void routing_manager_client::log_version() {
    VSOMEIP_INFO << "vSomeIP " << VSOMEIP_VERSION << " (" << VSOMEIP_GIT_COMMIT << ") | ";
}

async::hook routing_manager_client::stop() {
    {
        // ensure no new endpoint is accepted any longer (or rather dropped)
        // (need to happen before the receiver are stopped)
        std::scoped_lock provider_lock{provider_mutex_};
        ++provider_token_;
    }

    async::hook when_no_sender;
    {
        std::scoped_lock lock{mutex_};
        state_machine_->target_shutdown();
        // Transition to ST_DEREGISTERED so that a subsequent start() finds a clean state.
        state_machine_->deregistered();
        // The debounce guards against reconnect loops, not against a deliberate restart.
        sender_debounce_->stop();
        sender_debounce_active_ = false;
        start_sender_after_debounce_ = false;
        when_no_sender = flush_sender(lock);
        auto stop_and_clear = [](auto& receiver) {
            if (receiver) {
                receiver->stop();
                receiver = nullptr;
            }
        };
        stop_and_clear(tcp_receiver_);
        stop_and_clear(uds_receiver_);
    }

    {
        std::scoped_lock its_lock{consumer_mutex_};
        request_debounce_timer_.cancel();
    }

    if (version_logger_) {
        version_logger_->stop();
    }

    // Unlike the consumer endpoints below, the provider endpoints can be flushed right away, without
    // waiting for the sender to stop.
    auto when_no_provider_eps = flush_provider();

    // The consumer endpoints are only flushed once the sender stopped. Because once the sender is stopped no in-flight routing info is used
    // to create a new consumer endpoint.
    // When the sender is cleaned up, no new routing info can be received, and the routing info for which there
    // wasn't a consumer endpoint created was also removed by the flush_sender. As such, no consumer endpoints
    // can be created after the sender has finished its flush.
    async::trigger consumers_stopped{io_};
    auto when_no_consumer_eps = consumers_stopped.get_hook();
    auto when_sender_done = when_no_sender.then([weak_self = weak_from_this(), consumers_stopped] {
        if (auto self = weak_self.lock(); self) {
            VSOMEIP_INFO << "rmc::stop: sender stopped. Flushing the consumer endpoints";
            self->flush_consumer().then([consumers_stopped] { consumers_stopped.fire(); });
        }
    });
    auto when_no_eps = async::when_all(when_no_provider_eps, when_no_consumer_eps);
    auto when_all_stopped = async::when_all(when_no_eps, when_sender_done);
    return when_all_stopped.then([weak_self = weak_from_this()] {
        if (auto self = weak_self.lock(); self) {
            VSOMEIP_INFO << "rmc::stop: All endpoints cleared. Finishing the shutdown";
            // once all endpoints have been cleared -> this function is going to be invoked
            self->finish_shutdown();
        }
    });
}

std::shared_ptr<configuration> routing_manager_client::get_configuration() const {
    return host_->get_configuration();
}

bool routing_manager_client::offer_service(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                           minor_version_t _minor) {

    std::scoped_lock its_lock(provider_mutex_, mutex_);
    if (auto its_info = offered_services_.find(protocol::service_data{.key_ = {_service, _instance, _major}, .minor_version_ = _minor});
        its_info) {
        if (its_info->key_.major != _major || its_info->minor_version_ != _minor) {
            VSOMEIP_ERROR_P << "Service property mismatch (" << hex4(_client) << "): " << *its_info
                            << " passed: " << static_cast<uint32_t>(_major) << ":" << _minor;
            return false;
        }
        return true; // we are already offering this service -> no need to do anything else!
    }

    // Set major version for all registered events of this service and instance
    if (auto const it = provided_events_.find(service_instance_t{_service, _instance}); it != provided_events_.end()) {
        for (auto const& [_, ptr] : it->second) {
            ptr->set_version(_major);
        }
    }

    // This is the point at which the major of the provided events becomes known, so resolve the
    // registrations pending since register_event() and forward them before the offer itself
    auto const its_resolved_registrations = stamp_provided_event_registrations(_service, _instance, _major, its_lock);

    // order matters:
    // 1. Ensure that it is part of the pending_offers set
    // 2. check for the state
    // otherwise:
    // state might be not be registered, but turn registered just after the check,
    // rushing ahead sending the pending offers that do not contain this offer yet.
    protocol::service_data offer_data{.key_ = {.service = _service, .instance = _instance, .major = _major}, .minor_version_ = _minor};
    offered_services_.insert(offer_data);
    if (state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
        client_t const its_client = state_machine_->client();
        // One batch, so the event registrations cannot be observed after the offer they belong to.
        command_batch its_batch;
        if (!its_resolved_registrations.empty()) {
            its_batch.add(protocol::create_register_events_cmd(its_client, its_resolved_registrations));
            for (auto const& its_registration : its_resolved_registrations) {
                VSOMEIP_INFO << "REGISTER EVENT(" << hex4(its_client) << "): ["
                             << event_key{its_registration.service_key_, its_registration.event_} << ":is_provider=" << std::boolalpha
                             << true << ":eventgroups={" << hex4_list(its_registration.eventgroups_) << "}]";
            }
        }
        its_batch.add(protocol::create_offer_service_cmd(its_client, offer_data));
        if (!sender_ || !sender_->send(its_batch)) {
            VSOMEIP_ERROR_P << "Failure offering service " << offer_data;
        }
    }
    return true;
}

void routing_manager_client::stop_offer_service(client_t _client, service_t _service, instance_t _instance, major_version_t _major,
                                                minor_version_t _minor) {

    (void)_client;
    std::scoped_lock its_lock(provider_mutex_);
    stop_offer_service_base(_client, _service, _instance, _major, _minor, its_lock);
    clear_remote_subscriber_count(_service, _instance, its_lock);

    // order matters:
    // 1. Remove the offer from the set,
    // 2. Send the removal if we are registered
    // otherwise it might happen that we don't send the stop offer,
    // but have not removed the offer when REGISTERED is entered

    protocol::service_data offer_data{.key_ = {.service = _service, .instance = _instance, .major = _major}, .minor_version_ = _minor};
    offered_services_.remove(offer_data);

    // No cleanup of the provided-event registrations here: stopping the offer does not un-offer the
    // events (that is stop_offer_event), and their stored major records what the host was told - a
    // same-major re-offer then stays quiet, while a re-offer under a different major restamps and
    // re-announces them (stamp_provided_event_registrations).

    std::scoped_lock inner_lock(mutex_);
    if (state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
        client_t const its_client = state_machine_->client();
        if (sender_) {
            if (!sender_->send(protocol::create_stop_offer_service_cmd(its_client, offer_data))) {
                VSOMEIP_ERROR_P << "Failed to send STOP_OFFER_SERVICE for service " << offer_data;
            }
        } else {
            VSOMEIP_ERROR_P << "Failed due to a missing sender";
        }
    }
}

void routing_manager_client::request_service([[maybe_unused]] client_t _client, service_t _service, instance_t _instance,
                                             major_version_t _major, minor_version_t _minor) {

    {
        size_t request_debouncing_time = configuration_->get_request_debounce_time(host_->get_name());
        protocol::service_data request = {.key_ = {.service = _service, .instance = _instance, .major = _major}, .minor_version_ = _minor};
        std::scoped_lock its_lock{consumer_mutex_};
        if (auto const* existing = requests_.find(request); existing) {
            if (existing->key_.major != _major) {
                VSOMEIP_ERROR_P << "Dropping request for: " << request.key_ << ", already requested: " << existing->key_
                                << " and multiple major versions can not be requested";
            }
            return;
        }
        if (auto const* existing = requests_to_debounce_.find(request); existing) {
            if (existing->key_.major != _major) {
                VSOMEIP_ERROR_P << "Dropping request for: " << request.key_ << ", already requested: " << existing->key_
                                << " and multiple major versions can not be requested";
            }
            return;
        }
        if (!request_debouncing_time) {
            // order matters:
            // 1. Ensure that the set contains this request
            // 2. Try to send if we are registered
            // If exchanged the sending after the registration is going to race with
            // the subsequent logic.
            requests_.insert(request);
            std::scoped_lock lock{mutex_};
            if (state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
                local_service_table requests;
                requests.insert(request);
                send_request_services(requests.view(), lock);
            }
        } else {
            requests_to_debounce_.insert(request);
            if (!request_debounce_timer_running_) {
                request_debounce_timer_running_ = true;
                request_debounce_timer_.expires_after(std::chrono::milliseconds(request_debouncing_time));
                request_debounce_timer_.async_wait(std::bind(&routing_manager_client::request_debounce_timeout_cbk,
                                                             std::dynamic_pointer_cast<routing_manager_client>(shared_from_this()),
                                                             std::placeholders::_1));
            }
        }

        // A concrete major is known from here on, so the registrations pending since register_event()
        // can be resolved and forwarded. Deliberately not tied to the request debouncing above: the
        // version does not depend on when the request goes out, and the events must reach the routing
        // manager before any subscription. Order matches send_pending_commands(): requests, then
        // consumed events. A request that names no major resolves nothing here -- an event belongs to
        // one major's interface, and only the subscription names it -- so those registrations stay
        // pending until subscribe() supplies a concrete major.
        if (_major != ANY_MAJOR) {
            if (auto const its_resolved = release_consumed_event_registrations(_service, _instance, _major, its_lock);
                !its_resolved.empty()) {
                std::scoped_lock lock{mutex_};
                if (state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
                    send_event_registrations(state_machine_->client(), its_resolved, lock);
                }
            }
        }
    }
}

void routing_manager_client::release_service(client_t _client, service_t _service, instance_t _instance) {

    (void)_client;

    bool already_requested(false);
    major_version_t its_major{ANY_MAJOR};
    {
        std::scoped_lock its_service_guard(consumer_mutex_);
        // Read before the request is dropped below - afterwards the major is no longer deducible.
        its_major = find_requested_major(_service, _instance, its_service_guard);
        remove_pending_subscription(_service, _instance, 0xFFFF, ANY_EVENT, its_service_guard);
        // Clear subscription bookkeeping from consumed_events_ entries; erase orphan entries
        // (null event_ created by subscribe() before register_event() was called).
        if (auto its_si = consumed_events_.find({_service, _instance}); its_si != consumed_events_.end()) {
            for (auto& [ev_id, entry] : its_si->second) {
                entry.subscriptions_.clear();
            }
            std::erase_if(its_si->second, [](const auto& kv) { return !kv.second.event_; });
        }
        protocol::service_data request{.key_ = {.service = _service, .instance = _instance, .major = ANY_MAJOR},
                                       .minor_version_ = ANY_MINOR};
        requests_to_debounce_.remove(request);
        already_requested = requests_.remove(request);

        // A wildcard (ANY_INSTANCE) request for the same service - e.g. a ProxyManager watching for
        // any matching managed instance - relies on available_services_ to detect this concrete
        // instance's later removal, independently of the request being released here. Resetting the
        // entry while that request is still active would make the next stop-offer look like a
        // no-op (available_services_.remove() returning false), silently dropping the AS_UNAVAILABLE
        // notification for that other, still-interested requester.
        protocol::service_data const wildcard_request{.key_ = {.service = _service, .instance = ANY_INSTANCE, .major = ANY_MAJOR},
                                                      .minor_version_ = ANY_MINOR};
        const bool other_local_interest =
                _instance != ANY_INSTANCE && (requests_.contains(wildcard_request) || requests_to_debounce_.contains(wildcard_request));

        // Dropped without notifying, so the next request_service() + RIE_ADD is a real transition again.
        if (!other_local_interest) {
            available_services_.remove(_service, _instance, ANY_MAJOR);
        }
    }
    std::scoped_lock inner_lock(mutex_);
    if (already_requested && state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
        client_t const its_client = state_machine_->client();
        if (sender_) {
            if (!sender_->send(protocol::create_release_service_cmd(its_client,
                                                                    {.service = _service, .instance = _instance, .major = its_major}))) {
                VSOMEIP_ERROR_P << "Failed to send RELEASE_SERVICE for client 0x" << hex4(_client) << " and service [" << hex4(_service)
                                << "." << hex4(_instance) << "]";
            }
        } else {
            VSOMEIP_ERROR_P << "Failed due to a missing sender";
        }
    }
}

void routing_manager_client::register_event(client_t _client, service_t _service, instance_t _instance, event_t _notifier,
                                            const std::set<eventgroup_t>& _eventgroups, const event_type_e _type,
                                            reliability_type_e _reliability, std::chrono::milliseconds _cycle, bool _change_resets_cycle,
                                            bool _update_on_change, epsilon_change_func_t _epsilon_change_func, bool _is_provided) {

    bool is_cyclic(_cycle != std::chrono::milliseconds::zero());

    protocol::register_event_data reg_event_data{.service_key_ = {.service = _service, .instance = _instance, .major = ANY_MAJOR},
                                                 .event_ = _notifier,
                                                 .event_type_ = _type,
                                                 .is_provided_ = _is_provided,
                                                 .reliability_ = _reliability,
                                                 .is_cyclic_ = is_cyclic,
                                                 .eventgroups_ = {_eventgroups.begin(), _eventgroups.end()}};
    bool new_registration(false);
    bool is_pending(false);
    // Registration identity ignoring the major: that field is derived state stamped later by
    // offer_service() resp. request_service(), so a stored entry and a fresh one for the same event
    // are the same registration even while their majors differ. Keep the tie in sync when a field is
    // added to register_event_data.
    auto identity = [](protocol::register_event_data const& _d) {
        return std::tie(_d.service_key_.service, _d.service_key_.instance, _d.event_, _d.event_type_, _d.is_provided_, _d.reliability_,
                        _d.is_cyclic_, _d.eventgroups_);
    };
    auto is_new = [&reg_event_data, &identity](std::vector<protocol::register_event_data> const& _regs) {
        return std::none_of(_regs.begin(), _regs.end(), [&reg_event_data, &identity](protocol::register_event_data const& _reg) {
            return identity(_reg) == identity(reg_event_data);
        });
    };
    if (_is_provided) {
        std::scoped_lock its_lock{provider_mutex_};
        // Expected order is events before the offer, which leaves ANY_MAJOR; only the late case
        // flagged below resolves here and can go out right away.
        reg_event_data.service_key_.major = find_offered_major(_service, _instance, its_lock);
        is_pending = awaits_major(reg_event_data);
        new_registration = is_new(provided_event_registrations_);
        // Flag only the genuine late case - the offer is already on the wire. A re-registration
        // (`new_registration == false`) is not an ordering mistake.
        if (std::scoped_lock lock{mutex_}; new_registration && is_offered(_service, _instance, its_lock)
            && state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
            VSOMEIP_ERROR_P << "Event [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_notifier)
                            << "] offered after its service; offer events first.";
        }
        if (new_registration) {
            provided_event_registrations_.push_back(reg_event_data);
            register_provider_event(_service, _instance, _notifier, _eventgroups, _type, _cycle, _change_resets_cycle, _update_on_change,
                                    _epsilon_change_func, its_lock);
        }
    } else {
        std::scoped_lock its_lock{consumer_mutex_};
        // Expected order is request before events, which already knows the major; otherwise the
        // registration is pending until request_service() supplies it. A request made with ANY_MAJOR
        // supplies nothing usable -- an event belongs to one major's interface -- so the major is
        // taken from the subscription, which is where the application does name one. Registering
        // before subscribing is the expected order, so this resolves only when the event is
        // registered late; otherwise the registration stays pending until subscribe() releases it.
        reg_event_data.service_key_.major = find_requested_major(_service, _instance, its_lock);
        if (awaits_major(reg_event_data)) {
            reg_event_data.service_key_.major = find_subscribed_major(_service, _instance, its_lock);
        }
        is_pending = !is_requested(_service, _instance, its_lock) || awaits_major(reg_event_data);
        new_registration = is_new(consumed_event_registrations_) && is_new(pending_consumed_event_registrations_);
        // Only subscribing first is an ordering mistake; registering after request_service() is the
        // expected consumer order (the opposite of the offer path) and is not flagged.
        if (new_registration
            && std::any_of(_eventgroups.begin(), _eventgroups.end(),
                           [this, _service, _instance, _notifier, &its_lock](eventgroup_t _eventgroup) {
                               return is_subscribed(_service, _instance, _eventgroup, _notifier, its_lock);
                           })) {
            VSOMEIP_ERROR_P << "Event [" << event_key{reg_event_data.service_key_, _notifier}
                            << "] registered after subscribing to its eventgroup; register events before subscribing.";
        }
        if (new_registration) {
            (is_pending ? pending_consumed_event_registrations_ : consumed_event_registrations_).push_back(reg_event_data);
            register_consumer_event(_client, _service, _instance, _notifier, _eventgroups, _type, _reliability, _cycle,
                                    _change_resets_cycle, _update_on_change, _epsilon_change_func, false, its_lock);
        }
    }
    if (is_pending) {
        return;
    }
    std::scoped_lock lock{mutex_};
    if (state_machine_->state() == routing_client_state_e::ST_REGISTERED && new_registration) {
        client_t const its_client = state_machine_->client();
        if (send_event_registrations(its_client, std::span{&reg_event_data, 1}, lock)) {
            if (_is_provided) {
                VSOMEIP_INFO << "REGISTER EVENT(" << hex4(its_client) << "): [" << event_key{reg_event_data.service_key_, _notifier}
                             << ":is_provider=" << std::boolalpha << _is_provided << ":eventgroups={"
                             << hex4_list(reg_event_data.eventgroups_) << "}]";
            }
        } else {
            VSOMEIP_ERROR_P << "Failed to send the event registration [" << event_key{reg_event_data.service_key_, _notifier}
                            << ":is_provider=" << std::boolalpha << _is_provided << "]";
        }
    }
}

void routing_manager_client::unregister_event(client_t _client, service_t _service, instance_t _instance, event_t _notifier,
                                              bool _is_provided) {

    unregister_event_base(_client, _service, _instance, _notifier, _is_provided);

    major_version_t its_major{ANY_MAJOR};
    // order matters:
    // 1. Remove the event from the pending events
    // 2. Try to send the unregister command
    // Otherwise we might not send the command, but request it when entering REGISTERED
    {
        // Returns the major the erased registration was registered with, so UNREGISTER_EVENT names
        // the same one as its REGISTER_EVENT: a consumer request may have named no major at all.
        auto erase_from = [&](std::vector<protocol::register_event_data>& _regs) {
            auto its_reg = std::find_if(_regs.begin(), _regs.end(), [&](protocol::register_event_data const& _reg) {
                return _reg.service_key_.service == _service && _reg.service_key_.instance == _instance && _reg.event_ == _notifier;
            });
            std::optional<major_version_t> its_major_found;
            if (its_reg != _regs.end()) {
                its_major_found = its_reg->service_key_.major;
                _regs.erase(its_reg);
            }
            return its_major_found;
        };
        if (_is_provided) {
            std::scoped_lock its_lock(provider_mutex_);
            its_major = find_offered_major(_service, _instance, its_lock);
            erase_from(provided_event_registrations_);
        } else {
            std::scoped_lock its_lock(consumer_mutex_);
            auto const its_registered_major = erase_from(consumed_event_registrations_);
            erase_from(pending_consumed_event_registrations_);
            its_major = its_registered_major.value_or(find_requested_major(_service, _instance, its_lock));
        }
    }
    if (std::scoped_lock lock{mutex_}; state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
        client_t const its_client = state_machine_->client();
        if (sender_) {
            protocol::service_key const its_key{.service = _service, .instance = _instance, .major = its_major};
            if (!sender_->send(protocol::create_unregister_event_cmd(its_client, its_key, _notifier, _is_provided))) {
                VSOMEIP_ERROR_P << "Failed to send UNREGISTER_EVENT for event [" << event_key{its_key, _notifier}
                                << ":is_provider=" << std::boolalpha << _is_provided << "]";
            }
        } else {
            VSOMEIP_ERROR_P << "Failed due to a missing sender";
        }
    }
}

void routing_manager_client::subscribe(client_t _client, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                       major_version_t _major, event_t _event, const std::shared_ptr<debounce_filter_impl_t>& _filter) {

    (void)_client;

    bool send{false};
    client_t its_client{VSOMEIP_CLIENT_UNSET};
    {
        std::scoped_lock its_lock{consumer_mutex_};
        auto& its_consumed_event = consumed_events_[{_service, _instance}][_event];
        // A concrete event must be registered (register_event) before subscribe(); a null event_ here is a usage error.
        if (_event != ANY_EVENT && !its_consumed_event.event_) {
            VSOMEIP_ERROR_P << "(" << hex4(get_client()) << "): [" << versioned_service_instance_t{_service, _instance, _major} << ":"
                            << hex4(_eventgroup) << ":" << hex4(_event)
                            << "] subscribe called before register_event ~> the event is not registered yet.";
        }
        auto& its_subscriptions = its_consumed_event.subscriptions_;
        auto found_eg = its_subscriptions.find(_eventgroup);

        // Check if initial event was already received for this eventgroup, replay the cached value.
        if (found_eg != its_subscriptions.end() && found_eg->second.initial_notification_received_) {
            if (_event == ANY_EVENT) {
                send_back_cached_eventgroup_unlocked(_service, _instance, _eventgroup, its_lock);
            } else {
                send_back_cached_event_unlocked(_service, _instance, _event, its_lock);
            }
        }

        // Always register in pending_subscriptions_ so we re-subscribe on reconnect
        subscription_data_t subscription = {service_instance_t{_service, _instance}, _eventgroup, _major, _event, _filter};
        pending_subscriptions_.insert(subscription);

        // The subscription names the major the events of (_service, _instance) belong to, so this is
        // where registrations held back by a request that named none resolve. Sent here, before the
        // SUBSCRIBE below, and re-sent from consumed_event_registrations_ when not registered yet.
        if (_major != ANY_MAJOR) {
            if (auto const its_resolved = release_consumed_event_registrations(_service, _instance, _major, its_lock);
                !its_resolved.empty()) {
                std::scoped_lock inner_lock{mutex_};
                if (state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
                    send_event_registrations(state_machine_->client(), its_resolved, inner_lock);
                }
            }
        } else if (find_requested_major(_service, _instance, its_lock) == ANY_MAJOR) {
            // Neither the request nor the subscription names a major, so the events of this
            // eventgroup cannot be bound to an interface version and stay unregistered.
            VSOMEIP_ERROR_P << "(" << hex4(get_client()) << "): [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                            << "] subscribed with ANY_MAJOR after requesting with ANY_MAJOR ~> the major of its "
                            << "events is not deducible; subscribe with the major they belong to.";
        }

        // Check/update subscription state
        if (found_eg != its_subscriptions.end()) {
            if (found_eg->second.state_ == subscription_state_e::SUBSCRIPTION_ACKNOWLEDGED) {
                host_->on_subscription_status(_service, _instance, _eventgroup, _event, subscription_outcome_e::OK);
                // ACKNOWLEDGED: already subscribed, do not re-send
            } else if (found_eg->second.state_ == subscription_state_e::SUBSCRIPTION_NOT_ACKNOWLEDGED) {
                // A previous subscription was NACKed: retry it (re-enter IS_SUBSCRIBING and re-send).
                found_eg->second.state_ = subscription_state_e::IS_SUBSCRIBING;
                if (std::scoped_lock inner_lock{mutex_}; state_machine_->state() == routing_client_state_e::ST_REGISTERED
                    && available_services_.is_available(_service, _instance, _major)) {
                    its_client = state_machine_->client();
                    send = true;
                }
            }
            // IS_SUBSCRIBING: subscribe still in flight, do not re-send
        } else {
            its_subscriptions[_eventgroup].state_ = subscription_state_e::IS_SUBSCRIBING;
            if (std::scoped_lock inner_lock{mutex_}; state_machine_->state() == routing_client_state_e::ST_REGISTERED
                && available_services_.is_available(_service, _instance, _major)) {
                its_client = state_machine_->client();
                send = true;
            }
        }
    }

    if (send) {
        send_subscribe(its_client, _service, _instance, _eventgroup, _major, _event, _filter);
    }
}

void routing_manager_client::send_subscribe(client_t _client, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                            major_version_t _major, event_t _event,
                                            const std::shared_ptr<debounce_filter_impl_t>& _filter) {

    if (_event == ANY_EVENT) {
        auto const sec_client = get_sec_client();
        if (!is_subscribe_to_any_event_allowed(&sec_client, _client, _service, _instance, _eventgroup, false)) {
            VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(_client)
                          << " : routing_manager_proxy::subscribe: " << " isn't allowed to subscribe to service/instance/event "
                          << hex4(_service) << "/" << hex4(_instance) << "/ANY_EVENT which violates the security policy ~> Skip subscribe!";
            return;
        }
    } else {
        auto const sec_client = get_sec_client();
        if (VSOMEIP_SEC_OK != get_security()->is_client_allowed_to_access_member(&sec_client, _service, _instance, _event)) {
            VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(_client)
                          << " : routing_manager_proxy::subscribe: " << " isn't allowed to subscribe to service/instance/event "
                          << hex4(_service) << "/" << hex4(_instance) << "/" << hex4(_event);
            return;
        }
    }

    auto const cmd = protocol::create_subscribe_cmd(
            _client, _filter,
            protocol::subscribe_data{.service_key_{.service = _service, .instance = _instance, .major = _major},
                                     .eventgroup_ = _eventgroup,
                                     .event_ = _event,
                                     .pending_id_ = PENDING_SUBSCRIPTION_ID});
    client_t its_target_client = find_local_client(_service, _instance);
    if (its_target_client != VSOMEIP_ROUTING_CLIENT) {
        auto its_target = find_or_create_consumer_ep(its_target_client);
        if (its_target) {
            if (!its_target->send(cmd)) {
                VSOMEIP_ERROR_P << "Failed to send SUBSCRIBE to client 0x" << hex4(its_target_client) << " for [" << hex4(_service) << "."
                                << hex4(_instance) << "." << hex4(_eventgroup) << "." << hex4(_event) << ":" << hex2(_major) << "]";
            }
        } else {
            VSOMEIP_WARNING_P << "No target available to send subscription. Client=0x" << hex4(_client) << " service=" << hex4(_service)
                              << "." << hex4(_instance) << "." << hex2(_major) << " event=" << hex4(_event);
        }
    } else {
        std::scoped_lock lock{mutex_};
        if (sender_) {
            if (!sender_->send(cmd)) {
                VSOMEIP_ERROR_P << "Failed to send SUBSCRIBE to the router for [" << hex4(_service) << "." << hex4(_instance) << "."
                                << hex4(_eventgroup) << "." << hex4(_event) << ":" << hex2(_major) << "]";
            }
        } else {
            VSOMEIP_ERROR_P << "Failed due to a missing sender";
        }
    }
}

void routing_manager_client::send_subscribe_nack(client_t _subscriber, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                 event_t _event, remote_subscription_id_t _id,
                                                 std::scoped_lock<std::mutex> const& _provider_lock) {

    auto cmd = protocol::create_subscribe_nack_cmd(
            get_registered_client(),
            protocol::subscribe_answer_data{.service_key_ = {.service = _service,
                                                             .instance = _instance,
                                                             .major = find_offered_major(_service, _instance, _provider_lock)},
                                            .eventgroup_ = _eventgroup,
                                            .subscriber_ = _subscriber,
                                            .event_ = _event,
                                            .pending_id_ = _id});
    if (_subscriber != VSOMEIP_ROUTING_CLIENT && _id == PENDING_SUBSCRIPTION_ID) {
        auto its_target = find_provider_endpoint(_subscriber, _provider_lock);
        if (its_target) {
            if (!its_target->send(cmd)) {
                VSOMEIP_ERROR_P << "Failed to send SUBSCRIBE_NACK to subscriber 0x" << hex4(_subscriber) << " for [" << hex4(_service)
                                << "." << hex4(_instance) << "." << hex4(_eventgroup) << "." << hex4(_event) << "]";
            }
            return;
        } else {
            VSOMEIP_WARNING_P << "No target available to send subscription nack. Client=0x" << hex4(_subscriber)
                              << " service=" << hex4(_service) << "." << hex4(_instance) << " event=" << hex4(_event);
        }
    }
    {
        std::scoped_lock lock{mutex_};
        if (sender_) {
            if (!sender_->send(cmd)) {
                VSOMEIP_ERROR_P << "Failed to send SUBSCRIBE_NACK to the router for subscriber 0x" << hex4(_subscriber) << " and ["
                                << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup) << "." << hex4(_event) << "]";
            }
        } else {
            VSOMEIP_ERROR_P << "Failed due to a missing sender";
        }
    }
}

void routing_manager_client::send_subscribe_ack(client_t _subscriber, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                event_t _event, remote_subscription_id_t _id,
                                                std::scoped_lock<std::mutex> const& _provider_lock) {

    auto cmd = protocol::create_subscribe_ack_cmd(
            get_registered_client(),
            protocol::subscribe_answer_data{.service_key_ = {.service = _service,
                                                             .instance = _instance,
                                                             .major = find_offered_major(_service, _instance, _provider_lock)},
                                            .eventgroup_ = _eventgroup,
                                            .subscriber_ = _subscriber,
                                            .event_ = _event,
                                            .pending_id_ = _id});
    if (_subscriber != VSOMEIP_ROUTING_CLIENT && _id == PENDING_SUBSCRIPTION_ID) {
        auto its_target = find_provider_endpoint(_subscriber, _provider_lock);
        if (its_target) {
            if (!its_target->send(cmd)) {
                VSOMEIP_ERROR_P << "Failed to send SUBSCRIBE_ACK to subscriber 0x" << hex4(_subscriber) << " for [" << hex4(_service) << "."
                                << hex4(_instance) << "." << hex4(_eventgroup) << "." << hex4(_event) << "]";
            }
            return;
        } else {
            VSOMEIP_WARNING_P << "No target available to send subscription ack. Client=0x" << hex4(_subscriber)
                              << " service=" << hex4(_service) << "." << hex4(_instance) << " event=" << hex4(_event);
        }
    }
    {
        std::scoped_lock lock{mutex_};
        if (sender_) {
            if (!sender_->send(cmd)) {
                VSOMEIP_ERROR_P << "Failed to send SUBSCRIBE_ACK to the router for subscriber 0x" << hex4(_subscriber) << " and ["
                                << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup) << "." << hex4(_event) << "]";
            }
        } else {
            VSOMEIP_ERROR_P << "Failed due to a missing sender";
        }
    }
}

void routing_manager_client::unsubscribe(client_t _client, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                         event_t _event) {

    (void)_client;

    major_version_t its_major{ANY_MAJOR};
    {
        {
            std::scoped_lock its_service_guard(consumer_mutex_);
            // Read before the subscription is dropped below - afterwards the major is no longer deducible.
            its_major = find_subscribed_major(_service, _instance, its_service_guard);
            remove_pending_subscription(_service, _instance, _eventgroup, _event, its_service_guard);

            // Cleanup consumed_events_ subscription state and initial notification flags
            auto its_si = consumed_events_.find({_service, _instance});
            if (its_si != consumed_events_.end()) {
                if (_event == ANY_EVENT) {
                    for (auto& [ev_id, entry] : its_si->second) {
                        entry.subscriptions_.erase(_eventgroup);
                    }
                    std::erase_if(its_si->second, [](const auto& kv) { return !kv.second.event_ && kv.second.subscriptions_.empty(); });
                } else {
                    auto found_entry = its_si->second.find(_event);
                    if (found_entry != its_si->second.end()) {
                        auto& entry = found_entry->second;
                        entry.subscriptions_.erase(_eventgroup);
                        if (!entry.event_ && entry.subscriptions_.empty()) {
                            its_si->second.erase(found_entry);
                        }
                    }
                }
            }
        }
        // Resolve the target endpoint before acquiring mutex_
        auto its_target_client = find_local_client(_service, _instance);
        auto its_target = find_consumer_ep(its_target_client);
        std::scoped_lock lock{mutex_};
        if (state_machine_->state() == routing_client_state_e::ST_REGISTERED) {
            client_t const its_client = state_machine_->client();

            auto cmd = protocol::create_unsubscribe_cmd(
                    its_client,
                    protocol::subscribe_data{.service_key_ = {.service = _service, .instance = _instance, .major = its_major},

                                             .eventgroup_ = _eventgroup,
                                             .event_ = _event,
                                             .pending_id_ = PENDING_SUBSCRIPTION_ID});
            if (its_target) {
                if (!its_target->send(cmd)) {
                    VSOMEIP_ERROR_P << "Failed to send UNSUBSCRIBE to client 0x" << hex4(its_target_client) << " for [" << hex4(_service)
                                    << "." << hex4(_instance) << "." << hex4(_eventgroup) << "." << hex4(_event) << "]";
                }
            } else {
                if (its_target_client != VSOMEIP_ROUTING_CLIENT) {
                    VSOMEIP_WARNING_P << "Could not find endpoint for client 0x" << hex4(its_target_client) << ", sending to the router";
                }
                if (sender_) {
                    if (!sender_->send(cmd)) {
                        VSOMEIP_ERROR_P << "Failed to send UNSUBSCRIBE to the router for [" << hex4(_service) << "." << hex4(_instance)
                                        << "." << hex4(_eventgroup) << "." << hex4(_event) << "]";
                    }
                } else {
                    VSOMEIP_ERROR_P << "Failed due to a missing sender";
                }
            }
        }
    }
}

void routing_manager_client::on_message(const byte_t* _data, length_t _size, const local_client_data& _peer_data) {
    protocol::command_header its_header{};
    uint32_t parsed_hdr_bytes = protocol::deserialize(its_header, _data, _size);
    if (parsed_hdr_bytes == 0) {
        VSOMEIP_ERROR_P << "Failed to deserialize command header, memory: " << utility::dump(_data, _size);
        return;
    }

    protocol::id_e its_id = its_header.id_;
    client_t const its_client = its_header.client_;

    bool is_from_routing = (_peer_data.id_ == VSOMEIP_ROUTING_CLIENT);
    if (!is_from_routing && _peer_data.id_ != its_client) {
        VSOMEIP_ERROR_P << "Client 0x" << hex4(get_client()) << " received a message with command " << its_id << " from "
                        << hex4(its_client) << " which doesn't match the bound client " << hex4(_peer_data.id_) << " ~> skip message!";
        return;
    }

    // commands expected from any client (routing or not)
    switch (its_id) {
    case protocol::id_e::SEND_ID: {
        if (std::shared_ptr<message_impl> its_message;
            protocol::deserialize(its_message, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            its_message->set_sec_client(_peer_data.sec_client_);
            its_message->set_env(_peer_data.env_);

            bool has_active_subscription{true};

            if (!is_from_routing) {
                if (utility::is_request(its_message->get_message_type())) {
                    // NOTE: its_header.client_ and message::get_client are different fields, the extra check is needed
                    if (its_message->get_client() != _peer_data.id_) {
                        VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(get_client()) << " received a request from client 0x"
                                      << hex4(its_message->get_client()) << " to service/instance/method "
                                      << hex4(its_message->get_service()) << "/" << hex4(its_message->get_instance()) << "/"
                                      << hex4(its_message->get_method()) << " which doesn't match the bound client 0x"
                                      << hex4(_peer_data.id_) << " ~> skip message!";
                        return;
                    }

                    if (VSOMEIP_SEC_OK
                        != get_security()->is_client_allowed_to_access_member(&_peer_data.sec_client_, its_message->get_service(),
                                                                              its_message->get_instance(), its_message->get_method())) {
                        VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_message->get_client())
                                      << " : routing_manager_client::on_message: " << hex4(its_message->get_client())
                                      << " isn't allowed to send a request to service/instance/method " << hex4(its_message->get_service())
                                      << "/" << hex4(its_message->get_instance()) << "/" << hex4(its_message->get_method())
                                      << " ~> Skip message!";
                        return;
                    }
                } else { // Notification or Response
                    // TODO for external security ports are checked.
                    // Notification and responses were originally send out by the "sender".
                    // With the refactoring towards client-server we have to temporarily "lie"
                    // to security about the port we received the message from...
                    auto sec_client = _peer_data.sec_client_;

                    // If port is VSOMEIP_SEC_PORT_UNUSED (0) the connection is over UDS.
                    // Subtracting 1 from 0 would wrap around to VSOMEIP_SEC_PORT_UNSET
                    // (0xFFFF) which is not a valid registered port
                    if (ntohs(_peer_data.sec_client_.port) != VSOMEIP_SEC_PORT_UNUSED) {
                        sec_client.port = htons(ntohs(_peer_data.sec_client_.port) - 1);
                    }

                    // Verifies security offer rule for messages (notifications and
                    // responses).
                    if (bool is_offer_access_ok = (VSOMEIP_SEC_OK
                                                   == get_security()->is_client_allowed_to_offer(&sec_client, its_message->get_service(),
                                                                                                 its_message->get_instance()));
                        !is_offer_access_ok) {
                        VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(get_client())
                                      << " : routing_manager_client::on_message: received a "
                                      << (utility::is_notification(its_message->get_message_type()) ? "notification" : "response")
                                      << " from client 0x" << hex4(_peer_data.id_) << " which does not offer service/instance/method "
                                      << hex4(its_message->get_service()) << "/" << hex4(its_message->get_instance()) << "/"
                                      << hex4(its_message->get_method()) << " ~> Skip message!";
                        return;
                    }

                    const bool is_notification = utility::is_notification(its_message->get_message_type());

                    if (is_notification) {
                        auto const my_sec_client = get_sec_client();
                        const bool is_access_member_ok = (VSOMEIP_SEC_OK
                                                          == get_security()->is_client_allowed_to_access_member(
                                                                  &my_sec_client, its_message->get_service(), its_message->get_instance(),
                                                                  its_message->get_method()));

                        if (!is_access_member_ok) {
                            VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_message->get_client())
                                          << " : routing_manager_client::on_message: " << hex4(get_client())
                                          << " : routing_manager_client::on_message: isn't allowed to receive a "
                                          << " notification from service/instance/method " << hex4(its_message->get_service()) << "/"
                                          << hex4(its_message->get_instance()) << "/" << hex4(its_message->get_method())
                                          << " respectively from client 0x" << hex4(_peer_data.id_) << " ~> Skip message!";
                            return;
                        }
                        has_active_subscription = cache_event_payload(its_message);
                    }
                }
            } else {
                if (!configuration_->is_remote_access_allowed()) {
                    // if the message is from routing manager, check if
                    // policy allows remote requests.
                    VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(get_client())
                                  << " : routing_manager_client::on_message: Security: Remote clients via routing manager with "
                                  << "client ID 0x" << hex4(its_client) << " are not allowed to communicate with service/instance/method "
                                  << hex4(its_message->get_service()) << "/" << hex4(its_message->get_instance()) << "/"
                                  << hex4(its_message->get_method()) << " respectively with client 0x" << hex4(get_client())
                                  << " ~> Skip message!";
                    return;
                } else if (utility::is_notification(its_message->get_message_type())) {
                    // As subscription is sent on eventgroup level, incoming remote event
                    // ID's need to be checked as well if remote clients are allowed and the
                    // local policy only allows specific events in the eventgroup to be
                    // received.

                    if (auto const my_sec_client = get_sec_client(); VSOMEIP_SEC_OK
                        != get_security()->is_client_allowed_to_access_member(&my_sec_client, its_message->get_service(),
                                                                              its_message->get_instance(), its_message->get_method())) {
                        VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(get_client()) << " : routing_manager_client::on_message: "
                                      << " isn't allowed to receive a notification from service/instance/event "
                                      << hex4(its_message->get_service()) << "/" << hex4(its_message->get_instance()) << "/"
                                      << hex4(its_message->get_method()) << " ~> Skip message!";
                        return;
                    }
                    has_active_subscription = cache_event_payload(its_message);
                }
            }

            if (client_side_logging_
                && (client_side_logging_filter_.empty()
                    || (1 == client_side_logging_filter_.count(std::make_tuple(its_message->get_service(), ANY_INSTANCE)))
                    || (1
                        == client_side_logging_filter_.count(std::make_tuple(its_message->get_service(), its_message->get_instance()))))) {
                trace::header its_header;
                if (its_header.prepare(nullptr, false, its_message->get_instance(), trace::protocol_e::unknown)) {
                    uint32_t offset = parsed_hdr_bytes + protocol::ipc_message_header::wire_size_;
                    if (offset < _size) {
                        tc_->trace(its_header.data_, VSOMEIP_TRACE_HEADER_SIZE, _data + offset, _size - offset);
                    }
                }
            }

            if (utility::is_notification(its_message->get_message_type()) && !has_active_subscription) {
                // Log the eventgroups the lookup was done against: a mismatch with the subscribed eventgroup explains the drop.
                std::stringstream its_eventgroups;
                bool is_placeholder{false};
                if (auto its_event =
                            find_consumed_event(its_message->get_service(), its_message->get_instance(), its_message->get_method())) {
                    is_placeholder = its_event->is_cache_placeholder();
                    for (const auto eg : its_event->get_eventgroups()) {
                        its_eventgroups << (its_eventgroups.tellp() > 0 ? "," : "") << hex4(eg);
                    }
                }
                VSOMEIP_WARNING_P << "Client 0x" << hex4(get_client()) << " [" << hex4(its_message->get_service()) << "."
                                  << hex4(its_message->get_instance()) << "." << hex4(its_message->get_method()) << "] from "
                                  << hex4(_peer_data.id_) << ": notification dropped, no matching subscription (eventgroups={"
                                  << its_eventgroups.str() << "}, placeholder=" << std::boolalpha << is_placeholder << ")";
                return;
            }

            host_->on_message(std::move(its_message));

        } else {
            VSOMEIP_ERROR_P << "Send command deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::PING_ID: {
        VSOMEIP_INFO << "PING(" << hex4(get_client()) << ")";
        send_pong();
        return;
    }
    case protocol::id_e::SUBSCRIBE_ID: {
        if (protocol::subscribe_with_filter_data its_data;
            protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            auto its_service = its_data.data_.service_key_.service;
            auto its_instance = its_data.data_.service_key_.instance;
            auto its_eventgroup = its_data.data_.eventgroup_;
            auto its_major = its_data.data_.service_key_.major;
            auto its_event = its_data.data_.event_;
            auto its_pending_id = its_data.data_.pending_id_;
            auto its_filter = its_data.filter_;

            if (its_pending_id != PENDING_SUBSCRIPTION_ID) {
                std::scoped_lock lock{provider_mutex_};
                if (auto its_info = offered_services_.find({.key_ = {its_service, its_instance, its_major}, .minor_version_ = ANY_MINOR});
                    its_info) {
                    // Remote subscriber: Notify routing manager initially + count subscribes
                    auto self = shared_from_this();
                    host_->on_subscription(
                            its_service, its_instance, its_eventgroup, its_client, &_peer_data.sec_client_, _peer_data.env_, true,
                            [this, self, its_client, its_service, its_instance, its_eventgroup, its_event, its_filter, its_pending_id,
                             its_major, its_generation = _peer_data.lc_token_](const bool _subscription_accepted) {
                                // lock before asking for the token to ensure that an intermediate clean-up is honored
                                std::scoped_lock its_lock{provider_mutex_};
                                // remote subscriptions have to go through the router. If there is some lc change in the sender, all
                                // former subscriptions need to be dropped (the router will re-subscribe)
                                if (its_generation != lc_count_) {
                                    VSOMEIP_INFO << "SUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "."
                                                 << hex4(its_instance) << "." << hex4(its_eventgroup) << ":" << hex4(its_event)
                                                 << "] router connection superseded, discarding stale continuation.";
                                    return;
                                }
                                uint32_t its_count(0);
                                bool const is_inserted = _subscription_accepted
                                        && insert_subscription(its_service, its_instance, its_eventgroup, its_event, its_filter,
                                                               VSOMEIP_ROUTING_CLIENT, its_lock);
                                if (is_inserted) {
                                    // NOTE: order matters, send ACK _after_ inserting the subscription
                                    send_subscribe_ack(its_client, its_service, its_instance, its_eventgroup, its_event, its_pending_id,
                                                       its_lock);
                                    notify_remote_initially(its_service, its_instance, its_eventgroup, its_lock);

                                    its_count = get_remote_subscriber_count(its_service, its_instance, its_eventgroup, true, its_lock);
                                } else {
                                    send_subscribe_nack(its_client, its_service, its_instance, its_eventgroup, its_event, its_pending_id,
                                                        its_lock);
                                }
                                VSOMEIP_INFO << "SUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance)
                                             << "." << hex4(its_eventgroup) << ":" << hex4(its_event) << ":"
                                             << static_cast<uint16_t>(its_major) << "] " << (is_inserted ? "accepted." : "not accepted.")
                                             << " id=" << hex4(its_pending_id) << " subscribers=" << its_count;
                            });
                } else {
                    send_subscribe_nack(its_client, its_service, its_instance, its_eventgroup, its_event, its_pending_id, lock);
                }
            } else { // local subscription
                if (!is_from_routing) {
                    if (its_event == ANY_EVENT) {
                        if (!is_subscribe_to_any_event_allowed(&_peer_data.sec_client_, its_client, its_service, its_instance,
                                                               its_eventgroup, true)) {
                            VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_client)
                                          << " : routing_manager_client::on_message: isn't allowed to subscribe to"
                                          << " service/instance/event " << hex4(its_service) << "/" << hex4(its_instance)
                                          << "/ANY_EVENT which violates the security policy ~> Skip subscribe!";
                            return;
                        }
                    } else {
                        if (VSOMEIP_SEC_OK
                            != get_security()->is_client_allowed_to_access_member(&_peer_data.sec_client_, its_service, its_instance,
                                                                                  its_event)) {
                            VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_client)
                                          << " : routing_manager_client::on_message: " << " subscribes to service/instance/event "
                                          << hex4(its_service) << "/" << hex4(its_instance) << "/" << its_event
                                          << " which violates the security policy ~> Skip subscribe!";
                            return;
                        }
                    }
                } else {
                    if (!configuration_->is_remote_access_allowed()) {
                        VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(its_client)
                                      << " : routing_manager_client::on_message: " << hex4(its_client)
                                      << "Routing manager with client ID 0x" << hex4(its_client)
                                      << " isn't allowed to subscribe to service/instance/event " << hex4(its_service) << "/"
                                      << hex4(its_instance) << "/" << its_event << " respectively to client 0x" << hex4(get_client())
                                      << " ~> Skip Subscribe!";
                        return;
                    }
                }

                std::scoped_lock lock{provider_mutex_};
                auto self = shared_from_this();
                if (auto its_provided = its_event != ANY_EVENT ? find_provided_event(its_service, its_instance, its_event, lock) : nullptr;
                    its_provided && !its_provided->accepts(its_eventgroup)) {
                    // can never be served: nack without asking the application, which would count a subscriber that is not stored
                    VSOMEIP_ERROR_P << "SUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance) << "."
                                    << hex4(its_eventgroup) << ":" << hex4(its_event) << ":" << static_cast<uint16_t>(its_major)
                                    << "] event offered with eventgroups={" << hex4_list(its_provided->groups()) << "}, not accepted.";
                    send_subscribe_nack(its_client, its_service, its_instance, its_eventgroup, its_event, PENDING_SUBSCRIPTION_ID, lock);
                } else if (auto its_info =
                                   offered_services_.find({.key_ = {its_service, its_instance, its_major}, .minor_version_ = ANY_MINOR});
                           its_info) {
                    host_->on_subscription(
                            its_service, its_instance, its_eventgroup, its_client, &_peer_data.sec_client_, _peer_data.env_, true,
                            [this, self, its_client, its_filter, its_pending_id, its_service, its_instance, its_eventgroup, its_event,
                             its_major, its_generation = _peer_data.lc_token_](const bool _subscription_accepted) {
                                // lock before asking for the token to ensure that an intermediate clean-up is honored
                                std::scoped_lock its_lock{provider_mutex_};
                                // a peer subscription needs to be bound to the peers connection -> use the corresponding token for
                                // this client id
                                if (its_generation != provider_token(its_client, its_lock)) {
                                    VSOMEIP_INFO << "SUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "."
                                                 << hex4(its_instance) << "." << hex4(its_eventgroup) << ":" << hex4(its_event)
                                                 << "] client connection superseded, discarding stale continuation.";
                                    return;
                                }
                                bool const is_inserted = _subscription_accepted
                                        && insert_subscription(its_service, its_instance, its_eventgroup, its_event, its_filter, its_client,
                                                               its_lock);
                                if (!is_inserted) {
                                    send_subscribe_nack(its_client, its_service, its_instance, its_eventgroup, its_event,
                                                        PENDING_SUBSCRIPTION_ID, its_lock);
                                } else {
                                    // NOTE: order matters, send ACK _after_ inserting
                                    // the subscription
                                    send_subscribe_ack(its_client, its_service, its_instance, its_eventgroup, its_event,
                                                       PENDING_SUBSCRIPTION_ID, its_lock);
                                    notify_one_current_value(its_client, its_service, its_instance, its_eventgroup, its_event, its_lock);
                                }

                                VSOMEIP_INFO << "SUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance)
                                             << "." << hex4(its_eventgroup) << ":" << hex4(its_event) << ":"
                                             << static_cast<uint16_t>(its_major) << "] " << std::boolalpha
                                             << (its_pending_id != PENDING_SUBSCRIPTION_ID)
                                             << (is_inserted ? " accepted" : " not accepted");
                            });
                } else {
                    send_subscribe_nack(its_client, its_service, its_instance, its_eventgroup, its_event, PENDING_SUBSCRIPTION_ID, lock);
                }
            }
            VSOMEIP_INFO << "SUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance) << "."
                         << hex4(its_eventgroup) << ":" << hex4(its_event) << ":" << static_cast<uint16_t>(its_major) << "] "
                         << std::boolalpha << (its_pending_id != PENDING_SUBSCRIPTION_ID);
        } else {
            VSOMEIP_ERROR_P << "Subscribe command deserialization failed:" << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::UNSUBSCRIBE_ID: {
        if (protocol::subscribe_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            auto its_service = its_data.service_key_.service;
            auto its_instance = its_data.service_key_.instance;
            auto its_eventgroup = its_data.eventgroup_;
            auto its_event = its_data.event_;
            auto its_pending_id = its_data.pending_id_;

            // Notify user asynchronously (informational only; unsubscription cannot be rejected)
            host_->on_subscription(
                    its_service, its_instance, its_eventgroup, its_client, &_peer_data.sec_client_, _peer_data.env_, false,
                    [this, self = shared_from_this(), its_pending_id, its_client, its_service, its_instance, its_eventgroup, its_event,
                     its_generation = _peer_data.lc_token_](bool) {
                        // lock before asking for the token to ensure that an intermediate clean-up is honored
                        std::scoped_lock its_lock{provider_mutex_};
                        if (its_generation
                            != (its_pending_id != PENDING_SUBSCRIPTION_ID ? lc_count_.load() : provider_token(its_client, its_lock))) {
                            VSOMEIP_INFO << "UNSUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance)
                                         << "." << hex4(its_eventgroup) << ":" << hex4(its_event) << "] " << std::boolalpha
                                         << (its_pending_id != PENDING_SUBSCRIPTION_ID)
                                         << " client connection superseded, discarding stale continuation.";
                            return;
                        }
                        uint32_t its_remote_subscriber_count(0);
                        if (its_pending_id == PENDING_SUBSCRIPTION_ID) {
                            // Local subscriber: withdraw subscription
                            unsubscribe_base(its_client, its_service, its_instance, its_eventgroup, its_event, its_lock);
                        } else {
                            // Remote subscriber: withdraw subscription only if no more remote subscriber exists
                            its_remote_subscriber_count =
                                    get_remote_subscriber_count(its_service, its_instance, its_eventgroup, false, its_lock);
                            if (!its_remote_subscriber_count) {
                                unsubscribe_base(VSOMEIP_ROUTING_CLIENT, its_service, its_instance, its_eventgroup, its_event, its_lock);
                            }
                            auto const its_major = find_offered_major(its_service, its_instance, its_lock);
                            std::scoped_lock lock{mutex_};
                            if (sender_) {
                                if (!sender_->send(protocol::create_unsubscribe_ack_cmd(
                                            state_machine_->client(),
                                            {.service = its_service, .instance = its_instance, .major = its_major}, its_eventgroup,
                                            its_pending_id))) {
                                    VSOMEIP_ERROR << VSOMEIP_LOG_PREFIX << "::on_message(UNSUBSCRIBE): Failed to send UNSUBSCRIBE_ACK"
                                                  << " for [" << hex4(its_service) << "." << hex4(its_instance) << "."
                                                  << hex4(its_eventgroup) << "]";
                                }
                            } else {
                                VSOMEIP_ERROR << VSOMEIP_LOG_PREFIX << "::on_message(UNSUBSCRIBE): Failed due to a missing sender";
                            }
                        }
                        VSOMEIP_INFO << "UNSUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance)
                                     << "." << hex4(its_eventgroup) << "." << hex4(its_event) << "] " << std::boolalpha
                                     << (its_pending_id != PENDING_SUBSCRIPTION_ID) << " subscribers=" << its_remote_subscriber_count;
                    });
            VSOMEIP_INFO << "UNSUBSCRIBE(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance) << "."
                         << hex4(its_eventgroup) << "." << hex4(its_event) << "] " << std::boolalpha
                         << (its_pending_id != PENDING_SUBSCRIPTION_ID);

        } else {
            VSOMEIP_ERROR_P << "Unsubscribe command deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::SUBSCRIBE_NACK_ID: {
        if (protocol::subscribe_answer_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            on_subscribe_outcome(its_data.subscriber_, its_data.service_key_.service, its_data.service_key_.instance, its_data.eventgroup_,
                                 its_data.event_, subscription_outcome_e::REJECTED);
            VSOMEIP_INFO << "SUBSCRIBE NACK(" << hex4(its_client) << "): [" << its_data.service_key_ << "." << hex4(its_data.eventgroup_)
                         << "." << hex4(its_data.event_) << "]";
        } else {
            VSOMEIP_ERROR_P << "Subscribe nack command deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::SUBSCRIBE_ACK_ID: {
        if (protocol::subscribe_answer_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            on_subscribe_outcome(its_data.subscriber_, its_data.service_key_.service, its_data.service_key_.instance, its_data.eventgroup_,
                                 its_data.event_, subscription_outcome_e::OK);
            VSOMEIP_INFO << "SUBSCRIBE ACK(" << hex4(its_client) << "): [" << its_data.service_key_ << "." << hex4(its_data.eventgroup_)
                         << "." << hex4(its_data.event_) << "]";
        } else {
            VSOMEIP_ERROR_P << "Subscribe ack command deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::CONFIG_ID: {
        std::vector<std::pair<std::string, std::string>> its_configs;
        protocol::deserialize(its_configs, _data + parsed_hdr_bytes, its_header.length_);
        for (auto const& [key, value] : its_configs) {
            if (key == "hostname") {
                lazy_load(value);
                break; // break inner loop
            }
        }
        return;
    }
    default:
        // probably a router command, keep going
        break;
    }

    if (!is_from_routing) {
        VSOMEIP_ERROR_P << "Client 0x" << hex4(get_client()) << " received a message with command " << its_id << " from 0x"
                        << hex4(its_client) << " which is not the router!";
        return;
    }

#ifndef VSOMEIP_DISABLE_SECURITY
    bool is_internal_policy_update = false;
#endif
    switch (its_id) {
    case protocol::id_e::ASSIGN_CLIENT_ACK_ID: {
        if (protocol::assign_client_ack_data its_data;
            protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            on_client_assign_ack(its_data.assigned_, its_data.session_, !_peer_data.routing_address_.is_unspecified(), its_data.policies_);
        } else {
            VSOMEIP_ERROR_P << "Assign client ack command deserialization failed memory: " << utility::dump(_data, _size);
            // If it fails early, tear the
            // sender down so it restarts registration
            std::scoped_lock lock{mutex_};
            if (sender_) {
                sender_->request_cleanup(true);
            }
        }
        return;
    }
    case protocol::id_e::ROUTING_INFO_ID: {
        on_routing_info(_data + parsed_hdr_bytes, _size - parsed_hdr_bytes);
        return;
    }
    case protocol::id_e::EXPIRE_ID: {
        if (protocol::subscribe_data its_data; protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            auto its_service = its_data.service_key_.service;
            auto its_instance = its_data.service_key_.instance;
            auto its_eventgroup = its_data.eventgroup_;
            auto its_event = its_data.event_;
            auto its_pending_id = its_data.pending_id_;

            host_->on_subscription(
                    its_service, its_instance, its_eventgroup, its_client, &_peer_data.sec_client_, _peer_data.env_, false,
                    [this, self = shared_from_this(), its_pending_id, its_client, its_service, its_instance, its_eventgroup, its_event,
                     lc_token = _peer_data.lc_token_](bool) {
                        // lock before asking for the token to ensure that an intermediate clean-up is honored
                        std::scoped_lock its_lock{provider_mutex_};
                        // expire commands are only send from the router -> check validity of the "sender_"
                        if (lc_token != lc_count_) {
                            VSOMEIP_INFO << "EXPIRED SUBSCRIPTION(" << hex4(its_client) << "): [" << hex4(its_service) << "."
                                         << hex4(its_instance) << "." << hex4(its_eventgroup) << ":" << hex4(its_event)
                                         << "] router connection superseded, discarding stale continuation.";
                            return;
                        }
                        uint32_t its_remote_subscriber_count{0};
                        if (its_pending_id == PENDING_SUBSCRIPTION_ID) {
                            // Local subscriber: withdraw subscription
                            unsubscribe_base(its_client, its_service, its_instance, its_eventgroup, its_event, its_lock);
                        } else {
                            // Remote subscriber: withdraw subscription only if no more remote subscriber exists
                            its_remote_subscriber_count =
                                    get_remote_subscriber_count(its_service, its_instance, its_eventgroup, false, its_lock);
                            if (!its_remote_subscriber_count) {
                                unsubscribe_base(VSOMEIP_ROUTING_CLIENT, its_service, its_instance, its_eventgroup, its_event, its_lock);
                            }
                        }
                        VSOMEIP_INFO << "EXPIRED SUBSCRIPTION(" << hex4(its_client) << "): [" << hex4(its_service) << "."
                                     << hex4(its_instance) << "." << hex4(its_eventgroup) << "." << hex4(its_event) << "] "
                                     << std::boolalpha << (its_pending_id != PENDING_SUBSCRIPTION_ID) << " " << its_remote_subscriber_count;
                    });

            VSOMEIP_INFO << "EXPIRED SUBSCRIPTION(" << hex4(its_client) << "): [" << hex4(its_service) << "." << hex4(its_instance) << "."
                         << hex4(its_eventgroup) << "." << hex4(its_event) << "] " << std::boolalpha
                         << (its_pending_id != PENDING_SUBSCRIPTION_ID);
        } else {
            VSOMEIP_ERROR_P << "Expire deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::OFFERED_SERVICES_RESPONSE_ID: {
        auto const its_payload_size = _size - parsed_hdr_bytes;
        if (std::vector<protocol::service_data> its_services;
            its_payload_size == 0 || protocol::deserialize(its_services, _data + parsed_hdr_bytes, its_payload_size)) {
            on_offered_services_info(its_services);
        } else {
            VSOMEIP_ERROR_P << "Offered services response command deserialization failed, memory: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::RESEND_PROVIDED_EVENTS_ID: {
        if (pending_remote_offer_id_t its_remote_offer_id;
            protocol::deserialize(its_remote_offer_id, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            resend_provided_event_registrations();

            std::scoped_lock lock{mutex_};
            if (sender_) {
                if (sender_->send(protocol::create_resend_provided_events_cmd(state_machine_->client(), its_remote_offer_id))) {
                    VSOMEIP_INFO << "RESEND_PROVIDED_EVENTS(" << hex4(its_client) << ")";
                } else {
                    VSOMEIP_ERROR_P << "Failed to send RESEND_PROVIDED_EVENTS for client 0x" << hex4(its_client);
                }
            } else {
                VSOMEIP_WARNING_P << "Failed due to a missing sender";
            }
        } else {
            VSOMEIP_ERROR_P << "Resend provided events command deserialization failed, memory: " << utility::dump(_data, _size);
        }
        return;
    }
#ifndef VSOMEIP_DISABLE_SECURITY
    case protocol::id_e::UPDATE_SECURITY_POLICY_INT_ID:
        is_internal_policy_update = true;
        [[fallthrough]];
    case protocol::id_e::UPDATE_SECURITY_POLICY_ID: {
        if (protocol::update_security_policy_data its_data;
            protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            if (apply_security_policy_update(its_data, is_internal_policy_update)) {
                std::scoped_lock lock{mutex_};
                if (sender_) {
                    if (!sender_->send(
                                protocol::create_update_security_policy_response_cmd(state_machine_->client(), its_data.update_id_))) {
                        VSOMEIP_ERROR_P << "Failed to send UPDATE_SECURITY_POLICY_RESPONSE for update id " << its_data.update_id_;
                    }
                } else {
                    VSOMEIP_ERROR_P << "Failed due to a missing sender";
                }
            }
        } else {
            VSOMEIP_ERROR << "vSomeIP Security: Policy deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::REMOVE_SECURITY_POLICY_ID: {
        if (protocol::remove_security_policy_data its_data;
            protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {

            uid_t its_uid(its_data.uid_);
            gid_t its_gid(its_data.gid_);

            if (get_policy_manager()->is_policy_removal_allowed(its_uid)) {
                get_policy_manager()->remove_security_policy(its_uid, its_gid);
                std::scoped_lock lock{mutex_};
                if (sender_) {
                    if (!sender_->send(
                                protocol::create_remove_security_policy_response_cmd(state_machine_->client(), its_data.update_id_))) {
                        VSOMEIP_ERROR_P << "Failed to send REMOVE_SECURITY_POLICY_RESPONSE for uid/gid " << its_uid << "/" << its_gid;
                    }
                } else {
                    VSOMEIP_ERROR_P << "Failed due to a missing sender";
                }
            }
        } else {
            VSOMEIP_ERROR_P << "Remove security policy command deserialization failed, memory: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::DISTRIBUTE_SECURITY_POLICIES_ID: {
        if (std::vector<std::shared_ptr<policy>> its_data;
            protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            for (auto p : its_data) {
                uid_t its_uid;
                gid_t its_gid;
                p->get_uid_gid(its_uid, its_gid);

                if (get_policy_manager()->is_policy_update_allowed(its_uid, p)) {
                    get_policy_manager()->update_security_policy(its_uid, its_gid, p);
                }
            }
        } else {
            VSOMEIP_ERROR_P << "Distribute security policies command deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
    case protocol::id_e::UPDATE_SECURITY_CREDENTIALS_ID: {
        if (std::vector<std::pair<uid_t, gid_t>> its_data;
            protocol::deserialize(its_data, _data + parsed_hdr_bytes, _size - parsed_hdr_bytes)) {
            on_update_security_credentials(its_data);
        } else {
            VSOMEIP_ERROR_P << "Update security credentials command deserialization failed: " << utility::dump(_data, _size);
        }
        return;
    }
#endif // !VSOMEIP_DISABLE_SECURITY
    default:
        VSOMEIP_ERROR_P << "Unknown router command " << its_id << ", memory: " << utility::dump(_data, _size);
        return;
    }
}

void routing_manager_client::on_routing_info(const byte_t* _data, uint32_t _size) {
    std::vector<protocol::routing_info_entry_data> its_entries;
    if (protocol::deserialize(its_entries, _data, _size) == 0) {
        VSOMEIP_ERROR_P << "Deserializing routing info command entries failed, memory: " << utility::dump(_data, _size);
        return;
    }

    for (const auto& e : its_entries) {
        auto its_client = e.client_;
        switch (e.type_) {
        case protocol::routing_info_entry_type_e::RIE_ADD_SERVICE_INSTANCE: {
            boost::asio::ip::address its_address = e.address_;
            port_t its_port = e.port_;
            if (!its_address.is_unspecified()) {
                // remove client (and endpoints!) at same address/port
                // as address/port are unique and that definitely means the client no longer exists
                if (client_t old_client = get_client_by_address(its_address, its_port);
                    old_client != VSOMEIP_CLIENT_UNSET && old_client != its_client) {
                    VSOMEIP_INFO_P << "Old client 0x" << hex4(old_client) << " removed due to new client 0x" << hex4(its_client) << " @ "
                                   << its_address.to_string() + ":" << its_port;

                    // Drop old_client's stale consumer entry; its endpoint's cleanup handler retires
                    // the services and re-requests them. If no endpoint was ever created there is
                    // nothing to tear down, this entry overwrites the stale availability
                    if (auto its_stale_ep = find_consumer_ep(old_client); its_stale_ep) {
                        its_stale_ep->request_cleanup(true);
                    }

                    // Drop old_client's stale provider entry only if that endpoint is still bound to old_client.
                    std::scoped_lock provider_lock{provider_mutex_};
                    if (auto its_provider_ep =
                                find_provider_endpoint_by_address(its_address, static_cast<port_t>(its_port + 1), provider_lock);
                        its_provider_ep && its_provider_ep->connected_client() == old_client) {
                        VSOMEIP_INFO_P << "Dropping stale provider endpoint of old client 0x" << hex4(old_client) << " @ "
                                       << its_address.to_string() << ":" << static_cast<port_t>(its_port + 1);
                        its_provider_ep->request_cleanup(true);
                    }
                }
            }

            std::optional<vsomeip_sec_client_t> its_reported_sec_client;
            if (its_client != VSOMEIP_ROUTING_CLIENT && (e.uid_ != ANY_UID || e.gid_ != ANY_GID)) {
                its_reported_sec_client = vsomeip_sec_client_t{};
                its_reported_sec_client->user = e.uid_;
                its_reported_sec_client->group = e.gid_;
                if (its_address.is_unspecified()) {
                    its_reported_sec_client->port = VSOMEIP_SEC_PORT_UNUSED; // local (UDS) offerer
                } else {
                    its_reported_sec_client->host = htonl(e.address_.to_uint()); // remote/guest (TCP) offerer
                    its_reported_sec_client->port = htons(its_port);
                }

                // The host is the trusted source for a client's credentials (it reads them off that
                // client's routing connection). If it now reports a different identity for the same
                // client id than we previously cached, the id was reused by a new client
                bool identity_changed{false};
                {
                    std::scoped_lock its_lock(consumer_mutex_);
                    if (auto it = consumer_.find(its_client); it != consumer_.end() && it->second.sec_client_
                        && (it->second.sec_client_->user != its_reported_sec_client->user
                            || it->second.sec_client_->group != its_reported_sec_client->group)) {
                        identity_changed = true;
                    }
                }
                if (identity_changed) {
                    VSOMEIP_INFO_P << "Client 0x" << hex4(get_client()) << " was told that client 0x" << hex4(its_client)
                                   << " now has a different security identity (uid/gid=" << its_reported_sec_client->user << "/"
                                   << its_reported_sec_client->group << ") -> treating as a new client, dropping stale state.";
                    cleanup_client(its_client, true, connection_role_e::consumer);
                }
            }

            std::vector<subscription_data_t> collected_subscriptions;
            {
                std::scoped_lock its_lock(consumer_mutex_);
                auto& data = consumer_[its_client];
                data.address_ = its_address;
                data.port_ = its_port;
                if (its_reported_sec_client) {
                    data.sec_client_ = its_reported_sec_client;
                }
                for (const auto& s : e.services_) {
                    const auto its_service(s.key_.service);
                    const auto its_instance(s.key_.instance);
                    const auto its_major(s.key_.major);
                    const auto its_minor(s.minor_version_);

                    // Ignore a stale RIE_ADD for a service this client no longer requests (e.g. it
                    // was in flight when release_service() ran).
                    auto const requested = [&](instance_t _instance) {
                        protocol::service_data const sd{.key_ = {.service = its_service, .instance = _instance, .major = ANY_MAJOR},
                                                        .minor_version_ = ANY_MINOR};
                        return requests_.contains(sd);
                    };
                    if (!requested(its_instance) && !requested(ANY_INSTANCE)) {
                        VSOMEIP_WARNING_P << "Ignoring routing_info RIE_ADD in client 0x" << hex4(get_client()) << " for released service ["
                                          << hex4(its_service) << "." << hex4(its_instance) << "]";
                        continue;
                    }

                    const bool newly_available = available_services_.add(its_service, its_instance, its_major, its_minor, its_client);
                    if (newly_available) {
                        host_->on_availability(its_service, its_instance, availability_state_e::AS_AVAILABLE, its_major, its_minor);
                        VSOMEIP_INFO << "ON_AVAILABLE(" << hex4(get_client()) << "): [" << hex4(its_service) << "." << hex4(its_instance)
                                     << ":" << int(its_major) << "." << its_minor << "]";
                        collect_pending_subscriptions(its_service, its_instance, its_major, collected_subscriptions, its_lock);
                    } else {
                        VSOMEIP_WARNING_P << "Received routing_info in client 0x" << hex4(get_client())
                                          << " for an already available service [" << hex4(its_service) << "." << hex4(its_instance) << ":"
                                          << int(its_major) << "." << its_minor << "] ~> ignoring duplicate.";
                    }
                }
            }
            if (!collected_subscriptions.empty()) {
                client_t const its_own_client = get_registered_client();
                for (auto const& sub : collected_subscriptions) {
                    const auto& [its_service, its_instance] = sub.service_instance_;
                    send_subscribe(its_own_client, its_service, its_instance, sub.eventgroup_, sub.major_, sub.event_, sub.filter_);
                }
            }
            break;
        }

        case protocol::routing_info_entry_type_e::RIE_DELETE_SERVICE_INSTANCE: {
            std::scoped_lock its_lock(consumer_mutex_);
            for (const auto& s : e.services_) {
                const bool was_available = available_services_.remove(s.key_.service, s.key_.instance, s.key_.major);
                on_stop_offer_service(s.key_.service, s.key_.instance, s.key_.major, s.minor_version_, was_available, its_lock);
            }
            break;
        }

        default:
            VSOMEIP_ERROR_P << "Unknown routing info entry type (" << static_cast<int>(e.type_) << ")";
            break;
        }
    }
}

void routing_manager_client::on_offered_services_info(std::vector<protocol::service_data> const& _services) {

    std::vector<std::pair<service_t, instance_t>> its_offered_services_info;
    its_offered_services_info.reserve(_services.size());

    for (const auto& s : _services) {
        its_offered_services_info.push_back(std::make_pair(s.key_.service, s.key_.instance));
    }

    host_->on_offered_services_info(its_offered_services_info);
}

void routing_manager_client::reconnect() {
    {
        // as a first step ensure that any in-flight endpoint
        // will be dropped
        std::scoped_lock provider_lock(provider_mutex_);
        ++provider_token_;
    }
    {
        // No further routing info arrives as the sender was stopped before reconnecting.
        // Drop the routing info for which no consumer endpoint was created, so that a racing subscribe or
        // request can no longer create one once the consumer endpoints flush begins.
        // The entries with an endpoint are kept.
        std::scoped_lock consumer_lock{consumer_mutex_};
        for (auto it = consumer_.begin(); it != consumer_.end();) {
            if (!it->second.ep_) {
                auto removed = available_services_.remove_all_for_client(it->first);
                for (auto const& [its_service, its_instance, its_major, its_minor, its_client] : removed) {
                    on_stop_offer_service(its_service, its_instance, its_major, its_minor, true, consumer_lock);
                }
                it = consumer_.erase(it);
            } else {
                ++it;
            }
        }
    }
    {
        std::scoped_lock lock{mutex_};
        // ensure that no further connections will be added to the list of endpoints
        if (routing_mode_ != routing_mode_e::UDS_ONLY) {
            // tcp needs to claim a port to ensure that the sender is not
            // blocking a wrong port
            if (tcp_receiver_) {
                // stop accepting connections + stop existing connections,
                // but don't close the socket to not free the claimed port.
                tcp_receiver_->halt();
            } else {
                // TODO this might end up looping forever, if the network is assumed
                // to be down. How to break out of this loop in case of "stop" ?
                tcp_receiver_ = ep_mgr_->create_local_server(transport_protocol_e::TCP);
            }
        }

        if (uds_receiver_) {
            uds_receiver_->stop();
            uds_receiver_ = nullptr;
        }
    }

    auto when_provider_cleaned = reconnect_request_cleanup_provider();
    if (!when_provider_cleaned) {
        return;
    }
    auto when_consumer_cleaned = reconnect_request_cleanup_consumer();
    if (!when_consumer_cleaned) {
        return;
    }
    async::when_all(when_provider_cleaned, when_consumer_cleaned).then([weak_self = weak_from_this()] {
        if (auto self = weak_self.lock(); self) {
            // The finish reconnect can be cancelled if we receive a stop before all endpoints are stopped
            self->finish_reconnect();
        }
    });
}

void routing_manager_client::finish_reconnect() {
    // Clean-up Phase
    //
    {
        std::scoped_lock provider_lock(provider_mutex_);
        clear_remote_subscriptions(provider_lock);
        cleanup_subscriber(provider_lock);
        ++lc_count_;
    }

    {
        std::scoped_lock lock{consumer_mutex_};
        // it is not guaranteed that all routing data was used for creating an endpoint
        // therefore it is better to remove the whole set, without a dependency to
        // a client id.
        auto removed = available_services_.clear();
        for (auto const& [service, instance, major, minor, client] : removed) {
            on_stop_offer_service(service, instance, major, minor, true, lock);
        }
        // the teardowns above erased only the entries that had an endpoint
        consumer_.clear();
    }

    // Restart Phase
    //
    VSOMEIP_INFO_P << "Application/Client 0x" << hex4(get_client()) << ": Reconnecting to routing manager.";
    {
        std::scoped_lock lock{mutex_};
        host_->on_state(state_type_e::ST_DEREGISTERED);
        create_sender(lock);
    }
}

void routing_manager_client::send_pong() const {
    std::scoped_lock lock{mutex_};
    if (auto state = state_machine_->state();
        is_value(state).any_of(routing_client_state_e::ST_REGISTERED, routing_client_state_e::ST_REGISTERING)) {
        client_t const its_client = state_machine_->client();
        if (sender_) {
            if (!sender_->send(protocol::create_pong_cmd(its_client))) {
                VSOMEIP_ERROR_P << "Failed to send PONG for client 0x" << hex4(its_client);
            }
        } else {
            VSOMEIP_ERROR_P << "Failed due to a missing sender";
        }
    } else {
        VSOMEIP_WARNING_P << "Pong command for Client 0x" << hex4(get_client()) << get_client()
                          << " not dispatched due to unexpected state: " << state;
    }
}

bool routing_manager_client::send_request_services(std::span<protocol::service_data const> _requests,
                                                   [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    if (!_requests.size()) {
        return true;
    }

    // Caller holds mutex_
    if (sender_) {
        if (!sender_->send(protocol::create_request_service_cmd(state_machine_->client(), _requests))) {
            for (protocol::service_data const& request : _requests) {
                VSOMEIP_ERROR_P << "Failed to send REQUEST_SERVICE for service " << request;
            }
            return false;
        }
        return true;
    } else {
        VSOMEIP_ERROR_P << "Failed due to a missing sender";
        return false;
    }
}

bool routing_manager_client::send_event_registrations(client_t _client, std::span<protocol::register_event_data const> _registrations,
                                                      [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    // Nothing to register: avoid emitting an empty REGISTER_EVENT command
    if (_registrations.empty()) {
        return true;
    }

    if (sender_) {
        if (!sender_->send(protocol::create_register_events_cmd(_client, _registrations))) {
            VSOMEIP_ERROR_P << "Failed to send REGISTER_EVENT with " << _registrations.size() << " event(s) for client 0x" << hex4(_client);
            return false;
        }
        return true;
    } else {
        VSOMEIP_ERROR_P << "Failed due to a missing sender";
        return false;
    }
}

void routing_manager_client::update_subscription_state_and_notify(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                                  event_t _event, subscription_outcome_e _outcome) {
    bool entry_found = false;
    {
        std::scoped_lock its_lock{consumer_mutex_};
        const subscription_state_e new_state = (_outcome == subscription_outcome_e::OK)
                ? subscription_state_e::SUBSCRIPTION_ACKNOWLEDGED
                : subscription_state_e::SUBSCRIPTION_NOT_ACKNOWLEDGED;
        auto update_event_entry = [&](const service_instance_t& si, event_t lookup_ev) {
            auto its_si = consumed_events_.find(si);
            if (its_si == consumed_events_.end()) {
                return false;
            }
            auto its_ev = its_si->second.find(lookup_ev);
            if (its_ev == its_si->second.end()) {
                return false;
            }
            auto& its_subscriptions = its_ev->second.subscriptions_;
            auto its_eg = its_subscriptions.find(_eventgroup);
            if (its_eg == its_subscriptions.end()) {
                its_eg = its_subscriptions.find(ANY_EVENTGROUP);
            }
            if (its_eg == its_subscriptions.end()) {
                return false;
            }
            its_eg->second.state_ = new_state;
            return true;
        };
        for (const service_instance_t si : {service_instance_t{_service, _instance}, service_instance_t{ANY_SERVICE, _instance}}) {
            if (update_event_entry(si, _event)) {
                entry_found = true;
            }
            if (update_event_entry(si, ANY_EVENT)) {
                entry_found = true;
            }
            if (entry_found) {
                break;
            }
        }
    }
    if (entry_found) {
        host_->on_subscription_status(_service, _instance, _eventgroup, _event, _outcome);
    }
}

void routing_manager_client::on_subscribe_outcome(client_t _client, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                  event_t _event, subscription_outcome_e _outcome) {
    (void)_client;

    if (_event == ANY_EVENT) {
        auto its_eventgroup = find_consumer_eventgroup(_service, _instance, _eventgroup);
        if (its_eventgroup) {
            for (const auto& its_event : its_eventgroup->get_events()) {
                update_subscription_state_and_notify(_service, _instance, _eventgroup, its_event->get_event(), _outcome);
            }
        }
    } else {
        update_subscription_state_and_notify(_service, _instance, _eventgroup, _event, _outcome);
    }
}

bool routing_manager_client::cache_event_payload(const std::shared_ptr<message>& _message) {
    const service_t its_service(_message->get_service());
    const instance_t its_instance(_message->get_instance());
    const method_t its_method(_message->get_method());

    std::scoped_lock its_lock(consumer_mutex_);
    auto its_event = find_consumed_event(its_service, its_instance, its_method, its_lock);
    if (!its_event) {
        // we received an event which was not yet requested.
        // create a placeholder until someone requests this event with
        // full information like eventgroup, field or not etc.
        std::set<eventgroup_t> its_eventgroups;
        register_consumer_event(host_->get_client(), its_service, its_instance, its_method, its_eventgroups, event_type_e::ET_UNKNOWN,
                                reliability_type_e::RT_UNKNOWN, std::chrono::milliseconds::zero(), false, true, nullptr, true, its_lock);
        its_event = find_consumed_event(its_service, its_instance, its_method, its_lock);
        its_event->set_version(_message->get_interface_version());
    } else {
        if (its_event->is_field() || its_event->get_type() == event_type_e::ET_UNKNOWN) {
            its_event->prepare_update_payload(_message->get_payload(), true);
            its_event->update_payload();
            its_event->set_version(_message->get_interface_version());
        }
    }

    // Only fields (and unresolved placeholders) cache a replayable value, so only those may set the initial-notification flag.
    const bool its_event_caches_value = its_event && (its_event->is_field() || its_event->get_type() == event_type_e::ET_UNKNOWN);

    bool has_active_subscription = false;
    auto found_si = consumed_events_.find({its_service, its_instance});
    if (found_si != consumed_events_.end()) {
        auto found_ev = found_si->second.find(its_method);
        if (found_ev != found_si->second.end() && !found_ev->second.subscriptions_.empty()) {
            has_active_subscription = true;
            if (its_event_caches_value) {
                for (auto& [eg_id, sub] : found_ev->second.subscriptions_) {
                    sub.initial_notification_received_ = true;
                }
            }
        }
        if (!has_active_subscription) {
            auto found_any_ev = found_si->second.find(ANY_EVENT);
            if (found_any_ev != found_si->second.end() && !found_any_ev->second.subscriptions_.empty()) {
                if (its_event) {
                    for (const auto eg : its_event->get_eventgroups()) {
                        if (auto found_eg = found_any_ev->second.subscriptions_.find(eg);
                            found_eg != found_any_ev->second.subscriptions_.end()) {
                            has_active_subscription = true;
                            if (its_event_caches_value) {
                                found_eg->second.initial_notification_received_ = true;
                            }
                        }
                    }
                }
                if (!has_active_subscription && (!its_event || its_event->get_eventgroups().empty())) {
                    has_active_subscription = true;
                    if (its_event_caches_value) {
                        for (auto& [fallback_eg, sub] : found_any_ev->second.subscriptions_) {
                            sub.initial_notification_received_ = true;
                        }
                    }
                }
            }
        }
    }
    return has_active_subscription;
}

void routing_manager_client::on_stop_offer_service(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor,
                                                   bool _was_available,
                                                   [[maybe_unused]] std::scoped_lock<std::mutex> const& _consumer_lock) {
    if (auto its_si = consumed_events_.find(service_instance_t{_service, _instance}); its_si != consumed_events_.end()) {
        for (auto& [event_id, entry] : its_si->second) {
            if (_was_available) {
                // Reset subscription state and initial-received flags for all consumed events of this service.
                for (auto& [its_eg_id, its_subscription] : entry.subscriptions_) {
                    its_subscription.initial_notification_received_ = false;
                    its_subscription.state_ = subscription_state_e::SUBSCRIPTION_NOT_ACKNOWLEDGED;
                }
            }
            if (entry.event_) {
                if (entry.event_->is_set()) {
                    VSOMEIP_INFO_P << "Unsetting payload for [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(event_id) << "]";
                }
                entry.event_->unset_payload();
            }
        }
    }

    // Notify the application after the internal state has been cleaned up (consistent with the other flows).
    if (_was_available) {
        host_->on_availability(_service, _instance, availability_state_e::AS_UNAVAILABLE, _major, _minor);
    }
    VSOMEIP_INFO << "ON_UNAVAILABLE(" << hex4(get_client()) << "): [" << hex4(_service) << "." << hex4(_instance) << ":"
                 << static_cast<int>(_major) << "." << _minor << "] forwarded=" << std::boolalpha << _was_available;
}

bool routing_manager_client::send_pending_commands([[maybe_unused]] std::scoped_lock<std::mutex, std::mutex> const& _consumer_provider_lock,
                                                   [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    // The consumer and provider mutexes are held by the caller (via _consumer_provider_lock), so both pending
    // registration sets (and the requests) can be referenced via non-owning spans while the batch is serialized.
    // mutex_ is held as well (via _lock), which is what makes the state machine and sender_ accesses below safe.
    // Order matters: provided events, offer services, request services, consumed events.
    client_t const its_client = state_machine_->client();
    command_batch batch;
    // Registrations whose major is still unresolved belong to a service that is not offered (yet, or
    // any more) and are re-sent by the next offer_service() instead.
    std::vector<protocol::register_event_data> its_provided_registrations;
    std::copy_if(provided_event_registrations_.begin(), provided_event_registrations_.end(), std::back_inserter(its_provided_registrations),
                 [](protocol::register_event_data const& _registration) { return !awaits_major(_registration); });
    if (!its_provided_registrations.empty()) {
        batch.add(protocol::create_register_events_cmd(its_client, its_provided_registrations));
    }
    for (auto const& po : offered_services_.view()) {
        batch.add(protocol::create_offer_service_cmd(its_client, po));
    }
    if (auto const its_requests = requests_.view(); !its_requests.empty()) {
        batch.add(protocol::create_request_service_cmd(its_client, its_requests));
    }
    if (!consumed_event_registrations_.empty()) {
        batch.add(protocol::create_register_events_cmd(its_client, consumed_event_registrations_));
    }
    if (batch.empty()) {
        return true;
    }

    if (!sender_) {
        VSOMEIP_ERROR_P << "Failed to send pending commands due to a missing sender";
        return false;
    }
    if (!sender_->send(batch)) {
        VSOMEIP_ERROR_P << "Failed to send the pending commands of client 0x" << hex4(its_client) << ": "
                        << provided_event_registrations_.size() << " provided event(s), " << offered_services_.size() << " offer(s), "
                        << requests_.size() << " request(s), " << consumed_event_registrations_.size() << " consumed event(s)";
        return false;
    }
    return true;
}

bool routing_manager_client::create_and_start_receiver([[maybe_unused]] std::scoped_lock<std::mutex> const& _lock, client_t _client) {
    auto create_receiver = [&](auto& _receiver, transport_protocol_e _protocol) {
        if (_receiver) {
            uint16_t its_port = _receiver->get_local_port();
            if (its_port != ILLEGAL_PORT && _protocol == transport_protocol_e::TCP) {
                VSOMEIP_INFO << "Reusing local server endpoint @" << its_port << " endpoint: " << _receiver;
            }
            return _receiver;
        }
        _receiver = ep_mgr_->create_local_server(_protocol);
        return _receiver;
    };

    auto start_receiver = [&](const auto& _receiver) {
        if (!_receiver) {
            return false;
        }
        _receiver->set_id(_client);
        _receiver->start([weak_self = weak_from_this(), token = provider_token_](auto ep) {
            if (auto self = weak_self.lock(); self) {
                std::scoped_lock lock{self->provider_mutex_};
                self->add_provider_endpoint(std::move(ep), token, lock);
            }
        });
        return true;
    };

    switch (routing_mode_) {
    case routing_mode_e::UDS_ONLY:
        return start_receiver(create_receiver(uds_receiver_, transport_protocol_e::UDS));
    case routing_mode_e::UDS_AND_TCP: {
        auto uds_started = start_receiver(create_receiver(uds_receiver_, transport_protocol_e::UDS));
        auto tcp_started = start_receiver(create_receiver(tcp_receiver_, transport_protocol_e::TCP));
        return uds_started && tcp_started;
    }
    default: // TCP_ONLY
        return start_receiver(create_receiver(tcp_receiver_, transport_protocol_e::TCP));
    }
}

void routing_manager_client::notify_remote_initially(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                     std::scoped_lock<std::mutex> const& _lock) {
    auto const* service = offered_services_.find({.key_ = {_service, _instance, ANY_MAJOR}, .minor_version_ = ANY_MINOR});
    if (!service) {
        VSOMEIP_ERROR_P << "Failed due to a missing service info: [" << hex4(_service) << "." << hex4(_instance) << ":" << hex4(_eventgroup)
                        << "]";
        return;
    }
    if (std::scoped_lock its_sender_lock{mutex_}; sender_) {
        client_t const its_client = state_machine_->client();
        for (auto const& event : find_provided_events_by_group(_service, _instance, _eventgroup, _lock)) {
            if (auto msg = event->get_current(); msg) {
                if (!sender_->send(protocol::create_send_cmd(protocol::id_e::NOTIFY_ID, its_client, msg, VSOMEIP_ROUTING_CLIENT))) {
                    VSOMEIP_ERROR_P << "Failed to send the initial notification for [" << hex4(_service) << "." << hex4(_instance) << ":"
                                    << hex4(_eventgroup) << "." << hex4(event->get_event()) << "]";
                }
            }
        }
    } else {
        VSOMEIP_ERROR_P << "Failed due to a missing sender. Not sending: [" << hex4(_service) << "." << hex4(_instance) << ":"
                        << hex4(_eventgroup) << "]";
    }
}

uint32_t routing_manager_client::get_remote_subscriber_count(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                             bool _increment, [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    uint32_t count(0);
    bool found(false);

    if (auto found_si = remote_subscriber_count_.find({_service, _instance}); found_si != remote_subscriber_count_.end()) {
        if (auto found_group = found_si->second.find(_eventgroup); found_group != found_si->second.end()) {
            found = true;
            if (_increment) {
                found_group->second = found_group->second + 1;
            } else {
                if (found_group->second > 0) {
                    found_group->second = found_group->second - 1;
                }
            }
            count = found_group->second;
        }
    }
    if (!found) {
        if (_increment) {
            remote_subscriber_count_[{_service, _instance}][_eventgroup] = 1;
            count = 1;
        }
    }
    return count;
}

void routing_manager_client::clear_remote_subscriber_count(service_t _service, instance_t _instance,
                                                           [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    remote_subscriber_count_.erase({_service, _instance});
}

bool routing_manager_client::create_placeholder_event_and_subscribe(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                                    event_t _notifier,
                                                                    const std::shared_ptr<debounce_filter_impl_t>& _filter,
                                                                    client_t _client,
                                                                    [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {

    if (offered_services_.find({.key_ = {_service, _instance, ANY_MAJOR}, .minor_version_ = ANY_MINOR})) {
        auto& event = provided_events_[{_service, _instance}][_notifier];
        // TODO this should be discouraged, because it means for any service we are offering,
        // a client can flood our memory with "unknown" events
        event = std::make_shared<provider_event>();
        return event->add_subscriber(_eventgroup, _client, _filter);
    } else {
        VSOMEIP_WARNING_P << "service: [" << hex4(_service) << "." << hex4(_instance)
                          << "] not offered. Not caching subscription for client: 0x" << hex4(_client);
        return false;
    }
}

void routing_manager_client::request_debounce_timeout_cbk(boost::system::error_code const& _error) {
    std::scoped_lock its_lock{consumer_mutex_};
    std::scoped_lock inner_lock{mutex_};
    if (!_error) {
        if (requests_to_debounce_.size()) {
            if (auto state = state_machine_->state(); state == routing_client_state_e::ST_REGISTERED) {
                send_request_services(requests_to_debounce_.view(), inner_lock);
                requests_.take(requests_to_debounce_);
            } else {
                request_debounce_timer_.expires_after(
                        std::chrono::milliseconds(configuration_->get_request_debounce_time(host_->get_name())));
                request_debounce_timer_.async_wait(std::bind(&routing_manager_client::request_debounce_timeout_cbk,
                                                             std::dynamic_pointer_cast<routing_manager_client>(shared_from_this()),
                                                             std::placeholders::_1));
                return;
            }
        }
    }
    request_debounce_timer_running_ = false;
}

// local_endpoint_manager_host
client_t routing_manager_client::get_client_id() {
    return get_client();
}

void routing_manager_client::set_port(port_t _port) {
    host_->set_sec_client_port(_port);
}

void routing_manager_client::register_error_handler(client_t _client, std::shared_ptr<local_endpoint> _ep, connection_role_e _role) {
    _ep->register_cleanup_handler([weak_self = weak_from_this(), _client, _role](bool _due_to_error) {
        if (auto self = weak_self.lock(); self) {
            self->cleanup_client(_client, _due_to_error, _role);
        }
    });
}

void routing_manager_client::cleanup_client(client_t _client, bool _due_to_error, connection_role_e _role) {

    if (_client != VSOMEIP_ROUTING_CLIENT) {
        VSOMEIP_INFO_P << "self 0x" << hex4(get_client()) << " handles cleanup of client 0x" << hex4(_client) << " ("
                       << (_role == connection_role_e::provider ? "provider" : "consumer") << "), not reconnecting";

        // The two roles ride distinct local sockets, so tear down only the
        // failing role's state; the other role stays intact.
        if (_role == connection_role_e::provider) {
            remove_local_provider(_client, _due_to_error);
        } else {
            // First ensure that the consumer connection is dropped, before
            // enforcing a reconnect from the client. Otherwise a client
            // subscribe might be handled by a partially cleaned-up connection.
            local_service_table requested_services;
            remove_local_consumer(_client, _due_to_error, requested_services);

            // Request the host these services again. Re-requesting peer-offered
            // services is a consumer-only concern;
            if (_due_to_error) {
                std::scoped_lock lock{mutex_};
                if (auto state = state_machine_->state(); state == routing_client_state_e::ST_REGISTERED) {
                    send_request_services(requested_services.view(), lock);
                }
            }
        }
    } else {
        {
            std::scoped_lock its_lock{mutex_};
            if (sender_) {
                sender_->stop(_due_to_error);
                sender_ = nullptr;
            }
            if (on_sender_stopped_) {
                on_sender_stopped_.fire();
                on_sender_stopped_ = {};
            }
            if (!_due_to_error) {
                VSOMEIP_INFO_P << "self 0x" << hex4(get_client()) << " handles shutdown. Not reconnecting to host 0x" << hex4(_client);
                return;
            }
            state_machine_->deregistered();
        }
        VSOMEIP_INFO_P << "self 0x" << hex4(get_client()) << " handles cleanup of host 0x" << hex4(_client) << ", will reconnect";
        reconnect();
    }
}

void routing_manager_client::send_get_offered_services_info(client_t _client, offer_type_e _offer_type) {
    std::scoped_lock lock{mutex_};
    if (sender_) {
        if (!sender_->send(protocol::create_offered_services_request_cmd(_client, _offer_type))) {
            VSOMEIP_ERROR_P << "Failed to send OFFERED_SERVICES_REQUEST for client 0x" << hex4(_client);
        }
    } else {
        VSOMEIP_ERROR_P << "Failed due to a missing sender";
    }
}

void routing_manager_client::resend_provided_event_registrations() {
    std::scoped_lock its_lock(provider_mutex_);
    std::scoped_lock inner_lock(mutex_);
    client_t const its_client = state_machine_->client();
    for (protocol::register_event_data const& reg : provided_event_registrations_) {
        // As in send_pending_commands(): an unresolved major means the service is not offered yet.
        if (awaits_major(reg)) {
            continue;
        }
        if (send_event_registrations(its_client, std::span{&reg, 1}, inner_lock)) {
            VSOMEIP_INFO << "REGISTER EVENT(" << hex4(its_client) << "): [" << event_key{reg.service_key_, reg.event_}
                         << ":is_provider=" << std::boolalpha << reg.is_provided_ << ":eventgroups={" << hex4_list(reg.eventgroups_)
                         << "}]";
        } else {
            VSOMEIP_ERROR_P << "Failed to resend the event registration [" << event_key{reg.service_key_, reg.event_}
                            << ":is_provider=" << std::boolalpha << reg.is_provided_ << "]";
        }
    }
}

#ifndef VSOMEIP_DISABLE_SECURITY

void routing_manager_client::on_update_security_credentials(std::vector<std::pair<uid_t, gid_t>> const& _credentials) {
    for (const auto& c : _credentials) {
        std::shared_ptr<policy> its_policy(std::make_shared<policy>());
        boost::icl::interval_set<gid_t> its_gid_set;
        uid_t its_uid(c.first);
        gid_t its_gid(c.second);

        its_gid_set.insert(its_gid);

        its_policy->credentials_ += std::make_pair(boost::icl::interval<uid_t>::closed(its_uid, its_uid), its_gid_set);
        its_policy->allow_who_ = true;
        its_policy->allow_what_ = true;

        get_policy_manager()->add_security_credentials(its_uid, its_gid, its_policy, get_client());
    }
}

bool routing_manager_client::apply_security_policy_update(protocol::update_security_policy_data const& _data, bool _is_internal) {
    auto its_policy = std::make_shared<policy>();
    const byte_t* ptr = _data.policy_.data();
    auto size = static_cast<uint32_t>(_data.policy_.size());
    if (size == 0 || !its_policy->deserialize(ptr, size)) {
        VSOMEIP_ERROR << "vSomeIP Security: Policy deserialization failed: "
                      << utility::dump(_data.policy_.data(), static_cast<uint32_t>(_data.policy_.size()));
        return false;
    }

    uid_t its_uid;
    gid_t its_gid;
    if (!its_policy->get_uid_gid(its_uid, its_gid)) {
        VSOMEIP_ERROR << "vSomeIP Security: Policy has no valid uid/gid!";
        return false;
    }

    if (!_is_internal && !get_policy_manager()->is_policy_update_allowed(its_uid, its_policy)) {
        VSOMEIP_ERROR << "vSomeIP Security: Update not allowed for uid " << its_uid;
        return false;
    }

    get_policy_manager()->update_security_policy(its_uid, its_gid, its_policy);
    return true;
}
#endif

void routing_manager_client::on_client_assign_ack(
        const client_t& _client, const session_t _session, bool _is_tcp,
        [[maybe_unused]] std::vector<protocol::update_security_policy_data> const& _requester_policy_updates) {

    if (_client == VSOMEIP_CLIENT_UNSET) {
        VSOMEIP_ERROR_P << "(" << host_->get_name() << ":" << hex4(_client) << ") Invalid clientID";
        return;
    }

    host_->set_client(_client);
    host_->set_session(_session);

#ifndef VSOMEIP_DISABLE_SECURITY
    // Bundled with the ack (rather than sent separately beforehand as UPDATE_SECURITY_POLICY_INT_ID)
    // so the client's id is already assigned by the time it applies them. No response is sent back
    // for these: this is the client's own initial state
    for (auto const& its_update : _requester_policy_updates) {
        apply_security_policy_update(its_update, true);
    }
#endif // !VSOMEIP_DISABLE_SECURITY

    {
        std::scoped_lock its_cp_lock{consumer_mutex_, provider_mutex_};
        std::scoped_lock its_lock{mutex_};

        if (state_machine_->state() == routing_client_state_e::ST_REGISTERING) {
#if defined(__linux__) || defined(__QNX__)
            const auto sec_client = get_sec_client();
            if (!get_policy_manager()->check_credentials(get_client(), &sec_client)) {
                VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(get_client())
                              << "isn't allowed to use the client endpoint due to credential check failed!";
                state_machine_->deregistered();
                sender_->request_cleanup(true);
                return;
            }
#endif

            if (!create_and_start_receiver(its_lock, _client)) {
                VSOMEIP_ERROR_P << ": (" << host_->get_name() << ":" << hex4(_client) << ") Receiver not started";
            } else {
                VSOMEIP_INFO_P << "Client 0x" << hex4(get_client()) << " (" << host_->get_name()
                               << ") successfully connected to routing via " << (_is_tcp ? "TCP" : "UDS") << " ~> registering...";

                auto its_configuration = get_configuration();
                auto const its_routing_host_address = its_configuration->get_routing_host_address();
                // UDS is used only when local routing is configured, or when uds-preferred is on and the routing manager has the same IP.
                // Otherwise TCP is used.
                bool const via_uds = (routing_mode_ == routing_mode_e::UDS_ONLY)
                        || (routing_mode_ == routing_mode_e::UDS_AND_TCP
                            && its_routing_host_address == its_configuration->get_routing_guest_address());
                if (via_uds) {
                    VSOMEIP_INFO_P << "Client 0x" << hex4(get_client()) << " Registering to routing manager @ "
                                   << its_configuration->get_network() << "-0";
                } else {
                    VSOMEIP_INFO_P << "Client 0x" << hex4(get_client()) << " Registering to routing manager @ "
                                   << its_routing_host_address.to_string() << ":" << its_configuration->get_routing_host_port();
                }

                // when changing the state we need to ensure that the debounce timer is not dispatching + altering the request set
                (void)state_machine_->registered(_client); // can't fail as we checked the state above
                VSOMEIP_INFO << "Application/Client " << hex4(get_client()) << " (" << host_->get_name() << ") is registered.";
                host_->on_state(state_type_e::ST_REGISTERED);
                if (!send_pending_commands(its_cp_lock, its_lock)) {
                    VSOMEIP_ERROR_P << ": Application/Client 0x" << hex4(get_client()) << " (" << host_->get_name()
                                    << ") could not send pending offers";
                } else {
                    // The routing manager is reachable, so the deadline is dropped.
                    connect_timeout_ = std::chrono::steady_clock::time_point::max();
                    return;
                }
            }
        }

        // This code path will only be reached if there was an error in the registration
        VSOMEIP_ERROR << "Application/Client " << hex4(get_client()) << " (" << host_->get_name()
                      << ") failed to register, will reconnect.";
        sender_->request_cleanup(true);
    }
}

void routing_manager_client::clear_remote_subscriptions(std::scoped_lock<std::mutex> const& _provider_lock) {

    // Unsubscribe everything that is left over.
    for (const auto& [si, eventgroups] : remote_subscriber_count_) {
        for (const auto& [eg, _] : eventgroups) {
            unsubscribe_base(VSOMEIP_ROUTING_CLIENT, si.service, si.instance, eg, ANY_EVENT, _provider_lock);
        }
    }

    // Remove all entries.
    remote_subscriber_count_.clear();
}

void routing_manager_client::create_sender([[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    if (sender_) {
        VSOMEIP_INFO_P << "A sender is already in place";
        return;
    }
    if (sender_debounce_active_) {
        start_sender_after_debounce_ = true;
        VSOMEIP_INFO_P << "The creation of the sender is debounced";
        return;
    }
    start_sender_after_debounce_ = false;
    if (!state_machine_->start_registration()) {
        return;
    }
    auto const its_now = std::chrono::steady_clock::now();
    if (connect_timeout_ == std::chrono::steady_clock::time_point::max()) {
        connect_timeout_ = its_now + std::chrono::milliseconds(VSOMEIP_RECONNECT_TIMEOUT);
    } else if (its_now >= connect_timeout_) {
        // Once the router could not be reached for VSOMEIP_RECONNECT_TIMEOUT, every further attempt
        // is reported and the client keeps retrying.
        auto const its_sec_client = get_sec_client();
        VSOMEIP_ERROR_P << "Application \"" << host_->get_name() << "\" (0x" << hex4(get_client()) << ", uid/gid=" << its_sec_client.user
                        << '/' << its_sec_client.group << ") could not connect to the routing manager for more than "
                        << VSOMEIP_RECONNECT_TIMEOUT << "ms";
    }
    sender_ = ep_mgr_->create_routing_client();
    if (sender_) {
        // The sender takes the VSOMEIP_ROUTING_CLIENT reconnect path in cleanup_client, so the role is unused here.
        register_error_handler(VSOMEIP_ROUTING_CLIENT, sender_, connection_role_e::consumer);
        // save to read even without acquiring the provider_mutex_, as a new
        // token is only generated during a reconnect or stop, start sequence,
        // which are serialized with the start of the sender.
        sender_->start(lc_count_.load());
        sender_debounce_active_ = true;
        sender_debounce_->start();
    } else {
        VSOMEIP_ERROR_P << "Failed due to a missing sender";
    }
}

void routing_manager_client::debounce_create_sender_done() {
    std::scoped_lock lock(mutex_);
    sender_debounce_active_ = false;
    if (start_sender_after_debounce_) {
        create_sender(lock);
    }
}

void routing_manager_client::lazy_load(const std::string& _client_host) {
#if !defined(VSOMEIP_DISABLE_SECURITY) && (defined(__linux__))
    std::scoped_lock lock{lazy_load_mtx_};
    if (configuration_->is_security_enabled() && !configuration_->is_security_external()) {
        auto& pm = *get_policy_manager();
        configuration_->lazy_load_security(_client_host, pm);
        configuration_->lazy_load_security(env_, pm); // necessary for lazy loading from inside android container
    }
#endif
    // The routing client has no need to store this data.
    // This data is better kept at the endpoint
}

void routing_manager_client::remove_local_provider(client_t _client, bool _due_to_error) {

    {
        std::scoped_lock lock(provider_mutex_);
        auto ep = find_provider_endpoint(_client, lock);
        std::string const env = ep ? ep->get_env() : "";
        auto const sec_client = ep ? ep->get_sec_client() : vsomeip_sec_client_t{};
        auto const subscribed_eventgroups = unsubscribe_client(_client, lock);
        for (auto subscriptions : subscribed_eventgroups) {
            auto [service, instance, eventgroup] = subscriptions;
            // because we are in the remove local function within which the connection token is bumped,
            // any inflight subscription for this client is going to be dropped, therefore adjust the book-keeping
            // immediately.
            unsubscribe_base(_client, service, instance, eventgroup, ANY_EVENT, lock);
            VSOMEIP_INFO << "UNSUBSCRIBE(" << hex4(_client) << "): [" << hex4(service) << "." << hex4(instance) << "." << hex4(eventgroup)
                         << "." << hex4(ANY_EVENT) << "]";
            host_->on_subscription(service, instance, eventgroup, _client, &sec_client, env, false, [](bool) {
                // no need to execute anything, subscribers are updated already
            });
        }

        // remove the provider endpoint under the provider_mutex_ to ensure that no subscription callback (dispatcher thread)
        // can mess up the book-keeping when checking the endpoint token
        remove_provider_endpoint(_client, _due_to_error, lock);
    }
}

void routing_manager_client::remove_local_consumer(client_t _client, bool _due_to_error, local_service_table& _requested_services) {

    {
        std::scoped_lock its_lock(consumer_mutex_);
        auto removed = available_services_.remove_all_for_client(_client);
        for (auto const& [its_service, its_instance, its_major, its_minor, its_client] : removed) {
            // save the removed available services to re-request them from the router
            _requested_services.insert(protocol::service_data{
                    .key_ = {.service = its_service, .instance = its_instance, .major = its_major}, .minor_version_ = its_minor});
            on_stop_offer_service(its_service, its_instance, its_major, its_minor, true, its_lock);
        }

        VSOMEIP_INFO_P << "self 0x" << hex4(get_client_id()) << ", client 0x" << hex4(_client) << ", error " << _due_to_error;
        if (auto const it = consumer_.find(_client); it != consumer_.end()) {
            if (it->second.ep_) {
                it->second.ep_->stop(_due_to_error);
            }
            consumer_.erase(it);
            if (on_consumer_cleaned_) {
                for (auto const& [_, data] : consumer_) {
                    if (data.ep_) {
                        return;
                    }
                }
                // no endpoint remains (note that it would not suffice to check for emptiness, as we might have received routing_info
                on_consumer_cleaned_.fire();
                on_consumer_cleaned_ = {};
            }
        }
    }
}

async::hook routing_manager_client::reconnect_request_cleanup_consumer() {
    std::scoped_lock lock{consumer_mutex_};
    if (on_consumer_cleaned_) {
        VSOMEIP_INFO_P << "Reconnect called during the stop, reconnect will not run and stop will proceed.";
        // Since the trigger already exists, it was created by stop.
        // By returning an empty hook reconnect will not be able
        // to attach a continuation and will do nothing
        return {};
    }
    on_consumer_cleaned_ = async::trigger(io_);
    bool done{true};
    for (auto const& [client, data] : consumer_) {
        if (data.ep_) {
            done = false;
            data.ep_->request_cleanup(true);
        }
    }
    // Return the hook attached to the new trigger so a continuation can be attached
    auto ret = on_consumer_cleaned_.get_hook();
    if (done) {
        // Fire the trigger if the cleanup is already completed
        // Still return an hook since a continuation can be attached by .then method
        on_consumer_cleaned_.fire();
        on_consumer_cleaned_ = {};
    }
    return ret;
}

async::hook routing_manager_client::reconnect_request_cleanup_provider() {
    std::scoped_lock lock{provider_mutex_};
    if (on_provider_cleaned_) {
        VSOMEIP_INFO_P << "Reconnect called during the stop, reconnect will not run and stop will proceed.";
        // Since the trigger already exists, it was created by stop.
        // By returning an empty hook reconnect will not be able
        // to attach a continuation and will do nothing
        return {};
    }
    // Reset the trigger
    on_provider_cleaned_ = async::trigger(io_);
    bool done{true};
    for (auto& [id, d] : provider_endpoints_) {
        if (d.active_) {
            done = false;
            d.active_->request_cleanup(true);
        }
        if (d.pending_) {
            d.pending_->stop(true); // never registered a cleanup handler
            d.pending_ = nullptr;
        }
    }
    // Return the hook attached to the new trigger so a continuation can be attached
    auto ret = on_provider_cleaned_.get_hook();
    if (done) {
        // Fire the trigger if the cleanup is already completed
        // Still return an hook since a continuation can be attached by .then method
        on_provider_cleaned_.fire();
        on_provider_cleaned_ = {};
    }
    return ret;
}

void routing_manager_client::cleanup_subscriber(std::scoped_lock<std::mutex> const& _provider_lock) {
    // Tracks unique (service, instance, eventgroup, client) tuples for which
    // the user notification and table invalidation must fire exactly once.
    struct sub_tuple {
        service_t service;
        instance_t instance;
        eventgroup_t eventgroup;
        client_t client;
        auto operator<=>(const sub_tuple&) const = default;
    };
    std::set<sub_tuple> unique_tuples;

    for (auto const& [si, evs] : provided_events_) {
        for (auto const& [event_id, event] : evs) {
            for (auto const& [group, subscriber] : event->clear_subscriber()) {
                for (auto const& client : subscriber) {
                    unique_tuples.insert({si.service, si.instance, group, client});
                }
            }
        }
    }

    // Per unique (svc, inst, group, client): invalidate all table entries
    // (ANY_EVENT expansion covers both ANY_EVENT and specific-event subscriptions)
    // and notify the user exactly once.
    for (auto const& [service, instance, group, client] : unique_tuples) {
        auto ep = find_provider_endpoint(client, _provider_lock);
        auto const env = ep ? ep->get_env() : "";
        auto const sec = ep ? ep->get_sec_client() : vsomeip_sec_client_t{};
        VSOMEIP_INFO << "UNSUBSCRIBE(" << hex4(client) << "): [" << hex4(service) << "." << hex4(instance) << "." << hex4(group) << "."
                     << hex4(ANY_EVENT) << "]";
        host_->on_subscription(service, instance, group, client, &sec, env, false, [](bool) {
            // no need to execute anything, as the endpoint token is invalidated as well
        });
    }
}

client_t routing_manager_client::get_client_by_address(const boost::asio::ip::address& _address, port_t _port) const {
    std::scoped_lock lock{consumer_mutex_};
    auto const it = std::find_if(consumer_.begin(), consumer_.end(), [&_address, &_port](std::pair<client_t, consumer_data> const& p) {
        return p.second.address_ == _address && p.second.port_ == _port;
    });
    return it == consumer_.end() ? VSOMEIP_CLIENT_UNSET : it->first;
}

client_t routing_manager_client::find_local_client(service_t _service, instance_t _instance) const {
    std::scoped_lock its_lock(consumer_mutex_);
    // TODO major version
    return available_services_.find_client(_service, _instance, ANY_MAJOR);
}

bool routing_manager_client::send_event(client_t _client, std::shared_ptr<message> _message, bool _force) {
    if (!prepare_sending(_client, _message, _force)) {
        return false;
    }
    std::scoped_lock lock{provider_mutex_};
    return send_event(_client, _message, lock);
}

bool routing_manager_client::prepare_sending(client_t _client, std::shared_ptr<message> _message, bool _force) {

    instance_t its_instance = _message->get_instance();
    service_t its_service = _message->get_service();
    method_t its_method = _message->get_method();
    session_t its_session = _message->get_session();
    client_t its_client = _message->get_client();
    message_type_e its_message_type = _message->get_message_type();
    major_version_t its_major = _message->get_interface_version();
    if (utility::is_request(_message->get_message_type())) {
        _message->set_client(_client);
        if (!host_->is_routing() && !is_available(its_service, its_instance, its_major)) {
            VSOMEIP_WARNING_P << "this=" << this << "}::send{_client=" << _client << " _message=" << hex4(its_service) << "."
                              << hex4(its_method) << "." << static_cast<int>(its_message_type) << "."
                              << static_cast<int>(_message->get_return_code()) << " _force=" << _force
                              << "}: Service not available. instance=" << hex4(its_instance) << " version=" << hex4(its_major);
            if (!_force) {
                return false;
            }
        }
    }

    {
        std::scoped_lock lock(mutex_);
        if (auto const state = state_machine_->state(); state != routing_client_state_e::ST_REGISTERED) {
            VSOMEIP_WARNING_P << "(" << hex4(get_client()) << "): Dropping message for client: " << hex4(_client)
                              << ", due to unexpected state: " << state;
            return false;
        }
    }
    if (client_side_logging_) {
        if (client_side_logging_filter_.empty() || (1 == client_side_logging_filter_.count(std::make_tuple(its_service, ANY_INSTANCE)))
            || (1 == client_side_logging_filter_.count(std::make_tuple(its_service, its_instance)))) {
            VSOMEIP_INFO_P << "(" << hex4(get_client()) << "): [" << hex4(its_service) << "." << hex4(its_instance) << "."
                           << hex4(its_method) << ":" << hex4(its_session) << ":" << hex4(its_client) << "] " << "type=" << std::hex
                           << static_cast<uint32_t>(its_message_type) << " thread=" << std::hex << std::this_thread::get_id();
        }
    }
    return true;
}

bool routing_manager_client::send_event(client_t _client, std::shared_ptr<message> _message,
                                        std::scoped_lock<std::mutex> const& _provider_lock) {
    auto its_command = protocol::id_e::NOTIFY_ID;

    if (_client != VSOMEIP_ROUTING_CLIENT) {
        if (auto its_target = find_provider_endpoint(_client, _provider_lock); its_target) {
            client_t const its_client = _message->get_client();
            if (!its_target->send(protocol::create_send_cmd(protocol::id_e::SEND_ID, get_registered_client(), _message, its_client), tc_)) {
                VSOMEIP_ERROR_P << "Failed to send the event to client 0x" << hex4(_client) << " for [" << hex4(_message->get_service())
                                << "." << hex4(_message->get_instance()) << "." << hex4(_message->get_method()) << "]";
                return false;
            }
            return true;
        }
        its_command = protocol::id_e::NOTIFY_ONE_ID;
    }
    if (std::scoped_lock sender_lock{mutex_}; sender_) {
        // Re-read under the lock: the registration may have been superseded since its_own_client was taken.
        client_t const its_client = state_machine_->client();
        client_t const its_ipc_target = (its_command == protocol::id_e::NOTIFY_ONE_ID) ? _client : its_client;
        if (!sender_->send(protocol::create_send_cmd(its_command, its_client, _message, its_ipc_target), nullptr)) {
            VSOMEIP_ERROR_P << "Failed to send " << its_command << " to the router for target 0x" << hex4(its_ipc_target) << " and ["
                            << hex4(_message->get_service()) << "." << hex4(_message->get_instance()) << "." << hex4(_message->get_method())
                            << "]";
            return false;
        }
        return true;
    } else {
        VSOMEIP_ERROR_P << "Failed due to a missing sender";
        return false;
    }
}

bool routing_manager_client::send(client_t _client, std::shared_ptr<message> _message, bool _force) {
    if (!prepare_sending(_client, _message, _force)) {
        return false;
    }
    instance_t its_instance = _message->get_instance();
    service_t its_service = _message->get_service();
    client_t its_client = _message->get_client();
    message_type_e its_message_type = _message->get_message_type();
    std::shared_ptr<local_endpoint> its_target;
    if (utility::is_request(its_message_type)) {
        // Request
        client_t its_offerer = find_local_client(its_service, its_instance);
        if (its_offerer != VSOMEIP_ROUTING_CLIENT) {
            auto const its_sec_client = find_consumer_sec_client(its_offerer);
            if (!its_sec_client) {
                // The offerer's identity is unknown, so it can neither be checked against the offer
                // policy here nor be verified when connecting to it. Do not use a direct connection:
                // leave the message to the routing manager host, which checked the offer when it
                // accepted it.
                VSOMEIP_WARNING << "vSomeIP Security: Client 0x" << hex4(get_client())
                                << " : routing_manager_client::send: identity of peer client 0x" << hex4(its_offerer)
                                << " is unknown -> route request for service/instance " << hex4(its_service) << "/" << hex4(its_instance)
                                << " via the routing manager host!";
            } else if (VSOMEIP_SEC_OK != get_security()->is_client_allowed_to_offer(&*its_sec_client, its_service, its_instance)) {
                VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(get_client()) << " : routing_manager_client::send: peer client 0x"
                              << hex4(its_offerer) << " with uid/gid=" << its_sec_client->user << "/" << its_sec_client->group
                              << " is not allowed to offer service/instance " << hex4(its_service) << "/" << hex4(its_instance)
                              << " -> Skip request!";
                return false;
            } else {
                its_target = find_or_create_consumer_ep(its_offerer);
                if (!its_target) {
                    VSOMEIP_WARNING_P << "No endpoint to service to client: " << hex4(its_offerer) << " found or created";
                }
            }
        }
    } else if (!utility::is_notification(its_message_type)) {
        // Response — target is the original requester (from SOME/IP header)
        if (its_client != VSOMEIP_ROUTING_CLIENT) {
            std::scoped_lock provider_lock{provider_mutex_};
            its_target = find_provider_endpoint(its_client, provider_lock);
        }
    } else {
        VSOMEIP_ERROR_P << "Use notify or notify_one to dispatch a notification";
        std::scoped_lock provider_lock{provider_mutex_};
        return send_event(_client, _message, provider_lock);
    }
    // If no direct endpoint could be found
    // or for notifications ~> route to routing_manager_stub
    if (!its_target) {
        std::scoped_lock lock{mutex_};
        if (sender_) {
            client_t const its_own_client = state_machine_->client();
            return sender_->send(protocol::create_send_cmd(protocol::id_e::SEND_ID, its_own_client, _message, its_own_client), nullptr);
        } else {
            VSOMEIP_WARNING_P << "No connection to router. Message will be dropped: [" << hex4(its_service) << "." << hex4(its_instance)
                              << "." << hex4(_message->get_method()) << "]";
        }
    } else {
        client_t const its_own_client = get_registered_client();
        return its_target->send(protocol::create_send_cmd(protocol::id_e::SEND_ID, its_own_client, _message, its_own_client), tc_);
    }
    return false;
}

bool routing_manager_client::is_available(service_t _service, instance_t _instance, major_version_t _major) const {
    std::scoped_lock its_lock(consumer_mutex_);
    return available_services_.is_available(_service, _instance, _major);
}

void routing_manager_client::collect_pending_subscriptions(service_t _service, instance_t _instance, major_version_t _major,
                                                           std::vector<subscription_data_t>& _collected_subscriptions,
                                                           std::scoped_lock<std::mutex> const&) {
    for (auto& ps : pending_subscriptions_) {
        if (ps.service_instance_ == service_instance_t{_service, _instance} && ps.major_ == _major) {
            _collected_subscriptions.push_back(ps);
        }
    }
}

void routing_manager_client::remove_pending_subscription(service_t _service, instance_t _instance, eventgroup_t _eventgroup, event_t _event,
                                                         std::scoped_lock<std::mutex> const&) {
    if (_eventgroup == ANY_EVENTGROUP) {
        std::erase_if(pending_subscriptions_, [&_service, &_instance](const subscription_data_t& ps) {
            return ps.service_instance_ == service_instance_t{_service, _instance};
        });
    } else if (_event == ANY_EVENT) {
        std::erase_if(pending_subscriptions_, [&_service, &_instance, &_eventgroup](const subscription_data_t& ps) {
            return ps.service_instance_ == service_instance_t{_service, _instance} && ps.eventgroup_ == _eventgroup;
        });
    } else {
        std::erase_if(pending_subscriptions_, [&_service, &_instance, &_eventgroup, &_event](const subscription_data_t& ps) {
            return ps.service_instance_ == service_instance_t{_service, _instance} && ps.eventgroup_ == _eventgroup && ps.event_ == _event;
        });
    }
}

void routing_manager_client::register_consumer_event(client_t _client, service_t _service, instance_t _instance, event_t _notifier,
                                                     const std::set<eventgroup_t>& _eventgroups, const event_type_e _type,
                                                     reliability_type_e _reliability, std::chrono::milliseconds _cycle,
                                                     bool _change_resets_cycle, bool _update_on_change,
                                                     epsilon_change_func_t _epsilon_change_func, bool _is_cache_placeholder,
                                                     std::scoped_lock<std::mutex> const& _lock) {

    auto determine_event_reliability = [this, &_service, &_instance, &_notifier, &_reliability]() {
        reliability_type_e its_reliability = configuration_->get_event_reliability(_service, _instance, _notifier);
        if (its_reliability != reliability_type_e::RT_UNKNOWN) {
            // event was explicitly configured -> overwrite value passed via API
            return its_reliability;
        } else if (_reliability != reliability_type_e::RT_UNKNOWN) {
            // use value provided via API
            return _reliability;
        } else { // automatic mode, user service' reliability
            return configuration_->get_service_reliability(_service, _instance);
        }
    };

    auto its_event = find_consumed_event(_service, _instance, _notifier, _lock);
    bool transfer_subscriptions_from_any_event(false);
    if (its_event) {
        if (!its_event->is_cache_placeholder()) {
            if (_type == its_event->get_type() || its_event->get_type() == event_type_e::ET_UNKNOWN) {
                for (auto eg : _eventgroups) {
                    its_event->add_eventgroup(eg);
                }
                transfer_subscriptions_from_any_event = true;
            } else {
                VSOMEIP_ERROR_P << "Event registration update failed for client " << hex4(_client) << " [" << hex4(_service) << "."
                                << hex4(_instance) << "." << hex4(_notifier)
                                << "]: event type mismatch (registered=" << hex2(static_cast<uint8_t>(its_event->get_type()))
                                << ", requested=" << hex2(static_cast<uint8_t>(_type)) << ")";
            }
        } else {
            // the found event was a placeholder for caching.
            // update it with the real values
            if (_type != event_type_e::ET_FIELD) {
                // don't cache payload for non-fields
                if (its_event->is_set()) {
                    VSOMEIP_INFO_P << "Unsetting payload for [" << hex4(_service) << "." << hex4(_instance) << "."
                                   << hex4(its_event->get_event()) << "]";
                }
                its_event->unset_payload(true);
            }
            its_event->set_type(_type);
            its_event->set_reliability(determine_event_reliability());
            its_event->set_provided(false);
            its_event->set_cache_placeholder(false);
            if (_eventgroups.size() == 0) { // No eventgroup specified
                std::set<eventgroup_t> its_eventgroups;
                its_eventgroups.insert(_notifier);
                its_event->set_eventgroups(its_eventgroups);
            } else {
                for (auto eg : _eventgroups) {
                    its_event->add_eventgroup(eg);
                }
            }

            its_event->set_epsilon_change_function(_epsilon_change_func);
            its_event->set_change_resets_cycle(_change_resets_cycle);
            its_event->set_update_cycle(_cycle);
        }
    } else {
        its_event = std::make_shared<event>(io_, *this, false, false);
        its_event->set_service(_service);
        its_event->set_instance(_instance);
        its_event->set_event(_notifier);
        its_event->set_type(_type);
        its_event->set_reliability(determine_event_reliability());
        its_event->set_provided(false);
        its_event->set_cache_placeholder(_is_cache_placeholder);

        if (_eventgroups.size() == 0) { // No eventgroup specified
            std::set<eventgroup_t> its_eventgroups;
            its_eventgroups.insert(_notifier);
            its_event->set_eventgroups(its_eventgroups);
        } else {
            its_event->set_eventgroups(_eventgroups);
        }

        its_event->set_epsilon_change_function(_epsilon_change_func);
        its_event->set_change_resets_cycle(_change_resets_cycle);
        its_event->set_update_cycle(_cycle);
        its_event->set_update_on_change(_update_on_change);
    }

    if (transfer_subscriptions_from_any_event) {
        // check if someone subscribed to ANY_EVENT and the subscription
        // was stored in the cache placeholder. Move the subscribers
        // into new event

        auto its_any_event = find_consumed_event(_service, _instance, ANY_EVENT, _lock);
        if (its_any_event) {
            std::set<eventgroup_t> any_events_eventgroups = its_any_event->get_eventgroups();
            for (eventgroup_t eventgroup : _eventgroups) {
                auto found_eg = any_events_eventgroups.find(eventgroup);
                if (found_eg != any_events_eventgroups.end()) {
                    std::set<client_t> its_any_event_subscribers = its_any_event->get_subscribers(eventgroup);
                    for (const client_t subscriber : its_any_event_subscribers) {
                        its_event->add_subscriber(eventgroup, nullptr, subscriber, true);
                    }
                }
            }
        }
    }
    if (!_is_cache_placeholder) {
        its_event->add_ref(_client, false);
    }

    for (auto eg : _eventgroups) {
        auto its_eventgroupinfo = find_consumer_eventgroup(_service, _instance, eg, _lock);
        if (!its_eventgroupinfo) {
            its_eventgroupinfo = std::make_shared<eventgroupinfo>();
            its_eventgroupinfo->set_service(_service);
            its_eventgroupinfo->set_instance(_instance);
            its_eventgroupinfo->set_eventgroup(eg);
            its_eventgroupinfo->set_max_remote_subscribers(configuration_->get_max_remote_subscribers());
            consumed_eventgroups_[service_instance_t{_service, _instance}][eg] = its_eventgroupinfo;
        }
        its_eventgroupinfo->add_event(its_event);
    }
    consumed_events_[service_instance_t{_service, _instance}][_notifier].event_ = its_event;
}

void routing_manager_client::register_provider_event(service_t _service, instance_t _instance, event_t _notifier,
                                                     const std::set<eventgroup_t>& _eventgroups, const event_type_e _type,
                                                     std::chrono::milliseconds _cycle, bool _change_resets_cycle, bool _update_on_change,
                                                     epsilon_change_func_t _epsilon_change_func,
                                                     std::scoped_lock<std::mutex> const& _lock) {
    std::shared_ptr<provider_event> placeholder;

    if (auto event = find_provided_event(_service, _instance, _notifier, _lock); event) {
        if (event->is_placeholder()) {
            placeholder = event;
        } else {
            // Re-offering an already-registered event is not supported: keep the existing
            // registration (with its live subscribers and value) untouched and reject the re-offer.
            VSOMEIP_ERROR_P << "event: [" << hex4(_service) << "." << hex4(_instance) << ":" << hex4(_notifier)
                            << "] already registered; ignoring re-offer";
            return;
        }
    }
    auto& event = provided_events_[{_service, _instance}][_notifier];
    event = std::make_shared<provider_event>(
            provider_event::definition{
                    .type_ = _type, .service_ = _service, .instance_ = _instance, .event_ = _notifier, .groups_ = _eventgroups},
            provider_event::options{.update_on_change_ = _update_on_change,
                                    .update_resets_cycle_ = _change_resets_cycle,
                                    .epsilon_change_func_ = std::move(_epsilon_change_func)},
            _cycle, io_, [weak_self = weak_from_this(), _service, _instance, _notifier]() {
                if (auto self = weak_self.lock()) {
                    self->periodic_notify(_service, _instance, _notifier);
                }
            });

    if (auto const* service = offered_services_.find({.key_ = {_service, _instance, ANY_MAJOR}, .minor_version_ = ANY_MINOR}); service) {
        VSOMEIP_ERROR_P << "Application [" << hex4(get_client()) << ", '" << host_->get_name() << "', uid " << host_->get_sec_client_uid()
                        << "] registering events for [" << hex4(_service) << "." << hex4(_instance)
                        << "], after already offering the service is wrong behavior! Potentially missing major version on "
                           "following event messages";
        event->set_version(service->key_.major);
    }

    // Move over the subscribers (and their per-client debounce filters) that accumulated on the
    // placeholder while the event was not yet offered.
    if (placeholder) {
        for (auto const& [eventgroup, clients] : event->adopt_subscribers(*placeholder)) {
            for (auto const client : clients) {
                // acknowledged while the event was unknown, but it is offered without this eventgroup: take it back
                send_subscribe_nack(client, _service, _instance, eventgroup, _notifier, PENDING_SUBSCRIPTION_ID, _lock);
                auto const ep = find_provider_endpoint(client, _lock);
                auto const sec_client = ep ? ep->get_sec_client() : vsomeip_sec_client_t{};
                host_->on_subscription(_service, _instance, eventgroup, client, &sec_client, ep ? ep->get_env() : "", false, [](bool) {});
            }
        }
    }
    if (auto any_event = find_provided_event(_service, _instance, ANY_EVENT, _lock); any_event) {
        for (eventgroup_t eventgroup : event->groups()) {
            for (auto subscriber : any_event->get_subscriber(eventgroup)) {
                std::ignore = event->add_subscriber(eventgroup, subscriber, nullptr);
            }
        }
    }
}

void routing_manager_client::periodic_notify(service_t _service, instance_t _instance, event_t _event) {
    // Cyclic re-notify poke from a provider_event timer. provider_event owns the scheduling; here we
    // re-lock provider_mutex_, re-find the event, pull its filtered cyclic subscriber set and send.
    std::scoped_lock its_lock{provider_mutex_};

    if (auto its_event = find_provided_event(_service, _instance, _event, its_lock); its_event) {
        auto [msg, subscriber] = its_event->cyclic();
        if (!msg || subscriber.empty()) {
            return;
        }
        msg->set_session(get_event_session());
        for (auto const& client : subscriber) {
            if (prepare_sending(client, msg, false)) {
                send_event(client, msg, its_lock);
            }
        }
    }
}

void routing_manager_client::unregister_event_base(client_t _client, service_t _service, instance_t _instance, event_t _event,
                                                   bool _is_provided) {
    std::shared_ptr<event> its_unrefed_event;

    if (_is_provided) {
        std::scoped_lock its_lock(provider_mutex_);
        if (auto it_si = provided_events_.find({_service, _instance}); it_si != provided_events_.end()) {
            it_si->second.erase(_event);
        }
    } else {
        std::scoped_lock its_lock(consumer_mutex_);
        auto it_search = consumed_events_.find(service_instance_t{_service, _instance});
        if (it_search != consumed_events_.end()) {
            auto found_entry = it_search->second.find(_event);
            if (found_entry != it_search->second.end()) {
                auto& entry = found_entry->second;
                if (entry.event_) {
                    entry.event_->remove_ref(_client, false);
                    if (!entry.event_->has_ref()) {
                        its_unrefed_event = entry.event_;
                        entry.event_ = nullptr;
                        if (entry.subscriptions_.empty()) {
                            it_search->second.erase(found_entry);
                        }
                    }
                }
            }
        }
    }

    if (its_unrefed_event && !_is_provided) {
        auto its_eventgroups = its_unrefed_event->get_eventgroups();
        for (auto eg : its_eventgroups) {
            auto its_eventgroup_info = find_consumer_eventgroup(_service, _instance, eg);
            if (its_eventgroup_info) {
                its_eventgroup_info->remove_event(its_unrefed_event);
                if (0 == its_eventgroup_info->get_events().size()) {
                    remove_consumer_eventgroup_info(_service, _instance, eg);
                }
            }
        }
    }
}

void routing_manager_client::remove_consumer_eventgroup_info(service_t _service, instance_t _instance, eventgroup_t _eventgroup) {
    std::scoped_lock lck(consumer_mutex_);
    const auto search = consumed_eventgroups_.find(service_instance_t{_service, _instance});
    if (search != consumed_eventgroups_.end()) {
        const auto found_eventgroup = search->second.find(_eventgroup);
        if (found_eventgroup != search->second.end()) {
            search->second.erase(found_eventgroup);
        }
    }
}

std::shared_ptr<provider_event>
routing_manager_client::find_provided_event(service_t _service, instance_t _instance, event_t _event,
                                            [[maybe_unused]] std::scoped_lock<std::mutex> const& _provider_lock) const {
    if (auto const it = provided_events_.find({_service, _instance}); it != provided_events_.end()) {
        if (auto const it_ev = it->second.find(_event); it_ev != it->second.end()) {
            return it_ev->second;
        }
    }
    return nullptr;
}

std::set<std::shared_ptr<event>> routing_manager_client::find_consumed_events(service_t _service, instance_t _instance,
                                                                              eventgroup_t _eventgroup) const {
    std::scoped_lock its_lock(consumer_mutex_);
    const auto search = consumed_eventgroups_.find(service_instance_t{_service, _instance});
    if (search != consumed_eventgroups_.end()) {
        const auto found_eventgroup = search->second.find(_eventgroup);
        if (found_eventgroup != search->second.end()) {
            return found_eventgroup->second->get_events();
        }
    }

    return std::set<std::shared_ptr<event>>();
}

void routing_manager_client::unsubscribe_base(client_t _client, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                              event_t _event, std::scoped_lock<std::mutex> const& _lock) {

    if (_event != ANY_EVENT) {
        auto its_event = find_provided_event(_service, _instance, _event, _lock);
        if (its_event) {
            its_event->remove_subscriber(_eventgroup, _client);
        }
    } else {
        for (auto const& event : find_provided_events_by_group(_service, _instance, _eventgroup, _lock)) {
            event->remove_subscriber(_eventgroup, _client);
        }
    }
}

bool routing_manager_client::insert_subscription(service_t _service, instance_t _instance, eventgroup_t _eventgroup, event_t _event,
                                                 const std::shared_ptr<debounce_filter_impl_t>& _filter, client_t _client,
                                                 std::scoped_lock<std::mutex> const& _lock) {

    if (_event != ANY_EVENT) { // subscribe to specific event
        auto its_event = find_provided_event(_service, _instance, _event, _lock);
        if (its_event) {
            return its_event->add_subscriber(_eventgroup, _client, _filter);
        } else {
            VSOMEIP_WARNING_P << "(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                              << "." << hex4(_event) << "] received subscription for unknown (unrequested /unoffered) event. Creating"
                              << " placeholder event holding subscription until event is requested/offered.";
            return create_placeholder_event_and_subscribe(_service, _instance, _eventgroup, _event, _filter, _client, _lock);
        }
    } else { // subscribe to all events of the eventgroup
        auto its_events = find_provided_events_by_group(_service, _instance, _eventgroup, _lock);
        if (!its_events.empty()) {
            // only events that are part of the eventgroup are found, none of them can reject it
            for (auto const& event : its_events) {
                std::ignore = event->add_subscriber(_eventgroup, _client, _filter);
            }
            return true;
        } else {
            if (auto its_event = find_provided_event(_service, _instance, ANY_EVENT, _lock); its_event) {
                // in case we already have a placeholder add the client to the placeholder for future subscriptions
                VSOMEIP_WARNING_P << ":(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                                  << "." << hex4(_event)
                                  << "] received subscription for unknown eventgroup. Adding the client of the placeholder";
                return its_event->add_subscriber(_eventgroup, _client, _filter);
            } else {
                VSOMEIP_WARNING_P << ":(" << hex4(_client) << "): [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                                  << "." << hex4(_event)
                                  << "] received subscription for unknown (unrequested /unoffered) eventgroup. Creating"
                                  << " placeholder event holding subscription until event is requested/offered.";
                return create_placeholder_event_and_subscribe(_service, _instance, _eventgroup, _event, _filter, _client, _lock);
            }
        }
    }
}
std::set<std::tuple<service_t, instance_t, eventgroup_t>>
routing_manager_client::unsubscribe_client(const client_t _client, [[maybe_unused]] std::scoped_lock<std::mutex> const& _provider_lock) {
    std::set<std::tuple<service_t, instance_t, eventgroup_t>> result;
    for (const auto& [key, eventmap] : provided_events_) {
        for (auto [event_id, event] : eventmap) {
            auto its_eventgroups = event->unsubscribe(_client);
            for (const auto& e : its_eventgroups) {
                result.insert(std::make_tuple(key.service, key.instance, e));
            }
        }
    }

    return result;
}

void routing_manager_client::notify_one(service_t _service, instance_t _instance, event_t _event, std::shared_ptr<payload> _payload,
                                        client_t _client, bool _force) {
    std::scoped_lock its_lock{provider_mutex_};
    if (!offered_services_.contains({.key_ = {_service, _instance, ANY_MAJOR}, .minor_version_ = ANY_MINOR})) {
        // Note that notify_one should really only be used for selective broadcast
        VSOMEIP_ERROR_P << "Attempt to update a event/field for a not provided service [" << hex4(_service) << "." << hex4(_instance) << "."
                        << hex4(_event) << "]";
        return;
    }
    auto its_event = find_provided_event(_service, _instance, _event, its_lock);
    if (its_event) {
        const bool is_local = find_provider_endpoint(_client, its_lock) != nullptr;
        if (!is_local || its_event->is_subscribed(_client)) {
            if (auto msg = its_event->update_without_subscriber(_payload, _force); msg) {
                msg->set_session(get_event_session());
                if (prepare_sending(_client, msg, _force)) {
                    send_event(_client, msg, its_lock);
                }
            }
        } else {
            VSOMEIP_ERROR_P << "Attempt to notify the not-subscribed client: 0x" << hex4(_client) << " about the event/field ["
                            << hex4(_service) << "." << hex4(_instance) << "." << hex4(_event) << "]";
        }
    } else {
        VSOMEIP_ERROR_P << "Attempt to update the undefined event/field [" << hex4(_service) << "." << hex4(_instance) << "."
                        << hex4(_event) << "]";
    }
}

void routing_manager_client::notify_one_current_value(client_t _client, service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                      event_t _event, std::scoped_lock<std::mutex> const& _lock) {
    if (auto its_target = find_provider_endpoint(_client, _lock); its_target) {
        client_t const its_own_client = get_registered_client();
        auto send = [&](auto const& event) {
            if (auto msg = event->get_current(); msg) {
                msg->set_session(get_event_session());
                if (!its_target->send(protocol::create_send_cmd(protocol::id_e::SEND_ID, its_own_client, msg, _client), tc_)) {
                    VSOMEIP_ERROR << VSOMEIP_LOG_PREFIX << "::notify_one_current_value: Failed to send the current value to client 0x"
                                  << hex4(_client) << " for [" << hex4(_service) << "." << hex4(_instance) << "."
                                  << hex4(event->get_event()) << "]";
                }
            }
        };
        if (_event != ANY_EVENT) {
            if (auto event = find_provided_event(_service, _instance, _event, _lock); event) {
                send(event);
            }
        } else {
            for (auto const& event : find_provided_events_by_group(_service, _instance, _eventgroup, _lock)) {
                send(event);
            }
        }
    } else {
        VSOMEIP_WARNING_P << "No target available to send the current value. Client=0x" << hex4(_client) << " service=" << hex4(_service)
                          << "." << hex4(_instance) << " eventgroup=" << hex4(_eventgroup) << " event=" << hex4(_event);
    }
}

void routing_manager_client::notify(service_t _service, instance_t _instance, event_t _event, std::shared_ptr<payload> _payload,
                                    bool _force) {

    std::scoped_lock its_lock{provider_mutex_};

    if (auto its_event = find_provided_event(_service, _instance, _event, its_lock); its_event) {
        auto [msg, subscriber] = its_event->update(_payload, _force);
        if (!msg || subscriber.empty()) {
            return;
        }
        msg->set_session(get_event_session());
        for (auto const& client : subscriber) {
            if (prepare_sending(client, msg, _force)) {
                send_event(client, msg, its_lock);
            }
        }
    } else {
        VSOMEIP_ERROR_P << "Attempt to update the undefined event/field [" << hex4(_service) << "." << hex4(_instance) << "."
                        << hex4(_event) << "]";
    }
}

bool routing_manager_client::is_subscribe_to_any_event_allowed(const vsomeip_sec_client_t* _sec_client, client_t _client,
                                                               service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                               bool _is_provided) {

    auto const is_allowed = [&](auto const& event) {
        bool const val =
                VSOMEIP_SEC_OK == get_security()->is_client_allowed_to_access_member(_sec_client, _service, _instance, event->get_event());
        if (!val) {
            VSOMEIP_ERROR << "vSomeIP Security: Client 0x" << hex4(_client)
                          << " : routing_manager_client::is_subscribe_to_any_event_allowed: " << "subscribes to service/instance/event "
                          << hex4(_service) << "/" << hex4(_instance) << "/" << hex4(event->get_event())
                          << " which violates the security policy!";
        }
        return val;
    };
    if (_is_provided) {
        std::scoped_lock its_lock(provider_mutex_);
        for (auto const& event : find_provided_events_by_group(_service, _instance, _eventgroup, its_lock)) {
            if (!is_allowed(event)) {
                return false;
            }
        }
    } else {
        auto its_eventgroup = find_consumer_eventgroup(_service, _instance, _eventgroup);
        if (its_eventgroup) {
            for (const auto& e : its_eventgroup->get_events()) {
                if (!is_allowed(e)) {
                    return false;
                }
            }
        }
    }

    return true;
}

std::shared_ptr<event> routing_manager_client::find_consumed_event(service_t _service, instance_t _instance, event_t _event) const {
    std::scoped_lock its_lock(consumer_mutex_);
    return find_consumed_event(_service, _instance, _event, its_lock);
}
std::shared_ptr<event> routing_manager_client::find_consumed_event(service_t _service, instance_t _instance, event_t _event,
                                                                   [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) const {
    std::shared_ptr<event> its_event;
    if (const auto search = consumed_events_.find(service_instance_t{_service, _instance}); search != consumed_events_.end()) {
        const auto found_event = search->second.find(_event);
        if (found_event != search->second.end()) {
            its_event = found_event->second.event_;
        }
    }
    return its_event;
}

std::shared_ptr<eventgroupinfo> routing_manager_client::find_consumer_eventgroup(service_t _service, instance_t _instance,
                                                                                 eventgroup_t _eventgroup) const {
    return find_consumer_eventgroup(_service, _instance, _eventgroup, std::scoped_lock{consumer_mutex_});
}

std::set<std::shared_ptr<provider_event>>
routing_manager_client::find_provided_events_by_group(service_t _service, instance_t _instance, eventgroup_t _group,
                                                      [[maybe_unused]] std::scoped_lock<std::mutex> const& _provider_lock) const {

    std::set<std::shared_ptr<provider_event>> its_events;
    if (const auto search = provided_events_.find(service_instance_t{_service, _instance}); search != provided_events_.end()) {
        for (auto const& [_, event] : search->second) {
            if (event && event->is_part_of(_group)) {
                its_events.insert(event);
            }
        }
    }
    return its_events;
}

std::shared_ptr<eventgroupinfo> routing_manager_client::find_consumer_eventgroup(service_t _service, instance_t _instance,
                                                                                 eventgroup_t _eventgroup,
                                                                                 std::scoped_lock<std::mutex> const&) const {
    if (const auto search = consumed_eventgroups_.find(service_instance_t{_service, _instance}); search != consumed_eventgroups_.end()) {
        const auto found_eventgroup = search->second.find(_eventgroup);
        if (found_eventgroup != search->second.end()) {
            return found_eventgroup->second;
        }
    }
    return std::shared_ptr<eventgroupinfo>();
}

void routing_manager_client::stop_offer_service_base([[maybe_unused]] client_t _client, service_t _service, instance_t _instance,
                                                     [[maybe_unused]] major_version_t _major, [[maybe_unused]] minor_version_t _minor,
                                                     [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    if (const auto search = provided_events_.find(service_instance_t{_service, _instance}); search != provided_events_.end()) {
        for (const auto& [event_id, event_ptr] : search->second) {
            event_ptr->reset();
        }
    }
}

bool routing_manager_client::is_offered(service_t _service, instance_t _instance) const {
    std::scoped_lock its_lock(provider_mutex_);
    return is_offered(_service, _instance, its_lock);
}

bool routing_manager_client::is_offered(service_t _service, instance_t _instance, std::scoped_lock<std::mutex> const&) const {
    // ANY_MAJOR/ANY_MINOR are inert in this lookup: local_service_table keys only on
    // (service, instance) and ignores the version fields. See local_service_table.hpp.
    return offered_services_.find({.key_ = {_service, _instance, ANY_MAJOR}, .minor_version_ = ANY_MINOR}) != nullptr;
}

bool routing_manager_client::is_requested(service_t _service, instance_t _instance) const {
    std::scoped_lock its_lock{consumer_mutex_};
    return is_requested(_service, _instance, its_lock);
}

bool routing_manager_client::is_requested(service_t _service, instance_t _instance, std::scoped_lock<std::mutex> const&) const {
    // ANY_MAJOR/ANY_MINOR are inert in this lookup: local_service_table keys only on
    // (service, instance), so contains() ignores the version fields. See local_service_table.hpp.
    // ANY_INSTANCE has to be probed separately; the RIE_ADD path in on_routing_info() does the same.
    for (const instance_t its_instance : {_instance, ANY_INSTANCE}) {
        const protocol::service_data its_request{.key_ = {.service = _service, .instance = its_instance, .major = ANY_MAJOR},
                                                 .minor_version_ = ANY_MINOR};
        if (requests_.contains(its_request) || requests_to_debounce_.contains(its_request)) {
            return true;
        }
    }
    return false;
}

major_version_t routing_manager_client::find_offered_major(service_t _service, instance_t _instance,
                                                           std::scoped_lock<std::mutex> const&) const {
    auto const* its_offer = offered_services_.find({.key_ = {_service, _instance, ANY_MAJOR}, .minor_version_ = ANY_MINOR});
    return its_offer ? its_offer->key_.major : ANY_MAJOR;
}

major_version_t routing_manager_client::find_requested_major(service_t _service, instance_t _instance,
                                                             std::scoped_lock<std::mutex> const&) const {
    for (const instance_t its_instance : {_instance, ANY_INSTANCE}) {
        const protocol::service_data its_probe{.key_ = {.service = _service, .instance = its_instance, .major = ANY_MAJOR},
                                               .minor_version_ = ANY_MINOR};
        if (auto const* its_request = requests_.find(its_probe)) {
            return its_request->key_.major;
        }
        if (auto const* its_request = requests_to_debounce_.find(its_probe)) {
            return its_request->key_.major;
        }
    }
    return ANY_MAJOR;
}

major_version_t routing_manager_client::find_subscribed_major(service_t _service, instance_t _instance,
                                                              std::scoped_lock<std::mutex> const&) const {
    // Mirrors the major that subscribe() put on the wire rather than the requested one: the public
    // subscribe() defaults to DEFAULT_MAJOR while request_service() defaults to ANY_MAJOR, so taking
    // the request here would make SUBSCRIBE and UNSUBSCRIBE disagree for the very common case of an
    // application that passes neither.
    auto const its_subscription =
            std::find_if(pending_subscriptions_.begin(), pending_subscriptions_.end(), [_service, _instance](auto const& _subscription) {
                return _subscription.service_instance_ == service_instance_t{_service, _instance};
            });
    return its_subscription != pending_subscriptions_.end() ? its_subscription->major_ : ANY_MAJOR;
}

std::vector<protocol::register_event_data>
routing_manager_client::stamp_provided_event_registrations(service_t _service, instance_t _instance, major_version_t _major,
                                                           std::scoped_lock<std::mutex, std::mutex> const&) {
    std::vector<protocol::register_event_data> its_resolved;
    for (auto& its_registration : provided_event_registrations_) {
        if (its_registration.service_key_.service != _service || its_registration.service_key_.instance != _instance
            || its_registration.service_key_.major == _major) {
            continue;
        }
        its_registration.service_key_.major = _major;
        its_resolved.push_back(its_registration);
    }
    return its_resolved;
}

std::vector<protocol::register_event_data>
routing_manager_client::release_consumed_event_registrations(service_t _service, instance_t _instance, major_version_t _major,
                                                             std::scoped_lock<std::mutex> const&) {
    std::vector<protocol::register_event_data> its_released;
    // _instance == ANY_INSTANCE matches every pending instance of _service: a wildcard request covers
    // them all.
    auto const stays_pending = [_service, _instance](protocol::register_event_data const& _registration) {
        return _registration.service_key_.service != _service
                || (_instance != ANY_INSTANCE && _registration.service_key_.instance != _instance);
    };
    // Filtered in place, keeps both orders, no temporary buffer.
    auto its_write = pending_consumed_event_registrations_.begin();
    for (auto it = pending_consumed_event_registrations_.begin(); it != pending_consumed_event_registrations_.end(); ++it) {
        if (stays_pending(*it)) {
            if (its_write != it) {
                *its_write = std::move(*it);
            }
            ++its_write;
            continue;
        }
        it->service_key_.major = _major;
        its_released.push_back(*it);
        consumed_event_registrations_.push_back(std::move(*it));
    }
    pending_consumed_event_registrations_.erase(its_write, pending_consumed_event_registrations_.end());
    return its_released;
}

bool routing_manager_client::is_subscribed(service_t _service, instance_t _instance, eventgroup_t _eventgroup, event_t _event) const {
    std::scoped_lock its_lock{consumer_mutex_};
    return is_subscribed(_service, _instance, _eventgroup, _event, its_lock);
}

bool routing_manager_client::is_subscribed(service_t _service, instance_t _instance, eventgroup_t _eventgroup, event_t _event,
                                           std::scoped_lock<std::mutex> const&) const {
    return std::any_of(pending_subscriptions_.begin(), pending_subscriptions_.end(),
                       [_service, _instance, _eventgroup, _event](const subscription_data_t& _subscription) {
                           return _subscription.service_instance_ == service_instance_t{_service, _instance}
                           && (_eventgroup == ANY_EVENTGROUP || _subscription.eventgroup_ == _eventgroup)
                                   && (_event == ANY_EVENT || _subscription.event_ == ANY_EVENT || _subscription.event_ == _event);
                       });
}

session_t routing_manager_client::get_event_session() {
    return host_->get_session(false);
}

bool routing_manager_client::send_event_to(const client_t, const std::shared_ptr<endpoint_definition>&, std::shared_ptr<message>) {
    VSOMEIP_ERROR_P << "Not implemented";
    return false;
}

client_t routing_manager_client::get_client() const {
    return host_->get_client();
}

client_t routing_manager_client::get_registered_client() const {
    std::scoped_lock lock{mutex_};
    return state_machine_->client();
}

void routing_manager_client::finish_shutdown() {
    {
        // By now all endpoints have been stopped
        // -> all still queued continuations will be marked "stale"
        std::scoped_lock its_lock(provider_mutex_);
        // also mark boardnet continuations that are in flight as stale
        ++lc_count_;
        // any in-flight continuation is now either "stale" or "done" as it had acquired the provider lock.
        clear_remote_subscriptions(its_lock);
        cleanup_subscriber(its_lock);
    }
    {
        std::scoped_lock lock(consumer_mutex_);
        auto removed = available_services_.clear();
        for (auto const& [service, instance, major, minor, client] : removed) {
            on_stop_offer_service(service, instance, major, minor, true, lock);
        }
        // By now every consumer endpoint was removed through its cleanup handler, which erases only
        // the entries it was invoked for. The ones that never got an endpoint (added upon receiving
        // routing_info) are still around and must not survive into a subsequent start().
        consumer_.clear();
    }
    if (status_logger_) {
        status_logger_->stop();
    }

    host_->on_state(state_type_e::ST_DEREGISTERED);
}
std::string const& routing_manager_client::get_name() const {
    return host_->get_name();
}

vsomeip_sec_client_t routing_manager_client::get_sec_client() const {
    return host_->get_sec_client();
}

bool routing_manager_client::is_available(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor) const {
    std::scoped_lock its_lock{consumer_mutex_};
    return available_services_.has_available(_service, _instance, _major, _minor);
}

bool routing_manager_client::are_available(available_t& _available, service_t _service, instance_t _instance, major_version_t _major,
                                           minor_version_t _minor) const {
    std::scoped_lock its_lock{consumer_mutex_};

    available_services_.for_each_available(_service, _instance, _major, _minor, [&_available](const local_offering_table::entry& e) {
        _available[e.service][e.instance][e.major] = e.minor;
        return true;
    });

    return !_available.empty();
}

void routing_manager_client::send_back_cached_event_unlocked(service_t _service, instance_t _instance, event_t _event,
                                                             std::scoped_lock<std::mutex> const& _consumer_lock) {
    auto its_event = find_consumed_event(_service, _instance, _event, _consumer_lock);
    if (its_event && its_event->is_field() && its_event->is_set()) {
        auto its_message = runtime::get()->create_notification();
        its_message->set_service(_service);
        its_message->set_method(_event);
        its_message->set_interface_version(its_event->get_version());
        its_message->set_instance(_instance);
        its_message->set_payload(its_event->get_payload());
        its_message->set_initial(true);
        host_->on_message(std::move(its_message));
        VSOMEIP_INFO_P << "Sending back cached event (" << hex4(get_client()) << "): [" << hex4(_service) << "." << hex4(_instance) << "."
                       << static_cast<int>(its_event->get_version()) << ":" << hex4(_event) << "]";
    }
}

void routing_manager_client::send_back_cached_eventgroup_unlocked(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                                  std::scoped_lock<std::mutex> const&) {
    const auto search = consumed_eventgroups_.find(service_instance_t{_service, _instance});
    if (search == consumed_eventgroups_.end()) {
        return;
    }
    const auto found_eventgroup = search->second.find(_eventgroup);
    if (found_eventgroup == search->second.end()) {
        return;
    }
    for (const auto& e : found_eventgroup->second->get_events()) {
        if (e && e->is_field() && e->is_set()) {
            auto its_message = runtime::get()->create_notification();
            its_message->set_service(_service);
            its_message->set_method(e->get_event());
            its_message->set_interface_version(e->get_version());
            its_message->set_instance(_instance);
            its_message->set_payload(e->get_payload());
            its_message->set_initial(true);
            host_->on_message(std::move(its_message));
            VSOMEIP_INFO_P << "Sending back cached event (" << hex4(get_client()) << "): [" << hex4(_service) << "." << hex4(_instance)
                           << "." << static_cast<int>(e->get_version()) << ":" << hex4(e->get_event()) << "] from eventgroup "
                           << hex4(_eventgroup);
        }
    }
}

std::shared_ptr<local_endpoint> routing_manager_client::find_or_create_consumer_ep(client_t _client) {
    std::scoped_lock lock{consumer_mutex_};
    auto const it = consumer_.find(_client);
    if (it == consumer_.end()) {
        // because we add unconditionally an entry to this map, upon receiving routing_info
        // -> not finding any entry means we better not connect (would be possible via uds)
        VSOMEIP_WARNING_P << "No consumer entry found for: 0x" << hex4(_client);
        return nullptr;
    }
    if (!it->second.ep_) {
        auto ep = ep_mgr_->create_consumer_endpoint(_client, get_client(), it->second.address_, it->second.port_, it->second.sec_client_);
        if (!ep) {
            return nullptr;
        }
        it->second.ep_ = ep;
        // TODO this should be adjusted, but it does imply we need to take a deep look how to delete what security mapping
        register_error_handler(_client, ep, connection_role_e::consumer);
        ep->start();
    }
    return it->second.ep_;
}

std::shared_ptr<local_endpoint> routing_manager_client::find_consumer_ep(client_t _client) {
    std::scoped_lock lock{consumer_mutex_};
    auto const it = consumer_.find(_client);
    return it == consumer_.end() ? nullptr : it->second.ep_;
}

std::optional<vsomeip_sec_client_t> routing_manager_client::find_consumer_sec_client(client_t _client) const {
    std::scoped_lock lock{consumer_mutex_};
    auto const it = consumer_.find(_client);
    return it == consumer_.end() ? std::nullopt : it->second.sec_client_;
}

async::hook routing_manager_client::flush_sender([[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    // Takes the lock of the caller, so that stop() flushes the sender within the same critical
    // section in which it deregistered
    if (on_sender_stopped_) {
        VSOMEIP_INFO_P << "Interrupting the reconnect process due to stop";
    }
    on_sender_stopped_ = async::trigger(io_);
    auto ret = on_sender_stopped_.get_hook();
    if (sender_) {
        VSOMEIP_INFO_P << "starting to flush the sender";
        sender_->start_flushing();
    } else {
        VSOMEIP_INFO_P << "sender already cleared";
        on_sender_stopped_.fire();
        on_sender_stopped_ = {};
    }
    // Flushing that takes longer than expected escalates to a cleanup of the sender, whose
    // cleanup handler then still fires the trigger the returned hook waits on
    auto when_stopped = ret.when_not_within(std::chrono::milliseconds(500), [weak_self = weak_from_this()] {
        VSOMEIP_WARNING << "rmc::stop: sender was not flushed and stopped within time. Requesting its cleanup";
        if (auto self = weak_self.lock(); self) {
            std::scoped_lock lock{self->mutex_};
            if (self->sender_) {
                self->sender_->request_cleanup(true);
            }
        }
    });
    // No further routing info arrives once the sender is stopped. Drop the routing info for which no consumer endpoint
    // was created, so that a racing subscribe or request can no longer create one once the consumer endpoints flush begins.
    // The entries with an endpoint are kept.
    return when_stopped.then([weak_self = weak_from_this()] {
        if (auto self = weak_self.lock(); self) {
            std::scoped_lock its_lock{self->consumer_mutex_};
            for (auto it = self->consumer_.begin(); it != self->consumer_.end();) {
                if (!it->second.ep_) {
                    auto removed = self->available_services_.remove_all_for_client(it->first);
                    for (auto const& [its_service, its_instance, its_major, its_minor, its_client] : removed) {
                        self->on_stop_offer_service(its_service, its_instance, its_major, its_minor, true, its_lock);
                    }
                    it = self->consumer_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    });
}

async::hook routing_manager_client::flush_consumer() {
    std::scoped_lock its_lock{consumer_mutex_};
    if (on_consumer_cleaned_) {
        // Since this is only called by stop, even if a reconnect hook had attached a continuation,
        // since the hook went out of scope (since reconnect finished),
        // Resetting the trigger will delete the reconnect continuation
        // and instead the stop one will run
        VSOMEIP_WARNING_P << "Interrupting the reconnect in favor of stop";
    }
    on_consumer_cleaned_ = async::trigger(io_);
    bool done{true};
    for (auto const& [client, data] : consumer_) {
        if (data.ep_) {
            done = false;
            data.ep_->start_flushing();
        }
    }
    auto ret = on_consumer_cleaned_.get_hook();
    if (done) {
        on_consumer_cleaned_.fire();
        on_consumer_cleaned_ = {};
    }
    // Flushing that takes longer than expected escalates to a cleanup of the endpoints, whose
    // cleanup handlers then still fire the trigger the returned hook waits on
    return ret.when_not_within(std::chrono::milliseconds(500), [weak_self = weak_from_this()] {
        VSOMEIP_WARNING << "rmc::stop: consumer endpoints were not flushed within time. Requesting their cleanup";
        if (auto self = weak_self.lock(); self) {
            std::scoped_lock lock{self->consumer_mutex_};
            for (auto const& [client, data] : self->consumer_) {
                if (data.ep_) {
                    data.ep_->request_cleanup(true);
                }
            }
        }
    });
}

async::hook routing_manager_client::flush_provider() {
    std::scoped_lock its_lock{provider_mutex_};
    if (on_provider_cleaned_) {
        // Since this is only called by stop, even if a reconnect hook had attached a continuation,
        // since the hook went out of scope (since reconnect finished),
        // Resetting the trigger will delete the reconnect continuation
        // and instead the stop one will run
        VSOMEIP_WARNING_P << "Interrupting the reconnect in favor of stop";
    }
    on_provider_cleaned_ = async::trigger(io_);
    bool done{true};
    for (auto& [client, data] : provider_endpoints_) {
        if (data.active_) {
            done = false;
            data.active_->start_flushing();
        }
        if (data.pending_) {
            data.pending_->stop(true);
            data.pending_ = nullptr;
        }
    }
    auto ret = on_provider_cleaned_.get_hook();
    if (done) {
        on_provider_cleaned_.fire();
        on_provider_cleaned_ = {};
    }
    // Flushing that takes longer than expected escalates to a cleanup of the endpoints, whose
    // cleanup handlers then still fire the trigger the returned hook waits on
    return ret.when_not_within(std::chrono::milliseconds(500), [weak_self = weak_from_this()] {
        VSOMEIP_WARNING << "rmc::stop: producer endpoints were not flushed and stopped within time. Requesting their cleanup";
        if (auto self = weak_self.lock(); self) {
            std::scoped_lock lock{self->provider_mutex_};
            for (auto const& [client, data] : self->provider_endpoints_) {
                if (data.active_) {
                    data.active_->request_cleanup(true);
                }
            }
        }
    });
}

std::shared_ptr<policy_manager_impl> routing_manager_client::get_policy_manager() const {
    return host_->get_policy_manager_impl();
}

std::shared_ptr<security> routing_manager_client::get_security() const {
    return host_->get_security();
}

void routing_manager_client::add_provider_endpoint(std::shared_ptr<local_endpoint> _ep, uint32_t _token,
                                                   [[maybe_unused]] std::scoped_lock<std::mutex> const& _provider_lock) {
    if (_token != provider_token_) {
        _ep->stop(true);
        return;
    }
    auto const client = _ep->connected_client();
    if (auto const it = provider_endpoints_.find(client); it != provider_endpoints_.end()) {
        if (it->second.active_) {
            VSOMEIP_WARNING_P << "Already existing endpoint found for client 0x" << hex4(client)
                              << ". Enforcing a clean-up of endpoint:" << it->second.active_->name()
                              << " but queuing endpoint: " << _ep->name();
            if (it->second.pending_) {
                VSOMEIP_WARNING_P << "Replacing existing pending connection: " << it->second.pending_->name() << " for client 0x"
                                  << hex4(client);
                it->second.pending_->stop(true);
            }
            it->second.pending_ = _ep;
            it->second.active_->request_cleanup(true);
            return;
        }
    }
    register_error_handler(client, _ep, connection_role_e::provider);
    auto& data = provider_endpoints_[client];
    data.active_ = _ep;
    _ep->start(data.token_);
    VSOMEIP_INFO_P << "self 0x" << hex4(get_client()) << ", client 0x" << hex4(client) << ", connection > " << _ep->name();
}

void routing_manager_client::remove_provider_endpoint(client_t _client, bool _due_to_error,
                                                      [[maybe_unused]] std::scoped_lock<std::mutex> const& _lock) {
    VSOMEIP_INFO_P << "self 0x" << hex4(get_client()) << ", client 0x" << hex4(_client) << ", error " << _due_to_error;
    if (auto const it = provider_endpoints_.find(_client); it != provider_endpoints_.end()) {
        if (it->second.active_) {
            it->second.active_->stop(_due_to_error);
            it->second.active_ = nullptr;
            bump_token(it->second.token_);
        }
        if (it->second.pending_) {
            auto ep = std::move(it->second.pending_);
            it->second.pending_ = nullptr;
            // Passing the *current* provider_token_ (rather than ep's original capture-time token)
            // is safe: stop()/reconnect() both bump provider_token_ as their first step and only
            // later clear pending_ (via flush_provider()/request_cleanup_provider()), all while
            // holding provider_mutex_. So if pending_ was still set here, no such bump-then-clear
            // cycle has completed since ep was queued - either none is in progress (nothing to
            // invalidate), or one is still ahead of us and will stop this endpoint once promoted.
            add_provider_endpoint(ep, provider_token_, _lock);
        }
    }
    if (on_provider_cleaned_
        && std::none_of(provider_endpoints_.begin(), provider_endpoints_.end(), [](auto const& _d) { return _d.second.active_; })) {
        on_provider_cleaned_.fire();
        on_provider_cleaned_ = {};
    }
}
std::shared_ptr<local_endpoint>
routing_manager_client::find_provider_endpoint(client_t _client,
                                               [[maybe_unused]] std::scoped_lock<std::mutex> const& _provider_lock) const {
    if (auto const it = provider_endpoints_.find(_client); it != provider_endpoints_.end()) {
        return it->second.active_;
    }
    return nullptr;
}

std::shared_ptr<local_endpoint>
routing_manager_client::find_provider_endpoint_by_address(const boost::asio::ip::address& _peer_address, port_t _peer_port,
                                                          [[maybe_unused]] std::scoped_lock<std::mutex> const& _provider_lock) const {
    for (auto const& [client, d] : provider_endpoints_) {
        if (d.active_) {
            auto const its_peer = d.active_->peer_endpoint();
            if (its_peer.port() == _peer_port && its_peer.address() == _peer_address) {
                return d.active_;
            }
        }
    }
    return nullptr;
}

uint32_t routing_manager_client::provider_token(client_t _client,
                                                [[maybe_unused]] std::scoped_lock<std::mutex> const& _provider_lock) const {
    if (auto const it = provider_endpoints_.find(_client); it != provider_endpoints_.end()) {
        return it->second.token_;
    }
    return invalid_client_token_;
}

} // namespace vsomeip_v3

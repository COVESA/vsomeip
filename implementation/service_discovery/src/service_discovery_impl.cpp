// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include <tuple>
#include <vsomeip/constants.hpp>

#include <chrono>
#include <iomanip>
#include <forward_list>
#include <sstream>
#include <thread>
#include <algorithm>

#include "logger_ext.hpp"
#include "../include/constants.hpp"
#include "../include/defines.hpp"
#include "../include/deserializer.hpp"
#include "../include/enumeration_types.hpp"
#include "../include/eventgroupentry_impl.hpp"
#include "../include/ipv4_option_impl.hpp"
#include "../include/ipv6_option_impl.hpp"
#include "../include/selective_option_impl.hpp"
#include "../include/message_impl.hpp"
#include "../include/remote_subscription_ack.hpp"
#include "../include/request.hpp"
#include "../include/service_discovery_host.hpp"
#include "../include/service_discovery_impl.hpp"
#include "../include/serviceentry_impl.hpp"
#include "../include/subscription.hpp"
#include "../../configuration/include/configuration.hpp"
#include "../../endpoints/include/abstract_socket_factory.hpp"
#include "../../endpoints/include/client_endpoint.hpp"
#include "../../endpoints/include/endpoint_definition.hpp"
#include "../../endpoints/include/tcp_client_endpoint_impl.hpp"
#include "../../endpoints/include/tcp_server_endpoint_impl.hpp"
#include "../../endpoints/include/udp_server_endpoint_impl.hpp"
#include "../../message/include/serializer.hpp"
#include "../../plugin/include/plugin_manager_impl.hpp"
#include "../../routing/include/event.hpp"
#include "../../routing/include/eventgroupinfo.hpp"
#include "../../routing/include/serviceinfo.hpp"
#include "../../utility/include/bithelper.hpp"
#include "../../utility/include/blocking_guard.hpp"
#include "../../utility/include/utility.hpp"
#include "../../tracing/include/connector_impl.hpp"
#include "../../tracing/include/header.hpp"
#include "vsomeip/primitive_types.hpp"

namespace vsomeip_v3 {

#define VSOMEIP_LOG_PREFIX "sdi"

namespace sd {

const char* reliability_to_str(reliability_type_e _type) {
    switch (_type) {
    case reliability_type_e::RT_RELIABLE:
        return "RT_RELIABLE";
    case reliability_type_e::RT_UNRELIABLE:
        return "RT_UNRELIABLE";
    case reliability_type_e::RT_BOTH:
        return "RT_BOTH";
    default:
        return "RT_UNKNOWN";
    }
}

service_discovery_impl::service_discovery_impl(service_discovery_host* _host, const std::shared_ptr<configuration>& _configuration,
                                               std::shared_ptr<trace::connector_impl> _trace_connector) :
    io_(_host->get_io()), host_(_host), configuration_(_configuration), tc_(std::move(_trace_connector)), port_(VSOMEIP_SD_DEFAULT_PORT),
    reliable_(false), serializer_(std::make_shared<serializer>(configuration_->get_buffer_shrink_threshold())),
    deserializer_(std::make_shared<deserializer>(configuration_->get_buffer_shrink_threshold())), ttl_timer_(io_),
    ttl_timer_runtime_(VSOMEIP_SD_DEFAULT_CYCLIC_OFFER_DELAY / 2), ttl_(VSOMEIP_SD_DEFAULT_TTL),
    subscription_expiration_timer_(abstract_socket_factory::get()->create_timer(io_)),
    offer_debounce_time_(VSOMEIP_SD_DEFAULT_OFFER_DEBOUNCE_TIME), repetitions_base_delay_(VSOMEIP_SD_DEFAULT_REPETITIONS_BASE_DELAY),
    repetitions_max_(VSOMEIP_SD_DEFAULT_REPETITIONS_MAX), cyclic_offer_delay_(VSOMEIP_SD_DEFAULT_CYCLIC_OFFER_DELAY),
    offer_debounce_timer_(io_), find_initial_debounce_time_(VSOMEIP_SD_INITIAL_FIND_DEBOUNCE_TIME),
    remaining_find_initial_debounce_reps_(VSOMEIP_SD_INITIAL_FIND_DEBOUNCE_REPS),
    find_debounce_time_(VSOMEIP_SD_DEFAULT_FIND_DEBOUNCE_TIME), find_debounce_timer_(io_), main_phase_timer_(io_), is_suspended_(false),
    sd_generation_(0), suspend_stop_offer_watchdog_{io_}, stop_offer_watchdog_time_{VSOMEIP_SD_STOP_OFFER_WATCHDOG_TIME},
    offers_watchdog_{io_}, offers_watchdog_time_{VSOMEIP_SD_OFFERS_WATCHDOG_TIME}, offers_received_after_last_resume_{0},
    offers_received_{0}, offer_entries_sent_{0}, offer_entries_sent_after_last_resume_{0},
    last_multicast_processed_{std::chrono::steady_clock::now()} {

    next_subscription_expiration_ = std::chrono::steady_clock::now() + std::chrono::hours(24);
}

service_discovery_impl::~service_discovery_impl() { }

void service_discovery_impl::init() {
    unicast_ = configuration_->get_unicast_address();
    sd_multicast_ = configuration_->get_sd_multicast();
    sd_multicast_addr_ = boost::asio::ip::make_address(sd_multicast_);

    port_ = configuration_->get_sd_port();
    reliable_ = (configuration_->get_sd_protocol() == "tcp");

    ttl_ = configuration_->get_sd_ttl();

    // no need for "real" entrophy here, it's good enough to seed with uptime; avoid `random_device`
    random_generator_.seed(static_cast<std::mt19937::result_type>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::high_resolution_clock::now().time_since_epoch()).count()));

    repetitions_base_delay_ = std::chrono::milliseconds(configuration_->get_sd_repetitions_base_delay());
    repetitions_max_ = configuration_->get_sd_repetitions_max();
    cyclic_offer_delay_ = std::chrono::milliseconds(configuration_->get_sd_cyclic_offer_delay());
    remaining_find_initial_debounce_reps_ = configuration_->get_sd_find_initial_debounce_reps();
    find_initial_debounce_time_ = std::chrono::milliseconds(configuration_->get_sd_find_initial_debounce_time());
    offer_debounce_time_ = std::chrono::milliseconds(configuration_->get_sd_offer_debounce_time());
    ttl_timer_runtime_ = cyclic_offer_delay_ / 2;
    find_debounce_time_ = std::chrono::milliseconds(configuration_->get_sd_find_debounce_time());

    ttl_factor_offers_ = configuration_->get_ttl_factor_offers();
    ttl_factor_subscriptions_ = configuration_->get_ttl_factor_subscribes();
    stop_offer_watchdog_time_ = std::chrono::milliseconds(configuration_->get_sd_stop_offer_watchdog_time());
    if (stop_offer_watchdog_time_ != std::chrono::milliseconds::zero()) {
        VSOMEIP_INFO << "Service Discovery Stop Offer watchdog enabled.";
    }
    offers_watchdog_time_ = std::chrono::milliseconds(configuration_->get_sd_offers_watchdog_time());
    if (offers_watchdog_time_ != std::chrono::milliseconds::zero()) {
        VSOMEIP_INFO << "Service Discovery Offer watchdog enabled.";
    }

    sd_acceptance_rules_ = configuration_->get_sd_acceptance_rules();
}

void service_discovery_impl::start(const versioned_services_t& _offers, bool _start_offer_watchdog) {
    bool restart_endpoint{false};

    if (!endpoint_) {
        endpoint_ = host_->create_service_discovery_endpoint(sd_multicast_, port_, reliable_);

        if (!endpoint_) {
            VSOMEIP_ERROR << "Couldn't start service discovery";
            return;
        }
    } else if (is_suspended_) {
        restart_endpoint = true;
    }
    {
        std::scoped_lock its_lock(serialize_mutex_);
        sessions_sent_.clear();
    }

    if (is_suspended_) {
        // make sure to sent out FindService messages after resume
        {
            std::scoped_lock its_lock(requested_mutex_);
            for (const auto& [si, req] : requested_) {
                req->set_sent_counter(0);
            }
        }
    }
    if (stop_offer_watchdog_time_ != std::chrono::milliseconds::zero()) {
        std::scoped_lock lock{suspend_stop_offer_mutex_};
        suspend_stop_offer_watchdog_.cancel();
    }

    // see PRS_SOMEIPSD_00399: initial wait phase before sending any messages
    std::uniform_int_distribution<uint32_t> distribution{configuration_->get_sd_initial_delay_min(),
                                                         configuration_->get_sd_initial_delay_max()};
    std::chrono::milliseconds initial_delay{distribution(random_generator_)};

    if (offers_watchdog_time_ != std::chrono::milliseconds::zero()) {
        offers_received_after_last_resume_ = offers_received_.load();
        offer_entries_sent_after_last_resume_ = offer_entries_sent_.load();
        offers_watchdog_.cancel();
        if (_start_offer_watchdog) {
            // No offer leaves before the initial wait phase ends, so the watchdog only starts counting then.
            const auto its_window = offers_watchdog_time_ + initial_delay;
            VSOMEIP_INFO_P << "Start_offer_watchdog, window=" << its_window.count() << "ms";
            offers_watchdog_.expires_after(its_window);
            offers_watchdog_.async_wait([this, its_offers_received = offers_received_after_last_resume_.load(),
                                         its_window](const boost::system::error_code& _error) {
                check_offer_services(_error, its_offers_received, its_window);
            });
        }
    }

    // Start processing incoming messages.
    {
        std::scoped_lock its_lock(mutex_);
        sessions_received_.clear();
        sessions_received_by_peer_.clear();
        is_suspended_ = false;
    }

    if (restart_endpoint) {
        // Resume sd endpoint
        endpoint_->restart();
    }

    // collect the offers before the initial wait phase is started, otherwise
    // they may miss its end and be delayed by one offer debounce time
    for (const auto& [service, info] : _offers) {
        offer_service(info);
    }

    start_main_phase_timer();
    {
        std::scoped_lock its_lock{debounce_timer_mutex_};
        start_offer_debounce_timer(initial_delay, sd_generation_, its_lock);
        start_find_debounce_timer(initial_delay, sd_generation_, its_lock);
    }
    start_ttl_timer();
}

void service_discovery_impl::suspend() {
    std::scoped_lock its_lock(mutex_);
    is_suspended_ = true;
    stop_ttl_timer();
    {
        std::scoped_lock its_lock{debounce_timer_mutex_};
        ++sd_generation_;
    }
    stop_find_debounce_timer();
    stop_offer_debounce_timer();
    stop_main_phase_timer();
    offers_watchdog_.cancel();
    observed_hosts_.clear();
}

void service_discovery_impl::suspend_endpoint() {
    if (!endpoint_) {
        return;
    }

    // flush SOME/IP-SD ,e.g., make sure all StopOffers/StopSubs were actually sent!
    if (auto const its_server_endpoint = std::dynamic_pointer_cast<udp_server_endpoint_impl>(endpoint_)) {
        its_server_endpoint->wait_until_sent();
    }

    endpoint_->stop(false);
}

void service_discovery_impl::stop() {
    suspend(); // for general cleanup

    {
        std::scoped_lock its_lock(collected_offers_mutex_);
        collected_offers_.clear(); // because it holds refs to serviceinfo (therefore endpoints)
    }
    {
        std::scoped_lock its_lock(repetition_phase_timers_mutex_);
        repetition_phase_timers_.clear();
    }
    {
        std::scoped_lock its_lock(find_repetition_phase_timers_mutex_);
        find_repetition_phase_timers_.clear();
    }

    {
        std::scoped_lock its_lock(subscribed_mutex_);
        pending_remote_subscriptions_.clear();
        subscribed_.clear();
    }
}

void service_discovery_impl::request_service(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor,
                                             ttl_t _ttl) {
    bool state_changed = false;
    {
        std::scoped_lock its_lock(requested_mutex_);
        // Keyed including major: two majors of the same (service, instance) are tracked as
        // separate pending requests, each with its own FindService repetition/debounce state --
        // otherwise the second request silently no-ops because the (service, instance) slot is
        // already taken by the first.
        auto [it, inserted] = requested_.emplace(versioned_service_instance_t{_service, _instance, _major}, std::shared_ptr<request>{});
        if (inserted) {
            it->second = std::make_shared<request>(_major, _minor, _ttl);
            state_changed = true;
        }
    }
    if (state_changed) {
        VSOMEIP_INFO << "REQUEST SD: [" << hex4(_service) << "." << hex4(_instance) << ":" << static_cast<int>(_major) << "." << _minor
                     << "]";
    }
}

void service_discovery_impl::release_service(service_t _service, instance_t _instance, major_version_t _major) {
    bool state_changed = false;
    {
        std::scoped_lock its_lock(requested_mutex_);
        // Keyed including major: only forget the specific major being released, so a different
        // client's still-active request for another major of the same (service, instance) keeps
        // its own FindService repetition/debounce state untouched.
        if (auto it = requested_.find(versioned_service_instance_t{_service, _instance, _major}); it != requested_.end()) {
            requested_.erase(it);
            state_changed = true;
        }
    }
    if (state_changed) {
        VSOMEIP_INFO << "RELEASE SD: [" << hex4(_service) << "." << hex4(_instance) << ":" << static_cast<int>(_major) << "]";
    }
}

void service_discovery_impl::reset_request_sent_counter(service_t _service, instance_t _instance, major_version_t _major) {
    std::scoped_lock its_lock{requested_mutex_};
    // Only the major whose TTL expired goes back into the FindService repetition phase; another,
    // still-available major must keep its own "already found" state.
    if (auto it = requested_.find(versioned_service_instance_t{_service, _instance, _major}); it != requested_.end()) {
        it->second->set_sent_counter(0);
    }
    // Unlike an event, a FindService request may legitimately be made for ANY_MAJOR and is stored
    // under that key. TTL expiry is always reported for a concrete major, but such a requester cares
    // about any major disappearing exactly as much as it cared about one appearing.
    if (auto it = requested_.find(versioned_service_instance_t{_service, _instance, ANY_MAJOR}); it != requested_.end()) {
        it->second->set_sent_counter(0);
    }
}

void service_discovery_impl::update_request(service_t _service, instance_t _instance, major_version_t _major) {
    std::scoped_lock its_lock(requested_mutex_);
    const auto its_counter = uint8_t(repetitions_max_ + 1);
    if (auto it = requested_.find(versioned_service_instance_t{_service, _instance, _major}); it != requested_.end()) {
        it->second->set_sent_counter(its_counter);
    }
    // An incoming OfferService carries a concrete major, but it also satisfies a request stored under
    // ANY_MAJOR -- stop that one's repetition phase too, or it keeps sending redundant Finds for a
    // service that is already available.
    if (auto it = requested_.find(versioned_service_instance_t{_service, _instance, ANY_MAJOR}); it != requested_.end()) {
        it->second->set_sent_counter(its_counter);
    }
}

void service_discovery_impl::subscribe(service_t _service, instance_t _instance, eventgroup_t _eventgroup, major_version_t _major,
                                       ttl_t _ttl, client_t _client, const std::shared_ptr<eventgroupinfo>& _info) {

    if (is_suspended_) {
        VSOMEIP_WARNING_P << "Ignoring subscription to [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                          << "] as we are suspended";
        return;
    }

    std::scoped_lock its_lock(subscribed_mutex_);
    if (auto found_si = subscribed_.find({_service, _instance, _major}); found_si != subscribed_.end()) {
        if (auto found_eventgroup = found_si->second.find(_eventgroup); found_eventgroup != found_si->second.end()) {
            if (auto its_subscription = found_eventgroup->second; its_subscription->is_selective()) {
                if (its_subscription->add_client(_client, subscription_state_e::ST_NOT_ACKNOWLEDGED)) {
                    its_subscription->set_stop_subscribe_pending_since(std::chrono::steady_clock::now());
                    send_subscription(its_subscription, _service, _instance, _eventgroup, _client);
                }
            }
            return;
        }
    }

    std::shared_ptr<boardnet_endpoint> its_reliable, its_unreliable;
    get_subscription_endpoints(_service, _instance, _major, its_reliable, its_unreliable);

    // New subscription
    std::shared_ptr<subscription> its_subscription = create_subscription(_major, _ttl, its_reliable, its_unreliable, _info);

    if (!its_subscription) {
        VSOMEIP_ERROR_P << "Creating subscription failed!";
        return;
    }

    subscribed_[{_service, _instance, _major}][_eventgroup] = its_subscription;

    its_subscription->add_client(_client, subscription_state_e::ST_NOT_ACKNOWLEDGED);

    send_subscription(its_subscription, _service, _instance, _eventgroup, _client);
}

void service_discovery_impl::send_subscription(const std::shared_ptr<subscription>& _subscription, const service_t _service,
                                               const instance_t _instance, const eventgroup_t _eventgroup, const client_t _client) {
    (void)_client;

    auto its_reliable = _subscription->get_endpoint(true);
    auto its_unreliable = _subscription->get_endpoint(false);

    boost::asio::ip::address its_address;
    get_subscription_address(its_reliable, its_unreliable, its_address);
    if (!its_address.is_unspecified()) {
        entry_data_t its_data;
        const reliability_type_e its_reliability_type = get_eventgroup_reliability(_service, _instance, _eventgroup, _subscription);
        if (its_reliability_type == reliability_type_e::RT_UNRELIABLE && its_unreliable) {
            if (its_unreliable->is_established()) {
                its_data = create_eventgroup_entry(_service, _instance, _eventgroup, _subscription, its_reliability_type);
            } else {
                _subscription->set_udp_connection_established(false);
            }
        } else if (its_reliability_type == reliability_type_e::RT_RELIABLE && its_reliable) {
            if (its_reliable->is_established()) {
                its_data = create_eventgroup_entry(_service, _instance, _eventgroup, _subscription, its_reliability_type);
            } else {
                _subscription->set_tcp_connection_established(false);
            }
        } else if (its_reliability_type == reliability_type_e::RT_BOTH && its_reliable && its_unreliable) {
            if (its_reliable->is_established() && its_unreliable->is_established()) {
                its_data = create_eventgroup_entry(_service, _instance, _eventgroup, _subscription, its_reliability_type);
            } else {
                if (!its_reliable->is_established()) {
                    _subscription->set_tcp_connection_established(false);
                }
                if (!its_unreliable->is_established()) {
                    _subscription->set_udp_connection_established(false);
                }
            }
        } else if (its_reliability_type == reliability_type_e::RT_UNKNOWN) {
            VSOMEIP_WARNING_P << "Couldn't determine reliability type for subscription to [" << hex4(_service) << "." << hex4(_instance)
                              << "." << hex4(_eventgroup) << "] ";
        }

        if (its_data.entry_) {
            // TODO: Implement a simple path, that sends a single message
            auto its_current_message = std::make_shared<message_impl>();
            std::vector<std::shared_ptr<message_impl>> its_messages;
            its_messages.push_back(its_current_message);

            add_entry_data(its_messages, its_data);

            serialize_and_send(its_messages, its_address);
        }
    }
}

void service_discovery_impl::get_subscription_endpoints(service_t _service, instance_t _instance, major_version_t _major,
                                                        std::shared_ptr<boardnet_endpoint>& _reliable,
                                                        std::shared_ptr<boardnet_endpoint>& _unreliable) const {
    // Always resolve to the concrete major of this subscription -- never ANY_MAJOR. This keeps
    // endpoint_manager_impl::remote_services_ consistently keyed by a concrete major, so a later
    // release (which recovers the requester's own possibly-ANY_MAJOR bookkeeping key) can't
    // silently create a second, independent connection to the same remote service alongside this
    // one, or leave this one's key ambiguous.
    _unreliable = host_->find_or_create_remote_client(_service, _instance, _major, false);
    _reliable = host_->find_or_create_remote_client(_service, _instance, _major, true);
}

void service_discovery_impl::get_subscription_address(const std::shared_ptr<boardnet_endpoint>& _reliable,
                                                      const std::shared_ptr<boardnet_endpoint>& _unreliable,
                                                      boost::asio::ip::address& _address) const {
    if (_reliable) {
        auto its_client_endpoint = std::dynamic_pointer_cast<client_endpoint>(_reliable);
        if (its_client_endpoint) {
            its_client_endpoint->get_remote_address(_address);
            return;
        }
    }
    if (_unreliable) {
        auto its_client_endpoint = std::dynamic_pointer_cast<client_endpoint>(_unreliable);
        if (its_client_endpoint) {
            its_client_endpoint->get_remote_address(_address);
        }
    }
}

void service_discovery_impl::unsubscribe(service_t _service, instance_t _instance, major_version_t _major, eventgroup_t _eventgroup,
                                         client_t _client) {
    if (is_suspended_) {
        VSOMEIP_WARNING_P << "Ignoring unsubscription from [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                          << "] as we are suspended";
        return;
    }

    auto its_current_message = std::make_shared<message_impl>();

    boost::asio::ip::address its_address;
    {
        std::scoped_lock its_lock(subscribed_mutex_);
        if (auto found_si = subscribed_.find({_service, _instance, _major}); found_si != subscribed_.end()) {
            if (auto found_eventgroup = found_si->second.find(_eventgroup); found_eventgroup != found_si->second.end()) {
                auto its_subscription = found_eventgroup->second;
                if (its_subscription->remove_client(_client)) {
                    auto its_reliable = its_subscription->get_endpoint(true);
                    auto its_unreliable = its_subscription->get_endpoint(false);
                    get_subscription_address(its_reliable, its_unreliable, its_address);
                    if (!its_subscription->has_client()) {
                        its_subscription->set_ttl(0);
                    } else if (its_subscription->is_selective()) {
                        // create a dummy subscription object to unsubscribe
                        // the single client.
                        its_subscription = std::make_shared<subscription>(its_subscription->get_major(), true /*is-selective*/, 0,
                                                                          its_reliable, its_unreliable);
                    }
                }

                // For selective subscriptions, the client must be added again
                // to generate the selective option
                if (its_subscription->is_selective()) {
                    its_subscription->add_client(_client, subscription_state_e::ST_NOT_ACKNOWLEDGED);
                }

                const reliability_type_e its_reliability_type =
                        get_eventgroup_reliability(_service, _instance, _eventgroup, its_subscription);
                auto its_data = create_eventgroup_entry(_service, _instance, _eventgroup, its_subscription, its_reliability_type);
                if (its_data.entry_) {
                    its_current_message->add_entry_data(its_data.entry_, its_data.options_);
                }

                // Remove it again before updating (only impacts last unsubscribe)
                if (its_subscription->is_selective()) {
                    (void)its_subscription->remove_client(_client);
                }

                // Ensure to update the "real" subscription
                its_subscription = found_eventgroup->second;

                // Finally update the subscriptions
                if (!its_subscription->has_client()) {
                    found_si->second.erase(found_eventgroup);
                    if (found_si->second.empty()) {
                        subscribed_.erase(found_si);
                    }
                }
            }
        }
    }

    serialize_and_send(its_current_message, its_address);
}

void service_discovery_impl::unsubscribe_all(service_t _service, instance_t _instance, major_version_t _major) {
    if (is_suspended_) {
        VSOMEIP_WARNING_P << "Ignoring unsubscription from all eventgroups of [" << hex4(_service) << "." << hex4(_instance)
                          << "] as we are suspended";
        return;
    }

    auto its_current_message = std::make_shared<message_impl>();
    boost::asio::ip::address its_address;

    {
        std::scoped_lock its_lock(subscribed_mutex_);
        if (auto found_si = subscribed_.find({_service, _instance, _major}); found_si != subscribed_.end()) {
            for (auto& [its_eventgroup_id, its_subscription] : found_si->second) {
                its_subscription->set_ttl(0);

                const reliability_type_e its_reliability =
                        get_eventgroup_reliability(_service, _instance, its_eventgroup_id, its_subscription);

                auto its_data = create_eventgroup_entry(_service, _instance, its_eventgroup_id, its_subscription, its_reliability);
                auto its_reliable = its_subscription->get_endpoint(true);
                auto its_unreliable = its_subscription->get_endpoint(false);
                get_subscription_address(its_reliable, its_unreliable, its_address);
                if (its_data.entry_) {
                    its_current_message->add_entry_data(its_data.entry_, its_data.options_);
                }
            }
            found_si->second.clear();
        }
    }

    serialize_and_send(its_current_message, its_address);
}

bool service_discovery_impl::unsubscribe_all_if_expired(service_t _service, instance_t _instance, major_version_t _major,
                                                        const std::shared_ptr<boardnet_endpoint>& _expired_reliable,
                                                        const std::shared_ptr<boardnet_endpoint>& _expired_unreliable) {
    auto its_current_message = std::make_shared<message_impl>();
    boost::asio::ip::address its_address;
    bool is_offered_again{false};

    {
        std::scoped_lock its_lock(subscribed_mutex_);
        // Offers are processed under subscribed_mutex_ (see on_message()), so a re-offer can not re-add the
        // routing info between this check and the cleanup below.
        is_offered_again = host_->has_remote_routing_info(_service, _instance, _major);
        if (is_suspended_) {
            VSOMEIP_WARNING_P << "Ignoring unsubscription from all eventgroups of [" << hex4(_service) << "." << hex4(_instance)
                              << "] as we are suspended";
            return !is_offered_again;
        }
        if (auto found_si = subscribed_.find({_service, _instance, _major}); found_si != subscribed_.end()) {
            for (const auto& [its_eventgroup_id, its_subscription] : found_si->second) {
                auto its_data = create_expired_stop_subscribe_entry(_service, _instance, its_eventgroup_id, its_subscription,
                                                                    _expired_reliable, _expired_unreliable);
                if (its_data.entry_) {
                    get_subscription_address(_expired_reliable, _expired_unreliable, its_address);
                    its_current_message->add_entry_data(its_data.entry_, its_data.options_);
                }
            }
            if (is_offered_again) {
                // The subscriptions already moved to the endpoints of the new offer, only the expired ones are stopped.
                VSOMEIP_INFO_P << "Keeping subscriptions of [" << hex4(_service) << "." << hex4(_instance) << "." << hex2(_major)
                               << "] as it has been offered again";
            } else {
                found_si->second.clear();
            }
        }
    }

    serialize_and_send(its_current_message, its_address);
    return !is_offered_again;
}

entry_data_t service_discovery_impl::create_expired_stop_subscribe_entry(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                                         const std::shared_ptr<subscription>& _subscription,
                                                                         const std::shared_ptr<boardnet_endpoint>& _expired_reliable,
                                                                         const std::shared_ptr<boardnet_endpoint>& _expired_unreliable) {
    // The subscription may already point to the endpoints of a re-offer (or to none), so stop the ports it was sent
    // from instead. Unless the routing info of a re-offer uses that port again, as that would stop the new subscription.
    // This may even be the expired endpoint itself, as a client endpoint stays alive while it is shared with other
    // services reachable through the same remote port.
    // Offers are processed under subscribed_mutex_, so no Subscribe can be sent from a port that is not yet in use here.
    auto is_in_use = [&](const std::shared_ptr<boardnet_endpoint>& _expired, bool _reliable) {
        if (!_expired) {
            return false;
        }
        const auto its_current = host_->get_remote_client_endpoint(_service, _instance, _subscription->get_major(), _reliable);
        return its_current && its_current->get_local_port() == _expired->get_local_port();
    };
    auto its_expired = std::make_shared<subscription>(_subscription->get_major(), _subscription->is_selective(), 0,
                                                      is_in_use(_expired_reliable, true) ? nullptr : _expired_reliable,
                                                      is_in_use(_expired_unreliable, false) ? nullptr : _expired_unreliable);
    for (const auto& [its_client, _] : _subscription->get_clients()) {
        its_expired->add_client(its_client, subscription_state_e::ST_NOT_ACKNOWLEDGED);
    }
    return create_eventgroup_entry(_service, _instance, _eventgroup, its_expired,
                                   get_eventgroup_reliability(_service, _instance, _eventgroup, _subscription));
}

void service_discovery_impl::unsubscribe_all_on_suspend() {

    std::map<boost::asio::ip::address, std::vector<std::shared_ptr<message_impl>>> its_stopsubscribes;

    {
        std::scoped_lock its_lock(subscribed_mutex_);
        for (auto& [its_si, its_eventgroups] : subscribed_) {
            const auto its_service = its_si.service;
            const auto its_instance = its_si.instance;
            for (auto& [its_eventgroup_id, its_subscription] : its_eventgroups) {
                boost::asio::ip::address its_address;
                auto its_current_message = std::make_shared<message_impl>();
                its_subscription->set_ttl(0);
                const reliability_type_e its_reliability =
                        get_eventgroup_reliability(its_service, its_instance, its_eventgroup_id, its_subscription);
                auto its_data = create_eventgroup_entry(its_service, its_instance, its_eventgroup_id, its_subscription, its_reliability);
                auto its_reliable = its_subscription->get_endpoint(true);
                auto its_unreliable = its_subscription->get_endpoint(false);
                get_subscription_address(its_reliable, its_unreliable, its_address);
                if (its_data.entry_ && its_current_message->add_entry_data(its_data.entry_, its_data.options_)) {
                    its_stopsubscribes[its_address].push_back(its_current_message);
                } else {
                    VSOMEIP_WARNING_P << "Failed to create StopSubscribe entry for: " << hex4(its_service) << "." << hex4(its_instance)
                                      << "." << hex4(its_eventgroup_id) << " address: " << its_address.to_string();
                }
            }
        }
        subscribed_.clear();
    }

    for (auto its_address : its_stopsubscribes) {
        if (!serialize_and_send(its_address.second, its_address.first)) {
            VSOMEIP_WARNING_P << "Failed to send StopSubscribe to address: " << its_address.first.to_string();
        }
    }
}

std::pair<session_t, bool> service_discovery_impl::get_session(const boost::asio::ip::address& _address) {
    std::pair<session_t, bool> its_session;
    auto found_session = sessions_sent_.find(_address);
    if (found_session == sessions_sent_.end()) {
        its_session = sessions_sent_[_address] = {1, true};
    } else {
        its_session = found_session->second;
    }
    return its_session;
}

void service_discovery_impl::increment_session(const boost::asio::ip::address& _address) {
    auto found_session = sessions_sent_.find(_address);
    if (found_session != sessions_sent_.end()) {
        found_session->second.first++;
        if (found_session->second.first == 0) {
            found_session->second = {1, false};
        }
    }
}

bool service_discovery_impl::is_reboot(const boost::asio::ip::address& _sender, bool _is_multicast, bool _reboot_flag, session_t _session) {
    bool result(false);

    auto its_received = sessions_received_.find(_sender);

    // Initialize both sessions with 0. Thus, the session identifier
    // for the session not being received from the network is stored
    // as 0 and will never trigger the reboot detection.
    session_t its_multicast_session(0), its_unicast_session(0);

    // Initialize both flags with true. Thus, the flag not being
    // received from the network will never trigger the reboot detection.
    bool its_multicast_reboot_flag(true), its_unicast_reboot_flag(true);

    if (_is_multicast) {
        its_multicast_session = _session;
        its_multicast_reboot_flag = _reboot_flag;
    } else {
        its_unicast_session = _session;
        its_unicast_reboot_flag = _reboot_flag;
    }

    if (its_received == sessions_received_.end()) {
        sessions_received_[_sender] =
                std::make_tuple(its_multicast_session, its_unicast_session, its_multicast_reboot_flag, its_unicast_reboot_flag);
    } else {
        // Reboot detection: Either the flag has changed from false to true,
        // or the session identifier overrun while the flag is true.
        if (_reboot_flag
            && ((_is_multicast && !std::get<2>(its_received->second)) || (!_is_multicast && !std::get<3>(its_received->second)))) {
            result = true;
            VSOMEIP_INFO_P << "Reboot detected, rbt flag: " << _reboot_flag << " Sender: " << _sender.to_string()
                           << " is multicast: " << _is_multicast << " multicast old reboot flag: " << std::get<2>(its_received->second)
                           << " unicast old reboot flag " << std::get<3>(its_received->second);
        } else {
            session_t its_old_session;
            bool its_old_reboot_flag;

            if (_is_multicast) {
                its_old_session = std::get<0>(its_received->second);
                its_old_reboot_flag = std::get<2>(its_received->second);
            } else {
                its_old_session = std::get<1>(its_received->second);
                its_old_reboot_flag = std::get<3>(its_received->second);
            }

            if (its_old_reboot_flag && _reboot_flag && its_old_session >= _session) {
                result = true;
                VSOMEIP_INFO_P << "Reboot detected, rbt flag: " << _reboot_flag << " Sender: " << _sender.to_string()
                               << " is multicast: " << _is_multicast << " old reboot flag: " << its_old_reboot_flag
                               << " current session: " << _session << " old session: " << its_old_session;
            }
        }

        if (result == false) {
            // no reboot -> update session/flag
            if (_is_multicast) {
                std::get<0>(its_received->second) = its_multicast_session;
                std::get<2>(its_received->second) = its_multicast_reboot_flag;
            } else {
                std::get<1>(its_received->second) = its_unicast_session;
                std::get<3>(its_received->second) = its_unicast_reboot_flag;
            }
        } else {
            // reboot -> reset the sender data
            sessions_received_.erase(_sender);
        }
    }

    return result;
}

bool service_discovery_impl::check_session_id_sequence(const boost::asio::ip::address& _sender, const bool _is_multicast,
                                                       const session_t& _session, session_t& _missing_session) {

    using address_pair_t = std::pair<boost::asio::ip::address, bool>;
    address_pair_t peer_to_peer(_sender, _is_multicast);
    if (auto it = sessions_received_by_peer_.find(peer_to_peer); it != sessions_received_by_peer_.end()) {
        if ((_session > it->second) && (_session != (it->second + 1))) {
            _missing_session = static_cast<session_t>(it->second + 1);
            sessions_received_by_peer_[peer_to_peer] = _session;
            return false;
        }
    }

    sessions_received_by_peer_[peer_to_peer] = _session;
    return true;
}

void service_discovery_impl::insert_find_entries(std::vector<std::shared_ptr<message_impl>>& _messages, const requests_t& _requests) {

    entry_data_t its_data;
    its_data.entry_ = its_data.other_ = nullptr;

    for (const auto& [its_si, its_request] : _requests) {
        std::scoped_lock its_lock(requested_mutex_);

        // check if release_service was called / offer was received
        if (requested_.count(its_si) > 0) {
            uint8_t its_sent_counter = its_request->get_sent_counter();
            if (its_sent_counter != repetitions_max_ + 1) {
                auto its_entry = std::make_shared<serviceentry_impl>();
                if (its_entry) {
                    its_entry->set_type(entry_type_e::FIND_SERVICE);
                    its_entry->set_service(its_si.service);
                    its_entry->set_instance(its_si.instance);
                    its_entry->set_major_version(its_request->get_major());
                    its_entry->set_minor_version(its_request->get_minor());
                    its_entry->set_ttl(its_request->get_ttl());
                    its_sent_counter++;

                    its_request->set_sent_counter(its_sent_counter);

                    its_data.entry_ = its_entry;
                    add_entry_data(_messages, its_data);
                } else {
                    VSOMEIP_ERROR_P << "Failed to create service entry!";
                }
            }
        }
    }
}

void service_discovery_impl::insert_offer_entries(std::vector<std::shared_ptr<message_impl>>& _messages,
                                                  const versioned_services_t& _services, bool _ignore_phase) {
    if (is_suspended_) {
        return;
    }
    for (const auto& [service_instance, info] : _services) {
        // Only insert services that are ready to be offered. A service configured with both
        // reliable and unreliable endpoints is withheld until BOTH endpoints are up.
        if ((_ignore_phase || info->is_in_mainphase()) && info->is_ready_to_offer()) {
            insert_offer_service(_messages, info);
        }
    }
}

bool service_discovery_impl::has_unreceived_field_value(const std::shared_ptr<subscription>& _subscription) const {
    if (auto its_info = _subscription->get_eventgroupinfo().lock()) {
        for (const auto& its_event : its_info->get_events()) {
            if (its_event->is_field() && !its_event->is_set()) {
                return true;
            }
        }
    }

    return false;
}

entry_data_t service_discovery_impl::create_eventgroup_entry(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                             const std::shared_ptr<subscription>& _subscription,
                                                             reliability_type_e _reliability_type) {

    entry_data_t its_data;
    its_data.entry_ = nullptr;
    its_data.other_ = nullptr;

    std::shared_ptr<boardnet_endpoint> its_reliable_endpoint(_subscription->get_endpoint(true));
    std::shared_ptr<boardnet_endpoint> its_unreliable_endpoint(_subscription->get_endpoint(false));

    bool insert_reliable(false);
    bool insert_unreliable(false);
    switch (_reliability_type) {
    case reliability_type_e::RT_RELIABLE:
        if (its_reliable_endpoint) {
            insert_reliable = true;
        } else {
            VSOMEIP_WARNING_P << "Cannot create subscription as reliable endpoint is zero: [" << hex4(_service) << "." << hex4(_instance)
                              << "." << hex4(_eventgroup) << "]";
        }
        break;
    case reliability_type_e::RT_UNRELIABLE:
        if (its_unreliable_endpoint) {
            insert_unreliable = true;
        } else {
            VSOMEIP_WARNING_P << "Cannot create subscription as unreliable endpoint is zero: [" << hex4(_service) << "." << hex4(_instance)
                              << "." << hex4(_eventgroup) << "]";
        }
        break;
    case reliability_type_e::RT_BOTH:
        if (its_reliable_endpoint && its_unreliable_endpoint) {
            insert_reliable = true;
            insert_unreliable = true;
        } else {
            VSOMEIP_WARNING_P << "Cannot create subscription as endpoint is zero: [" << hex4(_service) << "." << hex4(_instance) << "."
                              << hex4(_eventgroup) << "] reliable: " << !!its_reliable_endpoint
                              << " unreliable: " << !!its_unreliable_endpoint;
        }
        break;
    default:
        break;
    }

    if (!insert_reliable && !insert_unreliable && _reliability_type != reliability_type_e::RT_UNKNOWN) {
        VSOMEIP_WARNING_P << "Didn't insert subscription as subscription doesn't match reliability type: [" << hex4(_service) << "."
                          << hex4(_instance) << "." << hex4(_eventgroup) << "] " << static_cast<uint16_t>(_reliability_type);
        return its_data;
    }
    std::shared_ptr<eventgroupentry_impl> its_entry, its_other;
    if (insert_reliable && its_reliable_endpoint) {
        const uint16_t its_port = its_reliable_endpoint->get_local_port();
        if (its_port) {
            its_entry = std::make_shared<eventgroupentry_impl>();
            if (!its_entry) {
                VSOMEIP_ERROR_P << "Could not create eventgroup entry.";
                return its_data;
            }

            its_entry->set_type(entry_type_e::SUBSCRIBE_EVENTGROUP);
            its_entry->set_service(_service);
            its_entry->set_instance(_instance);
            its_entry->set_eventgroup(_eventgroup);
            its_entry->set_major_version(_subscription->get_major());
            its_entry->set_ttl(_subscription->get_ttl());
            its_data.entry_ = its_entry;

            for (const auto& [_, its_state] : _subscription->get_clients()) {
                if (its_state == subscription_state_e::ST_RESUBSCRIBING_NOT_ACKNOWLEDGED) {
                    its_other = std::make_shared<eventgroupentry_impl>();
                    its_other->set_type(entry_type_e::STOP_SUBSCRIBE_EVENTGROUP);
                    its_other->set_service(_service);
                    its_other->set_instance(_instance);
                    its_other->set_eventgroup(_eventgroup);
                    its_other->set_major_version(_subscription->get_major());
                    its_other->set_ttl(0);
                    its_data.other_ = its_other;
                    break;
                }
            }

            auto its_option = create_ip_option(unicast_, its_port, true);
            its_data.options_.push_back(its_option);
        } else {
            VSOMEIP_WARNING_P << "Cannot create subscription as local reliable port is zero: [" << hex4(_service) << "." << hex4(_instance)
                              << "." << hex4(_eventgroup) << "]";
            its_data.entry_ = nullptr;
            its_data.other_ = nullptr;
            return its_data;
        }
    }

    if (insert_unreliable && its_unreliable_endpoint) {
        const uint16_t its_port = its_unreliable_endpoint->get_local_port();
        if (its_port) {
            if (!its_entry) {
                its_entry = std::make_shared<eventgroupentry_impl>();
                if (!its_entry) {
                    VSOMEIP_ERROR_P << "Could not create eventgroup entry.";
                    return its_data;
                }

                its_entry->set_type(entry_type_e::SUBSCRIBE_EVENTGROUP);
                its_entry->set_service(_service);
                its_entry->set_instance(_instance);
                its_entry->set_eventgroup(_eventgroup);
                its_entry->set_major_version(_subscription->get_major());
                its_entry->set_ttl(_subscription->get_ttl());
                its_data.entry_ = its_entry;
            }

            for (const auto& [_, its_state] : _subscription->get_clients()) {
                if (its_state == subscription_state_e::ST_RESUBSCRIBING_NOT_ACKNOWLEDGED) {
                    if (!its_other) {
                        its_other = std::make_shared<eventgroupentry_impl>();
                        its_other->set_type(entry_type_e::STOP_SUBSCRIBE_EVENTGROUP);
                        its_other->set_service(_service);
                        its_other->set_instance(_instance);
                        its_other->set_eventgroup(_eventgroup);
                        its_other->set_major_version(_subscription->get_major());
                        its_other->set_ttl(0);
                        its_data.other_ = its_other;
                        break;
                    }
                }
            }

            auto its_option = create_ip_option(unicast_, its_port, false);
            its_data.options_.push_back(its_option);
        } else {
            VSOMEIP_WARNING_P << ": Cannot create subscription as local unreliable port is zero: [" << hex4(_service) << "."
                              << hex4(_instance) << "." << hex4(_eventgroup) << "]";
            its_data.entry_ = nullptr;
            its_data.other_ = nullptr;
            return its_data;
        }
    }

    if (its_entry && _subscription->is_selective()) {
        auto its_selective_option = std::make_shared<selective_option_impl>();
        std::set<uint16_t> its_clients;
        for (const auto& [its_client, _] : _subscription->get_clients()) {
            its_clients.insert(its_client);
        }
        its_selective_option->set_clients(its_clients);
        its_data.options_.push_back(its_selective_option);
    }

    if (its_entry && its_other) {
        its_data.entry_ = its_other;
        its_data.other_ = its_entry;
    }

    return its_data;
}

void service_discovery_impl::insert_subscription_ack(const std::shared_ptr<remote_subscription_ack>& _acknowledgement,
                                                     const std::shared_ptr<eventgroupinfo>& _info, ttl_t _ttl,
                                                     const std::shared_ptr<endpoint_definition>& _target,
                                                     const std::set<client_t>& _clients) {
    auto its_message = _acknowledgement->get_current_message();

    auto its_service = _info->get_service();
    auto its_instance = _info->get_instance();
    auto its_eventgroup = _info->get_eventgroup();
    auto its_major = _info->get_major();

    for (const auto& its_entry : its_message->get_entries()) {
        if (its_entry->is_eventgroup_entry()) {
            std::shared_ptr<eventgroupentry_impl> its_eventgroup_entry = std::dynamic_pointer_cast<eventgroupentry_impl>(its_entry);
            if (its_eventgroup_entry->get_type() == entry_type_e::SUBSCRIBE_EVENTGROUP_ACK
                && its_eventgroup_entry->get_service() == its_service && its_eventgroup_entry->get_instance() == its_instance
                && its_eventgroup_entry->get_eventgroup() == its_eventgroup && its_eventgroup_entry->get_major_version() == its_major
                && its_eventgroup_entry->get_ttl() == _ttl) {

                if (_ttl > 0) {
                    if (_target) {
                        if (_target->is_reliable()) {
                            if (!its_eventgroup_entry->get_target(true)) {
                                its_eventgroup_entry->add_target(_target);
                            }
                        } else {
                            if (!its_eventgroup_entry->get_target(false)) {
                                its_eventgroup_entry->add_target(_target);
                            }
                        }
                    }
                }

                if (_clients.size() > 1 || (*(_clients.begin())) != 0) {
                    auto its_selective_option = its_eventgroup_entry->get_selective_option();
                    if (its_selective_option) {
                        its_selective_option->set_clients(_clients);
                    }
                }

                return;
            }
        }
    }

    entry_data_t its_data;

    auto its_entry = std::make_shared<eventgroupentry_impl>();
    its_entry->set_type(entry_type_e::SUBSCRIBE_EVENTGROUP_ACK);
    its_entry->set_service(its_service);
    its_entry->set_instance(its_instance);
    its_entry->set_eventgroup(its_eventgroup);
    its_entry->set_major_version(its_major);
    // SWS_SD_00315
    its_entry->set_ttl(_ttl);
    if (_ttl > 0) {
        if (_target) {
            its_entry->add_target(_target);
        }

        boost::asio::ip::address its_address;
        uint16_t its_port;
        if (_info->get_multicast(its_address, its_port) && _info->get_threshold() > 0) {
            // SIP_SD_855
            // Only insert a multicast option for eventgroups with multicast threshold > 0
            auto its_option = create_ip_option(its_address, its_port, false);
            its_data.options_.push_back(its_option);
        }
    }

    // Selective
    if (_clients.size() > 1 || (*(_clients.begin())) != 0) {
        auto its_selective_option = std::make_shared<selective_option_impl>();
        static_cast<void>(its_selective_option->set_clients(_clients));

        its_data.options_.push_back(its_selective_option);
    }

    its_data.entry_ = its_entry;
    its_data.other_ = nullptr;

    add_entry_data_to_remote_subscription_ack_msg(_acknowledgement, its_data);
}

// Interface boardnet_endpoint_host
void service_discovery_impl::on_message(const byte_t* _data, length_t _length, const boost::asio::ip::address& _sender,
                                        bool _is_multicast) {
    std::scoped_lock its_lock(mutex_);
    std::scoped_lock its_subscribed_lock(subscribed_mutex_);

    // Ignore all SD messages if we are suspended
    if (is_suspended_) {
        return;
    }

    // Print KPI on first message from host.
    if (!observed_hosts_.observe(_sender, _is_multicast)) {
        VSOMEIP_INFO << "KPI NET4 First SD " << (_is_multicast ? "multicast" : "unicast") << " message from " << _sender
                     << ", size=" << _length << ", session=" << hex4(bithelper::read_uint16_be(_data + VSOMEIP_SESSION_POS_MIN));
    }

    // ignore all SD messages with source address equal to node's unicast address
    if (!check_source_address(_sender)) {
        return;
    }

    if (_is_multicast) {
        last_multicast_processed_ = std::chrono::steady_clock::now();
    }

    current_remote_address_ = _sender;
    std::shared_ptr<message_impl> its_message;
    deserialize_data(_data, _length, its_message);
    if (its_message) {
        // ignore all messages which are sent with invalid header fields
        if (!check_static_header_fields(its_message, _sender)) {
            return;
        }

        // Expire all subscriptions / services in case of reboot
        if (is_reboot(_sender, _is_multicast, its_message->get_reboot_flag(), its_message->get_session())) {
            VSOMEIP_INFO << "Reboot detected: IP=" << _sender.to_string();
            VSOMEIP_INFO << "Reboot message: " << utility::dump(_data, _length);

            host_->expire_subscriptions(_sender);
            host_->expire_services(_sender);
            // The teardown above leaves next_subscription_expiration_ on an entry it just removed,
            // and the SubscribeEventgroup of this same datagram can only ever tighten that value.
            refresh_subscription_expiration_timer();
            reboot_notification_handler_t its_reboot_notification_handler;
            {
                std::scoped_lock its_lock(handlers_mutex_);
                its_reboot_notification_handler = reboot_notification_handler_;
            }
            if (its_reboot_notification_handler) {
                ip_address_t ip;
                if (_sender.is_v4()) {
                    ip.address_.v4_ = _sender.to_v4().to_bytes();
                    ip.is_v4_ = true;
                } else {
                    ip.address_.v6_ = _sender.to_v6().to_bytes();
                    ip.is_v4_ = false;
                }
                invoke_watched(its_reboot_notification_handler, "reboot_notification_handler(" + _sender.to_string() + ")", ip);
            }
        }

        session_t start_missing_sessions;
        if (!check_session_id_sequence(_sender, _is_multicast, its_message->get_session(), start_missing_sessions)) {
            std::stringstream log;
            log << "SD messages lost from " << _sender.to_string() << " to ";
            if (_is_multicast) {
                log << sd_multicast_;
            } else {
                log << unicast_.to_string();
            }
            log << " - session_id[" << start_missing_sessions;
            if (its_message->get_session() - start_missing_sessions != 1) {
                log << ":" << its_message->get_session() - 1;
            }
            log << "]";
            VSOMEIP_WARNING << log.str();
        }

        std::vector<std::shared_ptr<option_impl>> its_options = its_message->get_options();

        auto its_acknowledgement = std::make_shared<remote_subscription_ack>(_sender);

        std::vector<std::shared_ptr<message_impl>> its_resubscribes;
        its_resubscribes.push_back(std::make_shared<message_impl>());

        const message_impl::entries_t& its_entries = its_message->get_entries();
        const message_impl::entries_t::const_iterator its_end = its_entries.end();
        bool is_stop_subscribe_subscribe(false);
        bool force_initial_events(false);

        bool sd_acceptance_queried(false);
        sd_acceptance_state_t accept_state{false, false};

        subscription_answers_t its_answers;

        for (auto iter = its_entries.begin(); iter != its_end; iter++) {
            if (!sd_acceptance_queried) {
                sd_acceptance_queried = true;
                sd_acceptance_handler_t its_sd_acceptance_handler;
                {
                    std::scoped_lock its_lock(handlers_mutex_);
                    its_sd_acceptance_handler = sd_acceptance_handler_;
                }
                if (its_sd_acceptance_handler) {
                    accept_state.sd_acceptance_required_ = is_protected_device_unlocked(_sender);
                    remote_info_t remote;
                    remote.first_ = ANY_PORT;
                    remote.last_ = ANY_PORT;
                    remote.is_range_ = false;
                    if (_sender.is_v4()) {
                        remote.ip_.address_.v4_ = _sender.to_v4().to_bytes();
                        remote.ip_.is_v4_ = true;
                    } else {
                        remote.ip_.address_.v6_ = _sender.to_v6().to_bytes();
                        remote.ip_.is_v4_ = false;
                    }
                    accept_state.accept_entries_ =
                            invoke_watched(its_sd_acceptance_handler, "sd_acceptance_handler(" + _sender.to_string() + ")", remote);
                } else {
                    accept_state.accept_entries_ = true;
                }
            }
            if ((*iter)->is_service_entry()) {
                std::shared_ptr<serviceentry_impl> its_service_entry = std::dynamic_pointer_cast<serviceentry_impl>(*iter);
                bool its_unicast_flag = its_message->get_unicast_flag();
                process_serviceentry(its_service_entry, its_options, its_unicast_flag, its_resubscribes, _is_multicast, accept_state);
            } else {
                std::shared_ptr<eventgroupentry_impl> its_eventgroup_entry = std::dynamic_pointer_cast<eventgroupentry_impl>(*iter);

                bool must_process(true);
                // Do we need to process it?
                if (its_eventgroup_entry->get_type() == entry_type_e::SUBSCRIBE_EVENTGROUP) {
                    must_process = !has_same(iter, its_end, its_options);
                }

                if (must_process) {
                    if (is_stop_subscribe_subscribe) {
                        force_initial_events = true;
                    }
                    is_stop_subscribe_subscribe = check_stop_subscribe_subscribe(iter, its_end, its_options);
                    process_eventgroupentry(its_eventgroup_entry, its_options, its_acknowledgement, _sender, _is_multicast,
                                            is_stop_subscribe_subscribe, force_initial_events, accept_state, its_answers);
                    force_initial_events = false;
                }
            }
        }

        send_subscription_ack(its_acknowledgement);

        // Only decided once all entries are processed, as a SubscribeAck may follow the SubscribeNack
        restart_nacked_endpoints(its_answers);

        // check resubscriptions for validity
        for (auto iter = its_resubscribes.begin(); iter != its_resubscribes.end();) {
            if ((*iter)->get_entries().empty() || (*iter)->get_options().empty()) {
                iter = its_resubscribes.erase(iter);
            } else {
                iter++;
            }
        }
        if (!its_resubscribes.empty()) {
            serialize_and_send(its_resubscribes, _sender);
        }
    } else {
        VSOMEIP_ERROR_P << "Deserialization error from message from: " << _sender.to_string();
        return;
    }
}

// OfferService entries a message announces, StopOffers excluded.
static uint32_t count_offer_entries(const message_impl::entries_t& _entries) {
    uint32_t its_offers{0};
    for (const auto& its_entry : _entries) {
        if (its_entry->get_type() == entry_type_e::OFFER_SERVICE && its_entry->get_ttl() > 0) {
            its_offers++;
        }
    }
    return its_offers;
}

void service_discovery_impl::sent_messages(const byte_t* _data, length_t _size, const boost::asio::ip::address& _remote_address) {
    // Record first message KPI.
    const bool is_multicast = _remote_address.is_unspecified();
    if (!observed_hosts_.observe(unicast_, is_multicast)) {
        VSOMEIP_INFO << "KPI NET4 First SD " << (is_multicast ? "multicast" : "unicast") << " message from " << unicast_ << " (self)"
                     << ", size=" << _size << ", session=" << hex4(bithelper::read_uint16_be(_data + VSOMEIP_SESSION_POS_MIN));
    }

    std::shared_ptr<message_impl> its_message;
    deserialize_data(_data, _size, its_message);
    if (its_message) {
        const message_impl::entries_t& its_entries = its_message->get_entries();
        const auto its_offers = count_offer_entries(its_entries);
        const bool is_first_after_resume = its_offers > 0 && offers_received_ == offers_received_after_last_resume_;

        check_sent_offers(its_entries, _remote_address);

        if (is_first_after_resume) {
            VSOMEIP_INFO_P << "First own offer observed after resume via " << (_remote_address.is_unspecified() ? "multicast" : "unicast")
                           << ", entries=" << its_offers << ", offers_received=" << offers_received_.load();
        }
    } else {
        VSOMEIP_WARNING_P << "Deserialization of own SD message failed, size=" << _size;
    }
}

// Entry processing
void service_discovery_impl::check_sent_offers(const message_impl::entries_t& _entries, const boost::asio::ip::address&) {

    // only the offers messages sent by itself to multicast or unicast will be verified
    // the another messages sent by itself will be ignored here
    // the multicast offers are checked when SD receive its
    // the unicast offers are checked in the send_cbk method, when SD send its
    for (auto iter = _entries.begin(); iter != _entries.end(); iter++) {
        if ((*iter)->get_type() == entry_type_e::OFFER_SERVICE) {
            auto its_service = (*iter)->get_service();
            auto its_instance = (*iter)->get_instance();
            if ((*iter)->get_ttl() > 0) {
                // Offer service.
                std::shared_ptr<serviceinfo> its_info = host_->get_offered_service(its_service, its_instance, (*iter)->get_major_version());
                if (its_info) {
                    offers_received_++;
                }
            } else if ((*iter)->get_ttl() == 0 && stop_offer_watchdog_time_ != std::chrono::milliseconds::zero()) {
                // Stop offer service.
                std::scoped_lock lock{suspend_stop_offer_mutex_};
                const service_instance_t si_pair = {its_service, its_instance};
                const auto its_si_found = suspend_stop_offer_services_.find(si_pair);
                // Only stop offers collected during STR are inserted in suspend_stop_offer_services_, regular stop offers will not be
                // processed.
                if (its_si_found != suspend_stop_offer_services_.end()) {
                    if (its_si_found->second.erase((*iter)->get_major_version()) && its_si_found->second.empty()) {
                        suspend_stop_offer_services_.erase(its_si_found);
                    }
                    VSOMEIP_INFO_P << "Stop offer for service " << hex4(its_service) << "." << hex4(its_instance) << "."
                                   << hex4(+(*iter)->get_major_version()) << " has been sent to the network during STR";
                }
            }
        }
    }
}

void service_discovery_impl::process_serviceentry(std::shared_ptr<serviceentry_impl>& _entry,
                                                  const std::vector<std::shared_ptr<option_impl>>& _options, bool _unicast_flag,
                                                  std::vector<std::shared_ptr<message_impl>>& _resubscribes, bool _received_via_multicast,
                                                  const sd_acceptance_state_t& _sd_ac_state) {

    // Read service info from entry
    entry_type_e its_type = _entry->get_type();
    service_t its_service = _entry->get_service();
    instance_t its_instance = _entry->get_instance();
    major_version_t its_major = _entry->get_major_version();
    minor_version_t its_minor = _entry->get_minor_version();
    ttl_t its_ttl = _entry->get_ttl();

    // Read address info from options
    boost::asio::ip::address its_reliable_address;
    uint16_t its_reliable_port(ILLEGAL_PORT);

    boost::asio::ip::address its_unreliable_address;
    uint16_t its_unreliable_port(ILLEGAL_PORT);

    for (auto i : {1, 2}) {
        for (auto its_index : _entry->get_options(uint8_t(i))) {
            if (_options.size() > its_index) {
                std::shared_ptr<option_impl> its_option = _options[its_index];

                switch (its_option->get_type()) {
                case option_type_e::IP4_ENDPOINT: {
                    std::shared_ptr<ipv4_option_impl> its_ipv4_option = std::dynamic_pointer_cast<ipv4_option_impl>(its_option);

                    boost::asio::ip::address_v4 its_ipv4_address(its_ipv4_option->get_address());

                    if (its_ipv4_option->get_layer_four_protocol() == layer_four_protocol_e::UDP) {

                        its_unreliable_address = its_ipv4_address;
                        its_unreliable_port = its_ipv4_option->get_port();
                    } else {
                        its_reliable_address = its_ipv4_address;
                        its_reliable_port = its_ipv4_option->get_port();
                    }
                    break;
                }
                case option_type_e::IP6_ENDPOINT: {
                    std::shared_ptr<ipv6_option_impl> its_ipv6_option = std::dynamic_pointer_cast<ipv6_option_impl>(its_option);

                    boost::asio::ip::address_v6 its_ipv6_address(its_ipv6_option->get_address());

                    if (its_ipv6_option->get_layer_four_protocol() == layer_four_protocol_e::UDP) {
                        its_unreliable_address = its_ipv6_address;
                        its_unreliable_port = its_ipv6_option->get_port();
                    } else {
                        its_reliable_address = its_ipv6_address;
                        its_reliable_port = its_ipv6_option->get_port();
                    }
                    break;
                }
                case option_type_e::IP4_MULTICAST:
                case option_type_e::IP6_MULTICAST:
                    break;
                case option_type_e::CONFIGURATION:
                    break;
                case option_type_e::UNKNOWN:
                default:
                    VSOMEIP_ERROR_P << "Unsupported service option";
                    break;
                }
            }
        }
    }

    if (0 < its_ttl) {
        switch (its_type) {
        case entry_type_e::FIND_SERVICE:
            process_findservice_serviceentry(its_service, its_instance, its_major, its_minor, _unicast_flag);
            break;
        case entry_type_e::OFFER_SERVICE:
            process_offerservice_serviceentry(its_service, its_instance, its_major, its_minor, its_ttl, its_reliable_address,
                                              its_reliable_port, its_unreliable_address, its_unreliable_port, _resubscribes,
                                              _received_via_multicast, _sd_ac_state);
            break;
        case entry_type_e::UNKNOWN:
        default:
            VSOMEIP_ERROR_P << "Unsupported service entry type";
        }
    }
    // There is a possibility that a stop offer is not processed because no SA is present for the service/instance, but this should only
    // happen on a reboot, afterwards a offer will be processed and a reboot is detected, so it should not cause any issues.
    else if (its_type != entry_type_e::FIND_SERVICE && (!_sd_ac_state.sd_acceptance_required_ || _sd_ac_state.accept_entries_)) {

        // Ignore StopOffer for secure services received on non-secure ports
        bool is_secure = configuration_->is_secure_service(its_service, its_instance);
        if (is_secure
            && ((its_reliable_port != ILLEGAL_PORT && !is_secure_port_unlocked(its_reliable_address, its_reliable_port, true))
                || (its_unreliable_port != ILLEGAL_PORT && !is_secure_port_unlocked(its_unreliable_address, its_unreliable_port, false)))) {
            VSOMEIP_WARNING_P << "Ignoring StopOffer of [" << hex4(its_service) << "." << hex4(its_instance)
                              << "] port: reliable=" << its_reliable_port << " unreliable=" << its_unreliable_port;
            return;
        }

        // stop sending find service in repetition phase
        update_request(its_service, its_instance, its_major);

        remove_remote_offer_type(its_service, its_instance, its_reliable_address, its_reliable_port, its_unreliable_address,
                                 its_unreliable_port);
        // erase subscriptions
        subscribed_.erase({its_service, its_instance, its_major});
        if (!is_suspended_) {
            // explicit StopOffer: the peer is alive, so pending messages are still sent
            host_->del_routing_info(its_service, its_instance, its_major, (its_reliable_port != ILLEGAL_PORT),
                                    (its_unreliable_port != ILLEGAL_PORT), true, std::nullopt, true);
        }
    }
}

void service_discovery_impl::process_offerservice_serviceentry(service_t _service, instance_t _instance, major_version_t _major,
                                                               minor_version_t _minor, ttl_t _ttl,
                                                               const boost::asio::ip::address& _reliable_address, uint16_t _reliable_port,
                                                               const boost::asio::ip::address& _unreliable_address,
                                                               uint16_t _unreliable_port,
                                                               std::vector<std::shared_ptr<message_impl>>& _resubscribes,
                                                               bool _received_via_multicast, const sd_acceptance_state_t& _sd_ac_state) {

    // TODO: ought to have a codebase-wide helper, quite often to log service/instance/major or service/instance/major/minor..
    auto service_str = [&_service, &_instance, &_major, &_minor]() {
        std::stringstream s;
        s << "[" << hex4(_service) << "." << hex4(_instance) << ":" << hex2(_major) << "." << hex8(_minor) << "]";
        return s.str();
    };

    auto service_address_str = [&service_str, &_reliable_address, &_reliable_port, &_unreliable_address, &_unreliable_port]() {
        std::stringstream s;
        s << service_str() << " @ ";
        if (_reliable_port != ILLEGAL_PORT) {
            s << "tcp:" << _reliable_address.to_string() << ":" << _reliable_port;
        }
        if (_unreliable_port != ILLEGAL_PORT) {
            if (_reliable_port != ILLEGAL_PORT) {
                s << "+";
            }
            s << "udp:" << _unreliable_address.to_string() << ":" << _unreliable_port;
        }
        return s.str();
    };

    reliability_type_e offer_type = reliability_type_e::RT_UNKNOWN;
    if (_reliable_port != ILLEGAL_PORT && _unreliable_port != ILLEGAL_PORT && !_reliable_address.is_unspecified()
        && !_unreliable_address.is_unspecified()) {
        offer_type = reliability_type_e::RT_BOTH;
    } else if (_unreliable_port != ILLEGAL_PORT && !_unreliable_address.is_unspecified()) {
        offer_type = reliability_type_e::RT_UNRELIABLE;
    } else if (_reliable_port != ILLEGAL_PORT && !_reliable_address.is_unspecified()) {
        offer_type = reliability_type_e::RT_RELIABLE;
    }

    if (offer_type == reliability_type_e::RT_UNKNOWN) {
        VSOMEIP_ERROR_P << "Dropping offer of " << service_address_str() << " due to bad type " << reliability_to_str(offer_type);
        return;
    }

    bool is_secure = configuration_->is_secure_service(_service, _instance);
    if (is_secure
        && ((_reliable_port != ILLEGAL_PORT && !is_secure_port_unlocked(_reliable_address, _reliable_port, true))
            || (_unreliable_port != ILLEGAL_PORT && !is_secure_port_unlocked(_unreliable_address, _unreliable_port, false)))) {

        VSOMEIP_ERROR_P << "Dropping offer of " << service_address_str() << ", bad secure-port range";
        return;
    }

    // stop sending find service in repetition phase
    update_request(_service, _instance, _major);

    // return if the registered sd_acceptance handler returned false
    // and for the provided port sd_acceptance is necessary
    if (_sd_ac_state.sd_acceptance_required_ && !_sd_ac_state.accept_entries_
        && (is_protected_port_unlocked(_unreliable_address, _unreliable_port, false)
            || is_protected_port_unlocked(_reliable_address, _reliable_port, true))) {
        VSOMEIP_WARNING << "sdi::process_offerservice_serviceentry: Dropping offer of " << service_address_str() << " @ "
                        << (_reliable_port != ILLEGAL_PORT ? _reliable_address.to_string() : _unreliable_address.to_string())
                        << " due to no-acceptance";
        return;
    }

    // The routing manager evaluates the offer under its lock, everything below acts on that same result. As offers are
    // processed under subscribed_mutex_, an expiration of the routing info is only cleaned up here once this is done.
    const auto its_result =
            host_->add_routing_info(_service, _instance, _major, _minor, _ttl * get_ttl_factor(_service, _instance, ttl_factor_offers_),
                                    _reliable_address, _reliable_port, _unreliable_address, _unreliable_port);
    if (its_result.state_.drop_offer) {
        return;
    }

    if (update_remote_offer_type(_service, _instance, offer_type, _reliable_address, _reliable_port, _unreliable_address, _unreliable_port,
                                 _received_via_multicast, its_result.state_.endpoints_changed)) {
        update_eventgroup_reliability(_service, _instance, _major, offer_type, service_address_str());
    }

    const bool was_previously_offered_by_unicast =
            set_offer_multicast_state(_service, _instance, offer_type, _reliable_address, _reliable_port, _unreliable_address,
                                      _unreliable_port, _received_via_multicast);

    // No need to resubscribe for unicast offers
    if (_received_via_multicast) {
        if (const auto found_si = subscribed_.find({_service, _instance, _major}); found_si != subscribed_.end()) {
            for (const auto& [its_eventgroup_id, its_subscription] : found_si->second) {
                std::shared_ptr<boardnet_endpoint> its_reliable, its_unreliable;
                // TODO: horrifying - do we really need to lookup-and-set the endpoints for _every_ received offer?!
                get_subscription_endpoints(_service, _instance, its_subscription->get_major(), its_reliable, its_unreliable);
                its_subscription->set_endpoint(its_reliable, true);
                its_subscription->set_endpoint(its_unreliable, false);
                const bool its_field_value_missing = has_unreceived_field_value(its_subscription);
                std::vector<client_t> its_waiting_clients;
                // NOTE: we're mutating the subscription state directly
                for (auto& [its_client, its_state] : its_subscription->get_clients()) {
                    if (its_state == subscription_state_e::ST_ACKNOWLEDGED) {
                        if (its_field_value_missing) {
                            its_state = subscription_state_e::ST_RESUBSCRIBING_NOT_ACKNOWLEDGED;
                            its_waiting_clients.push_back(its_client);
                        } else {
                            its_state = subscription_state_e::ST_RESUBSCRIBING;
                        }
                    } else if (was_previously_offered_by_unicast) {
                        its_state = subscription_state_e::ST_RESUBSCRIBING;
                    } else {
                        its_state = subscription_state_e::ST_RESUBSCRIBING_NOT_ACKNOWLEDGED;
                        its_waiting_clients.push_back(its_client);
                    }
                }

                if (!its_waiting_clients.empty()) {
                    const auto its_offer_received = std::chrono::steady_clock::now();
                    const auto its_elapsed = its_offer_received - its_subscription->get_stop_subscribe_pending_since();
                    if (its_elapsed >= cyclic_offer_delay_ / 2) {
                        std::stringstream its_clients;
                        for (const auto its_client : its_waiting_clients) {
                            its_clients << " " << hex4(its_client);
                        }
                        VSOMEIP_WARNING_P << "Sending StopSubscribe/Subscribe for eventgroup [" << hex4(_service) << "." << hex4(_instance)
                                          << "." << hex4(its_eventgroup_id) << "] due to missing "
                                          << (its_field_value_missing ? "initial field value" : "SubscribeAck")
                                          << ", clients:" << its_clients.str();
                    } else {
                        for (const auto its_client : its_waiting_clients) {
                            its_subscription->get_clients().at(its_client) = subscription_state_e::ST_RESUBSCRIBING;
                        }
                    }
                }

                const reliability_type_e its_reliability =
                        get_eventgroup_reliability(_service, _instance, its_eventgroup_id, its_subscription);

                if (auto its_data = create_eventgroup_entry(_service, _instance, its_eventgroup_id, its_subscription, its_reliability);
                    its_data.entry_) {
                    add_entry_data(_resubscribes, its_data);
                }
                for (auto& [_, its_state] : its_subscription->get_clients()) {
                    its_state = subscription_state_e::ST_NOT_ACKNOWLEDGED;
                }
            }
        }
    }

    // Needs the offer type and eventgroup reliability updated above.
    for (const auto& its_endpoint : its_result.connected_endpoints_) {
        on_endpoint_connected(_service, _instance, _major, its_endpoint);
    }
}

void service_discovery_impl::update_eventgroup_reliability(service_t _service, instance_t _instance, major_version_t _major,
                                                           reliability_type_e _offer_type, const std::string& _service_address) {
    VSOMEIP_WARNING_P << "Offer type changed [" << hex4(_service) << "." << hex4(_instance) << "." << hex2(_major) << "]";
    // Only update eventgroup reliability type if it was initially unknown
    for (auto eg : host_->get_subscribed_eventgroups(_service, _instance, _major)) {
        auto its_info = host_->find_eventgroup(_service, _instance, _major, eg);
        if (its_info && its_info->is_reliability_auto_mode()) {
            if (_offer_type != reliability_type_e::RT_UNKNOWN && _offer_type != its_info->get_reliability()) {
                VSOMEIP_ERROR_P << "Eventgroup reliability type changed for eventgroup " << hex4(eg) << ", " << _service_address << " from "
                                << reliability_to_str(its_info->get_reliability()) << " to " << reliability_to_str(_offer_type);
                its_info->set_reliability(_offer_type);
            }
        }
    }
}

void service_discovery_impl::process_findservice_serviceentry(service_t _service, instance_t _instance, major_version_t _major,
                                                              minor_version_t _minor, bool _unicast_flag) {

    auto offered_instances = host_->get_offered_service_instances(_service);
    // send back all available instances
    for (const auto& info : offered_instances) {
        auto const instance = info->get_instance();
        auto const major = info->get_major();
        if (_instance == ANY_INSTANCE || _instance == instance) {
            if (info->is_ready_to_offer() && !is_in_initial_wait_phase(info)) {
                if (_major == ANY_MAJOR || _major == major) {
                    if (_minor == 0xFFFFFFFF || _minor <= info->get_minor()) {
                        send_uni_or_multicast_offerservice(info, _unicast_flag);
                    }
                }
            }
        }
    }
}

void service_discovery_impl::send_unicast_offer_service(const std::shared_ptr<const serviceinfo>& _info) {
    auto its_offer_message(std::make_shared<message_impl>());
    std::vector<std::shared_ptr<message_impl>> its_messages;
    its_messages.push_back(its_offer_message);

    insert_offer_service(its_messages, _info);

    serialize_and_send(its_messages, current_remote_address_);
}

void service_discovery_impl::send_multicast_offer_service(const std::shared_ptr<const serviceinfo>& _info) {
    auto its_offer_message(std::make_shared<message_impl>());
    std::vector<std::shared_ptr<message_impl>> its_messages;
    its_messages.push_back(its_offer_message);

    insert_offer_service(its_messages, _info);

    // send message as multicast offer service the same way it is sent
    // on the repetition phase to preserve the session id
    send(its_messages);
}

void service_discovery_impl::on_endpoint_connected(service_t _service, instance_t _instance, major_version_t _major,
                                                   const std::shared_ptr<boardnet_endpoint>& _endpoint) {

    // TODO: Simplify this method! It is not clear, why we need to check
    // both endpoints here although the method is always called for a
    // single one.

    // Grouped by destination: two majors of the same (service, instance) are offered by different
    // hosts, so their entries must not be batched into one message sent to a single address.
    std::map<boost::asio::ip::address, std::vector<std::shared_ptr<message_impl>>> its_resubscribes;

    {
        std::scoped_lock its_lock(subscribed_mutex_);
        for (const auto& [its_si, its_eventgroups] : subscribed_) {
            // The endpoint belongs to _major only; the flags below would resend another major's subscriptions.
            if (its_si.service != _service || its_si.instance != _instance || its_si.major != _major) {
                continue;
            }
            for (const auto& [its_eventgroup_id, its_subscription] : its_eventgroups) {
                if (its_subscription) {
                    if (!its_subscription->is_tcp_connection_established() || !its_subscription->is_udp_connection_established()) {
                        const std::shared_ptr<const boardnet_endpoint> its_reliable_endpoint(its_subscription->get_endpoint(true));
                        const std::shared_ptr<const boardnet_endpoint> its_unreliable_endpoint(its_subscription->get_endpoint(false));
                        if (its_reliable_endpoint && its_reliable_endpoint->is_established()) {
                            if (its_reliable_endpoint.get() == _endpoint.get()) {
                                // mark tcp as established
                                its_subscription->set_tcp_connection_established(true);
                            }
                        }
                        if (its_unreliable_endpoint && its_unreliable_endpoint->is_established()) {
                            if (its_unreliable_endpoint.get() == _endpoint.get()) {
                                // mark udp as established
                                its_subscription->set_udp_connection_established(true);
                            }
                        }

                        if ((its_reliable_endpoint && its_unreliable_endpoint && its_subscription->is_tcp_connection_established()
                             && its_subscription->is_udp_connection_established())
                            || (its_reliable_endpoint && !its_unreliable_endpoint && its_subscription->is_tcp_connection_established())
                            || (its_unreliable_endpoint && !its_reliable_endpoint && its_subscription->is_udp_connection_established())) {

                            std::shared_ptr<boardnet_endpoint> its_unreliable;
                            std::shared_ptr<boardnet_endpoint> its_reliable;
                            boost::asio::ip::address its_address;
                            get_subscription_endpoints(_service, _instance, its_subscription->get_major(), its_reliable, its_unreliable);
                            get_subscription_address(its_reliable, its_unreliable, its_address);

                            its_subscription->set_endpoint(its_reliable, true);
                            its_subscription->set_endpoint(its_unreliable, false);
                            for (auto& [_, its_state] : its_subscription->get_clients()) {
                                its_state = subscription_state_e::ST_NOT_ACKNOWLEDGED;
                            }

                            const reliability_type_e its_reliability_type =
                                    get_eventgroup_reliability(_service, _instance, its_eventgroup_id, its_subscription);
                            auto its_data =
                                    create_eventgroup_entry(_service, _instance, its_eventgroup_id, its_subscription, its_reliability_type);

                            if (its_data.entry_) {
                                auto& its_messages = its_resubscribes[its_address];
                                if (its_messages.empty()) {
                                    its_messages.push_back(std::make_shared<message_impl>());
                                }
                                add_entry_data(its_messages, its_data);
                            }
                        }
                    }
                }
            }
        }
    }

    for (const auto& [its_address, its_messages] : its_resubscribes) {
        serialize_and_send(its_messages, its_address);
    }
}

std::shared_ptr<option_impl> service_discovery_impl::create_ip_option(const boost::asio::ip::address& _address, uint16_t _port,
                                                                      bool _is_reliable) const {
    std::shared_ptr<option_impl> its_option;
    if (_address.is_v4()) {
        its_option = std::make_shared<ipv4_option_impl>(_address, _port, _is_reliable);
    } else {
        its_option = std::make_shared<ipv6_option_impl>(_address, _port, _is_reliable);
    }
    return its_option;
}

void service_discovery_impl::insert_offer_service(std::vector<std::shared_ptr<message_impl>>& _messages,
                                                  const std::shared_ptr<const serviceinfo>& _info) {
    entry_data_t its_data;
    its_data.entry_ = its_data.other_ = nullptr;

    std::shared_ptr<boardnet_endpoint> its_reliable = _info->get_endpoint(true);
    if (its_reliable) {
        auto its_new_option = create_ip_option(unicast_, its_reliable->get_local_port(), true);
        its_data.options_.push_back(its_new_option);
    }

    std::shared_ptr<boardnet_endpoint> its_unreliable = _info->get_endpoint(false);
    if (its_unreliable) {
        auto its_new_option = create_ip_option(unicast_, its_unreliable->get_local_port(), false);
        its_data.options_.push_back(its_new_option);
    }

    auto its_entry = std::make_shared<serviceentry_impl>();
    if (its_entry) {
        its_data.entry_ = its_entry;

        its_entry->set_type(entry_type_e::OFFER_SERVICE);
        its_entry->set_service(_info->get_service());
        its_entry->set_instance(_info->get_instance());
        its_entry->set_major_version(_info->get_major());
        its_entry->set_minor_version(_info->get_minor());

        ttl_t its_ttl = _info->get_ttl();
        if (its_ttl > 0) {
            its_ttl = ttl_;
        }
        its_entry->set_ttl(its_ttl);

        add_entry_data(_messages, its_data);
    } else {
        VSOMEIP_ERROR_P << "Failed to create service entry.";
    }
}

void service_discovery_impl::process_eventgroupentry(std::shared_ptr<eventgroupentry_impl>& _entry,
                                                     const std::vector<std::shared_ptr<option_impl>>& _options,
                                                     std::shared_ptr<remote_subscription_ack>& _acknowledgement,
                                                     const boost::asio::ip::address& _sender, bool _is_multicast,
                                                     bool _is_stop_subscribe_subscribe, bool _force_initial_events,
                                                     const sd_acceptance_state_t& _sd_ac_state, subscription_answers_t& _answers) {

    std::set<client_t> its_clients({VSOMEIP_ROUTING_CLIENT}); // maybe overridden for selectives

    auto its_sender = _acknowledgement->get_target_address();
    auto its_session = _entry->get_owning_message()->get_session();

    service_t its_service = _entry->get_service();
    instance_t its_instance = _entry->get_instance();
    eventgroup_t its_eventgroup = _entry->get_eventgroup();
    entry_type_e its_type = _entry->get_type();
    major_version_t its_major = _entry->get_major_version();
    ttl_t its_ttl = _entry->get_ttl();

    auto its_info = host_->find_eventgroup(its_service, its_instance, its_major, its_eventgroup);
    if (!its_info) {
        if (entry_type_e::SUBSCRIBE_EVENTGROUP == its_type) {
            // We received a subscription for a non-existing eventgroup.
            // --> Create dummy eventgroupinfo to send Nack.
            its_info = std::make_shared<eventgroupinfo>(its_service, its_instance, its_eventgroup, its_major, its_ttl,
                                                        VSOMEIP_DEFAULT_MAX_REMOTE_SUBSCRIBERS);
            VSOMEIP_ERROR_P << "Received a SubscribeEventGroup entry for unknown eventgroup from: " << its_sender.to_string() << " for: ["
                            << hex4(its_service) << "." << hex4(its_instance) << "." << hex4(its_eventgroup)
                            << "] session: " << hex4(its_session) << ", ttl: " << its_ttl;
            if (its_ttl > 0) {
                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
            }
        } else {
            // We received a subscription [n]ack for an eventgroup that does not exist.
            // --> Remove subscription.
            unsubscribe(its_service, its_instance, its_major, its_eventgroup, VSOMEIP_ROUTING_CLIENT);

            VSOMEIP_WARNING_P << "Received a SubscribeEventGroup[N]Ack entry for unknown eventgroup from: " << its_sender.to_string()
                              << " for: [" << hex4(its_service) << "." << hex4(its_instance) << "." << hex4(its_eventgroup)
                              << "] session: " << hex4(its_session) << ", ttl: " << its_ttl;
        }
        return;
    }

    if (_entry->get_owning_message()->get_return_code() != return_code) {
        VSOMEIP_ERROR_P << "Invalid return code in SOMEIP/SD header " << its_sender.to_string() << " session: " << hex4(its_session);
        if (its_ttl > 0) {
            insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
        }
        return;
    }

    if (its_type == entry_type_e::SUBSCRIBE_EVENTGROUP) {
        if (_is_multicast) {
            VSOMEIP_ERROR_P << "Received a SubscribeEventGroup entry on multicast address " << its_sender.to_string()
                            << " session: " << hex4(its_session);
            if (its_ttl > 0) {
                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
            }
            return;
        }
        if (_entry->get_num_options(1) == 0 && _entry->get_num_options(2) == 0) {
            VSOMEIP_ERROR_P << "Invalid number of options in SubscribeEventGroup entry " << its_sender.to_string()
                            << " session: " << hex4(its_session);
            if (its_ttl > 0) {
                // increase number of required acks by one as number required acks
                // is calculated based on the number of referenced options
                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
            }
            return;
        }
        if (_entry->get_owning_message()->get_options_length() < 12) {
            VSOMEIP_ERROR_P << "Invalid options length in SOMEIP/SD message " << its_sender.to_string()
                            << " session: " << hex4(its_session);
            if (its_ttl > 0) {
                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
            }
            return;
        }
        if (_options.size()
            // cast is needed in order to get unsigned type since int will be promoted
            // by the + operator on 16 bit or higher machines.
            < static_cast<std::vector<std::shared_ptr<option_impl>>::size_type>((_entry->get_num_options(1))
                                                                                + (_entry->get_num_options(2)))) {
            VSOMEIP_ERROR_P << "Fewer options in SOMEIP/SD message than referenced in EventGroup entry or malformed option received "
                            << its_sender.to_string() << " session: " << hex4(its_session);
            if (its_ttl > 0) {
                // set to 0 to ensure an answer containing at least this subscribe_nack is sent out
                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
            }
            return;
        }
        if (_entry->get_owning_message()->get_someip_length() < _entry->get_owning_message()->get_length() && its_ttl > 0) {
            VSOMEIP_ERROR_P << "SOME/IP length field in SubscribeEventGroup message header: ["
                            << _entry->get_owning_message()->get_someip_length()
                            << "] bytes, is shorter than length of deserialized message: [" << _entry->get_owning_message()->get_length()
                            << "] bytes. " << its_sender.to_string() << " session: " << hex4(its_session);
            return;
        }
    }

    boost::asio::ip::address its_first_address;
    uint16_t its_first_port(ILLEGAL_PORT);
    bool is_first_reliable(false);
    boost::asio::ip::address its_second_address;
    uint16_t its_second_port(ILLEGAL_PORT);
    bool is_second_reliable(false);

    for (auto i : {1, 2}) {
        for (auto its_index : _entry->get_options(uint8_t(i))) {
            std::shared_ptr<option_impl> its_option;
            try {
                its_option = _options.at(its_index);
            } catch (const std::out_of_range&) {
                VSOMEIP_ERROR_P << "Fewer options in SD message than referenced in EventGroup entry for option run number: " << i << " "
                                << its_sender.to_string() << " session: " << hex4(its_session);
                if (entry_type_e::SUBSCRIBE_EVENTGROUP == its_type && its_ttl > 0) {
                    insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                }
                return;
            }
            switch (its_option->get_type()) {
            case option_type_e::IP4_ENDPOINT: {
                if (entry_type_e::SUBSCRIBE_EVENTGROUP == its_type) {
                    std::shared_ptr<ipv4_option_impl> its_ipv4_option = std::dynamic_pointer_cast<ipv4_option_impl>(its_option);

                    boost::asio::ip::address_v4 its_ipv4_address(its_ipv4_option->get_address());
                    if (!check_layer_four_protocol(its_ipv4_option)) {
                        if (its_ttl > 0) {
                            insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                        }
                        return;
                    }

                    if (its_first_port == ILLEGAL_PORT) {
                        its_first_address = its_ipv4_address;
                        its_first_port = its_ipv4_option->get_port();
                        is_first_reliable = (its_ipv4_option->get_layer_four_protocol() == layer_four_protocol_e::TCP);

                        // reject subscription referencing two conflicting options of same protocol
                        // type ID: SIP_SD_1144
                        if (is_first_reliable == is_second_reliable && its_second_port != ILLEGAL_PORT) {
                            if (its_ttl > 0) {
                                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                            }
                            VSOMEIP_ERROR_P << "Multiple IPv4 endpoint options of same kind referenced! " << its_sender.to_string()
                                            << " session: " << hex4(its_session) << " is_first_reliable: " << is_first_reliable;
                            return;
                        }

                        if (!check_ipv4_address(its_first_address, its_sender) || 0 == its_first_port) {
                            if (its_ttl > 0) {
                                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                            }
                            VSOMEIP_ERROR_P << "Invalid port or IP address in first IPv4 endpoint option specified! "
                                            << its_sender.to_string() << " session: " << hex4(its_session) << " for: [" << hex4(its_service)
                                            << "." << hex4(its_instance) << "." << hex4(its_eventgroup)
                                            << "] option: " << its_first_address.to_string() << ":" << its_first_port;
                            return;
                        }
                    } else if (its_second_port == ILLEGAL_PORT) {
                        its_second_address = its_ipv4_address;
                        its_second_port = its_ipv4_option->get_port();
                        is_second_reliable = (its_ipv4_option->get_layer_four_protocol() == layer_four_protocol_e::TCP);

                        // reject subscription referencing two conflicting options of same protocol
                        // type ID: SIP_SD_1144
                        if (is_second_reliable == is_first_reliable && its_first_port != ILLEGAL_PORT) {
                            if (its_ttl > 0) {
                                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                            }
                            VSOMEIP_ERROR_P << "Multiple IPv4 endpoint options of same kind referenced! " << its_sender.to_string()
                                            << " session: " << hex4(its_session) << " is_second_reliable: " << is_second_reliable;
                            return;
                        }

                        if (!check_ipv4_address(its_second_address, its_sender) || 0 == its_second_port) {
                            if (its_ttl > 0) {
                                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                            }
                            VSOMEIP_ERROR_P << "Invalid port or IP address in second IPv4 endpoint option specified! "
                                            << its_sender.to_string() << " session: " << hex4(its_session) << " for: [" << hex4(its_service)
                                            << "." << hex4(its_instance) << "." << hex4(its_eventgroup)
                                            << "] option: " << its_second_address.to_string() << ":" << its_second_port;
                            return;
                        }
                    } else {
                        // TODO: error message, too many endpoint options!
                    }
                } else {
                    VSOMEIP_ERROR_P << "Invalid eventgroup option (IPv4 Endpoint)" << its_sender.to_string()
                                    << " session: " << hex4(its_session);
                }
                break;
            }
            case option_type_e::IP6_ENDPOINT: {
                if (entry_type_e::SUBSCRIBE_EVENTGROUP == its_type) {
                    std::shared_ptr<ipv6_option_impl> its_ipv6_option = std::dynamic_pointer_cast<ipv6_option_impl>(its_option);

                    boost::asio::ip::address_v6 its_ipv6_address(its_ipv6_option->get_address());
                    if (!check_layer_four_protocol(its_ipv6_option)) {
                        if (its_ttl > 0) {
                            insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                        }
                        VSOMEIP_ERROR << "Invalid layer 4 protocol type in IPv6 endpoint option specified! " << its_sender.to_string()
                                      << " session: " << hex4(its_session);
                        return;
                    }

                    if (its_first_port == ILLEGAL_PORT) {
                        its_first_address = its_ipv6_address;
                        its_first_port = its_ipv6_option->get_port();
                        is_first_reliable = (its_ipv6_option->get_layer_four_protocol() == layer_four_protocol_e::TCP);

                        if (is_first_reliable == is_second_reliable && its_second_port != ILLEGAL_PORT) {
                            if (its_ttl > 0) {
                                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                            }
                            VSOMEIP_ERROR_P << "Multiple IPv6 endpoint options of same kind referenced! " << its_sender.to_string()
                                            << " session: " << hex4(its_session) << its_session
                                            << " is_first_reliable: " << is_first_reliable;
                            return;
                        }
                    } else if (its_second_port == ILLEGAL_PORT) {
                        its_second_address = its_ipv6_address;
                        its_second_port = its_ipv6_option->get_port();
                        is_second_reliable = (its_ipv6_option->get_layer_four_protocol() == layer_four_protocol_e::TCP);

                        if (is_second_reliable == is_first_reliable && its_first_port != ILLEGAL_PORT) {
                            if (its_ttl > 0) {
                                insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                            }
                            VSOMEIP_ERROR_P << "Multiple IPv6 endpoint options of same kind referenced! " << its_sender.to_string()
                                            << " session: " << hex4(its_session) << its_session << its_session
                                            << " is_second_reliable: " << is_second_reliable;
                            return;
                        }
                    } else {
                        // TODO: error message, too many endpoint options!
                    }
                } else {
                    VSOMEIP_ERROR_P << "Invalid eventgroup option (IPv6 Endpoint) " << its_sender.to_string()
                                    << " session: " << hex4(its_session);
                }
                break;
            }
            case option_type_e::IP4_MULTICAST:
                if (entry_type_e::SUBSCRIBE_EVENTGROUP_ACK == its_type) {
                    std::shared_ptr<ipv4_option_impl> its_ipv4_option = std::dynamic_pointer_cast<ipv4_option_impl>(its_option);

                    boost::asio::ip::address_v4 its_ipv4_address(its_ipv4_option->get_address());

                    if (its_first_port == ILLEGAL_PORT) {
                        its_first_address = its_ipv4_address;
                        its_first_port = its_ipv4_option->get_port();
                    } else if (its_second_port == ILLEGAL_PORT) {
                        its_second_address = its_ipv4_address;
                        its_second_port = its_ipv4_option->get_port();
                    } else {
                        // TODO: error message, too many endpoint options!
                    }
                    // ID: SIP_SD_946, ID: SIP_SD_1144
                    if (its_first_port != ILLEGAL_PORT && its_second_port != ILLEGAL_PORT) {
                        VSOMEIP_ERROR_P << "Multiple IPv4 multicast options referenced! " << its_sender.to_string()
                                        << " session: " << hex4(its_session);
                        return;
                    }
                } else {
                    VSOMEIP_ERROR_P << "Invalid eventgroup option (IPv4 Multicast) " << its_sender.to_string()
                                    << " session: " << hex4(its_session);
                }
                break;
            case option_type_e::IP6_MULTICAST:
                if (entry_type_e::SUBSCRIBE_EVENTGROUP_ACK == its_type) {
                    std::shared_ptr<ipv6_option_impl> its_ipv6_option = std::dynamic_pointer_cast<ipv6_option_impl>(its_option);

                    boost::asio::ip::address_v6 its_ipv6_address(its_ipv6_option->get_address());

                    if (its_first_port == ILLEGAL_PORT) {
                        its_first_address = its_ipv6_address;
                        its_first_port = its_ipv6_option->get_port();
                    } else if (its_second_port == ILLEGAL_PORT) {
                        its_second_address = its_ipv6_address;
                        its_second_port = its_ipv6_option->get_port();
                    } else {
                        // TODO: error message, too many endpoint options!
                    }
                    // ID: SIP_SD_946, ID: SIP_SD_1144
                    if (its_first_port != ILLEGAL_PORT && its_second_port != ILLEGAL_PORT) {
                        VSOMEIP_ERROR_P << "Multiple IPv6 multicast options referenced! " << its_sender.to_string()
                                        << " session: " << hex4(its_session);
                        return;
                    }
                } else {
                    VSOMEIP_ERROR_P << "Invalid eventgroup option (IPv6 Multicast) " << its_sender.to_string()
                                    << " session: " << hex4(its_session);
                }
                break;
            case option_type_e::CONFIGURATION: {
                break;
            }
            case option_type_e::SELECTIVE: {
                auto its_selective_option = std::dynamic_pointer_cast<selective_option_impl>(its_option);
                if (its_selective_option) {
                    its_clients = its_selective_option->get_clients();
                }
                break;
            }
            case option_type_e::UNKNOWN:
            default:
                VSOMEIP_WARNING_P << "Unsupported eventgroup option [" << std::hex << static_cast<int>(its_option->get_type()) << "] "
                                  << its_sender.to_string() << " session: " << hex4(its_session);
                if (its_ttl > 0) {
                    insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, its_clients);
                    return;
                }
                break;
            }
        }
    }

    if (entry_type_e::SUBSCRIBE_EVENTGROUP == its_type) {
        handle_eventgroup_subscription(its_service, its_instance, its_eventgroup, its_major, its_ttl, its_session, its_first_address,
                                       its_first_port, is_first_reliable, its_second_address, its_second_port, is_second_reliable,
                                       _acknowledgement, _is_stop_subscribe_subscribe, _force_initial_events, its_clients, _sd_ac_state,
                                       its_info, _sender);
    } else {
        if (entry_type_e::SUBSCRIBE_EVENTGROUP_ACK == its_type) { // this type is used for ACK and NACK messages
            if (its_ttl > 0) {
                handle_eventgroup_subscription_ack(its_service, its_instance, its_eventgroup, its_major, its_ttl, 0, its_clients, _sender,
                                                   its_first_address, its_first_port, _answers);
            } else {
                handle_eventgroup_subscription_nack(its_service, its_instance, its_eventgroup, its_major, _answers);
            }
        }
    }
}

void service_discovery_impl::handle_eventgroup_subscription(
        service_t _service, instance_t _instance, eventgroup_t _eventgroup, major_version_t _major, ttl_t _ttl, session_t _session,
        const boost::asio::ip::address& _first_address, uint16_t _first_port, bool _is_first_reliable,
        const boost::asio::ip::address& _second_address, uint16_t _second_port, bool _is_second_reliable,
        std::shared_ptr<remote_subscription_ack>& _acknowledgement, bool _is_stop_subscribe_subscribe, bool _force_initial_events,
        const std::set<client_t>& _clients, const sd_acceptance_state_t& _sd_ac_state, const std::shared_ptr<eventgroupinfo>& _info,
        const boost::asio::ip::address& _sender) {

    auto its_messages = _acknowledgement->get_messages();

    auto dump_entry = [&_service, &_instance, &_eventgroup, &_session, &_sender]() {
        std::ostringstream s;
        s << "SubscribeEventGroup [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup) << ", session "
          << hex4(_session) << ", sender " << _sender.to_string() << "]";
        return s.str();
    };

    bool reliablility_nack(false);
    if (_info) {
        const bool first_port_set(_first_port != ILLEGAL_PORT);
        const bool second_port_set(_second_port != ILLEGAL_PORT);
        switch (_info->get_provider_reliability()) {
        case reliability_type_e::RT_UNRELIABLE:
            if (!(first_port_set && !_is_first_reliable) && !(second_port_set && !_is_second_reliable)) {
                reliablility_nack = true;
            }
            break;
        case reliability_type_e::RT_RELIABLE:
            if (!(first_port_set && _is_first_reliable) && !(second_port_set && _is_second_reliable)) {
                reliablility_nack = true;
            }
            break;
        case reliability_type_e::RT_BOTH:
            if (_first_port == ILLEGAL_PORT || _second_port == ILLEGAL_PORT) {
                reliablility_nack = true;
            }
            if (_is_first_reliable == _is_second_reliable) {
                reliablility_nack = true;
            }
            break;
        default:
            VSOMEIP_WARNING_P << "EventGroup has unknown reliability " << dump_entry();
            break;
        }
    }
    if (reliablility_nack && _ttl > 0) {
        insert_subscription_ack(_acknowledgement, _info, 0, nullptr, _clients);
        VSOMEIP_WARNING_P << "SubNack for " << dump_entry() << " due to event reliability "
                          << static_cast<uint32_t>(_info->get_reliability())
                          << " not matching provided endpoint options: " << _first_address.to_string() << ":" << _first_port << " "
                          << _second_address.to_string() << ":" << _second_port;
        return;
    }

    if (_ttl > 0) {
        std::shared_ptr<serviceinfo> its_info = host_->get_offered_service(_service, _instance, _major);
        bool send_nack = false;
        if (!its_info) {
            VSOMEIP_ERROR_P << "SubNack for " << dump_entry() << " due to unknown service";
            send_nack = true;
        } else if (its_info->get_ttl() == 0) {
            VSOMEIP_ERROR_P << "SubNack for " << dump_entry() << " due to not-accepting-remote-sub";
            send_nack = true;
        }
        if (send_nack) {
            insert_subscription_ack(_acknowledgement, _info, 0, nullptr, _clients);
            return;
        }
    }

    std::shared_ptr<endpoint_definition> its_subscriber;
    std::shared_ptr<endpoint_definition> its_reliable;
    std::shared_ptr<endpoint_definition> its_unreliable;

    // wrong major version
    if (_info && _major != _info->get_major()) {
        // Create a temporary info object with TTL=0 --> send NACK
        auto its_info =
                std::make_shared<eventgroupinfo>(_service, _instance, _eventgroup, _major, 0, VSOMEIP_DEFAULT_MAX_REMOTE_SUBSCRIBERS);

        VSOMEIP_ERROR_P << "SubNack for " << dump_entry() << " due to major-version mismatch, " << static_cast<uint32_t>(_major) << " vs "
                        << static_cast<uint32_t>(_info->get_major());
        if (_ttl > 0) {
            insert_subscription_ack(_acknowledgement, its_info, 0, nullptr, _clients);
        }
        return;
    } else {
        boost::asio::ip::address its_first_address, its_second_address;
        if (ILLEGAL_PORT != _first_port) {
            its_subscriber = endpoint_definition::get(_first_address, _first_port, _is_first_reliable, _service, _instance);
            if (_is_first_reliable) { // tcp unicast
                its_reliable = its_subscriber;
                // check if TCP connection is established by client
                if (_ttl > 0 && !is_tcp_connected(_service, _instance, _major, its_reliable)) {
                    insert_subscription_ack(_acknowledgement, _info, 0, nullptr, _clients);
                    VSOMEIP_ERROR_P << "SubNack for " << dump_entry() << " due to missing TCP connection to "
                                    << its_reliable->get_address().to_string() << ":" << its_reliable->get_port();
                    return;
                }
            } else { // udp unicast
                its_unreliable = its_subscriber;
            }
        }

        if (ILLEGAL_PORT != _second_port) {
            its_subscriber = endpoint_definition::get(_second_address, _second_port, _is_second_reliable, _service, _instance);
            if (_is_second_reliable) { // tcp unicast
                its_reliable = its_subscriber;
                // check if TCP connection is established by client
                if (_ttl > 0 && !is_tcp_connected(_service, _instance, _major, its_reliable)) {
                    insert_subscription_ack(_acknowledgement, _info, 0, nullptr, _clients);
                    VSOMEIP_ERROR_P << "SubNack for " << dump_entry() << " due to missing TCP connection to "
                                    << its_reliable->get_address().to_string() << ":" << its_reliable->get_port();
                    return;
                }
            } else { // udp unicast
                its_unreliable = its_subscriber;
            }
        }
    }

    // check if the subscription should be rejected because of sd_acceptance_handling
    if (_ttl > 0 && _sd_ac_state.sd_acceptance_required_) {
        bool insert_nack(false);
        if (_first_port != ILLEGAL_PORT && !_sd_ac_state.accept_entries_
            && is_protected_port_unlocked(_first_address, _first_port, _is_first_reliable)) {
            insert_nack = true;
        }
        if (!insert_nack && _second_port != ILLEGAL_PORT && !_sd_ac_state.accept_entries_
            && is_protected_port_unlocked(_second_address, _second_port, _is_second_reliable)) {
            insert_nack = true;
        }
        if (insert_nack) {
            VSOMEIP_ERROR_P << "SubNack for " << dump_entry() << " due to missing SD acceptance";
            insert_subscription_ack(_acknowledgement, _info, 0, nullptr, _clients);
            return;
        }
    }

    if (its_subscriber) {
        // Create subscription object
        auto its_subscription = std::make_shared<remote_subscription>(
                _info, _force_initial_events, _ttl ? _ttl * get_ttl_factor(_service, _instance, ttl_factor_subscriptions_) : 0,
                its_subscriber, its_reliable, its_unreliable);
        its_subscription->reset(_clients);

        if (_ttl == 0) { // --> unsubscribe
            if (!_is_stop_subscribe_subscribe) {
                pending_remote_subscriptions_[its_subscription] = _acknowledgement;
                _acknowledgement->add_subscription(its_subscription);
                host_->on_inbound_unsubscribe(its_subscription);
            }
            return;
        }

        pending_remote_subscriptions_[its_subscription] = _acknowledgement;
        _acknowledgement->add_subscription(its_subscription);

        host_->on_inbound_subscribe(its_subscription);
    }
}

// Whether the subscription carries the reliable option, i.e. its answer says something about the TCP connection.
// The reliable endpoint alone doesn't tell, as it is set for every subscription to a service offered over TCP.
static bool is_reliable_subscription(const std::shared_ptr<subscription>& _subscription) {
    auto its_info = _subscription->get_eventgroupinfo().lock();
    return its_info
            && (its_info->get_reliability() == reliability_type_e::RT_RELIABLE
                || its_info->get_reliability() == reliability_type_e::RT_BOTH);
}

void service_discovery_impl::handle_eventgroup_subscription_nack(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                                 major_version_t _major, subscription_answers_t& _answers) {

    if (auto found_si = subscribed_.find({_service, _instance, _major}); found_si != subscribed_.end()) {
        if (auto found_eventgroup = found_si->second.find(_eventgroup); found_eventgroup != found_si->second.end()) {
            auto its_subscription = found_eventgroup->second;
            // Don't report a subscription failure to the clients - a NACK can be transient, and the restart
            // of the reliable endpoint (see restart_nacked_endpoints) drives resubscription. The clients
            // only see the restart itself, as the services of the endpoint becoming unavailable.
            if (!its_subscription->is_selective()) {
                auto its_reliable = its_subscription->get_endpoint(true);
                if (its_reliable) {
                    VSOMEIP_WARNING_P << "Received a SubNack for [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                                      << "] major: " << static_cast<uint32_t>(_major) << ", endpoint > " << its_reliable.get();
                    // A NACK of a UDP-only subscription says nothing about the TCP connection, restarting it wouldn't help
                    if (is_reliable_subscription(its_subscription)) {
                        _answers.nacked_reliables_.insert(its_reliable);
                    }
                }
            }
        }
    }
}

void service_discovery_impl::restart_nacked_endpoints(const subscription_answers_t& _answers) {
    for (const auto& its_reliable : _answers.nacked_reliables_) {
        // The provider only acknowledges a reliable subscription if it has the TCP connection to the
        // subscriber, so a SubscribeAck in the same message proves the connection is fine and the
        // SubscribeNack has another cause (which a restart would not fix).
        if (_answers.acked_reliables_.count(its_reliable) > 0) {
            VSOMEIP_INFO_P << "Not restarting endpoint > " << its_reliable.get()
                           << " on SubNack, TCP connection confirmed by a SubAck in the same message";
            continue;
        }
        VSOMEIP_WARNING_P << "Restarting endpoint > " << its_reliable.get() << " due to SubNack";
        // The restart drops the queued messages of every service on the connection, so these are
        // reported unavailable until it is re-established.
        if (auto its_tcp_endpoint = std::dynamic_pointer_cast<tcp_client_endpoint_impl>(its_reliable); its_tcp_endpoint) {
            its_tcp_endpoint->restart_and_notify(disconnect_reason_e::SUBSCRIPTION_NACK);
        }
    }
}

void service_discovery_impl::handle_eventgroup_subscription_ack(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                                major_version_t _major, ttl_t _ttl, uint8_t _counter,
                                                                const std::set<client_t>& _clients, const boost::asio::ip::address& _sender,
                                                                const boost::asio::ip::address& _address, uint16_t _port,
                                                                subscription_answers_t& _answers) {
    (void)_ttl;
    (void)_counter;

    if (auto found_si = subscribed_.find({_service, _instance, _major}); found_si != subscribed_.end()) {
        if (auto found_eventgroup = found_si->second.find(_eventgroup); found_eventgroup != found_si->second.end()) {
            // Only a subscription that carried the reliable option proves the TCP connection
            if (is_reliable_subscription(found_eventgroup->second)) {
                if (auto its_reliable = found_eventgroup->second->get_endpoint(true); its_reliable) {
                    _answers.acked_reliables_.insert(its_reliable);
                }
            }
            for (const auto its_client : _clients) {
                auto itr = found_eventgroup->second->get_clients().find(its_client);
                if (itr != found_eventgroup->second->get_clients().end() && itr->second == subscription_state_e::ST_NOT_ACKNOWLEDGED) {
                    itr->second = subscription_state_e::ST_ACKNOWLEDGED;
                    host_->on_ack_outbound_subscribe(its_client, _service, _instance, _major, _eventgroup);
                }
            }
            if (_address.is_multicast()) {
                host_->on_ack_outbound_subscribe_with_multicast(_service, _instance, _major, _sender, _address, _port);
            }
        }
    }
}

bool service_discovery_impl::is_tcp_connected(service_t _service, instance_t _instance, major_version_t _major,
                                              const std::shared_ptr<endpoint_definition>& its_endpoint) {
    bool is_connected = false;
    std::shared_ptr<serviceinfo> its_info = host_->get_offered_service(_service, _instance, _major);
    if (its_info) {
        // get reliable server endpoint
        auto its_reliable_server_endpoint = std::dynamic_pointer_cast<tcp_server_endpoint_impl>(its_info->get_endpoint(true));
        if (its_reliable_server_endpoint && its_reliable_server_endpoint->is_established_to(its_endpoint)) {
            is_connected = true;
        }
    }
    return is_connected;
}

bool service_discovery_impl::send(const std::vector<std::shared_ptr<message_impl>>& _messages) {

    bool its_result(true);
    std::scoped_lock its_lock(serialize_mutex_);
    for (const auto& m : _messages) {
        if (m->has_entry()) {
            std::pair<session_t, bool> its_session = get_session(unicast_);
            m->set_session(its_session.first);
            m->set_reboot_flag(its_session.second);

            if (serializer_->serialize(m.get())) {
                if (endpoint_->send_to(endpoint_definition::get(sd_multicast_addr_, port_, reliable_, m->get_service(), m->get_instance()),
                                       serializer_->get_data(), serializer_->get_size())) {

                    if (tc_->is_sd_enabled()) {
                        trace::header its_header;
                        if (its_header.prepare(endpoint_, true, 0x0,
                                               endpoint_->is_reliable() ? trace::protocol_e::tcp : trace::protocol_e::udp)) {
                            tc_->trace(its_header.data_, VSOMEIP_TRACE_HEADER_SIZE, serializer_->get_data(), serializer_->get_size());
                        }
                    }

                    increment_session(unicast_);
                    offer_entries_sent_ += count_offer_entries(m->get_entries());
                }
            } else {
                VSOMEIP_ERROR_P << "Serialization failed!";
                its_result = false;
            }
            serializer_->reset();

        } else {
            its_result = false;
        }
    }
    return its_result;
}

bool service_discovery_impl::serialize_and_send(const std::vector<std::shared_ptr<message_impl>>& _messages,
                                                const boost::asio::ip::address& _address) {
    bool its_result(true);
    if (!_address.is_unspecified()) {
        std::scoped_lock its_lock(serialize_mutex_);
        for (const auto& m : _messages) {
            if (m->has_entry()) {
                std::pair<session_t, bool> its_session = get_session(_address);
                m->set_session(its_session.first);
                m->set_reboot_flag(its_session.second);

                if (serializer_->serialize(m.get())) {
                    if (endpoint_->send_to(endpoint_definition::get(_address, port_, reliable_, m->get_service(), m->get_instance()),
                                           serializer_->get_data(), serializer_->get_size())) {

                        if (tc_->is_sd_enabled()) {
                            trace::header its_header;
                            if (its_header.prepare(endpoint_, true, 0x0,
                                                   endpoint_->is_reliable() ? trace::protocol_e::tcp : trace::protocol_e::udp)) {
                                tc_->trace(its_header.data_, VSOMEIP_TRACE_HEADER_SIZE, serializer_->get_data(), serializer_->get_size());
                            }
                        }

                        increment_session(_address);
                        offer_entries_sent_ += count_offer_entries(m->get_entries());
                    }
                } else {
                    VSOMEIP_ERROR_P << "Serialization failed!";
                    its_result = false;
                }
                serializer_->reset();
            } else {
                its_result = false;
            }
        }
    }
    return its_result;
}

bool service_discovery_impl::serialize_and_send(const std::shared_ptr<message_impl>& _message, const boost::asio::ip::address& _address) {
    if (_address.is_unspecified() || !_message->has_entry()) {
        return false;
    }
    std::scoped_lock its_lock(serialize_mutex_);
    std::pair<session_t, bool> its_session = get_session(_address);
    _message->set_session(its_session.first);
    _message->set_reboot_flag(its_session.second);
    if (serializer_->serialize(_message.get())) {
        if (endpoint_->send_to(endpoint_definition::get(_address, port_, reliable_, _message->get_service(), _message->get_instance()),
                               serializer_->get_data(), serializer_->get_size())) {
            if (tc_->is_sd_enabled()) {
                trace::header its_header;
                if (its_header.prepare(endpoint_, true, 0x0, endpoint_->is_reliable() ? trace::protocol_e::tcp : trace::protocol_e::udp)) {
                    tc_->trace(its_header.data_, VSOMEIP_TRACE_HEADER_SIZE, serializer_->get_data(), serializer_->get_size());
                }
            }

            increment_session(_address);
        }
    } else {
        VSOMEIP_ERROR_P << "Serialization failed!";
        serializer_->reset();
        return false;
    }
    serializer_->reset();
    return true;
}

void service_discovery_impl::start_ttl_timer(int _shift) {

    std::scoped_lock its_lock(ttl_timer_mutex_);

    std::chrono::milliseconds its_timeout(ttl_timer_runtime_);
    if (_shift > 0) {
        if (its_timeout.count() > _shift) {
            its_timeout -= std::chrono::milliseconds(_shift);
        }

        if (its_timeout.count() > VSOMEIP_MINIMUM_CHECK_TTL_TIMEOUT) {
            its_timeout = std::chrono::milliseconds(VSOMEIP_MINIMUM_CHECK_TTL_TIMEOUT);
        }
    }

    ttl_timer_.expires_after(its_timeout);
    ttl_timer_.async_wait(std::bind(&service_discovery_impl::check_ttl, shared_from_this(), std::placeholders::_1));
}

void service_discovery_impl::stop_ttl_timer() {
    std::scoped_lock its_lock(ttl_timer_mutex_);
    ttl_timer_.cancel();
}

void service_discovery_impl::check_ttl(const boost::system::error_code& _error) {
    if (!_error) {
        int timeout{0};
        // Skipped while the routing manager modifies its routing info, e.g. while an offer is being added.
        // A ttl check may thus run in between the entries of one SD message.
        if (!host_->update_routing_info(ttl_timer_runtime_)) {
            timeout = VSOMEIP_MINIMUM_CHECK_TTL_TIMEOUT;
        }
        start_ttl_timer(timeout);
    }
}

bool service_discovery_impl::check_static_header_fields(const std::shared_ptr<const message>& _message,
                                                        const boost::asio::ip::address& _sender) const {
    if (_message->get_protocol_version() != protocol_version) {
        VSOMEIP_ERROR_P << "Invalid protocol version in SD header from: " << _sender.to_string();
        return false;
    }
    if (_message->get_interface_version() != interface_version) {
        VSOMEIP_ERROR_P << "Invalid interface version in SD header from: " << _sender.to_string();
        return false;
    }
    if (_message->get_message_type() != message_type) {
        VSOMEIP_ERROR_P << "Invalid message type in SD header from: " << _sender.to_string();
        return false;
    }
    if (_message->get_return_code() > return_code_e::E_OK && _message->get_return_code() < return_code_e::E_UNKNOWN) {
        VSOMEIP_ERROR_P << "Invalid return code in SD header from: " << _sender.to_string();
        return false;
    }
    // PRS_SOMEIPSD_00154
    // SD messages shall have Client-ID set to 0x0000
    if (_message->get_client() != VSOMEIP_SD_CLIENT) {
        VSOMEIP_ERROR_P << "Invalid client ID in SD header: expected 0x0000, got 0x" << hex4(_message->get_client())
                        << " from: " << _sender.to_string();
        return false;
    }
    return true;
}

bool service_discovery_impl::check_layer_four_protocol(const std::shared_ptr<const ip_option_impl>& _ip_option) const {
    if (_ip_option->get_layer_four_protocol() == layer_four_protocol_e::UNKNOWN) {
        VSOMEIP_ERROR << "Invalid layer 4 protocol in IP endpoint option";
        return false;
    }
    return true;
}

void service_discovery_impl::start_subscription_expiration_timer() {
    std::scoped_lock its_lock(subscription_expiration_timer_mutex_);
    start_subscription_expiration_timer_unlocked();
}

void service_discovery_impl::start_subscription_expiration_timer_unlocked() {
    subscription_expiration_timer_->expires_at(next_subscription_expiration_);
    subscription_expiration_timer_->async_wait(
            std::bind(&service_discovery_impl::expire_subscriptions, shared_from_this(), std::placeholders::_1));
}

void service_discovery_impl::stop_subscription_expiration_timer() {
    std::scoped_lock its_lock(subscription_expiration_timer_mutex_);
    stop_subscription_expiration_timer_unlocked();
}

void service_discovery_impl::stop_subscription_expiration_timer_unlocked() {
    subscription_expiration_timer_->cancel();
}

void service_discovery_impl::refresh_subscription_expiration_timer() {
    const std::chrono::steady_clock::time_point its_next = host_->expire_subscriptions(false);
    std::scoped_lock its_lock(subscription_expiration_timer_mutex_);
    next_subscription_expiration_ = its_next;
    start_subscription_expiration_timer_unlocked();
}

void service_discovery_impl::expire_subscriptions(const boost::system::error_code& _error) {
    if (!_error) {
        refresh_subscription_expiration_timer();
    }
}

bool service_discovery_impl::check_ipv4_address(const boost::asio::ip::address& its_address,
                                                const boost::asio::ip::address& _sender) const {
    // Check unallowed ipv4 address
    bool is_valid = true;

    const boost::asio::ip::address_v4::bytes_type its_unicast_address = unicast_.to_v4().to_bytes();
    const boost::asio::ip::address_v4::bytes_type endpoint_address = its_address.to_v4().to_bytes();
    const boost::asio::ip::address_v4::bytes_type its_netmask = configuration_->get_netmask().to_v4().to_bytes();

    // same address as unicast address of DUT not allowed
    if (its_unicast_address == endpoint_address) {
        VSOMEIP_ERROR_P << "Subscriber's IP address is same as host's address! endpoint option: " << its_address << ", host: " << unicast_
                        << ", sent by: " << _sender;
        is_valid = false;
    } else {
        const uint32_t self = bithelper::read_uint32_be(&its_unicast_address[0]);
        const uint32_t remote = bithelper::read_uint32_be(&endpoint_address[0]);
        const uint32_t netmask = bithelper::read_uint32_be(&its_netmask[0]);

        if ((self & netmask) != (remote & netmask)) {
            VSOMEIP_ERROR_P << "Subscriber's IP isn't in the same subnet as host's IP! endpoint option: " << its_address
                            << ", host: " << unicast_ << ", netmask: " << configuration_->get_netmask() << ", sent by: " << _sender;
            is_valid = false;
        }
    }
    return is_valid;
}

void service_discovery_impl::offer_service(const std::shared_ptr<serviceinfo>& _info) {
    service_t service = _info->get_service();
    instance_t instance = _info->get_instance();
    major_version_t major_version = _info->get_major();

    std::scoped_lock its_lock(collected_offers_mutex_);
    // no-op if the offer is already collected
    collected_offers_.emplace(versioned_service_instance_t{service, instance, major_version}, _info);
}

void service_discovery_impl::start_find_debounce_timer(std::chrono::milliseconds _duration, uint32_t _generation,
                                                       [[maybe_unused]] std::scoped_lock<std::mutex> const& _debounce_timer_lock) {
    find_debounce_timer_.expires_after(_duration);
    find_debounce_timer_.async_wait(
            std::bind(&service_discovery_impl::on_find_debounce_timer_expired, this, std::placeholders::_1, _generation));
}

void service_discovery_impl::stop_find_debounce_timer() {
    std::scoped_lock its_lock{debounce_timer_mutex_};
    try {
        find_debounce_timer_.cancel();
    } catch (boost::system::system_error&) {
        // ignore
    }
}

// initial delay
void service_discovery_impl::on_find_debounce_timer_expired(const boost::system::error_code& _error, uint32_t _generation) {
    if (_error) { // timer was canceled
        return;
    }

    std::scoped_lock its_debounce_timer_lock{debounce_timer_mutex_};
    if (_generation != sd_generation_) {
        VSOMEIP_INFO_P << "Timer was started before suspend and is now stopped";
        return;
    }

    std::chrono::milliseconds duration = [this]() {
        if (remaining_find_initial_debounce_reps_ > 0) {
            --remaining_find_initial_debounce_reps_;
            return find_initial_debounce_time_;
        } else {
            return find_debounce_time_;
        }
    }();

    // Only copy the accumulated requests of the initial wait phase
    // if the sent counter for the request is zero.
    requests_t repetition_phase_finds;
    {
        std::scoped_lock its_lock(requested_mutex_);
        for (const auto& [si, req] : requested_) {
            if (req->get_sent_counter() == 0) {
                repetition_phase_finds[si] = req;
            }
        }
    }

    if (repetition_phase_finds.empty()) {
        // TODO: we should *definitely* start this timer on demand instead of looping it constantly!
        start_find_debounce_timer(duration, _generation, its_debounce_timer_lock);
        return;
    }

    // Sent out finds for the first time as initial wait phase ended
    std::vector<std::shared_ptr<message_impl>> its_messages;
    auto its_message = std::make_shared<message_impl>();
    its_messages.push_back(its_message);
    // Serialize and send FindService (increments sent counter in requested_ map)
    insert_find_entries(its_messages, repetition_phase_finds);
    send(its_messages);

    std::chrono::milliseconds its_delay(repetitions_base_delay_);
    uint8_t its_repetitions(1);

    auto its_timer = std::make_shared<boost::asio::steady_timer>(io_);
    {
        std::scoped_lock its_lock(find_repetition_phase_timers_mutex_);
        find_repetition_phase_timers_[its_timer] = repetition_phase_finds;
    }

    its_timer->expires_after(its_delay);
    its_timer->async_wait(std::bind(&service_discovery_impl::on_find_repetition_phase_timer_expired, this, std::placeholders::_1, its_timer,
                                    its_repetitions, its_delay.count()));
    start_find_debounce_timer(duration, _generation, its_debounce_timer_lock);
}

void service_discovery_impl::start_offer_debounce_timer(std::chrono::milliseconds _duration, uint32_t _generation,
                                                        [[maybe_unused]] std::scoped_lock<std::mutex> const& _debounce_timer_lock) {
    offer_debounce_timer_.expires_after(_duration);
    offer_debounce_timer_.async_wait(
            std::bind(&service_discovery_impl::on_offer_debounce_timer_expired, this, std::placeholders::_1, _generation));
}

void service_discovery_impl::stop_offer_debounce_timer() {
    std::scoped_lock its_lock{debounce_timer_mutex_};
    try {
        offer_debounce_timer_.cancel();
    } catch (boost::system::system_error&) {
        // ignore
    }
}

void service_discovery_impl::on_offer_debounce_timer_expired(const boost::system::error_code& _error, uint32_t _generation) {
    if (_error) { // timer was canceled
        return;
    }

    std::scoped_lock its_lock(collected_offers_mutex_, repetition_phase_timers_mutex_);
    std::scoped_lock its_debounce_timer_lock{debounce_timer_mutex_};
    if (_generation != sd_generation_) {
        VSOMEIP_INFO_P << "Timer was started before suspend and is now stopped";
        return;
    }

    // Copy the accumulated offers of the initial wait phase
    versioned_services_t repetition_phase_offers;
    bool new_offers(false);
    {
        if (collected_offers_.size()) {
            repetition_phase_offers = collected_offers_;
            collected_offers_.clear();
            new_offers = true;
        }
    }

    if (!new_offers) {
        // TODO: we should *definitely* start this timer on demand instead of looping it constantly!
        start_offer_debounce_timer(offer_debounce_time_, _generation, its_debounce_timer_lock);
        return;
    }

    // Sent out offers for the first time as initial wait phase ended
    std::vector<std::shared_ptr<message_impl>> its_messages;
    auto its_message = std::make_shared<message_impl>();
    its_messages.push_back(its_message);
    insert_offer_entries(its_messages, repetition_phase_offers, true);

    // Serialize and send
    send(its_messages);

    std::chrono::milliseconds its_delay(0);
    uint8_t its_repetitions(0);
    if (repetitions_max_) {
        // Start timer for repetition phase the first time
        // with 2^0 * repetitions_base_delay
        its_delay = repetitions_base_delay_;
        its_repetitions = 1;
    } else {
        // If repetitions_max is set to zero repetition phase is skipped,
        // therefore wait one cyclic offer delay before entering main phase
        its_delay = cyclic_offer_delay_;
        its_repetitions = 0;
    }

    auto its_timer = std::make_shared<boost::asio::steady_timer>(io_);

    repetition_phase_timers_[its_timer] = repetition_phase_offers;

    its_timer->expires_after(its_delay);
    its_timer->async_wait(std::bind(&service_discovery_impl::on_repetition_phase_timer_expired, this, std::placeholders::_1, its_timer,
                                    its_repetitions, its_delay.count()));
    start_offer_debounce_timer(offer_debounce_time_, _generation, its_debounce_timer_lock);
}

void service_discovery_impl::on_repetition_phase_timer_expired(const boost::system::error_code& _error,
                                                               const std::shared_ptr<boost::asio::steady_timer>& _timer,
                                                               uint8_t _repetition, uint32_t _last_delay) {
    if (_error) {
        return;
    }
    if (_repetition == 0) {
        std::scoped_lock its_lock(repetition_phase_timers_mutex_);
        // We waited one cyclic offer delay, the offers can now be sent in the
        // main phase and the timer can be deleted
        move_offers_into_main_phase(_timer);
    } else {
        std::scoped_lock its_lock(repetition_phase_timers_mutex_);
        auto its_timer_pair = repetition_phase_timers_.find(_timer);
        if (its_timer_pair != repetition_phase_timers_.end()) {
            std::chrono::milliseconds new_delay(0);
            uint8_t repetition(0);
            if (_repetition <= repetitions_max_) {
                // Sent offers, double time to wait and start timer again.
                std::vector<std::shared_ptr<message_impl>> its_messages;
                auto its_message = std::make_shared<message_impl>();
                its_messages.push_back(its_message);
                insert_offer_entries(its_messages, its_timer_pair->second, true);

                // Serialize and send
                send(its_messages);

                new_delay = std::chrono::milliseconds(_last_delay * 2);
                repetition = ++_repetition;
            } else {
                // Repetition phase is now over we have to sleep one cyclic
                // offer delay before it's allowed to sent the offer again.
                // If the last offer was sent shorter than half the
                // configured cyclic_offer_delay_ago the offers are directly
                // moved into the mainphase to avoid potentially sleeping twice
                // the cyclic offer delay before moving the offers in to main
                // phase
                if (last_offer_shorter_half_offer_delay_ago()) {
                    move_offers_into_main_phase(_timer);
                    return;
                } else {
                    new_delay = cyclic_offer_delay_;
                    repetition = 0;
                }
            }

            its_timer_pair->first->expires_after(new_delay);
            its_timer_pair->first->async_wait(std::bind(&service_discovery_impl::on_repetition_phase_timer_expired, this,
                                                        std::placeholders::_1, its_timer_pair->first, repetition, new_delay.count()));
        }
    }
}

void service_discovery_impl::on_find_repetition_phase_timer_expired(const boost::system::error_code& _error,
                                                                    const std::shared_ptr<boost::asio::steady_timer>& _timer,
                                                                    uint8_t _repetition, uint32_t _last_delay) {
    if (_error) {
        return;
    }

    std::scoped_lock its_lock(find_repetition_phase_timers_mutex_);
    auto its_timer_pair = find_repetition_phase_timers_.find(_timer);
    if (its_timer_pair != find_repetition_phase_timers_.end()) {
        std::chrono::milliseconds new_delay(0);
        uint8_t repetition(0);
        if (_repetition <= repetitions_max_) {
            // Sent findService entries in one message, double time to wait and start timer again.
            std::vector<std::shared_ptr<message_impl>> its_messages;
            auto its_message = std::make_shared<message_impl>();
            its_messages.push_back(its_message);
            insert_find_entries(its_messages, its_timer_pair->second);
            send(its_messages);
            new_delay = std::chrono::milliseconds(_last_delay * 2);
            repetition = ++_repetition;
        } else {
            // Repetition phase is now over, erase the timer on next expiry time
            find_repetition_phase_timers_.erase(its_timer_pair);
            return;
        }
        its_timer_pair->first->expires_after(new_delay);
        its_timer_pair->first->async_wait(std::bind(&service_discovery_impl::on_find_repetition_phase_timer_expired, this,
                                                    std::placeholders::_1, its_timer_pair->first, repetition, new_delay.count()));
    }
}

void service_discovery_impl::move_offers_into_main_phase(const std::shared_ptr<boost::asio::steady_timer>& _timer) {
    // HINT: make sure to lock the repetition_phase_timers_mutex_ before calling
    // this function set flag on all serviceinfos bound to this timer that they
    // will be included in the cyclic offers from now on
    if (const auto timer = repetition_phase_timers_.find(_timer); timer != repetition_phase_timers_.end()) {
        for (const auto& [service_instance, info] : timer->second) {
            info->set_is_in_mainphase(true);
        }
        repetition_phase_timers_.erase(_timer);
    }
}

void service_discovery_impl::stop_offer_service(const std::shared_ptr<serviceinfo>& _info) {
    std::scoped_lock offer_lock(offer_mutex_);
    _info->set_ttl(0);
    service_t const service = _info->get_service();
    instance_t const instance = _info->get_instance();
    major_version_t const major = _info->get_major();
    bool stop_offer_required(false);
    auto remove_from_container = [service, instance, major, &stop_offer_required, &_info](auto& container) {
        if (auto found_service = container.find({service, instance, major});
            found_service != container.end() && found_service->second == _info) {
            stop_offer_required = true;
            container.erase(found_service);
        }
    };
    // Delete from initial phase offers
    {
        std::scoped_lock collected_offers_lock(collected_offers_mutex_);
        remove_from_container(collected_offers_);
    }

    // Delete from repetition phase offers
    {
        std::scoped_lock repetition_phase_lock(repetition_phase_timers_mutex_);
        for (auto rpt = repetition_phase_timers_.begin(); rpt != repetition_phase_timers_.end();) {
            remove_from_container(rpt->second);
            if (!rpt->second.size()) {
                rpt = repetition_phase_timers_.erase(rpt);
            } else {
                ++rpt;
            }
        }
    }

    if (is_suspended_) {
        // nothing to do, cannot send StopOffers anyhow
        return;
    }

    if (_info->is_in_mainphase() || stop_offer_required) {
        // Send stop offer
        send_stop_offer(_info);
    }

    // sent out NACKs for all pending subscriptions
    // TODO: remote_subscription_not_acknowledge_all(service, instance);
}

bool service_discovery_impl::send_stop_offer(const std::shared_ptr<serviceinfo>& _info) {

    if (_info->get_endpoint(false) || _info->get_endpoint(true)) {
        std::vector<std::shared_ptr<message_impl>> its_messages;
        auto its_current_message = std::make_shared<message_impl>();
        its_messages.push_back(its_current_message);

        insert_offer_service(its_messages, _info);

        // Serialize and send
        return send(its_messages);
    }
    return false;
}

bool service_discovery_impl::send_collected_stop_offers(const std::vector<std::shared_ptr<serviceinfo>>& _infos) {
    std::vector<std::shared_ptr<message_impl>> its_messages;
    auto its_current_message = std::make_shared<message_impl>();
    its_messages.push_back(its_current_message);

    if (stop_offer_watchdog_time_ != std::chrono::milliseconds::zero()) {
        suspend_stop_offer_watchdog_.expires_after(stop_offer_watchdog_time_);
        suspend_stop_offer_watchdog_.async_wait(
                std::bind(&service_discovery_impl::check_stopped_services_on_suspend, this, std::placeholders::_1));
    }
    // pack multiple stop offers together
    {
        std::scoped_lock lock{suspend_stop_offer_mutex_};
        for (auto its_info : _infos) {
            if (its_info->get_endpoint(false) || its_info->get_endpoint(true)) {
                insert_offer_service(its_messages, its_info);
                if (stop_offer_watchdog_time_ != std::chrono::milliseconds::zero()) {
                    suspend_stop_offer_services_[{its_info->get_service(), its_info->get_instance()}].insert(its_info->get_major());
                }
            }
        }
    }
    // Serialize and send
    return send(its_messages);
}

void service_discovery_impl::start_main_phase_timer() {
    std::scoped_lock its_lock(main_phase_timer_mutex_);
    main_phase_timer_.expires_after(cyclic_offer_delay_);
    main_phase_timer_.async_wait(std::bind(&service_discovery_impl::on_main_phase_timer_expired, this, std::placeholders::_1));
}

void service_discovery_impl::stop_main_phase_timer() {
    std::scoped_lock its_lock(main_phase_timer_mutex_);
    main_phase_timer_.cancel();
}

void service_discovery_impl::on_main_phase_timer_expired(const boost::system::error_code& _error) {
    if (_error) {
        return;
    }

    // send offers
    {
        std::scoped_lock its_lock(offer_mutex_);
        std::vector<std::shared_ptr<message_impl>> its_messages = {std::make_shared<message_impl>()};
        versioned_services_t its_offers = host_->get_offered_services();
        insert_offer_entries(its_messages, its_offers, false);
        send(its_messages);
    }

    // sanity multicast check
    // if we've been many, many, many SD cycles without "hearing from anyone", something might be up
    auto now = std::chrono::steady_clock::now();
    auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_multicast_processed_);
    if (diff > cyclic_offer_delay_ * 10) {
        VSOMEIP_ERROR << "Didn't receive a multicast SD message for " << diff.count() << "ms.";

        // because we can, log sessions; it is a good summary of the known state of the network
        for (auto [sender, state] : sessions_received_) {
            VSOMEIP_INFO << "Sessions of " << sender.to_string() << ": 0x" << hex4(std::get<0>(state)) << " (multicast), 0x"
                         << hex4(std::get<1>(state)) << " (unicast)";
        }

        // rejoin multicast group
        if (endpoint_ && !reliable_) {
            if (auto its_server_endpoint = std::dynamic_pointer_cast<udp_server_endpoint_impl>(endpoint_); its_server_endpoint) {
                its_server_endpoint->leave(sd_multicast_);
                its_server_endpoint->join(sd_multicast_);
            }
        }
    }

    start_main_phase_timer();
}

void service_discovery_impl::send_uni_or_multicast_offerservice(const std::shared_ptr<const serviceinfo>& _info, bool _unicast_flag) {
    if (_unicast_flag) { // SID_SD_826
        if (last_offer_shorter_half_offer_delay_ago()) { // SIP_SD_89
            send_unicast_offer_service(_info);
        } else { // SIP_SD_90
            send_multicast_offer_service(_info);
        }
    } else {
        // SIP_SD_91
        // Find messages received with Unicast Flag set to 0 (multicast), shall be ignored
    }
}

bool service_discovery_impl::is_in_initial_wait_phase(const std::shared_ptr<const serviceinfo>& _info) {
    // Offers stay in collected_offers_ until the offer debounce timer moves them into the repetition phase
    std::scoped_lock its_lock(collected_offers_mutex_);
    if (auto const it = collected_offers_.find({_info->get_service(), _info->get_instance(), _info->get_major()});
        it != collected_offers_.end()) {
        return it->second == _info;
    }
    return false;
}

bool service_discovery_impl::last_offer_shorter_half_offer_delay_ago() {
    // Get remaining time to next offer since last offer
    std::chrono::milliseconds remaining(0);
    {
        std::scoped_lock its_lock(main_phase_timer_mutex_);
        remaining = std::chrono::duration_cast<std::chrono::milliseconds>(main_phase_timer_.expiry() - std::chrono::steady_clock::now());
    }
    if (std::chrono::milliseconds(0) > remaining) {
        remaining = cyclic_offer_delay_;
    }
    const std::chrono::milliseconds half_cyclic_offer_delay = cyclic_offer_delay_ / 2;

    return remaining > half_cyclic_offer_delay;
}

bool service_discovery_impl::check_source_address(const boost::asio::ip::address& its_source_address) const {

    bool is_valid = true;
    // Check if source address is same as nodes unicast address
    if (unicast_ == its_source_address) {
        VSOMEIP_ERROR << "Source address of message is same as DUT's unicast address! : " << its_source_address.to_string();
        is_valid = false;
    }
    return is_valid;
}

void service_discovery_impl::update_remote_subscription(const std::shared_ptr<remote_subscription>& _subscription) {

    std::scoped_lock its_lock(subscribed_mutex_);

    // check if parent subscription exists, if so use it to check for pending clients, otherwise use the subscription itself to check
    // for pending clients
    auto subscription_ = _subscription->get_parent_or_self();
    if (!subscription_->is_pending() || 0 == subscription_->get_answers()) {
        auto found_ack = pending_remote_subscriptions_.find(_subscription);
        if (found_ack != pending_remote_subscriptions_.end()) {
            std::shared_ptr<remote_subscription_ack> its_ack = found_ack->second;
            send_subscription_ack(its_ack); // might invalidate `found_ack`
        }
    }
}

void service_discovery_impl::update_subscription_expiration_timer(const std::vector<std::shared_ptr<message_impl>>& _messages) {
    std::scoped_lock its_lock(subscription_expiration_timer_mutex_);
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    stop_subscription_expiration_timer_unlocked();
    for (const auto& m : _messages) {
        for (const auto& e : m->get_entries()) {
            if (e && e->get_type() == entry_type_e::SUBSCRIBE_EVENTGROUP_ACK && e->get_ttl()) {
                const std::chrono::steady_clock::time_point its_expiration = now
                        + std::chrono::seconds(e->get_ttl()
                                               * get_ttl_factor(e->get_service(), e->get_instance(), ttl_factor_subscriptions_));
                if (its_expiration < next_subscription_expiration_) {
                    next_subscription_expiration_ = its_expiration;
                }
            }
        }
    }
    start_subscription_expiration_timer_unlocked();
}

bool service_discovery_impl::check_stop_subscribe_subscribe(message_impl::entries_t::const_iterator _iter,
                                                            message_impl::entries_t::const_iterator _end,
                                                            const message_impl::options_t& _options) const {

    return (*_iter)->get_ttl() == 0 && (*_iter)->get_type() == entry_type_e::STOP_SUBSCRIBE_EVENTGROUP
            && has_opposite(_iter, _end, _options);
}

bool service_discovery_impl::has_opposite(message_impl::entries_t::const_iterator _iter, message_impl::entries_t::const_iterator _end,
                                          const message_impl::options_t& _options) const {
    const auto its_entry = std::dynamic_pointer_cast<eventgroupentry_impl>(*_iter);
    auto its_other = std::next(_iter);
    for (; its_other != _end; its_other++) {
        if ((*its_other)->get_type() == entry_type_e::SUBSCRIBE_EVENTGROUP) {
            const auto its_other_entry = std::dynamic_pointer_cast<eventgroupentry_impl>(*its_other);
            if ((its_entry->get_ttl() == 0 && its_other_entry->get_ttl() > 0)
                || (its_entry->get_ttl() > 0 && its_other_entry->get_ttl() == 0)) {
                if (its_entry->matches(*(its_other_entry.get()), _options)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool service_discovery_impl::has_same(message_impl::entries_t::const_iterator _iter, message_impl::entries_t::const_iterator _end,
                                      const message_impl::options_t& _options) const {
    const auto its_entry = std::dynamic_pointer_cast<eventgroupentry_impl>(*_iter);
    auto its_other = std::next(_iter);
    for (; its_other != _end; its_other++) {
        if (its_entry->get_type() == (*its_other)->get_type()) {
            const auto its_other_entry = std::dynamic_pointer_cast<eventgroupentry_impl>(*its_other);
            if (its_entry->get_ttl() == its_other_entry->get_ttl() && its_entry->matches(*(its_other_entry.get()), _options)) {
                return true;
            }
        }
    }
    return false;
}

bool service_discovery_impl::is_subscribed(const std::shared_ptr<eventgroupentry_impl>& _entry,
                                           const message_impl::options_t& _options) const {
    const auto its_service = _entry->get_service();
    const auto its_instance = _entry->get_instance();
    auto its_info = host_->find_eventgroup(its_service, its_instance, _entry->get_major_version(), _entry->get_eventgroup());
    if (its_info) {
        std::shared_ptr<endpoint_definition> its_reliable, its_unreliable;
        for (const auto& o : _options) {
            if (o->get_type() == option_type_e::IP4_ENDPOINT) {
                const auto its_endpoint_option = std::dynamic_pointer_cast<ipv4_option_impl>(o);
                if (its_endpoint_option) {
                    if (its_endpoint_option->get_layer_four_protocol() == layer_four_protocol_e::TCP) {
                        its_reliable = endpoint_definition::get(boost::asio::ip::address_v4(its_endpoint_option->get_address()),
                                                                its_endpoint_option->get_port(), true, its_service, its_instance);
                    } else if (its_endpoint_option->get_layer_four_protocol() == layer_four_protocol_e::UDP) {
                        its_unreliable = endpoint_definition::get(boost::asio::ip::address_v4(its_endpoint_option->get_address()),
                                                                  its_endpoint_option->get_port(), false, its_service, its_instance);
                    }
                }
            } else if (o->get_type() == option_type_e::IP6_ENDPOINT) {
                const auto its_endpoint_option = std::dynamic_pointer_cast<ipv6_option_impl>(o);
                if (its_endpoint_option->get_layer_four_protocol() == layer_four_protocol_e::TCP) {
                    its_reliable = endpoint_definition::get(boost::asio::ip::address_v6(its_endpoint_option->get_address()),
                                                            its_endpoint_option->get_port(), true, its_service, its_instance);
                } else if (its_endpoint_option->get_layer_four_protocol() == layer_four_protocol_e::UDP) {
                    its_unreliable = endpoint_definition::get(boost::asio::ip::address_v6(its_endpoint_option->get_address()),
                                                              its_endpoint_option->get_port(), false, its_service, its_instance);
                }
            }
        }
        if (its_reliable || its_unreliable) {
            for (const auto& its_subscription : its_info->get_remote_subscriptions()) {
                if ((!its_reliable || its_subscription->get_reliable() == its_reliable)
                    && (!its_unreliable || its_subscription->get_unreliable() == its_unreliable)) {
                    return true;
                }
            }
        }
    }
    return false;
}

configuration::ttl_factor_t service_discovery_impl::get_ttl_factor(service_t _service, instance_t _instance,
                                                                   const configuration::ttl_map_t& _ttl_map) const {
    configuration::ttl_factor_t its_ttl_factor(1);
    if (auto found_ttl_factor = _ttl_map.find({_service, _instance}); found_ttl_factor != _ttl_map.end()) {
        its_ttl_factor = found_ttl_factor->second;
    }
    return its_ttl_factor;
}

reliability_type_e service_discovery_impl::get_remote_offer_type(service_t _service, instance_t _instance) const {
    std::scoped_lock its_lock(remote_offer_types_mutex_);
    auto found_si = remote_offer_types_.find(std::make_pair(_service, _instance));
    if (found_si != remote_offer_types_.end()) {
        return found_si->second;
    }
    return reliability_type_e::RT_UNKNOWN;
}

bool service_discovery_impl::update_remote_offer_type(service_t _service, instance_t _instance, reliability_type_e _offer_type,
                                                      const boost::asio::ip::address& _reliable_address, uint16_t _reliable_port,
                                                      const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port,
                                                      bool _received_via_multicast, bool _endpoints_changed) {
    bool ret(false);
    std::scoped_lock its_lock(remote_offer_types_mutex_);
    const remote_offer_info_t its_service_instance(_service, _instance, _received_via_multicast);
    auto found_si = remote_offer_types_.find(its_service_instance.service_info);
    if (found_si != remote_offer_types_.end()) {
        if (found_si->second != _offer_type) {
            found_si->second = _offer_type;
            ret = true;
        }
    } else {
        remote_offer_types_[its_service_instance.service_info] = _offer_type;
    }

    // If any endpoint changed in the most recent offer,
    // delete the endpoints which are no longer used
    if (_endpoints_changed) {
        ret = true;
        std::vector<std::pair<boost::asio::ip::address, std::pair<bool, uint16_t>>> its_current_endpoints;
        switch (_offer_type) {
        case reliability_type_e::RT_UNRELIABLE:
            its_current_endpoints.emplace_back(_unreliable_address, std::make_pair(false, _unreliable_port));
            break;
        case reliability_type_e::RT_RELIABLE:
            its_current_endpoints.emplace_back(_reliable_address, std::make_pair(true, _reliable_port));
            break;
        case reliability_type_e::RT_BOTH:
            its_current_endpoints.emplace_back(_unreliable_address, std::make_pair(false, _unreliable_port));
            its_current_endpoints.emplace_back(_reliable_address, std::make_pair(true, _reliable_port));
            break;
        default:
            break;
        }

        std::set<boost::asio::ip::address> its_current_addresses;
        for (const auto& its_endpoint : its_current_endpoints) {
            its_current_addresses.insert(its_endpoint.first);
        }

        for (const auto& its_address : its_current_addresses) {
            for (auto it_port = remote_offers_by_ip_.lower_bound({its_address, false, 0});
                 it_port != remote_offers_by_ip_.end() && std::get<0>(it_port->first) == its_address;) {
                const auto& [its_offer_address, its_reliable, its_port] = it_port->first;
                bool is_current_endpoint(false);
                for (const auto& its_endpoint : its_current_endpoints) {
                    if (its_endpoint.first == its_address && its_endpoint.second == std::make_pair(its_reliable, its_port)) {
                        is_current_endpoint = true;
                        break;
                    }
                }
                if (!is_current_endpoint) {
                    it_port->second.erase(its_service_instance);
                }
                if (it_port->second.empty()) {
                    it_port = remote_offers_by_ip_.erase(it_port);
                } else {
                    ++it_port;
                }
            }
        }
    }

    switch (_offer_type) {
    case reliability_type_e::RT_UNRELIABLE:
        remote_offers_by_ip_[{_unreliable_address, false, _unreliable_port}].insert(its_service_instance);
        break;
    case reliability_type_e::RT_RELIABLE:
        remote_offers_by_ip_[{_reliable_address, true, _reliable_port}].insert(its_service_instance);
        break;
    case reliability_type_e::RT_BOTH:
        remote_offers_by_ip_[{_unreliable_address, false, _unreliable_port}].insert(its_service_instance);
        remote_offers_by_ip_[{_reliable_address, true, _reliable_port}].insert(its_service_instance);
        break;
    case reliability_type_e::RT_UNKNOWN:
    default:
        VSOMEIP_ERROR_P << "Unknown offer type [" << hex4(_service) << "." << hex4(_instance) << "]" << static_cast<int>(_offer_type);
        break;
    }
    return ret;
}

void service_discovery_impl::remove_remote_offer_type(service_t _service, instance_t _instance,
                                                      const boost::asio::ip::address& _reliable_address, uint16_t _reliable_port,
                                                      const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port) {
    std::scoped_lock its_lock(remote_offer_types_mutex_);
    const remote_offer_info_t its_service_instance(_service, _instance);

    remote_offer_types_.erase(its_service_instance.service_info);

    auto delete_from_remote_offers_by_ip = [&](const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) {
        if (auto found_port = remote_offers_by_ip_.find({_address, _reliable, _port}); found_port != remote_offers_by_ip_.end()) {
            if (found_port->second.erase(its_service_instance) && found_port->second.empty()) {
                remote_offers_by_ip_.erase(found_port);
            }
        }
    };
    if (_reliable_port != ILLEGAL_PORT) {
        delete_from_remote_offers_by_ip(_reliable_address, _reliable_port, true);
    }
    if (_unreliable_port != ILLEGAL_PORT) {
        delete_from_remote_offers_by_ip(_unreliable_address, _unreliable_port, false);
    }
}

void service_discovery_impl::remove_remote_offer_type_by_ip(const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) {
    std::scoped_lock its_lock(remote_offer_types_mutex_);
    if (_port == ANY_PORT) {
        auto it_port = remote_offers_by_ip_.lower_bound({_address, false, 0});
        while (it_port != remote_offers_by_ip_.end() && std::get<0>(it_port->first) == _address) {
            for (const auto& si : it_port->second) {
                remote_offer_types_.erase(si.service_info);
            }
            it_port = remote_offers_by_ip_.erase(it_port);
        }
    } else if (const auto found_port = remote_offers_by_ip_.find({_address, _reliable, _port}); found_port != remote_offers_by_ip_.end()) {
        for (const auto& si : found_port->second) {
            remote_offer_types_.erase(si.service_info);
        }
        remote_offers_by_ip_.erase(found_port);
    }
}

bool service_discovery_impl::set_offer_multicast_state(service_t _service, instance_t _instance, reliability_type_e _offer_type,
                                                       const boost::asio::ip::address& _reliable_address, port_t _reliable_port,
                                                       const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port,
                                                       bool _received_via_multicast) {
    std::scoped_lock its_lock(remote_offer_types_mutex_);
    bool was_unicast = false;

    auto check_offer_info = [this, &was_unicast, _received_via_multicast](const boost::asio::ip::address& address, bool reliable,
                                                                          port_t port, service_t service_id, instance_t instance_id) {
        if (auto found_port = remote_offers_by_ip_.find({address, reliable, port}); found_port != remote_offers_by_ip_.end()) {
            auto found_offer_info = found_port->second.find({service_id, instance_id});
            if (found_offer_info != found_port->second.end()) {
                if (!found_offer_info->offer_received_via_multicast) {
                    was_unicast = true;
                    found_offer_info->offer_received_via_multicast = _received_via_multicast;
                }
            }
        }
    };

    switch (_offer_type) {
    case reliability_type_e::RT_UNRELIABLE:
        check_offer_info(_unreliable_address, false, _unreliable_port, _service, _instance);
        break;
    case reliability_type_e::RT_RELIABLE:
        check_offer_info(_reliable_address, true, _reliable_port, _service, _instance);
        break;
    case reliability_type_e::RT_BOTH:
        check_offer_info(_unreliable_address, false, _unreliable_port, _service, _instance);
        check_offer_info(_reliable_address, true, _reliable_port, _service, _instance);
        break;
    case reliability_type_e::RT_UNKNOWN:
    default:
        VSOMEIP_WARNING_P << "Unknown offer type [" << hex4(_service) << "." << hex4(_instance) << "]" << static_cast<int>(_offer_type);
        break;
    }

    return was_unicast;
}

std::shared_ptr<subscription> service_discovery_impl::create_subscription(major_version_t _major, ttl_t _ttl,
                                                                          const std::shared_ptr<boardnet_endpoint>& _reliable,
                                                                          const std::shared_ptr<boardnet_endpoint>& _unreliable,
                                                                          const std::shared_ptr<eventgroupinfo>& _info) const {
    auto its_subscription = std::make_shared<subscription>(_major, _info->is_selective(), _ttl, _reliable, _unreliable);

    if (_reliable) {
        its_subscription->set_tcp_connection_established(_reliable->is_established());
    }
    if (_unreliable) {
        its_subscription->set_udp_connection_established(_unreliable->is_established());
    }

    its_subscription->set_eventgroupinfo(_info);

    return its_subscription;
}

void service_discovery_impl::send_subscription_ack(const std::shared_ptr<remote_subscription_ack>& _acknowledgement) {
    // caller must be holding `subscribed_mutex_`

    if (_acknowledgement->is_pending() || _acknowledgement->is_done()) {
        return;
    }

    _acknowledgement->done();

    uint32_t its_max_answers(1); // Must be 1 as "_acknowledgement" not
                                 // necessarily contains subscriptions

    auto its_subscriptions = _acknowledgement->get_subscriptions();
    // Find highest number of necessary answers
    for (const auto& its_subscription : its_subscriptions) {
        its_max_answers = std::max(its_max_answers, its_subscription->get_answers());
    }

    // send messages
    for (uint32_t i = 0; i < its_max_answers; i++) {
        for (const auto& its_subscription : its_subscriptions) {
            if (i < its_subscription->get_answers()) {
                if (its_subscription->get_ttl() > 0) {
                    auto its_info = its_subscription->get_eventgroupinfo();
                    if (its_info) {
                        std::set<client_t> its_acked;
                        std::set<client_t> its_nacked;
                        // check if parent subscription exists, if so use it to create ack entries for clients of parent subscription,
                        // otherwise use the subscription itself
                        auto subscription_ = its_subscription->get_parent_or_self();
                        for (const auto& its_client : subscription_->get_clients()) {
                            if (subscription_->get_client_state(its_client) == remote_subscription_state_e::SUBSCRIPTION_ACKED) {
                                its_acked.insert(its_client);
                            } else {
                                its_nacked.insert(its_client);
                            }
                        }

                        if (0 < its_acked.size()) {
                            insert_subscription_ack(_acknowledgement, its_info, its_subscription->get_ttl(),
                                                    its_subscription->get_subscriber(), its_acked);
                        }

                        if (0 < its_nacked.size()) {
                            insert_subscription_ack(_acknowledgement, its_info, 0, its_subscription->get_subscriber(), its_nacked);
                        }
                    }
                }
            }
        }

        auto its_messages = _acknowledgement->get_messages();
        serialize_and_send(its_messages, _acknowledgement->get_target_address());
        update_subscription_expiration_timer(its_messages);
    }

    for (const auto& its_subscription : its_subscriptions) {
        // initial events

        // Assumption: We do _NOT_ need to check whether this is a child
        // subscription, as this only applies to selective events, which
        // are owned by exclusive event groups.
        if (its_subscription->get_ttl() > 0 && its_subscription->is_initial()) {
            its_subscription->set_initial(false);
            auto its_info = its_subscription->get_eventgroupinfo();
            if (its_info) {
                its_info->send_initial_events(its_subscription->get_reliable(), its_subscription->get_unreliable());
            }
        }

        // and cleanup pending remote subscriptions
        pending_remote_subscriptions_.erase(its_subscription);
    }
}

void service_discovery_impl::add_entry_data(std::vector<std::shared_ptr<message_impl>>& _messages, const entry_data_t& _data) {
    auto its_current_message = _messages.back();
    const auto is_fitting = its_current_message->add_entry_data(_data.entry_, _data.options_, _data.other_);
    if (!is_fitting) {
        its_current_message = std::make_shared<message_impl>();
        (void)its_current_message->add_entry_data(_data.entry_, _data.options_, _data.other_);
        _messages.push_back(its_current_message);
    }
}

void service_discovery_impl::add_entry_data_to_remote_subscription_ack_msg(const std::shared_ptr<remote_subscription_ack>& _acknowledgement,
                                                                           const entry_data_t& _data) {
    auto its_current_message = _acknowledgement->get_current_message();
    const auto is_fitting = its_current_message->add_entry_data(_data.entry_, _data.options_, _data.other_);
    if (!is_fitting) {
        its_current_message = _acknowledgement->add_message();
        (void)its_current_message->add_entry_data(_data.entry_, _data.options_, _data.other_);
    }
}

void service_discovery_impl::register_sd_acceptance_handler(const sd_acceptance_handler_t& _handler) {
    std::scoped_lock its_lock(handlers_mutex_);
    sd_acceptance_handler_ = _handler;
}

void service_discovery_impl::register_reboot_notification_handler(const reboot_notification_handler_t& _handler) {
    std::scoped_lock its_lock(handlers_mutex_);
    reboot_notification_handler_ = _handler;
}

void service_discovery_impl::set_sd_acceptance_rule(const boost::asio::ip::address& _address, const std::string& _path, bool _reliable,
                                                    bool _enable) {
    const auto its_optional_default = get_default_sd_acceptance_optional_ports();
    const auto its_secure_default = get_default_sd_acceptance_secure_ports();
    const char* its_protocol = _reliable ? "tcp" : "udp";

    std::scoped_lock its_lock(mutex_);

    auto found_address = sd_acceptance_rules_.find(_address);
    if (found_address == sd_acceptance_rules_.end()) {
        if (!_enable) {
            return;
        }
        found_address = sd_acceptance_rules_.try_emplace(_address).first;
    }

    auto& its_rule = found_address->second;
    its_rule.paths_.insert(_path);

    auto& its_transport = its_rule.ports(_reliable);
    if (!its_transport) {
        if (_enable) {
            its_transport = sd_acceptance_ports_t{its_optional_default, its_secure_default};
            sd_acceptance_rules_active_.insert(_address);
            VSOMEIP_INFO_P << _address << "[" << _path << "]:" << its_protocol << ": using default ranges " << its_optional_default << " "
                           << its_secure_default;
        }
        return;
    }

    auto& [its_optional, its_secure] = *its_transport;
    if (_enable) {
        // Only add the default ranges if no others are configured
        if (its_optional.empty() && its_secure.empty()) {
            its_optional += its_optional_default;
            its_secure += its_secure_default;
            sd_acceptance_rules_active_.insert(_address);
            VSOMEIP_INFO_P << _address << "[" << _path << "]:" << its_protocol << ": using default ranges " << its_optional << " "
                           << its_secure;
        } else {
            VSOMEIP_INFO_P << _address << "[" << _path << "]:" << its_protocol << ": using configured ranges " << its_optional << " "
                           << its_secure;
        }
    } else {
        its_optional -= its_optional_default;
        its_secure -= its_secure_default;
        if (its_optional.empty() && its_secure.empty()) {
            its_transport.reset();
            if (its_rule.empty()) { // no more rules for the address
                sd_acceptance_rules_.erase(found_address);
                sd_acceptance_rules_active_.erase(_address);
            }
        }
    }
}

void service_discovery_impl::set_sd_acceptance_rules_active(const boost::asio::ip::address& _address, bool _enable) {
    std::scoped_lock its_lock(mutex_);
    if (_enable) {
        sd_acceptance_rules_active_.insert(_address);
    } else {
        sd_acceptance_rules_active_.erase(_address);
    }
}

configuration::sd_acceptance_rules_t service_discovery_impl::get_sd_acceptance_rules() const {
    std::scoped_lock its_lock(mutex_);
    return sd_acceptance_rules_;
}

bool service_discovery_impl::is_protected_device_unlocked(const boost::asio::ip::address& _address) const {
    return sd_acceptance_rules_active_.find(_address) != sd_acceptance_rules_active_.end();
}

// Port is either semi-secure (optional) or secure
bool service_discovery_impl::is_protected_port_unlocked(const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) const {

    bool is_required(is_protected_device_unlocked(_address));

    if (!is_required) {
        return false;
    }

    const auto found_address = sd_acceptance_rules_.find(_address);
    if (found_address != sd_acceptance_rules_.end()) {
        if (const auto& its_transport = found_address->second.ports(_reliable)) {
            const auto its_range = boost::icl::interval<uint16_t>::closed(_port, _port);

            bool is_optional = (its_transport->optional_.find(its_range) != its_transport->optional_.end());

            bool is_secure = (its_transport->secure_.find(its_range) != its_transport->secure_.end());

            is_required = is_optional || is_secure;
        }
    }

    return is_required;
}

bool service_discovery_impl::is_secure_port_unlocked(const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) const {

    bool is_secure(false);

    const auto found_address = sd_acceptance_rules_.find(_address);
    if (found_address != sd_acceptance_rules_.end()) {
        if (const auto& its_transport = found_address->second.ports(_reliable)) {
            const auto its_range = boost::icl::interval<uint16_t>::closed(_port, _port);
            return (its_transport->secure_.find(its_range) != its_transport->secure_.end());
        }
    }

    return is_secure;
}

reliability_type_e service_discovery_impl::get_eventgroup_reliability(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                                      const std::shared_ptr<subscription>& _subscription) {
    reliability_type_e its_reliability = reliability_type_e::RT_UNKNOWN;
    auto its_info = _subscription->get_eventgroupinfo().lock();
    if (its_info) {
        its_reliability = its_info->get_reliability();
        if (its_reliability == reliability_type_e::RT_UNKNOWN && its_info->is_reliability_auto_mode()) {
            // fallback: determine how service is offered
            // and update reliability type of eventgroup
            its_reliability = get_remote_offer_type(_service, _instance);
            VSOMEIP_WARNING_P << "Couldn't determine eventgroup reliability type for [" << hex4(_service) << "." << hex4(_instance) << "."
                              << hex4(_eventgroup) << "] using reliability type:  " << hex4(static_cast<uint16_t>(its_reliability));
            its_info->set_reliability(its_reliability);
        }
    } else {
        VSOMEIP_WARNING_P << "Couldn't lock eventgroupinfo [" << hex4(_service) << "." << hex4(_instance) << "." << hex4(_eventgroup)
                          << "]";
        auto its_eg_info = host_->find_eventgroup(_service, _instance, _subscription->get_major(), _eventgroup);
        if (its_eg_info) {
            _subscription->set_eventgroupinfo(its_eg_info);
            its_reliability = its_eg_info->get_reliability();
        }
    }

    if (its_reliability == reliability_type_e::RT_UNKNOWN) {
        VSOMEIP_WARNING_P << "Eventgroup reliability type is unknown [" << hex4(_service) << "." << hex4(_instance) << "."
                          << hex4(_eventgroup) << "]";
    }
    return its_reliability;
}

void service_discovery_impl::deserialize_data(const byte_t* _data, const length_t& _size, std::shared_ptr<message_impl>& _message) {
    std::scoped_lock its_lock(deserialize_mutex_);
    deserializer_->set_data(_data, _size);
    _message = deserializer_->deserialize_sd_message();
    deserializer_->reset();
}

void service_discovery_impl::check_stopped_services_on_suspend(const boost::system::error_code& error) {
    if (error && error.value() != boost::asio::error::operation_aborted) {
        VSOMEIP_ERROR_P << "Suspend stop offer watchdog error " << error.message();
    } else {
        std::scoped_lock lock{suspend_stop_offer_mutex_};
        for (const auto& [its_si, majors] : suspend_stop_offer_services_) {
            for (const auto& major : majors) {
                VSOMEIP_ERROR_P << "Stop offer not sent for [" << its_si << "." << hex4(+major) << "]";
            }
        }
        suspend_stop_offer_services_.clear();
    }
}

void service_discovery_impl::check_offer_services(const boost::system::error_code& error, uint32_t _offers_received_when_armed,
                                                  std::chrono::milliseconds _window) {
    if (error && error.value() != boost::asio::error::operation_aborted) {
        VSOMEIP_ERROR_P << "Suspend offer watchdog error " << error.message();
    } else if (!error) { // and there are offers being made
        // suspend() cancels the watchdog, but cannot recall a handler that already expired.
        if (is_suspended_) {
            return;
        }

        std::scoped_lock its_lock(subscribed_mutex_);
        if (_offers_received_when_armed != offers_received_) {
            return;
        }

        // Only offers SD announces can come back: services missing an endpoint, internal or stopped ones are never offered.
        std::size_t its_due_offers{0};
        for (const auto& [its_service_instance, its_info] : host_->get_offered_services()) {
            if (its_info->get_ttl() > 0 && its_info->is_ready_to_offer()) {
                its_due_offers++;
            }
        }
        if (its_due_offers == 0 && offer_entries_sent_after_last_resume_ == offer_entries_sent_) {
            VSOMEIP_WARNING_P << "No offer was sent or received within " << _window.count() << "ms after resume, but none is due anymore";
            return;
        }
        log_offer_watchdog_state(_window);
        VSOMEIP_TERMINATE("No offer was received after resume");
    }
}

void service_discovery_impl::log_offer_watchdog_state(std::chrono::milliseconds _window) const {
    bool its_joined{false};
    uint64_t its_own_multicast{0};
    const auto its_endpoint = std::dynamic_pointer_cast<udp_server_endpoint_impl>(endpoint_);
    if (its_endpoint) {
        its_joined = its_endpoint->is_joined(sd_multicast_);
        its_own_multicast = its_endpoint->get_own_multicast_received();
    }

    std::string its_age = std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                                               - last_multicast_processed_)
                                                 .count())
            + "ms ago";

    VSOMEIP_ERROR_P << "Offer watchdog expired after " << _window.count() << "ms: offers_received=" << offers_received_.load() << " ("
                    << offers_received_after_last_resume_.load() << " when armed), offer entries sent=" << offer_entries_sent_.load()
                    << " (" << offer_entries_sent_after_last_resume_.load() << " when armed), own multicast received=" << its_own_multicast
                    << ", joined " << sd_multicast_ << "=" << std::boolalpha << its_joined << ", last multicast processed " << its_age;

    if (its_endpoint) {
        its_endpoint->log_multicast_backlog();
    }
}

} // namespace sd
} // namespace vsomeip_v3

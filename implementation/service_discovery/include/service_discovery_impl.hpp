// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include <boost/asio/ip/address.hpp>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_set>
#include <forward_list>
#include <atomic>
#include <tuple>
#include <variant>
#include <random>

#include <boost/asio/steady_timer.hpp>

#include "../../configuration/include/configuration.hpp"
#include "../../endpoints/include/abstract_timer.hpp"
#include "../../endpoints/include/endpoint_definition.hpp"
#include "../../routing/include/types.hpp"
#include "../../routing/include/remote_subscription.hpp"
#include "../../utility/include/service_instance_map.hpp"

#include "enumeration_types.hpp"
#include "observer.hpp"
#include "service_discovery.hpp"
#include "ip_option_impl.hpp"
#include "ipv4_option_impl.hpp"
#include "ipv6_option_impl.hpp"
#include "deserializer.hpp"
#include "message_impl.hpp"

namespace vsomeip_v3 {

class boardnet_endpoint;
class serializer;

namespace trace {
class connector_impl;
}
namespace sd {

class entry_impl;
class eventgroupentry_impl;
class option_impl;
class remote_subscription_ack;
class request;
class serviceentry_impl;
class service_discovery_host;
class subscription;

typedef versioned_service_instance_map<std::shared_ptr<request>> requests_t;

// Repetition phase: the offers (serviceinfo) and finds (request) of one debounce tick repeat on one timer.
// The key carries the entry kind, as a remote service still being searched for may be offered locally meanwhile.
using repetition_entry_t = std::variant<std::shared_ptr<serviceinfo>, std::shared_ptr<request>>;
using repetition_key_t = std::pair<entry_type_e, versioned_service_instance_t>;
using repetition_batch_t = std::map<repetition_key_t, repetition_entry_t>;

struct entry_data_t {
    std::shared_ptr<entry_impl> entry_;
    std::vector<std::shared_ptr<option_impl>> options_;
    std::shared_ptr<entry_impl> other_;
};

class service_discovery_impl : public service_discovery, public std::enable_shared_from_this<service_discovery_impl> {
public:
    service_discovery_impl(service_discovery_host* _host, const std::shared_ptr<configuration>& _configuration,
                           std::shared_ptr<trace::connector_impl> _trace_connector);
    virtual ~service_discovery_impl();

    void init();
    void start(const versioned_services_t& _offers, bool _start_offer_watchdog);
    void stop();
    void suspend();
    void suspend_endpoint();

    void request_service(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor, ttl_t _ttl);
    void release_service(service_t _service, instance_t _instance, major_version_t _major);

    void subscribe(service_t _service, instance_t _instance, eventgroup_t _eventgroup, major_version_t _major, ttl_t _ttl, client_t _client,
                   const std::shared_ptr<eventgroupinfo>& _info);
    void unsubscribe(service_t _service, instance_t _instance, major_version_t _major, eventgroup_t _eventgroup, client_t _client);
    void unsubscribe_all(service_t _service, instance_t _instance, major_version_t _major);
    bool unsubscribe_all_if_expired(service_t _service, instance_t _instance, major_version_t _major,
                                    const std::shared_ptr<boardnet_endpoint>& _expired_reliable,
                                    const std::shared_ptr<boardnet_endpoint>& _expired_unreliable);
    void unsubscribe_all_on_suspend();
    void reset_request_sent_counter(service_t _service, instance_t _instance, major_version_t _major);

    void on_message(const byte_t* _data, length_t _length, const boost::asio::ip::address& _sender, bool _is_multicast);

    void sent_messages(const byte_t* _data, length_t _size, const boost::asio::ip::address& _remote_address = boost::asio::ip::address());

    void on_endpoint_connected(service_t _service, instance_t _instance, major_version_t _major,
                               const std::shared_ptr<boardnet_endpoint>& _endpoint);

    void offer_service(const std::shared_ptr<serviceinfo>& _info) override;
    void stop_offer_service(const std::shared_ptr<serviceinfo>& _info) override;
    bool send_collected_stop_offers(const std::vector<std::shared_ptr<serviceinfo>>& _infos) override;

    void update_remote_subscription(const std::shared_ptr<remote_subscription>& _subscription) override;

    void register_sd_acceptance_handler(const sd_acceptance_handler_t& _handler) override;
    void register_reboot_notification_handler(const reboot_notification_handler_t& _handler) override;

    void remove_remote_offer_type_by_ip(const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) override;

    void set_sd_acceptance_rule(const boost::asio::ip::address& _address, const std::string& _path, bool _reliable, bool _enable) override;
    void set_sd_acceptance_rules_active(const boost::asio::ip::address& _address, bool _enable) override;
    configuration::sd_acceptance_rules_t get_sd_acceptance_rules() const override;

private:
    bool is_protected_device_unlocked(const boost::asio::ip::address& _address) const;
    bool is_protected_port_unlocked(const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) const;
    bool is_secure_port_unlocked(const boost::asio::ip::address& _address, uint16_t _port, bool _reliable) const;

    std::pair<session_t, bool> get_session(const boost::asio::ip::address& _address);
    void increment_session(const boost::asio::ip::address& _address);

    bool is_reboot(const boost::asio::ip::address& _sender, bool _is_multicast, bool _reboot_flag, session_t _session);

    bool check_session_id_sequence(const boost::asio::ip::address& _sender, const bool _is_multicast, const session_t& _session,
                                   session_t& _missing_session);

    void insert_find_entry(std::vector<std::shared_ptr<message_impl>>& _messages, const versioned_service_instance_t& _si,
                           const std::shared_ptr<request>& _request);
    void insert_offer_entries(std::vector<std::shared_ptr<message_impl>>& _messages, const versioned_services_t& _services);
    void insert_offer_service(std::vector<std::shared_ptr<message_impl>>& _messages, const std::shared_ptr<const serviceinfo>& _info);
    void insert_repetition_entries(std::vector<std::shared_ptr<message_impl>>& _messages, const repetition_batch_t& _batch);

    entry_data_t create_eventgroup_entry(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                         const std::shared_ptr<subscription>& _subscription, reliability_type_e _offer_type);

    bool has_unreceived_field_value(const std::shared_ptr<subscription>& _subscription) const;

    void insert_subscription_ack(const std::shared_ptr<remote_subscription_ack>& _acknowledgement,
                                 const std::shared_ptr<eventgroupinfo>& _info, ttl_t _ttl,
                                 const std::shared_ptr<endpoint_definition>& _target, const std::set<client_t>& _clients);

    struct sd_acceptance_state_t {
        bool sd_acceptance_required_;
        bool accept_entries_;
    };

    // Reliable endpoints of the outbound subscriptions answered by a single SD message
    struct subscription_answers_t {
        std::set<std::shared_ptr<boardnet_endpoint>> acked_reliables_;
        std::set<std::shared_ptr<boardnet_endpoint>> nacked_reliables_;
    };

    void process_serviceentry(std::shared_ptr<serviceentry_impl>& _entry, const std::vector<std::shared_ptr<option_impl>>& _options,
                              bool _unicast_flag, std::vector<std::shared_ptr<message_impl>>& _resubscribes, bool _received_via_multicast,
                              const sd_acceptance_state_t& _sd_ac_state);
    void check_sent_offers(const message_impl::entries_t& _entries, const boost::asio::ip::address& _remote_address);
    void process_offerservice_serviceentry(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor,
                                           ttl_t _ttl, const boost::asio::ip::address& _reliable_address, uint16_t _reliable_port,
                                           const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port,
                                           std::vector<std::shared_ptr<message_impl>>& _resubscribes, bool _received_via_multicast,
                                           const sd_acceptance_state_t& _sd_ac_state);
    void send_offer_service(const std::shared_ptr<const serviceinfo>& _info, service_t _service, instance_t _instance,
                            major_version_t _major, minor_version_t _minor, bool _unicast_flag);

    void process_findservice_serviceentry(service_t _service, instance_t _instance, major_version_t _major, minor_version_t _minor,
                                          bool _unicast_flag);
    void process_eventgroupentry(std::shared_ptr<eventgroupentry_impl>& _entry, const std::vector<std::shared_ptr<option_impl>>& _options,
                                 std::shared_ptr<remote_subscription_ack>& _acknowledgement, const boost::asio::ip::address& _sender,
                                 bool _is_multicast, bool _is_stop_subscribe_subscribe, bool _force_initial_events,
                                 const sd_acceptance_state_t& _sd_ac_state, subscription_answers_t& _answers);
    void handle_eventgroup_subscription(service_t _service, instance_t _instance, eventgroup_t _eventgroup, major_version_t _major,
                                        ttl_t _ttl, session_t _session, const boost::asio::ip::address& _first_address,
                                        uint16_t _first_port, bool _is_first_reliable, const boost::asio::ip::address& _second_address,
                                        uint16_t _second_port, bool _is_second_reliable,
                                        std::shared_ptr<remote_subscription_ack>& _acknowledgement, bool _is_stop_subscribe_subscribe,
                                        bool _force_initial_events, const std::set<client_t>& _clients,
                                        const sd_acceptance_state_t& _sd_ac_state, const std::shared_ptr<eventgroupinfo>& _info,
                                        const boost::asio::ip::address& _sender);
    void handle_eventgroup_subscription_ack(service_t _service, instance_t _instance, eventgroup_t _eventgroup, major_version_t _major,
                                            ttl_t _ttl, uint8_t _counter, const std::set<client_t>& _clients,
                                            const boost::asio::ip::address& _sender, const boost::asio::ip::address& _address,
                                            uint16_t _port, subscription_answers_t& _answers);
    void handle_eventgroup_subscription_nack(service_t _service, instance_t _instance, eventgroup_t _eventgroup, major_version_t _major,
                                             subscription_answers_t& _answers);
    void restart_nacked_endpoints(const subscription_answers_t& _answers);

    bool send(const std::vector<std::shared_ptr<message_impl>>& _messages);
    bool serialize_and_send(const std::vector<std::shared_ptr<message_impl>>& _messages, const boost::asio::ip::address& _address);
    bool serialize_and_send(const std::shared_ptr<message_impl>& _message, const boost::asio::ip::address& _address);

    bool is_tcp_connected(service_t _service, instance_t _instance, major_version_t _major,
                          const std::shared_ptr<endpoint_definition>& its_endpoint);

    void start_ttl_timer(int _shift = 0);
    void stop_ttl_timer();

    void check_ttl(const boost::system::error_code& _error);

    void start_subscription_expiration_timer();
    void start_subscription_expiration_timer_unlocked();
    void stop_subscription_expiration_timer();
    void stop_subscription_expiration_timer_unlocked();
    void refresh_subscription_expiration_timer();
    void expire_subscriptions(const boost::system::error_code& _error);

    bool check_ipv4_address(const boost::asio::ip::address& its_address, const boost::asio::ip::address& _sender) const;

    bool check_static_header_fields(const std::shared_ptr<const message>& _message, const boost::asio::ip::address& _sender) const;
    bool check_layer_four_protocol(const std::shared_ptr<const ip_option_impl>& _ip_option) const;

    void get_subscription_endpoints(service_t _service, instance_t _instance, major_version_t _major,
                                    std::shared_ptr<boardnet_endpoint>& _reliable, std::shared_ptr<boardnet_endpoint>& _unreliable) const;
    void get_subscription_address(const std::shared_ptr<boardnet_endpoint>& _reliable,
                                  const std::shared_ptr<boardnet_endpoint>& _unreliable, boost::asio::ip::address& _address) const;

    void update_request(service_t _service, instance_t _instance, major_version_t _major);

    void stop_debounce_timer();

    /**
     *  Moves the collected offers and the unsent finds into the repetition phase, in one message. _generation is the
     *  sd_generation_ the wait was armed with: an expiry already queued when stop_debounce_timer() ran cannot be
     *  cancelled anymore, the mismatch drops it here.
     */
    void on_debounce_timer_expired(const boost::system::error_code& _error, uint32_t _generation);

    /**
     *  Arms the debounce timer for the offers in collected_offers_ and the finds of requested_ not sent yet, unless
     *  it is already armed or service discovery is not running. Needs to be called with debounce_mutex_ locked
     */
    void schedule_debounce_unlocked(std::chrono::milliseconds _duration = std::chrono::milliseconds(0));

    /**
     * Locks debounce_mutex_ and calls schedule_debounce_unlocked(). Must not be called with requested_mutex_ locked
     */
    void schedule_debounce();

    /**
     *  Whether a find of requested_ still has to be sent, i.e. its sent counter is zero
     */
    bool has_unsent_requests();

    /**
     *  Sends the entries of _batch for the first time and starts their repetition phase.
     *  Needs to be called with repetition_phase_timers_mutex_ locked.
     */
    void start_repetition_phase_unlocked(repetition_batch_t&& _batch);
    void on_repetition_phase_timer_expired(const boost::system::error_code& _error, const std::weak_ptr<boost::asio::steady_timer>& _timer,
                                           uint8_t _repetition, uint32_t _last_delay);
    void move_offers_into_main_phase(const std::shared_ptr<boost::asio::steady_timer>& _timer);

    bool send_stop_offer(const std::shared_ptr<serviceinfo>& _info);

    void start_main_phase_timer();
    void on_main_phase_timer_expired(const boost::system::error_code& _error);
    void stop_main_phase_timer();

    void send_uni_or_multicast_offerservice(const std::shared_ptr<const serviceinfo>& _info, bool _unicast_flag);
    bool is_in_initial_wait_phase(const std::shared_ptr<const serviceinfo>& _info);
    bool last_offer_shorter_half_offer_delay_ago();
    void send_unicast_offer_service(const std::shared_ptr<const serviceinfo>& _info);
    void send_multicast_offer_service(const std::shared_ptr<const serviceinfo>& _info);

    bool check_source_address(const boost::asio::ip::address& its_source_address) const;

    void update_subscription_expiration_timer(const std::vector<std::shared_ptr<message_impl>>& _messages);

    void remote_subscription_acknowledge(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                         const std::shared_ptr<remote_subscription>& _subscription);

    bool check_stop_subscribe_subscribe(message_impl::entries_t::const_iterator _iter, message_impl::entries_t::const_iterator _end,
                                        const message_impl::options_t& _options) const;

    bool has_opposite(message_impl::entries_t::const_iterator _iter, message_impl::entries_t::const_iterator _end,
                      const message_impl::options_t& _options) const;

    bool has_same(message_impl::entries_t::const_iterator _iter, message_impl::entries_t::const_iterator _end,
                  const message_impl::options_t& _options) const;

    bool is_subscribed(const std::shared_ptr<eventgroupentry_impl>& _entry, const message_impl::options_t& _options) const;

    configuration::ttl_factor_t get_ttl_factor(service_t _service, instance_t _instance, const configuration::ttl_map_t& _ttl_map) const;

    reliability_type_e get_remote_offer_type(service_t _service, instance_t _instance) const;

    entry_data_t create_expired_stop_subscribe_entry(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                     const std::shared_ptr<subscription>& _subscription,
                                                     const std::shared_ptr<boardnet_endpoint>& _expired_reliable,
                                                     const std::shared_ptr<boardnet_endpoint>& _expired_unreliable);

    void update_eventgroup_reliability(service_t _service, instance_t _instance, major_version_t _major, reliability_type_e _offer_type,
                                       const std::string& _service_address);
    bool update_remote_offer_type(service_t _service, instance_t _instance, reliability_type_e _offer_type,
                                  const boost::asio::ip::address& _reliable_address, uint16_t _reliable_port,
                                  const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port,
                                  bool _received_via_multicast, bool _endpoints_changed);
    void remove_remote_offer_type(service_t _service, instance_t _instance, const boost::asio::ip::address& _reliable_address,
                                  uint16_t _reliable_port, const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port);

    // Returns true if the state changes from unicast -> multicast, false any of the other 3 cases
    bool set_offer_multicast_state(service_t _service, instance_t _instance, reliability_type_e _offer_type,
                                   const boost::asio::ip::address& _reliable_address, port_t _reliable_port,
                                   const boost::asio::ip::address& _unreliable_address, uint16_t _unreliable_port,
                                   bool _received_via_multicast);

    std::shared_ptr<subscription> create_subscription(major_version_t _major, ttl_t _ttl,
                                                      const std::shared_ptr<boardnet_endpoint>& _reliable,
                                                      const std::shared_ptr<boardnet_endpoint>& _unreliable,
                                                      const std::shared_ptr<eventgroupinfo>& _info) const;

    std::shared_ptr<remote_subscription> get_remote_subscription(const service_t _service, const instance_t _instance,
                                                                 const eventgroup_t _eventgroup);

    void send_subscription_ack(const std::shared_ptr<remote_subscription_ack>& _acknowledgement);

    std::shared_ptr<option_impl> create_ip_option(const boost::asio::ip::address& _address, uint16_t _port, bool _is_reliable) const;

    void send_subscription(const std::shared_ptr<subscription>& _subscription, const service_t _service, const instance_t _instance,
                           const eventgroup_t _eventgroup, const client_t _client);

    void add_entry_data(std::vector<std::shared_ptr<message_impl>>& _messages, const entry_data_t& _data);

    void add_entry_data_to_remote_subscription_ack_msg(const std::shared_ptr<remote_subscription_ack>& _acknowledgement,
                                                       const entry_data_t& _data);
    reliability_type_e get_eventgroup_reliability(service_t _service, instance_t _instance, eventgroup_t _eventgroup,
                                                  const std::shared_ptr<subscription>& _subscription);
    void deserialize_data(const byte_t* _data, const length_t& _size, std::shared_ptr<message_impl>& _message);

    /**
     * @brief Verifies if stop offer commands are successfully sent for all the externally offered services that are collected on suspend.
     *
     * @param error boost steady timer error code.
     */
    void check_stopped_services_on_suspend(const boost::system::error_code& error);
    void check_offer_services(const boost::system::error_code& error, uint32_t _offers_received_when_armed,
                              std::chrono::milliseconds _window);

    // Reports the offer round trip, right before the watchdog terminates the process.
    void log_offer_watchdog_state(std::chrono::milliseconds _window) const;

private:
    boost::asio::io_context& io_;
    service_discovery_host* host_;
    std::shared_ptr<configuration> configuration_;
    std::shared_ptr<trace::connector_impl> tc_;

    boost::asio::ip::address unicast_;
    uint16_t port_;
    bool reliable_;
    std::shared_ptr<boardnet_endpoint> endpoint_;

    std::shared_ptr<serializer> serializer_;
    std::shared_ptr<deserializer> deserializer_;

    requests_t requested_;
    std::mutex requested_mutex_;
    // Keyed including the major: two majors of the same (service, instance) subscribe independently.
    versioned_service_instance_map<std::map<eventgroup_t, std::shared_ptr<subscription>>> subscribed_;
    std::recursive_mutex subscribed_mutex_;

    std::mutex serialize_mutex_;
    std::mutex deserialize_mutex_;

    // Sessions
    std::map<boost::asio::ip::address, std::pair<session_t, bool>> sessions_sent_;
    std::map<boost::asio::ip::address, std::tuple<session_t, session_t, bool, bool>> sessions_received_;
    std::map<std::pair<boost::asio::ip::address, bool>, session_t> sessions_received_by_peer_;

    // TTL handling for services offered by other hosts
    std::mutex ttl_timer_mutex_;
    boost::asio::steady_timer ttl_timer_;
    std::chrono::milliseconds ttl_timer_runtime_;
    ttl_t ttl_;

    // TTL handling for subscriptions done by other hosts
    std::mutex subscription_expiration_timer_mutex_;
    std::unique_ptr<abstract_timer> subscription_expiration_timer_;
    std::chrono::steady_clock::time_point next_subscription_expiration_;

    // RNG + SD parameters
    std::mt19937 random_generator_; // used for initial wait phase (see PRS_SOMEIPSD_00399)
    std::chrono::milliseconds repetitions_base_delay_;
    uint8_t repetitions_max_;
    std::chrono::milliseconds cyclic_offer_delay_;

    // Debounce: the offers and the finds collected while the timer runs enter the repetition phase together, in one
    // message.
    // The timer runs on demand: schedule_debounce_unlocked() arms it when an offer or a find is collected and its expiry does not re-arm
    // it.
    std::mutex debounce_mutex_;
    boost::asio::steady_timer debounce_timer_;
    bool debounce_armed_{false}; // a wait on debounce_timer_ is pending
    std::chrono::milliseconds debounce_time_;
    versioned_services_t collected_offers_;

    // the batches of offers and finds currently in repetition phase, by their timer
    std::mutex repetition_phase_timers_mutex_;
    std::map<std::shared_ptr<boost::asio::steady_timer>, repetition_batch_t> repetition_phase_timers_;

    std::mutex main_phase_timer_mutex_;
    boost::asio::steady_timer main_phase_timer_;

    std::atomic<bool> is_suspended_;

    uint32_t sd_generation_;

    std::string sd_multicast_;
    boost::asio::ip::address sd_multicast_addr_;

    // used within `on_message` because someone was lazy to pass it "down the stack"
    boost::asio::ip::address current_remote_address_;

    std::map<std::shared_ptr<remote_subscription>, std::shared_ptr<remote_subscription_ack>> pending_remote_subscriptions_;

    configuration::ttl_map_t ttl_factor_offers_;
    configuration::ttl_map_t ttl_factor_subscriptions_;

    mutable std::mutex remote_offer_types_mutex_;
    std::map<std::pair<service_t, instance_t>, reliability_type_e> remote_offer_types_;

    struct remote_offer_info_t {
        std::pair<service_t, instance_t> service_info;

        // The goal of this flag is to handle the SOMEIPSD_00577 requirement
        // To do so we will keep track of the last received offer for a given service+instance pair
        // The transition between unicast > multicast should be less strict in validations
        // and not trigger a [StopSubscribe][Subscribe]
        // It shall be mutable to allow the value to be updated within a std::set
        mutable bool offer_received_via_multicast;

        remote_offer_info_t(service_t _service, instance_t _instance, bool _received_via_multicast = true) :
            service_info(std::make_pair(_service, _instance)), offer_received_via_multicast(_received_via_multicast) { }

        // Use the service_info pair as the key for unique values within a std::set
        bool operator<(const remote_offer_info_t& other) const { return service_info < other.service_info; }
    };

    // (address, reliable, port); ordered, as offers are also handled per address
    std::map<std::tuple<boost::asio::ip::address, bool, uint16_t>, std::set<remote_offer_info_t>> remote_offers_by_ip_;

    std::mutex handlers_mutex_;
    reboot_notification_handler_t reboot_notification_handler_;
    sd_acceptance_handler_t sd_acceptance_handler_;

    // SD acceptance rules: seeded from the configuration, changed by the application at runtime.
    configuration::sd_acceptance_rules_t sd_acceptance_rules_;
    // Addresses whose rules are enforced.
    std::set<boost::asio::ip::address> sd_acceptance_rules_active_;

    std::mutex offer_mutex_;

    boost::asio::steady_timer suspend_stop_offer_watchdog_;
    std::mutex suspend_stop_offer_mutex_;
    service_instance_map<std::unordered_set<major_version_t>> suspend_stop_offer_services_;
    std::chrono::milliseconds stop_offer_watchdog_time_;

    boost::asio::steady_timer offers_watchdog_;
    std::chrono::milliseconds offers_watchdog_time_;
    std::atomic<uint32_t> offers_received_after_last_resume_;
    std::atomic<uint32_t> offers_received_;

    // Offer entries handed to the endpoint, against offers_received_: tells "not produced" from "not returned".
    std::atomic<uint32_t> offer_entries_sent_;
    std::atomic<uint32_t> offer_entries_sent_after_last_resume_;

    std::chrono::steady_clock::time_point last_multicast_processed_;

    // Tracks from which network hosts we have received messages.
    observer observed_hosts_;

    mutable std::mutex mutex_;
};

} // namespace sd
} // namespace vsomeip_v3

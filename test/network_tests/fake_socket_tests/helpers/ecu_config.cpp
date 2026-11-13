// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#include "ecu_config.hpp"

#include <algorithm>
#include <map>
#include <sstream>

namespace vsomeip_v3::testing {
ecu_config::ecu_config(std::vector<interface> offered, vsomeip::port_t base_port) {
    add_interface(offered, base_port);
}

ecu_config& ecu_config::add_interface(std::vector<interface> offered, vsomeip::port_t base_port) {

    vsomeip::port_t next_port = base_port;
    for (auto const& iface : offered) {
        service_config svc;
        svc.si_ = iface.instance_;

        bool needs_unreliable = false;
        bool needs_reliable = false;
        for (auto const& e : iface.events_) {
            if (e.reliability_ == vsomeip::reliability_type_e::RT_UNRELIABLE) {
                needs_unreliable = true;
            } else if (e.reliability_ == vsomeip::reliability_type_e::RT_RELIABLE) {
                needs_reliable = true;
            }
        }
        for (auto const& f : iface.fields_) {
            if (f.reliability_ == vsomeip::reliability_type_e::RT_UNRELIABLE) {
                needs_unreliable = true;
            } else if (f.reliability_ == vsomeip::reliability_type_e::RT_RELIABLE) {
                needs_reliable = true;
            }
        }
        if (needs_unreliable) {
            svc.unreliable_port_ = next_port++;
        }
        if (needs_reliable) {
            svc.reliable_port_ = {next_port++, false};
        }

        std::map<vsomeip::eventgroup_t, std::vector<vsomeip::event_t>> groups;
        for (auto const& e : iface.events_) {
            event_config ec{e.event_id_, false, e.reliability_ == vsomeip::reliability_type_e::RT_RELIABLE};
            svc.events_.push_back(ec);
            for (auto egid : e.eventgroup_id_) {
                groups[egid].push_back(e.event_id_);
            }
        }
        for (auto const& f : iface.fields_) {
            event_config ec{f.event_id_, true, f.reliability_ == vsomeip::reliability_type_e::RT_RELIABLE};
            svc.events_.push_back(ec);
            for (auto egid : f.eventgroup_id_) {
                groups[egid].push_back(f.event_id_);
            }
        }
        for (auto const& [egid, event_ids] : groups) {
            svc.event_groups_.push_back({egid, event_ids, {}});
        }

        if (iface.tp_ && needs_unreliable) {
            svc.tp_ = iface.tp_;
        }

        services_.push_back(std::move(svc));
    }

    return *this;
}

ecu_config& ecu_config::with_eventgroup_multicast(service_instance _si, vsomeip::eventgroup_t _eventgroup, std::string _address,
                                                  port_t _port, uint8_t _threshold) {
    for (auto& svc : services_) {
        if (svc.si_.service_ != _si.service_ || svc.si_.instance_ != _si.instance_ || svc.si_.major_ != _si.major_) {
            continue;
        }
        for (auto& eg : svc.event_groups_) {
            if (eg.eventgroup_id_ == _eventgroup) {
                eg.multicast_ = eventgroup_multicast_config{_address, _port, _threshold};
            }
        }
    }
    return *this;
}

ecu_config& ecu_config::with_major_version(service_instance _si) {
    for (auto& svc : services_) {
        if (svc.si_.service_ == _si.service_ && svc.si_.instance_ == _si.instance_ && svc.si_.major_ == _si.major_) {
            svc.has_major_ = true;
        }
    }
    return *this;
}

ecu_config& ecu_config::with_debounce(service_instance _si, vsomeip::event_t _event, std::chrono::milliseconds _interval, bool _has_major) {
    debounces_.push_back({_si, _has_major, _event, _interval});
    return *this;
}

ecu_config& ecu_config::with_application_debounce(std::string const& _app, service_instance _si, vsomeip::event_t _event,
                                                  std::chrono::milliseconds _interval, bool _has_major) {
    auto its_app = std::find_if(apps_.begin(), apps_.end(), [&_app](application_config const& _known) { return _known.name_ == _app; });
    if (its_app == apps_.end()) {
        its_app = apps_.insert(apps_.end(), application_config{_app, std::nullopt});
    }
    its_app->debounces_.push_back({_si, _has_major, _event, _interval});
    return *this;
}

ecu_config& ecu_config::with_initial_delay(uint32_t min, uint32_t max) {
    service_discovery_.initial_delay_min_ = min;
    service_discovery_.initial_delay_max_ = max;
    return *this;
}

ecu_config& ecu_config::with_debounce_time(std::chrono::milliseconds _time) {
    service_discovery_.debounce_time_ = _time;
    return *this;
}

ecu_config& ecu_config::with_offers_watchdog(std::chrono::milliseconds _time) {
    service_discovery_.offers_watchdog_ = _time;
    return *this;
}

ecu_config& ecu_config::with_initial_state_suspended() {
    service_discovery_.initial_state_suspended_ = true;
    return *this;
}

ecu_config& ecu_config::add_acceptance(acceptance_config rule) {
    acceptances_.push_back(std::move(rule));
    return *this;
}

ecu_config& ecu_config::add_secure_service(service_instance si) {
    secure_services_.push_back(si);
    return *this;
}

ecu_config& ecu_config::with_diagnosis(vsomeip::diagnosis_t diagnosis, vsomeip::diagnosis_t mask) {
    diagnosis_ = diagnosis;
    diagnosis_mask_ = mask;
    return *this;
}

namespace {

template<typename T>
void write_array(std::ostringstream& o, const std::vector<T>& items);

template<typename T>
std::string to_hex(T value) {
    std::ostringstream oss;
    oss << "0x" << std::hex << value;
    return oss.str();
}

void to_json(std::ostringstream& o, const application_config& app) {
    o << R"({ "name" : ")" << app.name_ << "\"";
    if (app.id_) {
        o << R"(, "id" : ")" << to_hex(*app.id_) << "\"";
    }
    if (app.threads_) {
        o << R"(, "threads" : ")" << *app.threads_ << "\"";
    }
    if (!app.debounces_.empty()) {
        o << R"(, "debounce" : )";
        write_array(o, app.debounces_);
    }
    o << " }";
}

void to_json(std::ostringstream& o, const event_config& event) {
    o << R"({ "event" : ")" << to_hex(event.event_id_) << "\"";
    o << R"(, "is_field" : ")" << (event.is_field_ ? "true" : "false") << "\"";
    o << R"(, "is_reliable" : ")" << (event.is_reliable_ ? "true" : "false") << "\"";
    o << " }";
}

void to_json(std::ostringstream& o, const debounce_config& debounce) {
    o << R"({ "service" : ")" << to_hex(debounce.si_.service_) << R"(", "instance" : ")" << to_hex(debounce.si_.instance_) << "\"";
    if (debounce.has_major_) {
        o << R"(, "major" : ")" << static_cast<int>(debounce.si_.major_) << "\"";
    }
    o << R"(, "events" : [ { "event" : ")" << to_hex(debounce.event_id_) << R"(", "interval" : ")" << debounce.interval_.count()
      << R"(" } ] })";
}

void to_json(std::ostringstream& o, vsomeip::event_t event_id) {
    o << '"' << to_hex(event_id) << '"';
}

void to_json(std::ostringstream& o, const eventgroup_config& eg) {
    o << R"({ "eventgroup" : ")" << to_hex(eg.eventgroup_id_) << R"(", "events" : )";
    write_array(o, eg.event_ids_);
    if (eg.multicast_) {
        o << R"(, "multicast" : { "address" : ")" << eg.multicast_->address_ << R"(", "port" : ")" << eg.multicast_->port_ << R"(" })";
        o << R"(, "threshold" : ")" << static_cast<int>(eg.multicast_->threshold_) << R"(")";
    }
    o << " }";
}

/// One "offers"/"requests" section of a policy body. The legacy single-instance form is enough
/// here and implies "all methods" for requests.
void write_policy_section(std::ostringstream& o, char const* _key, std::vector<service_instance> const& _instances) {
    o << R"( ")" << _key << R"(" : [)";
    for (size_t i = 0; i < _instances.size(); ++i) {
        o << R"( { "service" : ")" << to_hex(_instances[i].service_) << R"(", "instance" : ")" << to_hex(_instances[i].instance_) << "\" }";
        if (i + 1 < _instances.size()) {
            o << ",";
        }
    }
    o << " ]";
}

void to_json(std::ostringstream& o, const security_credentials& credentials) {
    o << R"({ "credentials" : { "uid" : ")" << credentials.uid_ << R"(", "gid" : ")" << credentials.gid_ << R"(" })";
    if (!credentials.offers_.empty() || !credentials.requests_.empty()) {
        o << R"(, "allow" : {)";
        if (!credentials.offers_.empty()) {
            write_policy_section(o, "offers", credentials.offers_);
        }
        if (!credentials.offers_.empty() && !credentials.requests_.empty()) {
            o << ",";
        }
        if (!credentials.requests_.empty()) {
            write_policy_section(o, "requests", credentials.requests_);
        }
        o << " }";
    }
    o << " }";
}

void to_json(std::ostringstream& o, const service_config& svc) {
    o << R"({ "service" : ")" << to_hex(svc.si_.service_) << "\",";
    o << R"( "instance" : ")" << to_hex(svc.si_.instance_) << "\"";
    if (svc.has_major_) {
        o << R"(, "major" : ")" << static_cast<int>(svc.si_.major_) << "\"";
    }
    if (svc.unreliable_port_) {
        o << R"(, "unreliable" : ")" << *svc.unreliable_port_ << "\"";
    }
    if (svc.reliable_port_) {
        o << R"(, "reliable" : { "port" : ")" << svc.reliable_port_->port_ << "\"";
        o << R"(, "enable-magic-cookies" : ")" << (svc.reliable_port_->enable_magic_cookies_ ? "true" : "false") << "\" }";
    }
    if (!svc.events_.empty()) {
        o << R"(, "events" : )";
        write_array(o, svc.events_);
    }
    if (!svc.event_groups_.empty()) {
        o << R"(, "eventgroups" : )";
        write_array(o, svc.event_groups_);
    }

    if (svc.tp_) {
        o << R"(, "someip-tp" : {)";
        o << R"( "client-to-service" : [)" << R"({)";
        o << R"( "method" : ")" << svc.tp_->client_.method_ << "\",";
        o << R"( "max-segment-length" : ")" << svc.tp_->client_.max_segment_length_ << "\",";
        o << R"( "separation-time" : ")" << svc.tp_->client_.separation_time_ << "\"";
        o << R"(})" << R"( ],)";
        o << R"( "service-to-client" : [)" << R"({)";
        o << R"( "method" : ")" << svc.tp_->server_.method_ << "\",";
        o << R"( "max-segment-length" : ")" << svc.tp_->server_.max_segment_length_ << "\",";
        o << R"( "separation-time" : ")" << svc.tp_->server_.separation_time_ << "\"";
        o << "}]" << "}";
    }
    o << " }";
}

void to_json(std::ostringstream& o, const std::string& value) {
    o << '"' << value << '"';
}

void to_json(std::ostringstream& o, const acceptance_port_range& range) {
    o << "{";
    if (range.ports_) {
        o << R"( "first" : ")" << range.ports_->first_ << R"(", "last" : ")" << range.ports_->last_ << "\",";
    }
    o << R"( "type" : ")" << (range.type_ == port_type::secure ? "secure" : "optional") << "\" }";
}

void to_json(std::ostringstream& o, const acceptance_config& acceptance) {
    o << R"({ "address" : ")" << acceptance.address_.to_string() << "\"";
    if (!acceptance.activation_paths_.empty()) {
        o << R"(, "path" : )";
        write_array(o, acceptance.activation_paths_);
    }
    if (!acceptance.unreliable_.empty()) {
        o << R"(, "unreliable" : )";
        write_array(o, acceptance.unreliable_);
    }
    if (!acceptance.reliable_.empty()) {
        o << R"(, "reliable" : )";
        write_array(o, acceptance.reliable_);
    }
    o << " }";
}

void to_json(std::ostringstream& o, const service_instance& si) {
    o << R"({ "service" : ")" << to_hex(si.service_) << R"(", "instance" : ")" << to_hex(si.instance_) << "\" }";
}

template<typename T>
void write_array(std::ostringstream& o, const std::vector<T>& items) {
    o << "[";
    for (size_t i = 0; i < items.size(); ++i) {
        o << " ";
        to_json(o, items[i]);
        if (i + 1 < items.size()) {
            o << ",";
        }
    }
    o << " ]";
}

void write_routing_tcp(std::ostringstream& o, const local_tcp_config& tcp) {
    o << "\"routing\" : {";
    o << R"( "host" : { "name" : ")" << tcp.router_name_ << "\",";
    o << R"( "unicast" : ")" << tcp.host_.to_string() << "\",";
    o << R"( "port" : "8998" },)";
    o << R"( "guests" : { "unicast" : ")" << tcp.guest_.to_string() << "\",";
    o << R"( "ports" : [ { "first" : "9000", "last" : "65535" } ] })";
    o << " }";
}

void write_client_ports(std::ostringstream& o, const client_port_config& cp) {
    o << R"("clients" : [ {)";
    o << R"( "reliable_remote_ports" : { "first" : ")" << cp.remote_ports_.first_ << R"(", "last" : ")" << cp.remote_ports_.last_
      << R"(" },)";
    o << R"( "unreliable_remote_ports" : { "first" : ")" << cp.remote_ports_.first_ << R"(", "last" : ")" << cp.remote_ports_.last_
      << R"(" },)";
    o << R"( "reliable_client_ports" : { "first" : ")" << cp.client_ports_.first_ << R"(", "last" : ")" << cp.client_ports_.last_
      << R"(" },)";
    o << R"( "unreliable_client_ports" : { "first" : ")" << cp.client_ports_.first_ << R"(", "last" : ")" << cp.client_ports_.last_
      << R"(" })";
    o << R"( } ])";
}

void write_security(std::ostringstream& o, const security_config& security) {
    o << R"("security" : { "check_credentials" : ")" << (security.check_credentials_ ? "true" : "false") << "\"";
    if (!security.allowed_.empty()) {
        o << R"(, "policies" : )";
        write_array(o, security.allowed_);
    }
    o << " }";
}

void write_service_discovery(std::ostringstream& o, bool enabled, const service_discovery_config& sd) {
    o << R"("service-discovery" : { "enable" : ")" << (enabled ? "true" : "false") << "\"";
    if (enabled) {
        o << R"(, "initial_delay_min" : ")" << sd.initial_delay_min_ << "\"";
        o << R"(, "initial_delay_max" : ")" << sd.initial_delay_max_ << "\"";
        o << R"(, "repetitions_max" : ")" << sd.repetitions_max_ << "\"";
        if (sd.repetitions_base_delay_) {
            o << R"(, "repetitions_base_delay" : ")" << *sd.repetitions_base_delay_ << "\"";
        }
        if (sd.cyclic_offer_delay_) {
            o << R"(, "cyclic_offer_delay" : ")" << sd.cyclic_offer_delay_->count() << "\"";
        }
        if (sd.debounce_time_) {
            o << R"(, "debounce_time" : ")" << sd.debounce_time_->count() << "\"";
        }
        if (sd.offers_watchdog_) {
            o << R"(, "offers_watchdog" : ")" << sd.offers_watchdog_->count() << "\"";
        }
        if (sd.initial_state_suspended_) {
            o << R"(, "initial_state" : "suspended")";
        }
        o << R"(, "ttl" : ")" << sd.ttl_ << "\"";
    }
    o << R"( })";
}

} // namespace

std::string to_json_string(const ecu_config& cfg) {
    std::ostringstream o;

    const std::string host_ip = cfg.unicast_ip_.to_string();

    o << R"({ "unicast" : ")" << host_ip << "\",";
    o << R"( "logging" : { "level" : "trace", "console" : "true", "version" : { "interval" : 0 } },)";
    o << R"( "tracing" : { "enable" : "true" },)";

    if (cfg.diagnosis_) {
        o << R"( "diagnosis" : ")" << to_hex(*cfg.diagnosis_) << "\",";
    }
    if (cfg.diagnosis_mask_) {
        o << R"( "diagnosis_mask" : ")" << to_hex(*cfg.diagnosis_mask_) << "\",";
    }

    o << R"( "applications" : )";
    write_array(o, cfg.apps_);
    o << ",";

    if (!cfg.services_.empty()) {
        o << R"( "services" : )";
        write_array(o, cfg.services_);
        o << ",";
    }

    if (cfg.client_ports_) {
        o << " ";
        write_client_ports(o, *cfg.client_ports_);
        o << ",";
    }

    if (!cfg.acceptances_.empty()) {
        o << R"( "acceptances" : )";
        write_array(o, cfg.acceptances_);
        o << ",";
    }

    if (!cfg.secure_services_.empty()) {
        o << R"( "secure-services" : )";
        write_array(o, cfg.secure_services_);
        o << ",";
    }

    if (!cfg.debounces_.empty()) {
        o << R"( "debounce" : )";
        write_array(o, cfg.debounces_);
        o << ",";
    }

    if (!cfg.network_.empty()) {
        o << R"( "network" : ")" << cfg.network_ << "\",";
    }

    if (cfg.routing_config_) {
        o << " ";
        std::visit(
                [&o](const auto& r) {
                    using R = std::decay_t<decltype(r)>;
                    if constexpr (std::is_same_v<R, local_tcp_config>) {
                        write_routing_tcp(o, r);
                    } else {
                        o << R"("routing" : ")" << r << "\"";
                    }
                },
                *cfg.routing_config_);
        o << ",";
    }

    if (cfg.uds_preferred_) {
        o << R"( "uds-preferred" : "true",)";
    }

    if (cfg.security_) {
        o << " ";
        write_security(o, *cfg.security_);
        o << ",";
    }

    o << " ";
    write_service_discovery(o, cfg.sd_, cfg.service_discovery_);

    o << " }";

    return o.str();
}

} // namespace vsomeip_v3::testing

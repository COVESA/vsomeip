// Copyright (C) 2014-2026 Bayerische Motoren Werke Aktiengesellschaft (BMW AG)
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at http://mozilla.org/MPL/2.0/.

#pragma once

#include "sockets/fake_tcp_socket_handle.hpp"
#include "sockets/fake_udp_socket_handle.hpp"
#include "fake_netlink_connector.hpp"
#include "app_connection.hpp"

#include <vsomeip/vsomeip_sec.h>

#include <boost/asio/ip/address.hpp>
#include <cstdint>
#include <mutex>
#include <map>
#include <set>
#include <memory>
#include <tuple>
#include <optional>
#include <utility>

namespace vsomeip_v3::testing {

class app_connection;

using fd_t = unsigned short;

/**
 * One side of a udp_pipe_rule. @p endpoint_ alone identifies the party when it is a concrete,
 * process-unique address (e.g. an ECU's own unicast address, or a literal multicast group
 * address used as a match-by-address-only destination). @p app_name_ is only needed to
 * disambiguate a party sharing that endpoint with other applications (e.g. several simulated
 * routers all binding the same multicast port). A nullopt @p endpoint_ (see any()) matches any
 * address on this side -- e.g. a sender that doesn't care which peer a datagram is addressed to.
 */
struct udp_party {
    std::optional<boost::asio::ip::udp::endpoint> endpoint_{};
    std::optional<std::string> app_name_{};

    /// Matches any address on this side, optionally still disambiguated by @p _app_name.
    static udp_party any(std::optional<std::string> _app_name = std::nullopt) { return {std::nullopt, std::move(_app_name)}; }
};

/**
 * Helper that
 * 1. connects fake socket and acceptors with app names,
 * 2. keeps track of connections,
 * 3. provides an API for error injections into the fake sockets
 **/
class socket_manager : public std::enable_shared_from_this<socket_manager> {
public:
    ~socket_manager();
    /**
     * Associates @p _io with the application name it was created for
     * (see fake_socket_factory::create_io_context()).
     * This mapping is used later to identify connections between different
     * applications.
     */
    void register_io_context(std::string const& _name, boost::asio::io_context* _io);

    /**
     * Because some sockets are not closed explicitly
     * (e.g. local_tcp_server_endpoint sockets that were connected to),
     * this function guarantees that these sockets belonging to the io_context,
     * do not try to use it upon closing.
     * Note that connected sockets (from other applications) are still receiving
     * connection errors.
     */
    void clear_handler(boost::asio::io_context* _io);

    /**
     *
     */
    void fail_on_bind(std::string const& _app, bool fail);

    /**
     * Like fail_on_bind, but ONLY affects UDS acceptor binds (i.e. the local UDS server
     * creation path). TCP/UDP socket binds are unaffected, so the app can still connect
     * to the router. Use this to simulate /var/run/someip not being ready at startup.
     */
    void fail_on_uds_bind(std::string const& _app, bool fail);

    /**
     * Makes unicast UDP socket binds to the given local port fail (returns an error) while
     * set. Unlike fail_on_bind (which is keyed by app and also blocks TCP and the SD
     * multicast), this is scoped to a single port so a test can keep exactly one server
     * endpoint (e.g. the unreliable one of a UDP+TCP service) from coming up while the
     * reliable endpoint and Service Discovery stay fully functional. Toggling it off lets a
     * subsequent bind on that port succeed, modelling the endpoint finally becoming ready.
     */
    void fail_on_udp_port_bind(port_t _port, bool fail);

    /**
     * Like fail_on_udp_port_bind, but for the reliable (TCP) server endpoint. Makes the TCP
     * acceptor bind to the given local port fail while set, so a test can keep exactly the
     * reliable endpoint of a UDP+TCP service from coming up while the unreliable endpoint and
     * Service Discovery stay fully functional. Toggling it off lets a subsequent bind on that
     * port succeed, modelling the endpoint finally becoming ready.
     */
    void fail_on_tcp_port_bind(port_t _port, bool fail);

    /**
     * In case a udp message is received by a host for a unassigned port the icmp message
     * Destination port unreachable might be returned to the sending host.
     * If a linux kernel receives such a message after sending with a "connected" udp port
     * it will queue the "connection refused" error that will then be returned in the
     * receive_cbk.
     * This option enables/disables the simulation of this behavior:
     * If a connected udp socket tries to send to an unreachable address (no bound udp socket),
     * the sending udp socket will receive a "connection_refused" error with the next
     * receive_cbk.
     **/
    void react_on_unassigned_udp_port(bool _react);

    /**
     * Waits until either the timeout expires, or the application associated
     * with this name called async_accept on some fake_acceptor.
     * Useful to await the start of the routing application.
     */
    [[nodiscard]] bool await_connectable(std::string const& _app, std::chrono::milliseconds _timeout = std::chrono::seconds(3));

    /**
     * Waits until either the timeout expires, or a TCP acceptor bound to the exact endpoint
     * @p _ep is awaiting connections. Unlike await_connectable — which returns as soon as
     * ANY of the app's acceptors is up (e.g. the routing acceptor) — this waits for one specific
     * server endpoint to be listening.
     */
    [[nodiscard]] bool await_acceptor(boost::asio::ip::tcp::endpoint const& _ep,
                                      std::chrono::milliseconds _timeout = std::chrono::seconds(3));

    /**
     * Waits until either the timeout expires, or the application associated
     * with _from established a connection to the application associated with _server.
     *
     * Note the implication is that the _server application called async_accept on
     * a fake_tcp_acceptor with some endpoint and that _from called async_connect
     * with some fake_tcp_socket towards this very endpoint.
     */
    [[nodiscard]] bool await_connection(std::string const& _client, std::string const& _server, std::chrono::milliseconds _timeout);

    /**
     * Counts how often the directed connection was established.
     */
    size_t count_established_connections(std::string const& _client, std::string const& _server);

    /**
     * Returns the bound TCP server (acceptor) port of guest application @p _app — the port the
     * routing manager advertises for it and that peers connect to. A peer's accepted endpoint sees
     * @p _app at (its address, server_port + 1).
     * @return the port if @p _app has a bound TCP acceptor, empty optional otherwise.
     */
    [[nodiscard]] std::optional<port_t> server_port(std::string const& _app);

    /**
     * Retrieves the socket type used by the connection between _client and _server.
     * @return socket_type if the connection exists, empty optional otherwise.
     */
    [[nodiscard]] std::optional<socket_type> get_connection_socket_type(std::string const& _client, std::string const& _server);

    /**
     * Searches for a directed connection _client_name to _server_name and calls
     * fake_tcp_socket_handle::disconnect and accumulates the result.
     */
    [[nodiscard]] bool disconnect(std::string const& _client_name, std::optional<boost::system::error_code> _client_error,
                                  std::string const& _server_name, std::optional<boost::system::error_code> _server_error,
                                  socket_role _side_to_disconnect = socket_role::unspecified);

    /**
     * Injects the handed over errors on connections attemps to _app_name.
     * The first error in the vector is the first to be injected.
     **/
    void report_on_connect(std::string const& _app_name, std::vector<boost::system::error_code> _next_errors);

    /**
     * Ignores connection attemps towards _app_name for _number_of_ignored_connections
     * times. This implies that no error handler will be invoked.
     **/
    void ignore_connections(std::string const& _app_name, size_t _number_of_ignored_connections);

    /**
     * Puts the associated fake_tcp_acceptor_handle into a state in which any attempt to connect
     * to _app_name is ignored as long as _ignore_connections is set to be true.
     * This is useful to have control "how long" a client might act as if he would be suspended.
     **/
    void set_ignore_connections(std::string const& _app_name, bool _ignore_connections);

    /**
     * Holds every TCP connection attempt towards _ep until release_held_connections() is called.
     **/
    void hold_connections(boost::asio::ip::tcp::endpoint const& _ep);

    /**
     * Waits until at least one connection attempt towards _ep is held.
     **/
    [[nodiscard]] bool await_held_connection(boost::asio::ip::tcp::endpoint const& _ep,
                                             std::chrono::milliseconds _timeout = std::chrono::seconds(3));

    /**
     * Stops holding connection attempts towards _ep and completes the held ones,
     * either by connecting them or, if _error is set, by failing them with _error.
     **/
    void release_held_connections(boost::asio::ip::tcp::endpoint const& _ep,
                                  std::optional<boost::system::error_code> _error = std::nullopt);

    /**
     * Adds the provided ip address to the group of ips that should not be able to connect
     * to outside networks.
     * Used to simulate a loss of network interface.
     */
    void set_ignore_ip(boost::asio::ip::address _ip, bool _ignore_connections);

    /**
     * Ensures that every udp message from or to this ip is dropped
     **/
    void set_block_udp_messages(boost::asio::ip::address _ip, bool _block);

    /**
     * Ensures that write calls from _client are reported to be successful, but if _delay == true,
     * the callback of _server is not invoked, but remains waiting until _delay turns true again.
     *
     * @return false, if the connection does not exist.
     **/
    [[nodiscard]] bool delay_message_processing(std::string const& _client, std::string const& _server, bool _delay,
                                                socket_role _role = socket_role::server);

    /**
     * Holds (or releases) the boardnet write completions on the socket of the given role for the
     * connection between _client and _server. While held, the asynchronous send callbacks that
     * drive server_endpoint_impl::send_cbk are stashed and only fired once released.
     *
     * @return false, if the connection does not exist.
     **/
    [[nodiscard]] bool delay_boardnet_completion(std::string const& _client, std::string const& _server, bool _delay,
                                                 socket_role _role = socket_role::server);

    /**
     * @return the number of boardnet write completions currently held on the socket of the given
     * role for the connection between _client and _server.
     **/
    [[nodiscard]] size_t held_boardnet_completion_count(std::string const& _client, std::string const& _server,
                                                        socket_role _role = socket_role::server);
    /**
     * Delays send-completion callbacks on the socket identified by the connection
     * _client -> _server. While delayed, the local_endpoint's send queue fills up
     * because the next async_write is not triggered until the completion fires.
     *
     * @return false, if the connection does not exist.
     **/
    [[nodiscard]] bool delay_sending(std::string const& _client, std::string const& _server, bool _delay,
                                     socket_role _role = socket_role::client);

    /**
     * Finds the UDP socket bound to @param _ep and delays its outgoing message processing.
     * @param _ep must be the sending endpoint.
     *
     * @return false, if no UDP socket matching _ep was found.
     **/
    [[nodiscard]] bool delay_boardnet_sending(boost::asio::ip::udp::endpoint const& _ep, bool _delay);

    /**
     * Ensures that a broken connection is not propagated, when the connected socket is closed.
     * The connection is identified by:
     * _client -> _server.
     * if _ignore_in_client is true, the _client socket will ignore closings of _server,
     * if _ignore_in_server is true, the _server socket will ignore closings of _client.
     *
     * Closing can later be triggered with disconnect()
     **/
    [[nodiscard]] bool set_ignore_inner_close(std::string const& _client, bool _ignore_in_client, std::string const& _server,
                                              bool _ignore_in_server);

    /**
     * Ensures that a async_receive will not fail, if the other socket disconnected.
     * This is helpful for simulating suspend sequences.
     * Note: This option is permanent to the connection and needs to be actively reset.
     * if ignore == true:
     *      if _role == client or unspecified -> client will ignore the error
     *      if _role == server or unspecified -> server will ignore the error
     **/
    void set_ignore_nothing_to_read_from(std::string const& _client, std::string const& _server, socket_role _role, bool _ignore);

    /**
     * searches for the _client -> _server connected sockets and demands from _client to block execution
     * for _client_block_time when close is invoked, equivalent for _server with _server_block_time.
     * @see fake_tcp_socket_handle::block_on_close_for() for further details.
     *
     * @return true, if all non nullopts could be forwarded
     **/
    [[nodiscard]] bool block_on_close_for(std::string const& _client, std::optional<std::chrono::milliseconds> _client_block_time,
                                          std::string const& _server, std::optional<std::chrono::milliseconds> _server_block_time);

    /**
     * Clears all received commands in the _server socket from the _client -> _server connection
     **/
    void clear_command_record(std::string const& _client, std::string const& _server);

    [[nodiscard]] bool setup_data_pipe(std::string const& _client, std::string const& _server, socket_role _applied_on,
                                       std::shared_ptr<data_pipe> const& _pipe);

    /**
     * Registers a data pipe gating the udp datagram flow from @p _sender to @p _receiver, matched
     * against the concrete addresses of every udp datagram passed to send_someip() -- independent
     * of bind/multicast-join order, since matching is address-data only and re-evaluated on every
     * send instead of being cached on a socket handle. Re-registering the exact same (@p _sender,
     * @p _receiver) tuple is rejected (@return false) rather than replacing the existing pipe --
     * see find_next_pipe()'s reliance on pipe identity/position never changing once registered.
     *
     * Ordering when multiple registered pipes apply to the same datagram:
     * Every applicable pipe is chained, in registration order -- not just the first match. A
     * datagram passes through each in turn; a CLOSED pipe holds it there until reopened, blocking
     * everything further down the chain. Registration order is the *only* thing that determines a
     * pipe's position -- not how broadly or narrowly its @p _sender/@p _receiver happen to be
     * constrained, and not whether the traffic turns out to be unicast or multicast: an
     * any()-sender pipe registered before a sender-scoped one runs first, an any()-sender pipe
     * registered after a sender-scoped one runs after it, exactly the same way for both transports
     * (see find_next_pipe() for unicast, find_towards_group_pipe() for multicast).
     *
     * Multicast has one further, unavoidable split: fanning out to the group's current members is
     * a separate, later phase (see route_multicast_datagram()), since that's the point a single
     * datagram genuinely becomes N separate deliveries -- there's no equivalent point for unicast.
     * Within that phase, multiple pipes registered for the *same* member still chain in
     * registration order too (see find_member_pipe()).
     *
     * Real multicast has no point-to-point channel to filter by original sender, so a @p _receiver
     * that unambiguously targets one specific group member (app_name_ set, endpoint_ a literal
     * multicast address) requires an unconstrained @p _sender (udp_party::any()); any other sender
     * is rejected outright (@return false) -- this combination could never be reached by the
     * per-member matching phase, whose own sender check requires udp_party::any() regardless. A
     * @p _receiver with app_name_ set but endpoint_ left unset is *not* rejected even with a
     * constrained @p _sender: it's simply a plain unicast rule (matched via find_next_pipe()),
     * which never reaches the multicast-only per-member phase either way.
     */
    [[nodiscard]] bool set_udp_data_pipe(udp_party _sender, udp_party _receiver, std::shared_ptr<data_pipe> const& _pipe);

    /**
     * Waits for _id to be received in the _client -> _server connection for _timeout amount of time.
     * @return false, if the _id was not received within time.
     **/
    [[nodiscard]] bool wait_for_command(std::string const& _client, std::string const& _server, protocol::id_e _id, socket_role _waiting,
                                        std::chrono::milliseconds _timeout = std::chrono::seconds(3));

    /**
     * Waits for _id to be the last received message in the _client -> _server connection for _timeout amount of time.
     * @return false, if the _id was not received within time.
     **/
    [[nodiscard]] bool wait_for_last_command(std::string const& _client, std::string const& _server, socket_role _waiting,
                                             protocol::id_e _id, std::chrono::milliseconds _timeout = std::chrono::seconds(3));

    /**
     * Watches for a drop on _client -> _server. Create before the trigger, then watch.wait().
     **/
    connection_drop_watch watch_connection_drop(std::string const& _client, std::string const& _server);

    /**
     * Set whether a write on a disconnected socket should result in a silent error, or a broken pipe
     */
    void set_ignore_broken_pipe(std::string const& _app_name, bool _set);

    /**
     * Called by a fake_tcp_socket_handle when a broken pipe situation occurs.
     * @return true, if the broken pipe should be ignored.
     **/
    [[nodiscard]] bool ignore_broken_pipe(fake_tcp_socket_handle const& _handle);

    /**
     * Configures the identity (uid/gid) to be reported as SO_PEERCRED-equivalent for UDS
     * connections to _app_name -- the fake UDS socket has no real peer credentials to read
     * (see fake_uds_socket::get_peer_credentials), so tests that need distinct, deterministic
     * local peer identities (e.g. to exercise identity-based security checks) configure them
     * here instead.
     **/
    void set_peer_identity(std::string const& _app_name, vsomeip_sec_client_t const& _identity);

    /**
     * Returns the identity configured via set_peer_identity() for _app_name, if any.
     **/
    [[nodiscard]] std::optional<vsomeip_sec_client_t> get_peer_identity(std::string const& _app_name) const;

    /**
     * associates a fake_tcp_socket_handle to a io_context and therefore to an app_name.
     **/
    void add_socket(std::weak_ptr<fake_socket_handle> _state, boost::asio::io_context* _io, socket_type _type);

    /**
     * associates a fake_netlink_connector to an io_context and therefore to an app_name.
     */
    void add_netlink_connector(std::weak_ptr<fake_netlink_connector> _connector, boost::asio::io_context* _io);

    /**
     * removes the fd from the internal map of fds.
     **/
    void remove(fd_t fd);

    /**
     * associates a fake_tcp_acceptor_handle to a io_context and therefore to an app_name.
     **/
    void add_acceptor(std::weak_ptr<fake_tcp_acceptor_handle> _state, boost::asio::io_context* _io, socket_type _type);

    /**
     * removes the fd from the internal map of fds.
     **/
    void remove_acceptor(fd_t _fd, boost::asio::ip::tcp::endpoint _ep);

    /**
     * removes the fd from the internal map of fds.
     **/
    void remove_acceptor(fd_t _fd, uds_endpoint _ep);

    /**
     * associates the fake_tcp_acceptor_handle to the endpoint. This allows fake_tcp_socket_handles
     * to try to connect to the acceptor.
     **/
    [[nodiscard]] bool bind_acceptor(boost::asio::ip::tcp::endpoint const& _ep, std::weak_ptr<fake_tcp_acceptor_handle> _state);

    /**
     * associates the fake_tcp_acceptor_handle to the endpoint. This allows fake_tcp_socket_handles
     * to try to connect to the acceptor.
     **/
    [[nodiscard]] bool bind_acceptor(uds_endpoint const& _ep, std::weak_ptr<fake_tcp_acceptor_handle> _state);

    /**
     **/
    [[nodiscard]] bool bind_socket(fake_tcp_socket_handle const& _handle, boost::asio::ip::tcp::endpoint const& _ep, fd_t _fd);

    [[nodiscard]] bool bind_socket(std::shared_ptr<fake_udp_socket_handle> _handle, boost::asio::ip::udp::endpoint const& _ep, fd_t _fd);

    /**
     * Searches for a fake_tcp_acceptor_handle @see socket_manager::bind_acceptor(),
     * and forwards the connect request from the passed in handle.
     **/
    void connect(boost::asio::ip::tcp::endpoint const& _ep, fake_tcp_socket_handle& _connecting, connect_handler _handler);

    /**
     * Searches for a fake_tcp_acceptor_handle @see socket_manager::bind_acceptor(),
     * and forwards the connect request from the passed in handle.
     **/
    void connect(uds_endpoint const& _ep, fake_tcp_socket_handle& _connecting, connect_handler _handler);

    /**
     * Helper to let the socket_manager know that some acceptor started to wait for connections.
     **/
    void awaiting();

    /**
     * Prepares a drop for the specific vsomeip command @param _id from @param _from towards @param _to, gives a future for when it happens
     *
     * NOTE: not composeable, difficut to use, take care..
     */
    std::future<protocol::id_e> drop_command_once(std::string const& _from, std::string const& _to, protocol::id_e _id);

    /**
     * Forces the delivery of payload @param _payload from @param _client to @param _server with vsomeip message parsing.
     * @param _target_role controls which side of the connection receives the injected data.
     */
    bool inject_command_tcp(std::string const& _client, std::string const& _server, std::vector<unsigned char>& _payload,
                            socket_role _target_role = socket_role::server);

    /**
     * Forces the delivery of payload @param _payload from @param _client to @param _server with no parsing
     */
    bool inject_message_tcp(std::string const& _client, std::string const& _server, std::vector<unsigned char>& _payload);

    /**
     * Forces the delivery of a payload @param _payload from @param _src to @param _dst via udp.
     */
    bool inject_message_udp(boost::asio::ip::udp::endpoint _src, boost::asio::ip::udp::endpoint _dst, std::vector<unsigned char>& _payload);

    /**
     * Forces the delivery of a payload @param _payload from @param _src to @param _dst via udp multicast.
     */
    bool inject_message_udp_multicast(boost::asio::ip::udp::endpoint _src, boost::asio::ip::udp::endpoint _dst,
                                      std::vector<unsigned char>& _payload);

    /**
     * Allows setting a custom vsomeip command controller @param _handler to be invoked every time a message
     * is parsed, enables the test to decide what can be delivered or to assert based on the payload.
     * The _sender argument specifies which messages to parse.
     * if _sender == client -> only parses messages from the client to the server
     * if _sender == server -> reverse
     * if _sender == unspecified -> both
     */
    void set_custom_command_handler(std::string const& _client, std::string const& _server, vsomeip_command_handler const& _handler,
                                    socket_role _sender = socket_role::unspecified);

    /**
     * Invoked by a connected socket upon closing the connection, if the connection
     * does no longer contain connected sockets connection drop will be notified
     **/
    void on_disconnect(std::string const& _one, std::string const& _two, socket_role _closing);

    /**
     * @brief Waits until @param _multicast group has at least @param _min_count sockets joined, or @param _timeout elapses.
     */
    [[nodiscard]] bool await_multicast_join(boost::asio::ip::address const& _multicast, size_t _min_count = 1,
                                            std::chrono::milliseconds _timeout = std::chrono::seconds(3));

    /**
     * @brief Waits until @param _multicast group has at most @param _max_count sockets joined, or @param _timeout elapses.
     */
    [[nodiscard]] bool await_multicast_leave(boost::asio::ip::address const& _multicast, size_t _max_count = 0,
                                             std::chrono::milliseconds _timeout = std::chrono::seconds(3));

    /**
     * @brief Adds member @param _fd to virtual multicast group @param _multicast.
     *
     * @param _multicast Multicast address to be joined.
     * @param _fd member to join group.
     * @param _app_name application name of member trying to join group.
     */
    void join_multicast_group(boost::asio::ip::address _multicast, fd_t _fd, std::string _app_name);

    /**
     * @brief Removes member @param _fd from virtual multicast group @param _multicast.
     *
     * @param _multicast Multicast address to be leaved.
     * @param _fd member to leave group.
     */
    void leave_multicast_group(boost::asio::ip::address _multicast, fd_t _fd);

    /**
     * if react_on_unassigned_udp_port_ == true,
     * this function returns false in case no unicast endpoint could be found
     * else,
     * always returns true
     *
     * Gated by any matching udp_pipe_rule (see set_udp_data_pipe()) -- this is what a real
     * socket's own outgoing send ends up calling.
     **/
    bool send_someip(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src, boost::asio::ip::udp::endpoint _dst);

    /**
     * The actual, uninstrumented udp delivery -- unicast lookup or multicast fan-out to every
     * joined fd, bypassing every udp_pipe_rule. Use this (not send_someip()) to inject synthetic
     * traffic that must land regardless of any gate a test has set up on the spoofed sender
     * endpoint, e.g. base_fake_socket_fixture::send_someip_sd_message().
     */
    bool deliver_udp_someip(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                            boost::asio::ip::udp::endpoint _dst);

    /*
     * Inserts an error into the next receive operation performed by the given endpoint.
     *
     * Returns `true` if successful.
     */
    [[nodiscard]] bool insert_udp_recv_error(const boost::asio::ip::udp::endpoint& _endpoint, boost::system::error_code _ec);

    /*
     * Inserts an error into the next send operation performed by the given endpoint.
     *
     * Returns `true` if successful.
     */
    [[nodiscard]] bool insert_udp_send_error(const boost::asio::ip::udp::endpoint& _endpoint, boost::system::error_code _ec);

    /**
     * @brief Set control flag to prevent application @param _router to join any multicast group.
     */
    void ignore_router_all_multicast_joins(std::string _router, bool _ignore);

    /**
     * Set the netlink connector state to the provided one by calling its handler.
     */
    void set_netlink_connector_state(std::string const& _client, fake_netlink_connector::state_e _state);

    /**
     * Allows connections to be re-established and communication unlocked to the provided ip address.
     * Only used for external connections
     */
    void allow_ip_address_to_external(boost::asio::ip::address _ip, bool _allow);

    /**
     * Called by a spin_detecting_timer of @param _io that keeps firing back to back.
     */
    void report_spinning_timer(boost::asio::io_context* _io);

    /**
     * Applications report_spinning_timer() was called for. Checked for every fake socket test by
     * base_fake_socket_fixture::TearDown().
     */
    [[nodiscard]] std::set<std::string> spinning_timer_apps() const;

    /**
     * Returns and removes from stashed_netconn_states_ the state for the netlink connector
     * saved for the provided io context
     */
    std::optional<fake_netlink_connector::state_e> extract_state(boost::asio::io_context* _io);

private:
    bool send_someip_to_multicast(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                                  boost::asio::ip::udp::endpoint _dst);
    bool send_someip_to_peer(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                             boost::asio::ip::udp::endpoint _dst);

    void flush_pipe(std::shared_ptr<data_pipe> const& _pipe);
    bool deliver_udp_to_peer(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint _src,
                             boost::asio::ip::udp::endpoint _dst, std::shared_ptr<fake_socket_handle>& _shared_handle,
                             std::scoped_lock<std::mutex> const& _lock);

    std::shared_ptr<data_pipe> find_next_pipe(std::shared_ptr<data_pipe> const& _last, boost::asio::ip::udp::endpoint _src,
                                              boost::asio::ip::udp::endpoint _dst, std::scoped_lock<std::mutex> const& _lock,
                                              std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive) const;

    // Only 2 rule shapes are valid for multicast traffic (a constrained sender together with a receiver
    // naming one specific member is rejected by set_udp_data_pipe(), since real multicast has no
    // point-to-point channel to narrow a per-recipient receiver by sender): "towards the group" (receiver
    // unconstrained, sender any() or scoped -- these are one combined category, not two separate stages, so
    // a unicast and a multicast send apply the same overlapping rules in the same registration order) and
    // "per member" (any sender, receiver naming one member). _last resumes the search just past it, exactly
    // like find_next_pipe(), so multiple distinct rules sharing a shape chain in registration order too.
    std::shared_ptr<data_pipe> find_towards_group_pipe(boost::asio::ip::udp::endpoint const& _src,
                                                       boost::asio::ip::udp::endpoint const& _dst, std::shared_ptr<data_pipe> const& _last,
                                                       std::scoped_lock<std::mutex> const& _lock,
                                                       std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive) const;
    std::shared_ptr<data_pipe> find_member_pipe(std::string const& _app_name, boost::asio::ip::udp::endpoint const& _dst,
                                                std::shared_ptr<data_pipe> const& _last, std::scoped_lock<std::mutex> const& _lock) const;

    /// Returns the receiver_.app_name_ of the rule owning _pipe, if any -- set means _pipe is a per-member
    /// rule, unset means it's a towards-the-group rule (or _pipe is no longer registered at all).
    std::optional<std::string> find_rule_receiver_app_name(std::shared_ptr<data_pipe> const& _pipe,
                                                           std::scoped_lock<std::mutex> const& _lock) const;

    /// Continues a multicast delivery after _last (nullptr for a fresh send) just released it: checks the next
    /// towards-the-group stage, then fans out to the group's *current* members once both are exhausted. Newly
    /// gated pipes are appended to _next_pipes for the caller to flush once mtx_ is released.
    void route_multicast_datagram(std::shared_ptr<data_pipe> const& _last, std::vector<unsigned char> const& _buffer,
                                  boost::asio::ip::udp::endpoint const& _src, boost::asio::ip::udp::endpoint const& _dst,
                                  std::scoped_lock<std::mutex> const& _lock, std::vector<std::shared_ptr<data_pipe>>& _next_pipes,
                                  std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive);

    void fan_out_to_multicast_members(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint const& _src,
                                      boost::asio::ip::udp::endpoint const& _dst, std::scoped_lock<std::mutex> const& _lock,
                                      std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive,
                                      std::vector<std::shared_ptr<data_pipe>>& _next_pipes);

    /// Terminal step of the per-member stage: delivers straight to _app_name's *current* handle, if still present.
    void deliver_to_multicast_member(std::vector<unsigned char> const& _buffer, boost::asio::ip::udp::endpoint const& _src,
                                     boost::asio::ip::udp::endpoint const& _dst, std::string const& _app_name,
                                     std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive,
                                     std::scoped_lock<std::mutex> const& _lock);

    void add_fd(boost::asio::io_context* _io, fd_t _fd, char const* _type);

    std::shared_ptr<app_connection> get_or_create_connection(std::string const& _client, std::string const& _server);

    struct udp_pipe_rule {
        udp_party sender_;
        udp_party receiver_;
        std::shared_ptr<data_pipe> pipe_;
    };

    /// A connection attempt parked by hold_connections(), completed by release_held_connections().
    struct held_connection {
        boost::asio::ip::tcp::endpoint endpoint_;
        std::weak_ptr<fake_socket_handle> socket_;
        connect_handler handler_;
    };

    /// Must be called with mtx_ held. Returns the app name owning the socket bound to _ep, if any.
    /// The resolved handle is appended to _keep_alive, which the caller must declare before taking
    /// mtx_: cannot hold mtx_ while destroying handle!
    std::optional<std::string> resolve_udp_app_unlocked(boost::asio::ip::udp::endpoint const& _ep,
                                                        std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive) const;

    /// Returns every currently-joined member of the multicast group @p _dst.address(), or an empty
    /// vector (with @p _blocked set) if @p _src/@p _dst is currently address-blocked.
    std::vector<std::shared_ptr<fake_udp_socket_handle>>
    resolve_multicast_group(boost::asio::ip::udp::endpoint const& _src, boost::asio::ip::udp::endpoint const& _dst, bool& _blocked);

    /// Returns every currently-joined member of the multicast group @p _address.
    std::vector<std::shared_ptr<fake_udp_socket_handle>> find_multicast_members(boost::asio::ip::address const& _address,
                                                                                std::scoped_lock<std::mutex> const& _lock) const;

    /// Returns the currently-joined multicast member owned by @p _app_name, if any.
    std::shared_ptr<fake_udp_socket_handle> find_multicast_member(boost::asio::ip::address const& _address, std::string const& _app_name,
                                                                  std::vector<std::shared_ptr<fake_socket_handle>>& _keep_alive,
                                                                  std::scoped_lock<std::mutex> const& _lock) const;

    mutable std::mutex mtx_;
    bool react_on_unassigned_udp_port_{false};
    std::condition_variable connectable_cv_;
    std::condition_variable multicast_join_cv_;
    std::atomic<fd_t> next_fd_{1};
    std::map<fd_t, std::weak_ptr<fake_socket_handle>> fd_to_handle_;
    std::map<fd_t, std::weak_ptr<fake_tcp_acceptor_handle>> fd_to_acceptor_states_;
    std::map<boost::asio::ip::tcp::endpoint, std::weak_ptr<fake_tcp_acceptor_handle>> ep_to_acceptor_states_;
    std::map<uds_endpoint, std::weak_ptr<fake_tcp_acceptor_handle>> uds_to_acceptor_states_;
    std::map<std::string, boost::asio::io_context*> name_to_context_;
    std::map<boost::asio::io_context*, std::string> context_to_name_;
    std::map<boost::asio::io_context*, std::vector<fd_t>> context_to_fd_;
    std::map<std::string, size_t> connection_name_to_connection_count_;
    std::map<std::string, std::shared_ptr<app_connection>> connections_;
    std::map<boost::asio::io_context*, std::weak_ptr<fake_netlink_connector>> context_to_netlink_conn_;
    std::map<std::string, fake_netlink_connector::state_e> stashed_netconn_states_;
    // these timers are not supposed to ever expire.
    // Instead the callback lifetime of these timers ensures that
    // the socket_manager will be notified once the io_context is destroyed,
    // which is then used to ensure that the referenced io_context (that is now invalid),
    // is no longer used to schedule any other task.
    std::map<boost::asio::io_context*, std::unique_ptr<boost::asio::steady_timer>> timers_;

    std::map<std::string, vsomeip_sec_client_t> app_name_to_identity_;
    std::map<std::string, size_t> app_name_to_ignore_connections_count_;
    std::map<std::string, std::vector<boost::system::error_code>> app_to_next_connection_errors_;
    std::map<boost::asio::ip::address, std::set<fd_t>> multicast_to_fds_;
    std::map<boost::asio::ip::tcp::endpoint, fd_t> endpoint_tcp_to_fd_;
    std::map<boost::asio::ip::udp::endpoint, fd_t> endpoint_udp_to_fd_;
    std::map<std::string, std::set<std::pair<boost::asio::ip::udp::endpoint, fd_t>>> binded_multicast_endpoints_;
    // persisted delay state per sending endpoint; applied immediately if already bound, or on bind
    // otherwise
    std::map<boost::asio::ip::udp::endpoint, bool> udp_sending_delay_;
    std::map<boost::asio::ip::address, bool> block_udp_messages_;
    std::vector<udp_pipe_rule> udp_pipe_rules_;
    std::set<std::string> connections_to_ignore_;
    std::set<boost::asio::ip::tcp::endpoint> connections_to_hold_;
    std::map<boost::asio::ip::tcp::endpoint, std::vector<held_connection>> held_connections_;
    std::condition_variable held_connections_cv_;
    std::set<boost::asio::ip::address> ignored_networks_;
    std::set<std::string> fail_on_bind_;
    std::set<std::string> fail_on_uds_bind_;
    std::set<port_t> fail_on_udp_port_bind_;
    std::set<port_t> fail_on_tcp_port_bind_;
    std::set<std::string> ignore_broken_pipe_;
    std::set<std::string> ignore_all_multicast_joins_;
    std::set<std::string> spinning_timer_apps_;
};
}

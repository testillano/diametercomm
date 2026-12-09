/*
 ___________________________________________________________________________
|                                                                           |
|      _ _                      _                                           |
|   __| (_) __ _ _ __ ___   ___| |_ ___ _ __ ___ ___  _ __ ___  _ __ ___    |
|  / _` | |/ _` | '_ ` _ \ / _ \ __/ _ \ '__/ __/ _ \| '_ ` _ \| '_ ` _ \   |
| | (_| | | (_| | | | | | |  __/ ||  __/ | | (_| (_) | | | | | | | | | | |  |
|  \__,_|_|\__,_|_| |_| |_|\___|\__\___|_|  \___\___/|_| |_| |_|_| |_| |_|  |
|                                                                           |
|___________________________________________________________________________|

C++ DIAMETER COMMUNICATIONS LIBRARY
https://github.com/testillano/diametercomm

Licensed under the MIT License <http://opensource.org/licenses/MIT>.
SPDX-License-Identifier: MIT
Copyright (c) 2024 Eduardo Ramos
*/

/**
 * @file Peer.hpp
 * @brief Diameter peer state machine with automatic base protocol handling.
 *
 * Manages the lifecycle of a Diameter peer connection:
 * - CER/CEA capability exchange (connection establishment)
 * - DWR/DWA device watchdog (keepalive and failure detection, RFC 3539)
 * - DPR/DPA disconnect peer (graceful shutdown)
 * - Hop-by-hop and end-to-end identifier generation
 * - Application message dispatch via callback
 *
 * The Peer owns a PeerConnection and handles base protocol messages (command
 * codes 257, 280, 282) automatically. Non-base messages are delivered to the
 * application through the RequestCallback.
 *
 * @see PeerConnection for the transport layer
 * @see DiameterServer for multi-peer server management
 * @see DiameterClient for client-side correlation and reconnection
 */

#pragma once

#include <atomic>
#include <boost/asio.hpp>
#include <cstdint>
#include <ert/diametercomm/PeerConnection.hpp>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ert {
namespace diametercomm {

/**
 * Diameter peer state machine.
 *
 * Manages the lifecycle of a Diameter peer connection including:
 * - CER/CEA capability exchange (connection establishment)
 * - DWR/DWA device watchdog (keepalive and failure detection, RFC 3539)
 * - DPR/DPA disconnect peer (graceful shutdown)
 * - Hop-by-hop / end-to-end ID generation
 *
 * The Peer owns a PeerConnection and handles base protocol messages
 * automatically. Application-level messages (non-base) are delivered
 * to the onRequest callback.
 *
 * RFC 6733 base protocol command codes:
 *   CER/CEA = 257 (Capabilities-Exchange)
 *   DWR/DWA = 280 (Device-Watchdog)
 *   DPR/DPA = 282 (Disconnect-Peer)
 */
class Peer : public std::enable_shared_from_this<Peer> {
   public:
    using Buffer = std::vector<uint8_t>;

    enum class State {
        Closed,   // No connection or connection lost
        WaitCEA,  // Client: CER sent, waiting for CEA
        WaitCER,  // Server: accepted connection, waiting for CER
        Open,     // Capability exchange done, ready for traffic
        Closing   // DPR sent, waiting for DPA
    };

    /**
     * Configuration for the peer.
     */
    struct Config {
        std::string originHost;                // Origin-Host for CER/CEA
        std::string originRealm;               // Origin-Realm for CER/CEA
        std::string hostIpAddress{"0.0.0.0"};  // Host-IP-Address for CER/CEA
        uint32_t vendorId{0};                  // Vendor-Id for CER/CEA
        std::string productName{"h2diagent"};  // Product-Name for CER/CEA
        uint32_t watchdogIntervalSec{30};      // DWR interval (0 = disabled)
        std::vector<uint32_t> applicationIds;  // Supported applications (advertised in CER/CEA)
        TlsConfig tls;                         // TLS/TCP security (disabled by default; TCP only)
        // Local source address to bind the OUTBOUND client connection to.
        //   - empty (default): auto-derive the egress source toward the peer
        //     (the `src` of `ip route get <peer>`); the SCTP INIT then advertises
        //     only that address.
        //   - non-empty: explicit override to PIN a specific egress address (e.g.
        //     when the default route picks an interface the peer will not answer).
        // For SCTP this single-homes the association, avoiding advertisement of
        // non-routable local interfaces (docker0, bridges) that would stall the
        // handshake in COOKIE_WAIT. See PeerConnection::asyncConnect for details.
        // Kept after the fields above to preserve positional aggregate initializers.
        std::string localAddress;
        // Extra AVPs appended verbatim to the CER (client side) / CEA (server side)
        // after the ones built from this config (Origin-Host, Origin-Realm,
        // Host-IP-Address, Vendor-Id, Product-Name, Auth-Application-Id; the CEA
        // also Result-Code). Already encoded AVPs, each one padded to 4 bytes (as
        // an encoder writes them), e.g. Supported-Vendor-Id or Firmware-Revision.
        // Empty (default): only the built ones. The content is not checked: the
        // caller must not repeat a built AVP.
        std::vector<uint8_t> extraCerAvps;
        std::vector<uint8_t> extraCeaAvps;
        // Result-Code of the CEA answered (server side), for negative capabilities
        // exchange tests: 2001 (default) opens the peer; any other code is sent and
        // the connection is closed (RFC 6733 5.3); a negative value sends no CEA at
        // all (the peer stays in WaitCER until the remote side gives up).
        int32_t ceaResultCode{2001};
        // SCTP association options (heartbeat interval, path max retransmissions,
        // primary peer address; see Sctp.hpp). Ignored for TCP. localAddress may be
        // a comma separated list for a multihomed client (and the client host a
        // list of peer addresses, see PeerConnection::asyncConnect).
        SctpOptions sctp;
        // Watchdog failure detection (RFC 3539, client side, where the DWRs are
        // sent): the connection is closed when this many consecutive DWRs got no
        // answer, i.e. no message at all was received from the peer between them
        // (any message counts as an answer). With the interval Tw, a peer that
        // goes mute is given up after about (N + 1) x Tw. Closing it lets the
        // client reconnect, instead of waiting for the transport (SCTP may keep
        // a dead association for minutes). 0 = never close (keepalive only).
        uint32_t watchdogMaxUnanswered{2};
    };

    /**
     * Callback for application-level messages (non-base protocol).
     * The peer has already validated the message and it's in Open state.
     */
    using RequestCallback = std::function<void(std::shared_ptr<Peer>, Buffer&&)>;

    /**
     * Callback for state changes.
     */
    using StateCallback = std::function<void(std::shared_ptr<Peer>, State)>;

    /**
     * Create a client-side peer (will send CER after connect).
     * @param transport Transport for the outbound connection (default: TCP).
     */
    Peer(boost::asio::io_context& io, const Config& config, Transport transport = Transport::TCP);

    /**
     * Create a server-side peer (will wait for CER after accept).
     */
    Peer(std::shared_ptr<PeerConnection> connection, boost::asio::io_context& io, const Config& config);

    ~Peer();

    // Non-copyable
    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;

    /**
     * Client-side: connect to remote peer and initiate CER/CEA.
     */
    void connect(const std::string& host, uint16_t port);

    /**
     * Server-side: start the peer (begin reading, wait for CER).
     */
    void start();

    /**
     * Send an application-level Diameter message.
     * Automatically sets hop-by-hop and end-to-end IDs if they are zero.
     * Returns false if peer is not in Open state.
     */
    bool send(Buffer msg);

    /**
     * Initiate graceful disconnect (send DPR, wait for DPA).
     */
    void disconnect(uint32_t disconnectCause = 0);

    /**
     * Force close (no DPR/DPA exchange).
     */
    void close();

    // --- Accessors ---
    State state() const { return state_.load(); }
    const std::string& remoteOriginHost() const { return remoteOriginHost_; }
    const std::string& remoteOriginRealm() const { return remoteOriginRealm_; }
    // Connection endpoints ("<address>:<port>"; "<closed>" / "<unknown>" when not
    // connected) and transport, for diagnostics (e.g. an admin peers listing).
    std::string localEndpoint() const { return connection_->localEndpoint(); }
    std::string remoteEndpoint() const { return connection_->remoteEndpoint(); }
    // SCTP: peer addresses (paths) with their state, and local addresses (empty for TCP)
    std::vector<sctp::PathInfo> sctpPaths() const { return connection_->sctpPaths(); }
    std::vector<std::string> sctpLocalAddresses() const { return connection_->sctpLocalAddresses(); }
    Transport transport() const { return connection_->transport(); }

    // --- Base protocol fault injection (tests) ---
    // Muted watchdog: the DWRs received are not answered and none is sent (a silent
    // peer for the remote watchdog), until unmuted. Any thread.
    void setWatchdogMuted(bool muted) {
        watchdogMuted_ = muted;
        if (!muted) watchdogUnanswered_ = 0;  // failure detection starts over
    }
    bool watchdogMuted() const { return watchdogMuted_.load(); }
    // Hop-by-Hop: per-connection sequence (this Peer), randomly seeded.
    uint32_t nextHopByHop() { return hopByHop_.fetch_add(1); }
    // End-to-End: node-wide sequence shared by all Peers of this process
    // (RFC 6733: set once by the originator, unique per node, not per hop).
    uint32_t nextEndToEnd() { return nodeEndToEnd_.fetch_add(1); }

    // --- Callbacks ---
    void setRequestCallback(RequestCallback cb) { onRequest_ = std::move(cb); }
    void setStateCallback(StateCallback cb) { onState_ = std::move(cb); }

    // --- Access underlying socket (for acceptor usage in server mode) ---
    boost::asio::ip::tcp::socket& socket() { return connection_->socket(); }

   private:
    // Message handling
    void onMessage(Buffer&& msg);
    void onError(const boost::system::error_code& ec);

    // Base protocol handlers
    void handleCER(const Buffer& msg);
    void handleCEA(const Buffer& msg);
    void handleDWR(const Buffer& msg);
    void handleDWA(const Buffer& msg);
    void handleDPR(const Buffer& msg);
    void handleDPA(const Buffer& msg);

    // Base protocol message builders
    Buffer buildCER() const;
    Buffer buildCEA(const Buffer& cer) const;
    Buffer buildDWR();
    Buffer buildDWA(const Buffer& dwr) const;
    Buffer buildDPA(const Buffer& dpr) const;

    // Watchdog timer: armed and fired on the connection strand; stopWatchdog()
    // may be called from any thread (posts the cancel to the strand).
    void startWatchdog();
    void stopWatchdog();

    // State management
    void setState(State newState);

    // Header helpers
    static uint32_t extractCommandCode(const Buffer& msg);
    static bool isRequest(const Buffer& msg);
    static uint32_t extractHopByHop(const Buffer& msg);
    static uint32_t extractEndToEnd(const Buffer& msg);
    static void setHopByHop(Buffer& msg, uint32_t hbh);
    static void setEndToEnd(Buffer& msg, uint32_t e2e);

    // Members
    boost::asio::io_context& io_;
    std::shared_ptr<PeerConnection> connection_;
    Config config_;
    // Read from any thread (send/isReady); each transition fires once.
    std::atomic<State> state_{State::Closed};

    // Hop-by-Hop is per-connection (per Peer); End-to-End is node-wide (shared
    // across all Peers of this process), per RFC 6733.
    std::atomic<uint32_t> hopByHop_{0};
    static std::atomic<uint32_t> nodeEndToEnd_;

    boost::asio::steady_timer watchdogTimer_;
    std::atomic<bool> watchdogMuted_{false};
    // Consecutive DWRs sent with no message received since (reset by any message).
    std::atomic<uint32_t> watchdogUnanswered_{0};

    std::string remoteOriginHost_;
    std::string remoteOriginRealm_;

    RequestCallback onRequest_;
    StateCallback onState_;
};

}  // namespace diametercomm
}  // namespace ert

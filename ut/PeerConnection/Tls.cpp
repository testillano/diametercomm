// TLS/TCP handshake tests for the server role: server authentication only
// (default) and mutual TLS (verifyPeer + caFile: the client certificate is
// required and must be signed by the CA). They run a real handshake on
// loopback with throwaway certificates made by the openssl CLI (skipped when
// it is not available). The verdict is taken on the server side: with TLS 1.3
// the client may finish its handshake before the server rejects its
// certificate, so the client view alone does not tell a refusal.

#include <gtest/gtest.h>
#include <stdlib.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ert/diametercomm/PeerConnection.hpp>
#include <memory>
#include <string>
#include <thread>

using namespace ert::diametercomm;

namespace {

// Server handshake outcome as seen by the server.
enum class Outcome { Accepted, Refused, Timeout };

// Throwaway PKI in a temporary directory: a CA, a server and a client
// certificate signed by it, and a self-signed "rogue" client certificate.
class Pki {
   public:
    Pki() {
        char dirTemplate[] = "/tmp/dcomm-mtls-XXXXXX";
        const char* dir = ::mkdtemp(dirTemplate);
        if (dir == nullptr) return;
        dir_ = dir;
        ok_ = run("openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=test-ca -days 1 -keyout " + path("ca.key") +
                  " -out " + path("ca.crt")) &&
              signed_by_ca("server") && signed_by_ca("client") &&
              run("openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=rogue -days 1 -keyout " + path("rogue.key") +
                  " -out " + path("rogue.crt"));
    }
    ~Pki() {
        if (!dir_.empty()) std::system(("rm -rf " + dir_).c_str());
    }
    bool ok() const { return ok_; }
    std::string path(const std::string& file) const { return dir_ + "/" + file; }

   private:
    static bool run(const std::string& cmd) { return std::system((cmd + " >/dev/null 2>&1").c_str()) == 0; }
    bool signed_by_ca(const std::string& name) const {
        return run("openssl req -newkey rsa:2048 -nodes -subj /CN=" + name + " -keyout " + path(name + ".key") +
                   " -out " + path(name + ".csr")) &&
               run("openssl x509 -req -in " + path(name + ".csr") + " -CA " + path("ca.crt") + " -CAkey " +
                   path("ca.key") + " -CAcreateserial -days 1 -out " + path(name + ".crt"));
    }
    std::string dir_;
    bool ok_{false};
};

// One handshake between a PeerConnection server and client on loopback.
Outcome handshake(const TlsConfig& serverTls, const TlsConfig& clientTls) {
    boost::asio::io_context io;
    auto work = boost::asio::make_work_guard(io);
    boost::asio::ip::tcp::acceptor acceptor(io, {boost::asio::ip::make_address("127.0.0.1"), 0});
    const uint16_t port = acceptor.local_endpoint().port();
    auto serverCtx = PeerConnection::makeServerContext(serverTls);

    std::atomic<int> outcome{-1};  // -1 pending, else Outcome
    std::shared_ptr<PeerConnection> server;
    auto sock = std::make_shared<boost::asio::ip::tcp::socket>(io);
    acceptor.async_accept(*sock, [&](const boost::system::error_code& ec) {
        if (ec) return;
        server = std::make_shared<PeerConnection>(std::move(*sock));
        server->enableTls(serverCtx, /*server*/ true);
        server->asyncHandshakeServer(
            [&]() { outcome = static_cast<int>(Outcome::Accepted); },
            [&](const boost::system::error_code&) { outcome = static_cast<int>(Outcome::Refused); });
    });

    auto client = std::make_shared<PeerConnection>(io);
    client->enableTls(PeerConnection::makeClientContext(clientTls), /*server*/ false);
    client->asyncConnect("127.0.0.1", port, []() {}, [](const boost::system::error_code&) {});

    std::thread ioThread([&]() { io.run(); });
    for (int i = 0; i < 400 && outcome < 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));

    // Tear down on the io thread side: close both ends, then stop.
    boost::asio::post(io, [&]() {
        if (server) server->close();
        client->close();
        acceptor.close();
    });
    work.reset();
    io.stop();
    ioThread.join();
    return outcome < 0 ? Outcome::Timeout : static_cast<Outcome>(outcome.load());
}

TlsConfig serverConfig(const Pki& pki, bool requireClientCert) {
    TlsConfig tls;
    tls.enabled = true;
    tls.certFile = pki.path("server.crt");
    tls.keyFile = pki.path("server.key");
    if (requireClientCert) {
        tls.caFile = pki.path("ca.crt");
        tls.verifyPeer = true;
    }
    return tls;
}

TlsConfig clientConfig(const Pki& pki, const std::string& certName) {
    TlsConfig tls;
    tls.enabled = true;
    if (!certName.empty()) {
        tls.certFile = pki.path(certName + ".crt");
        tls.keyFile = pki.path(certName + ".key");
    }
    return tls;
}

}  // namespace

class PeerConnectionTls_test : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!pki_.ok()) GTEST_SKIP() << "openssl CLI not available";
    }
    Pki pki_;
};

// Default server (no CA): server authentication only, a client without a
// certificate is accepted.
TEST_F(PeerConnectionTls_test, ServerAuthOnlyAcceptsClientWithoutCertificate) {
    EXPECT_EQ(handshake(serverConfig(pki_, false), clientConfig(pki_, "")), Outcome::Accepted);
}

// mTLS: a client certificate signed by the CA is accepted.
TEST_F(PeerConnectionTls_test, MutualTlsAcceptsClientSignedByCa) {
    EXPECT_EQ(handshake(serverConfig(pki_, true), clientConfig(pki_, "client")), Outcome::Accepted);
}

// mTLS: a client without a certificate is refused (verify_fail_if_no_peer_cert).
TEST_F(PeerConnectionTls_test, MutualTlsRefusesClientWithoutCertificate) {
    EXPECT_EQ(handshake(serverConfig(pki_, true), clientConfig(pki_, "")), Outcome::Refused);
}

// mTLS: a client certificate not signed by the CA is refused.
TEST_F(PeerConnectionTls_test, MutualTlsRefusesClientSignedByAnotherCa) {
    EXPECT_EQ(handshake(serverConfig(pki_, true), clientConfig(pki_, "rogue")), Outcome::Refused);
}

// verifyPeer without a CA keeps server authentication only (documented rule:
// verification needs both), so a client without a certificate is accepted.
TEST_F(PeerConnectionTls_test, VerifyPeerWithoutCaKeepsServerAuthOnly) {
    TlsConfig tls = serverConfig(pki_, false);
    tls.verifyPeer = true;
    EXPECT_EQ(handshake(tls, clientConfig(pki_, "")), Outcome::Accepted);
}

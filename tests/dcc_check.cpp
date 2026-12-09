#include "irc/dcc.hpp"
#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <openssl/ssl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace blast;
using namespace std::chrono_literals;

namespace {
struct Workspace {
    fs::path root;
    Workspace() {
        char tmp[] = "/tmp/blastirc-dcc-check.XXXXXX";
        const auto *created = mkdtemp(tmp);
        assert(created);
        root = created;
    }
    ~Workspace() { fs::remove_all(root); }
};

void put(const fs::path &path, const std::string &text) {
    std::ofstream out(path, std::ios::binary);
    out.write(text.data(), text.size());
    assert(out.good());
}
std::string get(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

template <class Condition> dcc::Progress until(dcc::Worker &worker, Condition predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (std::chrono::steady_clock::now() < deadline) {
        auto state = worker.poll();
        if (state.done || predicate(state)) return state;
        std::this_thread::sleep_for(2ms);
    }
    assert(false && "loopback transfer did not settle");
    return {};
}
dcc::Progress done(dcc::Worker &worker) {
    return until(worker, [](const auto &) { return false; });
}
std::uint16_t port(dcc::Worker &worker) {
    auto state = until(worker, [](const auto &p) { return p.port != 0; });
    assert(!state.done && state.port);
    return state.port;
}

void protocol() {
    const auto p = dcc::parse("\1DCC SSEND \"report 1.txt\" 2130706433 41002 4294967300\1");
    assert(p && p->verb == dcc::Verb::Send && p->secure && p->address == "127.0.0.1" &&
           p->port == 41002 && p->size == 4294967300ULL && p->name == "report 1.txt");
    assert(dcc::wire(*p) == "\1DCC SSEND \"report 1.txt\" 2130706433 41002 4294967300\1");
    const auto resume = dcc::parse("\1DCC RESUME \"report 1.txt\" 0 122 42\1");
    assert(resume && resume->verb == dcc::Verb::Resume && resume->port == 0 && resume->size == 122 &&
           resume->token == "42");
    assert(dcc::parse("\1DCC SSEND file 16843009 0 10 42\1")->token == "42");
    assert(dcc::parse("\1DCC SRSEND file 10\1")->secure);
    assert(dcc::parse("\1DCC SRECV file ::1 1234 4\1")->address == "::1");
    for (const auto *unsafe : {"\1DCC SEND ../hidden 2130706433 1 4\1", "\1DCC SEND .. 2130706433 1 4\1",
                              "\1DCC SEND dir\\file 2130706433 1 4\1", "\1DCC SEND file localhost 1 4\1",
                              "\1DCC SEND file 4294967296 1 4\1", "\1DCC SEND file 2130706433 65536 4\1",
                              "\1DCC SEND file 2130706433 0 4\1", "\1DCC SEND file 2130706433 1 68719476737\1",
                              "\1DCC SEND file 2130706433 1 4 5 extra\1", "\1DCC CHAT chat 2130706433 5\1",
                              "\1DCC SEND file 0 1 4\1", "\1DCC SEND file 224.0.0.1 1 4\1"})
        assert(!dcc::parse(unsafe));
    for (const auto *restricted : {"2130706433", "10.1.2.3", "100.64.0.1", "169.254.1.2",
                                  "172.31.0.1", "192.168.0.1", "198.18.0.1", "203.0.113.1",
                                  "::1", "fc00::1", "2001:db8::1", "2002:7f00:1::1", "3fff::1"})
        assert(dcc::numericAddress(restricted) && !dcc::publicAddress(restricted));
    for (const auto *publicIp : {"8.8.8.8", "134744072", "172.32.0.1", "2606:4700::1111"})
        assert(dcc::publicAddress(publicIp));
    assert(!dcc::publicAddress("::ffff:127.0.0.1") && !dcc::numericAddress("255.0.0.1"));
}

void loopback(bool secure, bool reverse) {
    Workspace workspace;
    const auto source = workspace.root / "source.bin";
    const auto downloads = workspace.root / "downloads";
    fs::create_directory(downloads);
    std::string data;
    for (int i = 0; i < 81955; ++i) data += static_cast<char>(i % 251);
    put(source, data);
    put(downloads / "report.bin", "untouched");
    dcc::Job send{true, !reverse, secure, source, "report.bin", "127.0.0.1", 0, data.size(), 0,
                  *inspectUploadFile(source), {}};
    dcc::Job recv{false, reverse, secure, downloads, "report.bin", "127.0.0.1", 0, data.size(), 0,
                  {}, {}};
    auto &listening = reverse ? recv : send;
    listening.firstPeer = true;
    listening.expectedPeer = "127.0.0.1";
    (reverse ? send : recv).approvedEndpoint = true;
    auto listener = std::make_unique<dcc::Worker>(reverse ? recv : send);
    (reverse ? send : recv).port = port(*listener);
    assert(!fs::exists(downloads / "report.bin (1)"));
    assert(listener->signalReceipt()(dcc::Signal::Written));
    auto connector = std::make_unique<dcc::Worker>(reverse ? send : recv);
    const auto listenerResult = done(*listener), connectorResult = done(*connector);
    assert(listenerResult.error.empty() && connectorResult.error.empty());
    assert(listenerResult.bytes == data.size() && connectorResult.bytes == data.size());
    if (secure) {
        assert(listenerResult.tls.starts_with("TLSv1."));
        assert(listenerResult.tls == connectorResult.tls);
    } else assert(listenerResult.tls.empty() && connectorResult.tls.empty());
    const auto &received = reverse ? listenerResult : connectorResult;
    assert(received.savedName == "report.bin (1)");
    assert(get(downloads / "report.bin") == "untouched");
    assert(get(downloads / received.savedName) == data);
    struct stat s{};
    assert(stat((downloads / received.savedName).c_str(), &s) == 0 && (s.st_mode & 0777) == 0600);
}

void resumePartial() {
    Workspace workspace;
    const auto source = workspace.root / "original";
    const auto downloads = workspace.root / "downloads";
    fs::create_directory(downloads);
    const std::string prefix = "known partial bytes", data = prefix + " and the rest of the file";
    put(source, prefix);
    dcc::Job send{true, true, false, source, "resume.txt", "127.0.0.1", 0, prefix.size(), 0,
                  *inspectUploadFile(source), {}};
    dcc::Job recv{false, false, false, downloads, "resume.txt", "127.0.0.1", 0, data.size(), 0, {}, {}};
    send.firstPeer = recv.approvedEndpoint = true;
    send.expectedPeer = "127.0.0.1";
    auto sender = std::make_unique<dcc::Worker>(send);
    recv.port = port(*sender);
    assert(sender->signalReceipt()(dcc::Signal::Written));
    dcc::Worker interrupted(recv);
    const auto sent = done(*sender), partial = done(interrupted);
    assert(sent.error.empty() && !partial.error.empty() && partial.partial && partial.bytes == prefix.size());
    assert(!fs::exists(downloads / "resume.txt"));
    sender.reset();
    put(source, data);
    send.size = data.size();
    send.identity = *inspectUploadFile(source);
    sender = std::make_unique<dcc::Worker>(send);
    recv.port = port(*sender);
    recv.partial = partial.partial;
    recv.offset = partial.bytes;
    assert(sender->signalReceipt()(dcc::Signal::Written));
    assert(sender->resumeAt(recv.offset));
    dcc::Worker resumed(recv);
    const auto finished = done(resumed);
    assert(finished.error.empty() && done(*sender).error.empty() && get(downloads / "resume.txt") == data);
}

void noDowngradeAndCancel() {
    Workspace workspace;
    const auto source = workspace.root / "source";
    const auto downloads = workspace.root / "downloads";
    fs::create_directory(downloads);
    const auto data = std::string(32, 't');
    put(source, data);
    dcc::Job send{true, true, false, source, "safe.bin", "127.0.0.1", 0, data.size(), 0,
                  *inspectUploadFile(source), {}};
    send.firstPeer = true;
    send.expectedPeer = "127.0.0.1";
    dcc::Worker sender(send);
    const auto listenerPort = port(sender);
    assert(sender.signalReceipt()(dcc::Signal::Written));
    dcc::Worker receiver({false, false, true, downloads, "safe.bin", "127.0.0.1", listenerPort,
                          data.size(), 0, {}, {}, false, false, true});
    const auto failed = done(receiver);
    assert(failed.error.find("no plaintext fallback") != std::string::npos && failed.bytes == 0);
    assert(!done(sender).error.empty() && !fs::exists(downloads / "safe.bin"));
    send.secure = true;
    dcc::Worker listening(send);
    port(listening);
    assert(!listening.rejectWhileWaiting());
    assert(listening.signalReceipt()(dcc::Signal::Written));
    assert(listening.rejectWhileWaiting() && !listening.rejectWhileWaiting());
    assert(done(listening).error == "Canceled");
    fs::create_symlink(source, workspace.root / "symlink");
    send.path = workspace.root / "symlink";
    dcc::Worker unsafe(send);
    assert(!done(unsafe).error.empty() && unsafe.poll().port == 0);
}

void anonymousTlsPeer() {
    Workspace workspace;
    const auto listenFd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(listenFd >= 0);
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listenFd, reinterpret_cast<sockaddr *>(&endpoint), sizeof(endpoint)) == 0);
    assert(listen(listenFd, 1) == 0);
    socklen_t len = sizeof(endpoint);
    assert(getsockname(listenFd, reinterpret_cast<sockaddr *>(&endpoint), &len) == 0);
    const std::string payload = "certificate-less TLS peer";
    std::jthread peer([&] {
        const auto fd = accept(listenFd, nullptr, nullptr);
        assert(fd >= 0);
        const timeval timeout{3, 0};
        assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
        auto *ctx = SSL_CTX_new(TLS_server_method());
        assert(ctx && SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) == 1);
        assert(SSL_CTX_set_max_proto_version(ctx, TLS1_2_VERSION) == 1);
        SSL_CTX_set_security_level(ctx, 0);
        auto *keygen = EVP_PKEY_CTX_new_from_name(nullptr, "DH", nullptr);
        EVP_PKEY *params = nullptr;
        assert(keygen && EVP_PKEY_paramgen_init(keygen) == 1);
        assert(EVP_PKEY_CTX_set_group_name(keygen, "ffdhe2048") == 1);
        assert(EVP_PKEY_paramgen(keygen, &params) == 1 && SSL_CTX_set0_tmp_dh_pkey(ctx, params) == 1);
        EVP_PKEY_CTX_free(keygen);
        assert(SSL_CTX_set_cipher_list(ctx, "ADH-AES128-GCM-SHA256") == 1);
        auto *tls = SSL_new(ctx);
        assert(tls && SSL_set_fd(tls, fd) == 1 && SSL_accept(tls) == 1);
        assert(SSL_write(tls, payload.data(), payload.size()) == static_cast<int>(payload.size()));
        std::uint32_t ack = 0;
        assert(SSL_read(tls, &ack, sizeof(ack)) == sizeof(ack) && ntohl(ack) == payload.size());
        SSL_shutdown(tls);
        SSL_free(tls);
        SSL_CTX_free(ctx);
        close(fd);
    });
    dcc::Worker receiver({false, false, true, workspace.root, "received", "127.0.0.1",
                          ntohs(endpoint.sin_port), payload.size(), 0, {}, {}, false, false, true});
    const auto received = done(receiver);
    assert(received.error.empty() && received.tls == "TLSv1.2 / ADH-AES128-GCM-SHA256");
    assert(get(workspace.root / "received") == payload);
    peer.join();
    close(listenFd);
}

void endpointConsentAndFolder() {
    Workspace workspace;
    const auto source = workspace.root / "source";
    put(source, "bytes");
    const auto real = workspace.root / "real", chosen = workspace.root / "chosen";
    fs::create_directories(real / "child");
    fs::create_directory_symlink(real, chosen);
    dcc::Job send{true, true, false, source, "file", "127.0.0.1", 0, 5, 0,
                  *inspectUploadFile(source), {}};
    send.expectedPeer = "127.0.0.1";
    dcc::Job receive{false, true, false, chosen / "child", "file", "127.0.0.1", 0, 5, 0, {}, {}};
    receive.expectedPeer = "127.0.0.1";
    for (const auto &job : {send, receive}) {
        dcc::Worker refused(job);
        const auto result = done(refused);
        assert(!result.port && result.error.find("unauthenticated") != std::string::npos);
    }

    send.firstPeer = true;
    send.expectedPeer.clear();
    dcc::Worker noPeer(send);
    assert(done(noPeer).error.find("peer's numeric IP") != std::string::npos);
    receive.firstPeer = true;
    dcc::Worker redirected(receive);
    const auto result = done(redirected);
    assert(!result.port && result.error.find("symlink") != std::string::npos &&
           fs::is_empty(real / "child"));

    receive.listen = false;
    receive.path = real / "child";
    receive.port = 1;
    dcc::Worker noEndpoint(receive);
    assert(done(noEndpoint).error.find("approval") != std::string::npos && fs::is_empty(receive.path));
}

void restrictedListenerAndProgress() {
    Workspace workspace;
    dcc::Job receive{false, true, false, workspace.root, "file", "127.0.0.1", 0, 1024, 0, {}, {}};
    receive.firstPeer = true;
    receive.expectedPeer = "127.0.0.2";
    receive.progressWindow = 400ms;
    dcc::Worker listener(receive);
    sockaddr_in destination{.sin_family = AF_INET, .sin_port = htons(port(listener)),
                            .sin_addr = {htonl(INADDR_LOOPBACK)}};
    const auto early = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(early >= 0);
    assert(connect(early, reinterpret_cast<sockaddr *>(&destination), sizeof(destination)) < 0 &&
           errno == ECONNREFUSED);
    close(early);
    assert(listener.signalReceipt()(dcc::Signal::Written));
    auto connectFrom = [&](uint32_t address) {
        const auto fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        assert(fd >= 0);
        sockaddr_in from{.sin_family = AF_INET, .sin_addr = {htonl(address)}};
        assert(bind(fd, reinterpret_cast<sockaddr *>(&from), sizeof(from)) == 0);
        assert(connect(fd, reinterpret_cast<sockaddr *>(&destination), sizeof(destination)) == 0);
        return fd;
    };
    const int refused = connectFrom(INADDR_LOOPBACK);
    pollfd closed{refused, POLLIN, 0};
    unsigned char byte = 0;
    assert(poll(&closed, 1, 1000) == 1 && recv(refused, &byte, 1, 0) == 0);
    close(refused);
    const auto peer = connectFrom(INADDR_LOOPBACK + 1);
    assert(until(listener, [](const auto &p) { return p.connected; }).connected);
    assert(!listener.rejectWhileWaiting());
    std::jthread dribble([&](std::stop_token stop) {
        while (!stop.stop_requested() && send(peer, "x", 1, MSG_NOSIGNAL) == 1)
            std::this_thread::sleep_for(15ms);
    });
    const auto result = done(listener);
    assert(!result.error.empty() && result.bytes && result.bytes < receive.size &&
           !fs::exists(workspace.root / receive.name));
    dribble.request_stop();
    dribble.join();
    close(peer);
}
} // namespace

int main() {
    protocol();
    loopback(false, false);
    loopback(true, false);
    loopback(false, true);
    loopback(true, true);
    resumePartial();
    noDowngradeAndCancel();
    anonymousTlsPeer();
    endpointConsentAndFolder();
    restrictedListenerAndProgress();
}

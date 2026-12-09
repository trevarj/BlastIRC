#include "irc/dcc.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <glib.h>
#include <mutex>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace blast::dcc {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using std::string;
using std::string_view;
using Error = std::runtime_error;

struct Fd {
    int value;
    explicit Fd(int fd = -1) : value(fd) {}
    ~Fd() { if (value >= 0) close(value); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    int release() { const int fd = value; value = -1; return fd; }
    operator int() const { return value; }
};

template <class T> bool number(string_view text, T &value) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size();
}
string_view word(string_view &text, bool quoted = false) {
    const auto first = text.find_first_not_of(' ');
    if (first == text.npos) { text = {}; return {}; }
    text.remove_prefix(first);
    if (quoted && text.front() == '"') {
        const auto end = text.find('"', 1);
        if (end == text.npos || (end + 1 < text.size() && text[end + 1] != ' '))
            return {};
        auto value = text.substr(1, end - 1);
        text.remove_prefix(end + 1);
        return value;
    }
    const auto end = text.find(' ');
    auto value = text.substr(0, end);
    text.remove_prefix(value.size());
    return value;
}

struct Address {
    sockaddr_storage value{};
    socklen_t size = 0;
};
Address endpoint(string_view host, std::uint16_t port, bool bind = false) {
    Address out;
    if (host.empty() || host.size() >= INET6_ADDRSTRLEN || host.find('\0') != host.npos)
        return out;
    char text[INET6_ADDRSTRLEN]{};
    std::copy(host.begin(), host.end(), text);
    sockaddr_in v4{};
    std::uint32_t numeric = 0;
    if (inet_pton(AF_INET, text, &v4.sin_addr) == 1 || number(host, numeric)) {
        if (numeric)
            v4.sin_addr.s_addr = htonl(numeric);
        const auto ip = ntohl(v4.sin_addr.s_addr);
        if ((ip >> 28) >= 0xe || (ip >> 24) == 0)
            return out;
        v4.sin_family = AF_INET;
        v4.sin_port = htons(port);
        if (bind) v4.sin_addr.s_addr = INADDR_ANY;
        std::memcpy(&out.value, &v4, sizeof(v4));
        out.size = sizeof(v4);
        return out;
    }
    sockaddr_in6 v6{};
    if (inet_pton(AF_INET6, text, &v6.sin6_addr) != 1 || IN6_IS_ADDR_UNSPECIFIED(&v6.sin6_addr) ||
        IN6_IS_ADDR_MULTICAST(&v6.sin6_addr) || IN6_IS_ADDR_V4MAPPED(&v6.sin6_addr) ||
        IN6_IS_ADDR_LINKLOCAL(&v6.sin6_addr))
        return out;
    v6.sin6_family = AF_INET6;
    v6.sin6_port = htons(port);
    if (bind) v6.sin6_addr = in6addr_any;
    std::memcpy(&out.value, &v6, sizeof(v6));
    out.size = sizeof(v6);
    return out;
}
string displayAddress(const Address &a) {
    char text[INET6_ADDRSTRLEN]{};
    if (a.value.ss_family == AF_INET) {
        const auto *v4 = reinterpret_cast<const sockaddr_in *>(&a.value);
        inet_ntop(AF_INET, &v4->sin_addr, text, sizeof(text));
    } else if (a.value.ss_family == AF_INET6) {
        const auto *v6 = reinterpret_cast<const sockaddr_in6 *>(&a.value);
        inet_ntop(AF_INET6, &v6->sin6_addr, text, sizeof(text));
    }
    return text;
}

bool publicEndpoint(const Address &address) {
    if (address.value.ss_family == AF_INET) {
        const auto ip = ntohl(reinterpret_cast<const sockaddr_in *>(&address.value)->sin_addr.s_addr);
        const auto top = ip >> 24, net = ip >> 16, subnet = ip >> 8;
        return top != 0 && top != 10 && top != 127 && top < 224 &&
               (ip >> 22) != 0x191 && net != 0xa9fe && net != 0xc0a8 &&
               (ip >> 20) != 0xac1 && subnet != 0xc00000 && subnet != 0xc00002 &&
               subnet != 0xc05863 && net != 0xc612 && net != 0xc613 &&
               subnet != 0xc63364 && subnet != 0xcb0071;
    }
    if (address.value.ss_family != AF_INET6) return false;
    const auto &ip = reinterpret_cast<const sockaddr_in6 *>(&address.value)->sin6_addr.s6_addr;
    // Only global unicast; exclude the special-purpose 2001::/23, documentation and 6to4.
    return (ip[0] & 0xe0) == 0x20 &&
           !(ip[0] == 0x20 && (ip[1] == 0x02 || (ip[1] == 0x01 &&
             (ip[2] <= 0x01 || (ip[2] == 0x0d && ip[3] == 0xb8))))) &&
           !(ip[0] == 0x3f && ip[1] == 0xff && (ip[2] & 0xf0) == 0);
}

bool sameAddress(const Address &a, const Address &b) {
    if (a.value.ss_family != b.value.ss_family) return false;
    if (a.value.ss_family == AF_INET)
        return reinterpret_cast<const sockaddr_in *>(&a.value)->sin_addr.s_addr ==
               reinterpret_cast<const sockaddr_in *>(&b.value)->sin_addr.s_addr;
    return a.value.ss_family == AF_INET6 &&
           std::memcmp(&reinterpret_cast<const sockaddr_in6 *>(&a.value)->sin6_addr,
                       &reinterpret_cast<const sockaddr_in6 *>(&b.value)->sin6_addr,
                       sizeof(in6_addr)) == 0;
}

void alive(std::stop_token stop) {
    if (stop.stop_requested()) throw Error("Canceled");
}
void waitFd(int fd, short events, Clock::time_point deadline, std::stop_token stop) {
    while (true) {
        alive(stop);
        if (Clock::now() >= deadline) throw Error("Peer connection timed out");
        pollfd p{fd, events, 0};
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        const int ready = poll(&p, 1, std::clamp<long long>(remaining.count(), 0, 100));
        if (ready > 0) return;
        if (ready < 0 && errno != EINTR) throw Error("Peer socket failed");
    }
}

using TlsContext = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
TlsContext tlsContext(bool server) {
    TlsContext context(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    if (!context || SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1)
        throw Error("Cannot initialize DCC TLS");
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
    const int policy = SSL_CTX_get_security_level(context.get());
    // Anonymous DCC peers need TLS 1.2 aNULL suites. Restrict ciphers here
    // and check the ephemeral key before any file bytes are passed to TLS.
    SSL_CTX_set_security_level(context.get(), server || policy > 2 ? std::max(2, policy) : 0);
    if (!server &&
        (SSL_CTX_set_max_proto_version(context.get(), TLS1_2_VERSION) != 1 ||
         SSL_CTX_set_cipher_list(context.get(), "ECDHE+AESGCM:ECDHE+CHACHA20:DHE+AESGCM:"
                                              "ADH-AES256-GCM-SHA384:ADH-AES128-GCM-SHA256") != 1))
        throw Error("Cannot configure the Secure DCC client ciphers");
    if (server) {
        std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> keygen(
            EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
        EVP_PKEY *generated = nullptr;
        if (!keygen || EVP_PKEY_keygen_init(keygen.get()) <= 0 ||
            EVP_PKEY_CTX_set_ec_paramgen_curve_nid(keygen.get(), NID_X9_62_prime256v1) <= 0 ||
            EVP_PKEY_keygen(keygen.get(), &generated) <= 0)
            throw Error("Cannot generate DCC TLS key");
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(generated, EVP_PKEY_free);
        std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
        if (!cert || X509_set_version(cert.get(), 2) != 1 ||
            ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1) != 1 ||
            !X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60) ||
            !X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400) ||
            X509_set_pubkey(cert.get(), key.get()) != 1)
            throw Error("Cannot generate DCC TLS certificate");
        auto *subject = X509_get_subject_name(cert.get());
        if (X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                reinterpret_cast<const unsigned char *>("BlastIRC DCC"), -1, -1, 0) != 1 ||
            X509_set_issuer_name(cert.get(), subject) != 1 ||
            X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0 ||
            SSL_CTX_use_certificate(context.get(), cert.get()) != 1 ||
            SSL_CTX_use_PrivateKey(context.get(), key.get()) != 1)
            throw Error("Cannot configure DCC TLS certificate");
    }
    return context;
}

class Stream {
  public:
    Stream(int fd, bool secure, bool server, std::stop_token stop) : fd_(fd), stop_(stop) {
        if (!secure) return;
        auto context = tlsContext(server);
        tls_.reset(SSL_new(context.get()));
        if (!tls_ || SSL_set_fd(tls_.get(), fd_) != 1) throw Error("Cannot start DCC TLS");
        if (server) SSL_set_accept_state(tls_.get());
        else SSL_set_connect_state(tls_.get());
        const auto deadline = Clock::now() + 20s;
        while (true) {
            alive(stop_);
            const int result = SSL_do_handshake(tls_.get());
            if (result == 1) break;
            const short events = tlsWant(result);
            if (!events) throw Error("Secure DCC TLS handshake failed; no plaintext fallback");
            waitFd(fd_, events, deadline, stop_);
        }
        if (!SSL_get_current_cipher(tls_.get()) || SSL_get_cipher_bits(tls_.get(), nullptr) < 128)
            throw Error("No sufficiently encrypted DCC TLS cipher negotiated");
        if (!server) {
            EVP_PKEY *peerKey = nullptr;
            SSL_get_peer_tmp_key(tls_.get(), &peerKey);
            std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(peerKey, EVP_PKEY_free);
            if (!key || EVP_PKEY_security_bits(key.get()) < 112)
                throw Error("Secure DCC peer offered an insufficient TLS key exchange");
        }
    }
    ~Stream() { if (tls_ && SSL_is_init_finished(tls_.get())) SSL_shutdown(tls_.get()); }
    string tls() const {
        return tls_ ? string(SSL_get_version(tls_.get())) + " / " + SSL_get_cipher(tls_.get()) : "";
    }
    void progressDeadline(Clock::time_point deadline) { progressDeadline_ = deadline; }
    size_t read(void *bytes, size_t count) { return transfer(false, bytes, count); }
    void exactRead(void *bytes, size_t count) {
        auto *data = static_cast<char *>(bytes);
        while (count) {
            const auto used = read(data, count);
            data += used;
            count -= used;
        }
    }
    void write(void *bytes, size_t count) {
        auto *data = static_cast<char *>(bytes);
        while (count) {
            const auto used = transfer(true, data, count);
            data += used;
            count -= used;
        }
    }

  private:
    int fd_;
    std::stop_token stop_;
    Clock::time_point progressDeadline_ = Clock::time_point::max();
    std::unique_ptr<SSL, decltype(&SSL_free)> tls_{nullptr, SSL_free};
    short tlsWant(int result) const {
        switch (SSL_get_error(tls_.get(), result)) {
        case SSL_ERROR_WANT_READ: return POLLIN;
        case SSL_ERROR_WANT_WRITE: return POLLOUT;
        default: return 0;
        }
    }
    size_t transfer(bool writing, void *data, size_t count) {
        const auto deadline = std::min(Clock::now() + 20s, progressDeadline_);
        while (true) {
            alive(stop_);
            if (Clock::now() >= deadline) throw Error("Direct peer did not make progress in time");
            short events = writing ? POLLOUT : POLLIN;
            if (tls_) {
                const int n = writing ? SSL_write(tls_.get(), data, count)
                                      : SSL_read(tls_.get(), data, count);
                if (n > 0) return n;
                events = tlsWant(n);
                if (!events) throw Error("Secure DCC connection ended");
            } else {
                const auto n = writing ? send(fd_, data, count, MSG_NOSIGNAL)
                                       : recv(fd_, data, count, 0);
                if (n > 0) return n;
                if (n == 0) throw Error("Peer closed the transfer");
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) throw Error("Peer socket failed");
            }
            waitFd(fd_, events, deadline, stop_);
        }
    }
};

bool sameFile(int fd, const UploadFileIdentity &expected) {
    struct stat s{};
    return fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && s.st_size >= 0 &&
           UploadFileIdentity{static_cast<std::uint64_t>(s.st_dev), static_cast<std::uint64_t>(s.st_ino),
               static_cast<std::uint64_t>(s.st_size), s.st_mtim.tv_sec, s.st_mtim.tv_nsec,
               s.st_ctim.tv_sec, s.st_ctim.tv_nsec} == expected;
}
} // namespace

bool safeName(string_view name) {
    if (name.empty() || name.size() > 180 || name == "." || name == ".." ||
        name.find_first_of("/\\:\"") != name.npos ||
        !g_utf8_validate(name.data(), name.size(), nullptr))
        return false;
    for (auto *p = name.data(); p != name.data() + name.size(); p = g_utf8_next_char(p)) {
        const auto c = g_utf8_get_char(p);
        const auto kind = g_unichar_type(c);
        if (kind == G_UNICODE_CONTROL || kind == G_UNICODE_FORMAT || kind == G_UNICODE_LINE_SEPARATOR ||
            kind == G_UNICODE_PARAGRAPH_SEPARATOR)
            return false;
    }
    return !g_unichar_isspace(g_utf8_get_char(name.data())) && name.back() != ' ';
}
bool numericAddress(string_view value) { return endpoint(value, 0).size != 0; }
bool publicAddress(string_view value) { return publicEndpoint(endpoint(value, 0)); }
string randomToken() {
    std::uint32_t raw = 0;
    if (RAND_bytes(reinterpret_cast<unsigned char *>(&raw), sizeof(raw)) != 1)
        throw Error("Cannot generate DCC token");
    return std::to_string(1 + (raw & 0x7ffffffe));
}

std::optional<Packet> parse(string_view text) {
    if (text.size() < 7 || text.size() > 440 || text.front() != '\1' || text.back() != '\1')
        return {};
    text.remove_prefix(1);
    text.remove_suffix(1);
    if (word(text) != "DCC") return {};
    Packet out;
    auto command = word(text);
    if (command == "REJECT") {
        out.verb = Verb::Reject;
        command = word(text);
        if (command != "SEND" && command != "SSEND" && command != "RSEND" && command != "SRSEND")
            return {};
    } else if (command == "SEND" || command == "SSEND") out.verb = Verb::Send;
    else if (command == "RSEND" || command == "SRSEND") out.verb = Verb::Reverse;
    else if (command == "RECV" || command == "SRECV") out.verb = Verb::Receive;
    else if (command == "RESUME") out.verb = Verb::Resume;
    else if (command == "ACCEPT") out.verb = Verb::Accept;
    else return {};
    out.secure = command == "SSEND" || command == "SRSEND" || command == "SRECV";
    out.name = word(text, true);
    if (!safeName(out.name)) return {};
    if (out.verb == Verb::Send || out.verb == Verb::Receive) {
        const auto address = word(text);
        if (!number(word(text), out.port)) return {};
        if (out.port) {
            const auto parsed = endpoint(address, out.port);
            if (!parsed.size) return {};
            out.address = displayAddress(parsed);
        } else if (out.verb != Verb::Send || (address != "0" && !numericAddress(address))) return {};
    } else if (out.verb == Verb::Resume || out.verb == Verb::Accept) {
        if (!number(word(text), out.port)) return {};
    }
    if (out.verb != Verb::Reject && (!number(word(text), out.size) || out.size > maxSize)) return {};
    if (out.verb == Verb::Send || out.verb == Verb::Resume || out.verb == Verb::Accept) {
        const auto token = word(text);
        std::uint32_t value = 0;
        if (!token.empty() && (!number(token, value) || !value || token.size() > 10)) return {};
        if (!out.port && token.empty()) return {};
        out.token = token;
    }
    if (!word(text).empty()) return {};
    return out;
}

string wire(const Packet &p) {
    string out = "\1DCC ";
    switch (p.verb) {
    case Verb::Send: out += p.secure ? "SSEND" : "SEND"; break;
    case Verb::Reverse: out += p.secure ? "SRSEND" : "RSEND"; break;
    case Verb::Receive: out += p.secure ? "SRECV" : "RECV"; break;
    case Verb::Resume: out += "RESUME"; break;
    case Verb::Accept: out += "ACCEPT"; break;
    case Verb::Reject: out += p.secure ? "REJECT SSEND" : "REJECT SEND"; break;
    }
    out += ' ';
    out += p.name.find(' ') == p.name.npos ? p.name : '"' + p.name + '"';
    if (p.verb == Verb::Send || p.verb == Verb::Receive) {
        const auto address = endpoint(p.address, p.port);
        out += ' ';
        if (!p.port) out += "16843009";
        else if (address.value.ss_family == AF_INET)
            out += std::to_string(ntohl(reinterpret_cast<const sockaddr_in *>(&address.value)->sin_addr.s_addr));
        else out += p.address;
    }
    if (p.verb != Verb::Reject && p.verb != Verb::Reverse) out += ' ' + std::to_string(p.port);
    if (p.verb != Verb::Reject) out += ' ' + std::to_string(p.size);
    if (!p.token.empty()) out += ' ' + p.token;
    return out + '\1';
}

namespace {
int openDownloadDirectory(const string &path) {
    constexpr int flags = O_PATH | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
    if (!path.starts_with('/') || path.find('\0') != path.npos) return -1;
    Fd dir(open("/", flags));
    for (size_t pos = 1; dir >= 0 && pos < path.size();) {
        const auto slash = path.find('/', pos);
        const auto component = path.substr(pos, slash - pos);
        if (component == "..") return -1;
        if (!component.empty() && component != ".") {
            const auto next = openat(dir, component.c_str(), flags);
            close(dir.release());
            dir.value = next;
        }
        if (slash == path.npos) break;
        pos = slash + 1;
    }
    return dir.release();
}
} // namespace

struct Partial {
    Fd directory, stage, file;
    string staging;
    explicit Partial(const string &path) : directory(openDownloadDirectory(path)) {
        if (directory < 0) throw Error("Choose an existing absolute download folder with no symlink components or '..'");
        staging = ".blastirc-dcc-" + randomToken() + '-' + randomToken();
        if (mkdirat(directory, staging.c_str(), 0700) != 0)
            throw Error("Cannot create a private partial in the download folder");
        stage.value = openat(directory, staging.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
        struct stat info{};
        if (stage >= 0 && fstat(stage, &info) == 0 && info.st_uid == geteuid() &&
            (info.st_mode & 0777) == 0700)
            file.value = openat(stage, "data", O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (file < 0) {
            unlinkat(directory, staging.c_str(), AT_REMOVEDIR);
            throw Error("Cannot open private download partial");
        }
    }
    ~Partial() {
        unlinkat(stage, "data", 0);
        unlinkat(directory, staging.c_str(), AT_REMOVEDIR);
    }
    string publish(const string &name, std::stop_token stop) {
        if (fsync(file) != 0) throw Error("Cannot flush the received file to disk");
        for (int i = 0; i < 100; ++i) {
            alive(stop);
            const string candidate = i ? name + " (" + std::to_string(i) + ')' : name;
            if (renameat2(stage, "data", directory, candidate.c_str(), RENAME_NOREPLACE) == 0)
                return candidate;
            if (errno != EEXIST) break;
        }
        throw Error("Cannot save received file without overwriting an existing file");
    }
};

struct Worker::State {
    mutable std::mutex lock;
    std::condition_variable_any changed;
    Progress state;
    bool started = false, announced = false, canceled = false;
    int boundListener = -1;
    std::uint64_t offset;
    const std::uint64_t size;
    std::jthread thread;

    bool canReject() const { return state.listening && !started && !canceled && !state.done; }
    void stop() {
        canceled = true;
        thread.request_stop();
    }

    bool signal(Signal outcome) {
        std::lock_guard guard(lock);
        if (boundListener < 0 || canceled || state.done) return false;
        if (outcome == Signal::Pending) return true;
        // A bound socket cannot queue early connections. Arm directly in the
        // IRC writer after its complete CTCP frame, not on the next core tick.
        state.listening = outcome == Signal::Written && listen(boundListener, 1) == 0;
        boundListener = -1;
        announced = true;
        changed.notify_one();
        return state.listening;
    }

    explicit State(Job job) : state{.bytes = job.offset}, offset(job.offset), size(job.size),
        thread([this, job = std::move(job)](std::stop_token stop) {
        sigset_t signals;
        sigemptyset(&signals);
        sigaddset(&signals, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &signals, nullptr);
        try {
            run(job, stop);
            std::lock_guard guard(lock);
            state.done = true;
        } catch (const Error &e) {
            std::lock_guard guard(lock);
            state.error = stop.stop_requested() ? "Canceled" : e.what();
            state.done = true;
        }
    }) {}

    void publish(Partial &partial, const string &name, std::stop_token stop) {
        auto saved = partial.publish(name, stop);
        std::lock_guard guard(lock);
        state.savedName = std::move(saved);
        state.partial.reset();
    }

    void run(const Job &job, std::stop_token stop) {
        alive(stop);
        if (!safeName(job.name) || job.size > maxSize || job.offset > job.size)
            throw Error("Invalid DCC filename, size or resume offset");
        if (job.saveOnly && (job.send || !job.partial || job.offset != job.size))
            throw Error("No complete private download to save");
        const auto address = endpoint(job.address, job.port);
        const auto expected = endpoint(job.expectedPeer, 0);
        if (!job.saveOnly) {
            if (!address.size || (!job.listen && !job.port))
                throw Error("Invalid direct peer address or port");
            if (job.listen) {
                if (!job.firstPeer)
                    throw Error("Explicit consent to an unauthenticated first peer is required");
                if ((!job.expectedPeer.empty() && address.value.ss_family != expected.value.ss_family) ||
                    (!publicEndpoint(address) && !expected.size))
                    throw Error("Specify the peer's numeric IP address for a non-public listener");
            } else if (!publicEndpoint(address) && !job.approvedEndpoint) {
                throw Error("Explicit approval of the peer endpoint is required");
            }
        }
        Fd source(job.send ? open(job.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK) : -1);
        if (job.send && (source < 0 || job.identity.size != job.size || !sameFile(source, job.identity)))
            throw Error("Selected file changed or is no longer a regular file; pick it again");
        auto partial = job.partial;
        if (!job.send) {
            if (!partial) partial = std::make_shared<Partial>(job.path);
            struct stat s{};
            if (fstat(partial->file, &s) != 0 || s.st_size < 0 || static_cast<std::uint64_t>(s.st_size) != job.offset)
                throw Error("Download partial does not match the resume offset");
        }
        {
            std::lock_guard guard(lock);
            state.partial = partial;
            state.bytes = job.offset;
        }
        if (job.saveOnly) {
            publish(*partial, job.name, stop);
            return;
        }
        alive(stop);
        Fd socketFd(socket(address.value.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        if (socketFd < 0) throw Error("Cannot open direct peer socket");
        const auto *addr = reinterpret_cast<const sockaddr *>(&address.value);
        if (job.listen) {
            const int reuse = 1;
            if (setsockopt(socketFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0)
                throw Error("Cannot configure the direct listener");
            int bound = bind(socketFd, addr, address.size);
            if (bound < 0 && errno == EADDRNOTAVAIL) {
                const auto forwarded = endpoint(job.address, job.port, true);
                bound = bind(socketFd, reinterpret_cast<const sockaddr *>(&forwarded.value),
                             forwarded.size);
            }
            if (bound != 0)
                throw Error("Cannot bind a direct peer on the requested port");
            sockaddr_storage actual{};
            socklen_t length = sizeof(actual);
            if (getsockname(socketFd, reinterpret_cast<sockaddr *>(&actual), &length) != 0)
                throw Error("Cannot determine DCC listening port");
            std::unique_lock guard(lock);
            state.port = ntohs(actual.ss_family == AF_INET ? reinterpret_cast<sockaddr_in &>(actual).sin_port
                                                           : reinterpret_cast<sockaddr_in6 &>(actual).sin6_port);
            boundListener = socketFd;
            changed.wait_for(guard, stop, 20s, [this] { return announced; });
            boundListener = -1;
            alive(stop);
            if (!state.listening)
                throw Error("Could not verify or announce the direct listener");
        }
        Fd connection;
        if (job.listen) {
            const auto deadline = Clock::now() + 90s;
            for (;;) {
                waitFd(socketFd, POLLIN, deadline, stop);
                Address peer;
                peer.size = sizeof(peer.value);
                connection.value = accept4(socketFd, reinterpret_cast<sockaddr *>(&peer.value), &peer.size,
                                           SOCK_CLOEXEC | SOCK_NONBLOCK);
                if (connection < 0) {
                    if (errno == EAGAIN || errno == EINTR) continue;
                    throw Error("Direct peer connection failed");
                }
                if (expected.size ? sameAddress(peer, expected) : publicEndpoint(peer)) {
                    std::lock_guard guard(lock);
                    alive(stop);
                    started = true;
                    state.listening = false;
                    break;
                }
                close(connection.release());
            }
            close(socketFd.release());
        } else {
            alive(stop);
            if (connect(socketFd, addr, address.size) != 0) {
                if (errno != EINPROGRESS) throw Error("Could not connect to direct peer");
                waitFd(socketFd, POLLOUT, Clock::now() + 20s, stop);
                int error = 0;
                socklen_t length = sizeof(error);
                if (getsockopt(socketFd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error)
                    throw Error("Could not connect to direct peer");
            }
            connection.value = socketFd.release();
        }
        std::uint64_t bytes;
        {
            std::lock_guard guard(lock);
            started = true;
            bytes = state.bytes = offset;
        }
        Stream stream(connection, job.secure, job.listen, stop);
        {
            std::lock_guard guard(lock);
            state.tls = stream.tls();
            state.connected = true;
        }
        std::array<char, 65536> block;
        std::uint64_t confirmed = bytes;
        // Renew only after a block of file bytes is written/acknowledged, never on tiny socket I/O.
        auto checkpoint = bytes;
        stream.progressDeadline(Clock::now() + job.progressWindow);
        while (bytes < job.size) {
            alive(stop);
            const auto wanted = static_cast<size_t>(std::min<std::uint64_t>(block.size(), job.size - bytes));
            if (job.send) {
                if (!sameFile(source, job.identity)) throw Error("Selected file changed during transfer");
                const auto n = pread(source, block.data(), wanted, bytes);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0 || !sameFile(source, job.identity)) throw Error("Cannot read selected file unchanged");
                stream.write(block.data(), n);
                bytes += n;
                while (confirmed < bytes) {
                    std::uint32_t ack;
                    stream.exactRead(&ack, sizeof(ack));
                    const std::uint32_t advance = ntohl(ack) - static_cast<std::uint32_t>(confirmed);
                    if (!advance || advance > bytes - confirmed) throw Error("Invalid DCC byte acknowledgement");
                    confirmed += advance;
                }
            } else {
                const auto n = stream.read(block.data(), wanted);
                for (std::size_t written = 0; written < n;) {
                    const auto used = pwrite(partial->file, block.data() + written, n - written, bytes);
                    if (used < 0 && errno == EINTR) continue;
                    if (used <= 0) throw Error("Cannot write to download partial");
                    bytes += used;
                    written += used;
                    std::lock_guard guard(lock);
                    state.bytes = bytes;
                }
                if (bytes < job.size) {
                    std::uint32_t ack = htonl(static_cast<std::uint32_t>(bytes));
                    stream.write(&ack, sizeof(ack));
                }
            }
            if (bytes - checkpoint >= block.size()) {
                checkpoint += block.size();
                stream.progressDeadline(Clock::now() + job.progressWindow);
            }
            std::lock_guard guard(lock);
            state.bytes = bytes;
        }
        if (!job.send) {
            publish(*partial, job.name, stop);
            stream.progressDeadline(Clock::now() + 20s);
            if (job.size > job.offset) {
                std::uint32_t ack = htonl(static_cast<std::uint32_t>(job.size));
                try { stream.write(&ack, sizeof(ack)); } catch (const Error &) { /* File is already saved. */ }
            }
        }
    }
};

Worker::Worker(Job job) : state_(std::make_shared<State>(std::move(job))) {}
Worker::~Worker() {
    cancel();
    join();
}
Progress Worker::poll() const {
    std::lock_guard guard(state_->lock);
    return state_->state;
}
void Worker::cancel() {
    std::lock_guard guard(state_->lock);
    state_->stop();
}
void Worker::join() {
    if (state_->thread.joinable()) state_->thread.join();
}
bool Worker::resumeAt(std::uint64_t offset) {
    std::lock_guard guard(state_->lock);
    if (!state_->canReject() || state_->offset || !offset || offset >= state_->size)
        return false;
    state_->offset = offset;
    return true;
}
bool Worker::awaitingPeer() const {
    std::lock_guard guard(state_->lock);
    return state_->canReject();
}
bool Worker::rejectWhileWaiting() {
    std::lock_guard guard(state_->lock);
    if (!state_->canReject()) return false;
    state_->stop();
    return true;
}
SignalReceipt Worker::signalReceipt() const {
    return [weak = std::weak_ptr<State>(state_)](Signal outcome) {
        const auto state = weak.lock();
        return state && state->signal(outcome);
    };
}
} // namespace blast::dcc

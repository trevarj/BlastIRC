#pragma once
#include "upload.hpp"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace blast::dcc {
enum class Verb { Send, Reverse, Receive, Resume, Accept, Reject };
struct Packet {
    Verb verb = Verb::Send;
    bool secure = false;
    std::string name, address, token;
    std::uint16_t port = 0;
    std::uint64_t size = 0;
};
constexpr std::uint64_t maxSize = 64ULL * 1024 * 1024 * 1024;
bool safeName(std::string_view);
bool numericAddress(std::string_view);
bool publicAddress(std::string_view);
std::string randomToken();
std::optional<Packet> parse(std::string_view ctcp);
std::string wire(const Packet &);

enum class Signal { Pending, Written, Failed };
using SignalReceipt = std::function<bool(Signal)>;

struct Partial;
struct Job {
    bool send = false, listen = false, secure = false;
    std::string path, name, address;
    std::uint16_t port = 0;
    std::uint64_t size = 0, offset = 0;
    UploadFileIdentity identity;
    std::shared_ptr<Partial> partial;
    bool saveOnly = false;
    bool firstPeer = false, approvedEndpoint = false;
    std::string expectedPeer{};
    std::chrono::milliseconds progressWindow{30000};
};
struct Progress {
    std::uint64_t bytes = 0;
    std::uint16_t port = 0;
    bool done = false, connected = false;
    bool listening = false;
    std::string error{}, savedName{}, tls{};
    std::shared_ptr<Partial> partial{};
};
class Worker {
  public:
    explicit Worker(Job);
    ~Worker();
    Progress poll() const;
    void cancel();
    void join();
    bool resumeAt(std::uint64_t);
    bool awaitingPeer() const;
    bool rejectWhileWaiting();
    SignalReceipt signalReceipt() const;

  private:
    struct State;
    std::shared_ptr<State> state_;
};
} // namespace blast::dcc

#include "application.hpp"
#include "commands.hpp"
#include <charconv>
#include <stdexcept>

namespace blast {
namespace {
using dcc::Packet;
using dcc::Verb;
constexpr auto maxTransfers = 24u;
constexpr auto maxWorkers = 3u;
constexpr auto maxUntouchedOffers = 16u;
constexpr auto maxRejectKeys = 128u;

bool peerName(std::string_view peer) {
    return !peer.empty() && peer.size() <= 64 &&
           std::ranges::none_of(peer, [](unsigned char ch) { return ch <= 32 || ch == 127; }) &&
           peer.find_first_of(",*:!@?$%~+") == peer.npos;
}
bool terminal(DccState s) {
    return s == DccState::Complete || s == DccState::Failed || s == DccState::Canceled;
}
std::string attr(const Action &a, const char *name) {
    const auto it = a.attributes.find(name);
    return it == a.attributes.end() ? string{} : it->second;
}
bool approvesEndpoint(const Action &a, const DccTransferView &view) {
    return attr(a, "peer-address") == view.address && attr(a, "peer-port") == std::to_string(view.port);
}
string peerAccount(const Event &e) {
    const auto account = e.tags.find("account");
    return account != e.tags.end() && account->second != "*" ? account->second : string{};
}
} // namespace

bool Application::dccAllowed(const string &server) {
    const auto network = model.networks.find(server);
    return !shuttingDown_ && !model.quit && !localResetInProgress_ && network != model.networks.end() &&
           network->second.state == "Ready" && !usesNetworkProxy(model, server) && client(server);
}

void Application::dccCommand(const Buffer &source, const string &args) {
    std::string_view words = args;
    const auto cmd = commandWord(words);
    auto peer = source.kind == "query" ? source.target : string{};
    bool secure = false, passive = false;
    if (commandEqual(cmd, "send")) {
        std::string_view nick;
        for (auto next = commandWord(words); !next.empty(); next = commandWord(words)) {
            if (next == "-secure" && !secure) secure = true;
            else if (next == "-passive" && !passive) passive = true;
            else if (!nick.empty()) {
                report("Usage: /dcc send [-secure] [-passive] [nick]", source.server, source.id);
                return;
            } else nick = next;
        }
        if (!nick.empty()) peer = nick;
    } else if (!cmd.empty() && !commandEqual(cmd, "list")) {
        report("Use /dcc to review transfers or /dcc send [-secure] [-passive] [nick].",
               source.server, source.id);
        return;
    }
    auto &panel = model.dcc;
    panel.server = source.server;
    panel.peer = std::move(peer);
    panel.secure = secure;
    panel.passive = passive;
    panel.status.clear();
    ++panel.openRequest;
}

void Application::dccSignal(const DccTransferView &view, const Packet &packet,
                            dcc::SignalReceipt receipt, const DccTask *verify) {
    if (!dccAllowed(view.server)) throw std::runtime_error("Direct transfers are unavailable on this connection");
    if (verify && verify->peerHost.empty())
        throw std::runtime_error("Cannot verify the original IRC sender");
    client(view.server)->dccFile(view.peer, dcc::wire(packet), std::move(receipt),
                                verify ? verify->peerHost : string{}, verify ? verify->peerAccount : string{});
}

void Application::startDcc(uint64_t id, bool saveOnly) {
    auto &task = dccTasks_.at(id);
    auto &view = model.dcc.transfers.at(id);
    if (!saveOnly && (!dccAllowed(view.server) || model.networks.at(view.server).transportGeneration != task.generation))
        throw std::runtime_error("Connection changed or disallows direct transfers");
    if (std::ranges::count_if(dccTasks_, [](const auto &row) { return bool(row.second.worker); }) >= maxWorkers)
        throw std::runtime_error("Three direct transfers are already using sockets; try again shortly");
    const auto port = view.listener ? task.listenPort : view.port;
    const auto &address = view.listener ? task.listenAddress : view.address;
    if (!saveOnly && !dcc::numericAddress(address))
        throw std::runtime_error("Set a numeric, reachable listen address before starting a direct listener");
    if (!saveOnly && view.listener && !task.firstPeer)
        throw std::runtime_error("Opt in to the first unauthenticated peer before opening a listener");
    if (!saveOnly && view.listener && !dcc::publicAddress(address) && !dcc::numericAddress(task.expectedPeer))
        throw std::runtime_error("Enter the approved peer IP address before using a non-public listener");
    if (!saveOnly && !view.listener && !dcc::publicAddress(address) && !task.approvedEndpoint)
        throw std::runtime_error("Approve the peer's exact non-public endpoint before connecting");
    task.worker = std::make_unique<dcc::Worker>(dcc::Job{
        view.outgoing, view.listener, view.secure, task.path, task.offer.name, address, port,
        view.size, saveOnly ? view.bytes : task.acceptedOffset, task.identity, task.partial, saveOnly,
        task.firstPeer, task.approvedEndpoint, task.expectedPeer});
    task.saving = saveOnly;
    task.canceling = false;
    view.state = DccState::Running;
    view.detail = saveOnly ? "Saving received file…" :
                  view.listener ? "Opening direct listener…" : "Connecting directly to peer…";
}

void Application::retryDccSend(uint64_t id) {
    auto &task = dccTasks_.at(id);
    auto &view = model.dcc.transfers.at(id);
    if (!dccAllowed(view.server)) throw std::runtime_error("Direct transfers are unavailable on this connection");
    if (!peerName(view.peer) || channel(view.server, view.peer) ||
        fold(view.server, view.peer) == fold(view.server, model.networks.at(view.server).nick))
        throw std::runtime_error("Choose another person's IRC nickname");
    if (task.peerChanged)
        throw std::runtime_error("Peer identity changed; select the recipient in a new offer");
    task.generation = model.networks.at(view.server).transportGeneration;
    std::erase_if(dccIssuedOffers_, [&](const auto &key) {
        const auto session = model.networks.find(std::get<0>(key));
        return session == model.networks.end() || session->second.transportGeneration != std::get<1>(key);
    });
    // REJECT is tokenless: never apply one to a later offer of the same name.
    task.rejectEligible = dccIssuedOffers_.size() < maxRejectKeys &&
        dccIssuedOffers_.emplace(view.server, task.generation, fold(view.server, view.peer),
                                 view.name, view.secure).second;
    task.announcement.reset();
    task.peerHost.clear();
    task.peerAccount.clear();
    task.approvedEndpoint = false;
    task.acceptedOffset = 0;
    task.sent = task.canceling = false;
    ++view.offerRevision;
    task.deadline = model.now + 120;
    view.bytes = view.port = 0;
    view.address.clear();
    view.tls.clear();
    task.offer = {Verb::Send, view.secure, view.name, {}, {}, 0, view.size};
    if (view.listener) {
        startDcc(id);
    } else {
        task.offer.token = dcc::randomToken();
        task.announcement = std::make_shared<std::atomic<dcc::Signal>>(dcc::Signal::Pending);
        dccSignal(view, task.offer, [weak = std::weak_ptr(task.announcement)](dcc::Signal result) {
            const auto outcome = weak.lock();
            if (!outcome) return false;
            auto pending = dcc::Signal::Pending;
            return result == pending ? outcome->load() == pending :
                                       outcome->compare_exchange_strong(pending, result);
        });
        task.sent = true;
        view.state = DccState::Waiting;
        view.detail = "Sending passive offer…";
    }
}

void Application::dccAction(const Action &a) {
    auto &panel = model.dcc;
    auto &transfers = panel.transfers;
    if (a.type == "dcc-send") {
        panel.status.clear();
        const auto peer = attr(a, "peer"), port = attr(a, "port"), name = attr(a, "name");
        const auto generation = attr(a, "generation");
        const auto network = model.networks.find(a.buffer);
        if (!dccAllowed(a.buffer) || generation != std::to_string(network->second.transportGeneration)) {
            panel.status = "The IRC connection changed or is not available for direct transfers.";
            return;
        }
        if (!a.dccFile || !dcc::safeName(name) || a.dccFile->size > dcc::maxSize ||
            !peerName(peer) || channel(a.buffer, peer) || fold(a.buffer, peer) == fold(a.buffer, network->second.nick)) {
            panel.status = "Choose one private nickname and a regular file with a safe name (up to 64 GiB).";
            return;
        }
        expireDccOffers();
        if (transfers.size() >= maxTransfers) {
            panel.status = "Transfer list is full. Remove finished transfers first.";
            return;
        }
        const bool listener = !a.attributes.contains("passive");
        if (listener && !a.attributes.contains("first-peer")) {
            panel.status = "Opt in to the first unauthenticated peer before opening a listener.";
            return;
        }
        uint16_t listenPort = 0;
        if (listener && !port.empty()) {
            const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), listenPort);
            if (ec != std::errc{} || end != port.data() + port.size() || !listenPort) {
                panel.status = "Use a port between 1 and 65535, or leave it blank.";
                return;
            }
        }
        const auto id = ++dccId_;
        auto &view = transfers[id];
        auto &task = dccTasks_[id];
        view.outgoing = true;
        view.secure = a.attributes.contains("secure");
        view.listener = listener;
        view.server = a.buffer;
        view.peer = peer;
        view.name = name;
        view.size = a.dccFile->size;
        task.path = a.text;
        task.listenPort = listenPort;
        task.listenAddress = attr(a, "address");
        if (task.listenAddress.empty()) task.listenAddress = network->second.dccLocalAddress;
        task.firstPeer = listener;
        task.expectedPeer = attr(a, "listen-peer");
        task.touched = true;
        task.identity = *a.dccFile;
        try { retryDccSend(id); }
        catch (const std::exception &e) { view.state = DccState::Failed; view.detail = e.what(); }
        return;
    }
    const auto item = transfers.find(a.requestId);
    if (item == transfers.end()) return;
    auto &view = item->second;
    auto &task = dccTasks_.at(item->first);
    if (attr(a, "offer") != std::to_string(view.offerRevision))
        return;
    if (a.type == "dcc-remove" && terminal(view.state) && !task.worker) {
        transfers.erase(item);
        dccTasks_.erase(a.requestId);
        return;
    }
    if (a.type == "dcc-approve-endpoint" && view.state == DccState::AwaitingEndpoint &&
        view.outgoing && !view.listener && approvesEndpoint(a, view)) {
        try {
            if (model.now >= task.deadline)
                throw std::runtime_error("Peer endpoint approval expired; send a new offer");
            task.approvedEndpoint = true;
            startDcc(item->first);
        } catch (const std::exception &error) {
            view.detail = error.what();
        }
        return;
    }
    if (a.type == "dcc-cancel" && !terminal(view.state) && !task.canceling) {
        task.touched = true;
        if (task.worker) {
            task.canceling = true;
            task.worker->cancel();
            view.state = DccState::Canceling;
            view.detail = "Closing direct connection…";
        } else {
            task.announcement.reset();
            if (!view.outgoing && dccAllowed(view.server) &&
                model.networks.at(view.server).transportGeneration == task.generation &&
                model.now < task.offerDeadline && view.state == DccState::Offered) {
                try { dccSignal(view, {Verb::Reject, view.secure, view.name, {}, {}, 0, 0}); }
                catch (const std::exception &e) { panel.status = e.what(); }
            }
            view.state = DccState::Canceled;
            view.detail = "Canceled";
        }
        return;
    }
    if (a.type == "dcc-retry" && terminal(view.state) && view.state != DccState::Complete && !task.worker) {
        if (view.outgoing) {
            if (view.listener) {
                task.firstPeer = a.attributes.contains("first-peer");
                task.expectedPeer = attr(a, "listen-peer");
            }
            try { retryDccSend(item->first); }
            catch (const std::exception &e) { view.state = DccState::Failed; view.detail = e.what(); }
        } else if (task.partial && view.bytes == view.size) {
            try { startDcc(item->first, true); }
            catch (const std::exception &e) { view.detail = e.what(); }
        } else if (dccAllowed(view.server) && model.networks.at(view.server).transportGeneration == task.generation &&
                   model.now < task.offerDeadline) {
            task.sent = task.awaitingAccept = task.canceling = false;
            task.deadline = task.offerDeadline;
            view.state = DccState::Offered;
            view.address = task.offer.address;
            view.port = task.offer.port;
            view.detail = "Review and accept again, or ask the peer to send a new offer";
            ++view.offerRevision;
        } else {
            view.detail = "The original offer has expired. Ask the peer to send a new offer";
        }
        return;
    }
    const bool resume = a.type == "dcc-resume";
    if ((a.type != "dcc-accept" && !resume) || view.state != DccState::Offered || view.outgoing)
        return;
    try {
        if (!dccAllowed(view.server) || model.networks.at(view.server).transportGeneration != task.generation)
            throw std::runtime_error("Connection changed or disallows direct transfers");
        if (model.now >= task.deadline)
            throw std::runtime_error("Offer expired; ask the peer to send it again");
        if (std::ranges::count_if(dccTasks_, [](const auto &row) { return bool(row.second.worker); }) >= maxWorkers)
            throw std::runtime_error("Three direct transfers are already using sockets; try again shortly");
        if (resume && (!task.partial || !view.bytes || view.bytes >= view.size)) return;
        const bool firstPeer = a.attributes.contains("first-peer");
        const bool approvedEndpoint = approvesEndpoint(a, view);
        if (view.listener && !firstPeer)
            throw std::runtime_error("Opt in to the first unauthenticated peer before accepting a passive offer");
        if (!view.listener && !dcc::publicAddress(view.address) && !approvedEndpoint)
            throw std::runtime_error("Approve the peer's exact non-public endpoint before connecting");
        const auto directory = resume ? view.directory : a.text;
        if (!directory.starts_with('/') || directory.find('\0') != string::npos)
            throw std::runtime_error("Enter an absolute path to an existing local download folder");
        task.listenAddress = attr(a, "address");
        if (task.listenAddress.empty()) task.listenAddress = model.networks.at(view.server).dccLocalAddress;
        task.listenPort = 0;
        const auto port = attr(a, "port");
        if (view.listener && !port.empty()) {
            const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), task.listenPort);
            if (ec != std::errc{} || end != port.data() + port.size() || !task.listenPort)
                throw std::runtime_error("Use a port between 1 and 65535, or leave it blank");
        }
        if (view.listener && !dcc::numericAddress(task.listenAddress))
            throw std::runtime_error("Set a numeric, reachable listen address before accepting a passive offer");
        task.expectedPeer = attr(a, "listen-peer");
        if (view.listener && ((!task.expectedPeer.empty() || !dcc::publicAddress(task.listenAddress)) &&
                              !dcc::numericAddress(task.expectedPeer)))
            throw std::runtime_error("Enter the approved peer's numeric IP address");
        task.firstPeer = firstPeer;
        task.approvedEndpoint = approvedEndpoint;
        task.touched = true;
        if (!resume) {
            task.partial.reset();
            view.bytes = 0;
            view.resumable = false;
            view.directory = directory;
        }
        task.path = directory;
        task.acceptedOffset = view.bytes;
        task.deadline = resume && task.offer.verb == Verb::Send ? model.now + 30 : task.offerDeadline;
        if (resume && task.offer.verb == Verb::Send) {
            dccSignal(view, {Verb::Resume, false, task.offer.name, {}, task.offer.token,
                             task.offer.port, task.acceptedOffset});
            task.awaitingAccept = true;
            view.state = DccState::Waiting;
            view.detail = "Waiting for peer to confirm the resume position";
        } else {
            startDcc(item->first);
        }
    } catch (const std::exception &e) {
        view.detail = e.what();
    }
}

void Application::dccEvent(const Event &e) {
    if (!dccAllowed(e.server) || e.history || e.own || !peerName(e.nick) || isFool(model, e.server, e.nick))
        return;
    const auto packet = dcc::parse(e.text);
    const auto host = e.tags.find("dcc-peer");
    if (!packet || host == e.tags.end() || host->second.empty()) return;
    auto &panel = model.dcc;
    auto &transfers = panel.transfers;
    const auto &network = model.networks.at(e.server);
    const auto generation = network.transportGeneration;
    const auto account = peerAccount(e);
    const auto nick = fold(e.server, e.nick);
    const bool identityChanged = packet->verb != Verb::Reject && std::ranges::any_of(transfers, [&](const auto &row) {
        const auto &view = row.second;
        const auto &task = dccTasks_.at(row.first);
        return view.server == e.server && task.generation == generation && !task.peerChanged &&
               view.state != DccState::Complete && fold(e.server, view.peer) == nick &&
               ((!task.peerHost.empty() && task.peerHost != host->second) ||
                (!task.peerAccount.empty() && (network.caps.contains("account-tag") || e.tags.contains("account")) &&
                 task.peerAccount != account));
    });
    if (identityChanged) invalidateDcc(e.server, e.nick);
    const auto matchesPeer = [&](const DccTransferView &view, const DccTask &task) {
        return view.server == e.server && fold(e.server, view.peer) == nick &&
               (task.peerHost.empty() || task.peerHost == host->second) &&
               (task.peerAccount.empty() || task.peerAccount == account);
    };
    const bool passiveAnswer = packet->verb == Verb::Send && packet->port && !packet->token.empty();
    const bool offer = packet->verb == Verb::Reverse || (packet->verb == Verb::Send && !passiveAnswer);
    if (offer) {
        expireDccOffers();
        uint64_t id = 0;
        unsigned pending = 0;
        for (const auto &[key, view] : transfers) {
            const auto &task = dccTasks_.at(key);
            if (!task.touched) ++pending;
            if (view.outgoing || task.generation != generation || task.peerChanged ||
                !matchesPeer(view, task) || view.name != packet->name ||
                view.secure != packet->secure || view.size != packet->size)
                continue;
            if (terminal(view.state) && !task.worker && view.state != DccState::Complete &&
                (!task.partial || view.bytes < view.size))
                id = key;
            else if (!terminal(view.state)) return;
        }
        if (!id && (transfers.size() >= maxTransfers - maxWorkers || pending >= maxUntouchedOffers)) return;
        if (!id) id = ++dccId_;
        auto &view = transfers[id];
        auto &task = dccTasks_[id];
        view.server = e.server;
        view.peer = e.nick;
        view.name = packet->name;
        view.address = packet->address;
        view.port = packet->port;
        view.size = packet->size;
        ++view.offerRevision;
        view.secure = packet->secure;
        view.listener = packet->verb == Verb::Reverse || !packet->port;
        view.state = DccState::Offered;
        view.resumable = task.partial && view.bytes && view.bytes < view.size;
        view.detail = view.resumable ? "Peer offered the file again; resume or start over" : "Waiting for your consent";
        view.tls.clear();
        task.offer = *packet;
        task.peerHost = host->second;
        task.peerAccount = account;
        task.generation = generation;
        task.deadline = task.offerDeadline = model.now + 120;
        task.acceptedOffset = 0;
        task.sent = task.awaitingAccept = task.canceling = false;
        task.firstPeer = task.approvedEndpoint = false;
        model.status = string(view.secure ? "Secure DCC" : "DCC") + " file offer from " + e.nick + " — /dcc to review";
        return;
    }
    const auto waitingForPeer = [&](const DccTransferView &view, const DccTask &task) {
        if (!view.outgoing || !task.sent || task.canceling) return false;
        if (view.listener) return task.worker && task.worker->awaitingPeer();
        return view.state == DccState::Waiting && model.now < task.deadline && task.announcement &&
               task.announcement->load() == dcc::Signal::Written;
    };
    if (packet->verb == Verb::Reject) {
        DccTransferView *rejected = nullptr;
        DccTask *rejectedTask = nullptr;
        for (auto &[id, view] : transfers) {
            auto &task = dccTasks_.at(id);
            if (view.secure != packet->secure || view.name != packet->name ||
                task.generation != generation || !matchesPeer(view, task) || !waitingForPeer(view, task))
                continue;
            if (rejected) return;
            rejected = &view;
            rejectedTask = &task;
        }
        if (rejected && rejectedTask->rejectEligible &&
            (!rejectedTask->worker || rejectedTask->worker->rejectWhileWaiting())) {
            rejectedTask->announcement.reset();
            rejectedTask->canceling = true;
            rejected->state = DccState::Failed;
            rejected->detail = "Peer declined the file offer";
        }
        return;
    }
    for (auto &[id, view] : transfers) {
        auto &task = dccTasks_.at(id);
        if (!matchesPeer(view, task) || task.generation != generation || view.name != packet->name ||
            terminal(view.state) || task.canceling)
            continue;
        if ((view.state == DccState::Waiting || view.state == DccState::AwaitingEndpoint) &&
            model.now >= task.deadline) continue;
        const auto sameEndpoint = task.offer.port == packet->port && task.offer.token == packet->token;
        try {
            if (!view.outgoing && view.state == DccState::Waiting && task.awaitingAccept &&
                packet->verb == Verb::Accept && sameEndpoint && task.acceptedOffset == packet->size) {
                task.awaitingAccept = false;
                startDcc(id);
                return;
            }
            if (!waitingForPeer(view, task)) continue;
            if (packet->verb == Verb::Resume && task.offer.verb == Verb::Send && sameEndpoint &&
                packet->size && packet->size < view.size &&
                (task.acceptedOffset == packet->size || (!task.acceptedOffset &&
                    (task.worker ? task.worker->resumeAt(packet->size) : view.state == DccState::Waiting)))) {
                task.acceptedOffset = packet->size;
                task.peerHost = host->second;
                task.peerAccount = account;
                Packet reply = *packet;
                reply.verb = Verb::Accept;
                dccSignal(view, reply);
                return;
            }
            if (view.state == DccState::Waiting && !view.listener && view.secure == packet->secure &&
                passiveAnswer && packet->token == task.offer.token && packet->size == view.size) {
                view.address = packet->address;
                view.port = packet->port;
                task.peerHost = host->second;
                task.peerAccount = account;
                ++view.offerRevision;
                view.state = DccState::AwaitingEndpoint;
                view.detail = "Approve this exact peer endpoint to send the file";
                return;
            }
        } catch (const std::exception &error) {
            if (task.worker) {
                task.worker->cancel();
                task.canceling = true;
            }
            view.state = DccState::Failed;
            view.detail = error.what();
            return;
        }
    }
}

void Application::expireDccOffers() {
    std::erase_if(model.dcc.transfers, [&](const auto &row) {
        const auto &task = dccTasks_.at(row.first);
        if (task.touched || model.now < task.deadline) return false;
        dccTasks_.erase(row.first);
        return true;
    });
}

void Application::cancelDcc(DccTransferView &view, DccTask &task, std::string_view reason) {
    if (task.worker) task.worker->cancel();
    task.announcement.reset();
    task.canceling = true;
    if (terminal(view.state)) return;
    view.state = DccState::Failed;
    view.detail = reason;
}

void Application::invalidateDcc(const string &server, const string &peer) {
    const auto nick = peer.empty() ? string{} : fold(server, peer);
    const auto matches = [&](const DccTransferView &view) {
        return (server.empty() || view.server == server) &&
               (peer.empty() || fold(server, view.peer) == nick);
    };
    auto &transfers = model.dcc.transfers;
    for (auto item = transfers.begin(); item != transfers.end();) {
        auto current = item++;
        auto &view = current->second;
        if (!matches(view)) continue;
        auto &task = dccTasks_.at(current->first);
        if (!task.touched) {
            dccTasks_.erase(current->first);
            transfers.erase(current);
            continue;
        }
        task.peerChanged |= !peer.empty();
        task.offerDeadline = 0;
        if (view.bytes < view.size) task.partial.reset();
        view.resumable = false;
        cancelDcc(view, task, peer.empty() ? "IRC connection changed" : "IRC peer identity changed");
    }
    if (peer.empty())
        for (auto &[id, view] : transfers)
            if (matches(view))
                if (auto &worker = dccTasks_.at(id).worker) worker->join();
}

void Application::tickDcc() {
    expireDccOffers();
    for (auto &[id, view] : model.dcc.transfers) {
        auto &task = dccTasks_.at(id);
        const bool current = dccAllowed(view.server) &&
                             model.networks.at(view.server).transportGeneration == task.generation;
        const bool negotiating = view.state == DccState::Offered || view.state == DccState::Waiting ||
                                 view.state == DccState::AwaitingEndpoint;
        if ((!current && !task.saving) || (negotiating && model.now >= task.deadline))
            if (!terminal(view.state) && !task.canceling)
                cancelDcc(view, task, current ? "DCC offer or negotiation expired" :
                                               "IRC connection changed or disallows direct transfers");
        if (!task.worker) {
            if (view.state == DccState::Waiting && task.announcement)
                switch (task.announcement->load()) {
                case dcc::Signal::Written: view.detail = "Waiting for the peer to accept and listen"; break;
                case dcc::Signal::Failed: cancelDcc(view, task, "Direct offer was not written"); break;
                case dcc::Signal::Pending: break;
                }
            continue;
        }
        auto progress = task.worker->poll();
        view.bytes = progress.bytes;
        if (!task.canceling && !progress.done && view.listener && progress.port && !task.sent) {
            try {
                view.address = task.listenAddress;
                view.port = progress.port;
                auto receipt = task.worker->signalReceipt();
                if (view.outgoing) {
                    task.offer.address = view.address;
                    task.offer.port = view.port;
                    dccSignal(view, task.offer, std::move(receipt));
                } else if (task.offer.verb == Verb::Reverse) {
                    dccSignal(view, {Verb::Receive, view.secure, task.offer.name, view.address, {}, view.port,
                                     task.acceptedOffset}, std::move(receipt), &task);
                } else {
                    dccSignal(view, {Verb::Send, view.secure, task.offer.name, view.address, task.offer.token,
                                     view.port, view.size}, std::move(receipt), &task);
                }
                task.sent = true;
                view.detail = view.outgoing ? "Sending direct listener offer…" :
                                              "Verifying the IRC sender before advertising the listener…";
            } catch (const std::exception &error) {
                view.state = DccState::Failed;
                view.detail = error.what();
                task.canceling = true;
                task.worker->cancel();
            }
        }
        if (progress.listening && !task.canceling && !progress.done)
            view.detail = "Waiting for a direct peer connection";
        if (!progress.tls.empty()) view.tls = std::move(progress.tls);
        if (progress.connected && view.state == DccState::Running)
            view.detail = view.outgoing ? "Sending file…" : "Receiving file…";
        if (!progress.done) continue;
        task.worker.reset();
        task.saving = false;
        if (progress.error.empty()) {
            task.partial.reset();
            view.resumable = false;
            view.state = DccState::Complete;
            view.detail = view.outgoing ? (view.size ? "Peer acknowledged the file" : "Empty file sent")
                                        : "Saved to " + view.directory + '/' + progress.savedName;
        } else {
            if (view.bytes && progress.partial && (view.bytes == view.size ||
                (current && !task.peerChanged && task.offerDeadline)))
                task.partial = std::move(progress.partial);
            view.resumable = task.partial && current && !task.peerChanged && view.bytes > 0 && view.bytes < view.size;
            if (view.state == DccState::Canceling) {
                view.state = DccState::Canceled;
                view.detail = "Canceled";
            } else if (!task.canceling) {
                view.state = DccState::Failed;
                view.detail = std::move(progress.error);
            }
        }
    }
}
} // namespace blast

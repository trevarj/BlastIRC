#include "desktop_core.hpp"
#include "application.hpp"
#include "desktop_model.hpp"
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <iterator>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace blast {
struct DesktopCore::Impl {
    using Clock = std::chrono::steady_clock;
    static constexpr auto tickInterval = std::chrono::microseconds(16'667);

    const Clock::time_point start = Clock::now();
    const std::function<void()> wakeFrontend;
    DesktopFrontend frontend;
    bool ready = false;
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<DesktopInput> pending;
    std::optional<DesktopUpdate> update;
    std::exception_ptr failure;
    bool preload = false;
    bool reconcileRequested = false;
    bool foregroundPending = false;
    std::stop_source credentialStop;
    std::jthread worker{[this](std::stop_token stop) { run(stop); }};

    explicit Impl(std::function<void()> wakeFrontend) : wakeFrontend(std::move(wakeFrontend)) {}

    double now() const { return std::chrono::duration<double>(Clock::now() - start).count(); }

    void sendReady() {
        {
            std::lock_guard lock(mutex);
            foregroundPending = true;
        }
        wake.notify_one();
    }

    void publish(DesktopProjection &projection, Model &model, uint64_t acknowledged) {
        auto next = projection.publish(model, acknowledged);
        std::lock_guard lock(mutex);
        update.emplace(std::move(next));
        if (reconcileRequested)
            wake.notify_all();
    }

    void run(std::stop_token stop) {
        try {
            DesktopProjection projection;
            auto app = Application::restoreDesktopSession(credentialStop.get_token(),
                                                          [this] { sendReady(); });
            auto &model = app->model;
            projection.bind(model);
            uint64_t acknowledged = 0;
            if (!stop.stop_requested())
                publish(projection, model, acknowledged);

            std::vector<DesktopInput> batch;
            std::vector<Event> deferredEffects;
            bool unpublished = false, foreground = false;
            auto nextTick = Clock::now();
            const auto stashEffects = [&] {
                if (deferredEffects.empty()) {
                    deferredEffects.swap(model.effects);
                } else {
                    deferredEffects.insert(deferredEffects.end(),
                                           std::make_move_iterator(model.effects.begin()),
                                           std::make_move_iterator(model.effects.end()));
                    model.effects.clear();
                }
            };
            const auto tick = [&](bool foreground) {
                stashEffects();
                nextTick = Clock::now() + tickInterval;
                app->tick(now(), foreground);
            };
            for (;;) {
                const bool publishingForeground = foreground && unpublished;
                bool finishing, reconciling, shouldPreload, foregroundWork;
                {
                    std::unique_lock lock(mutex);
                    wake.wait_until(
                        lock, publishingForeground ? Clock::time_point::max() : nextTick, [&] {
                            return stop.stop_requested() || reconcileRequested ||
                                   foregroundPending || (foreground && !update);
                        });
                    finishing = stop.stop_requested();
                    reconciling = reconcileRequested && !finishing;
                    batch.swap(pending);
                    shouldPreload = preload;
                    foregroundWork = std::exchange(foregroundPending, false);
                }
                if (finishing && batch.empty())
                    break;

                const bool running = !finishing && !reconciling;
                const bool tickDue = !publishingForeground && Clock::now() >= nextTick;
                foreground |= foregroundWork;
                if ((running && (tickDue || foregroundWork)) || !batch.empty()) {
                    for (auto &input : batch) {
                        acknowledged = input.revision;
                        projection.apply(model, std::move(input));
                        if (&input != &batch.back() && !model.actions.empty())
                            tick(foregroundWork);
                    }
                    batch.clear();
                    if (running || !model.actions.empty())
                        tick(foregroundWork);
                    unpublished = true;
                }
                if (finishing)
                    break;
                if (shouldPreload && !reconciling && !foreground)
                    app->preloadScrollback();

                if (unpublished) {
                    bool slotFree;
                    {
                        std::unique_lock lock(mutex);
                        if (reconciling)
                            wake.wait(lock, [&] { return !update || stop.stop_requested(); });
                        if (stop.stop_requested())
                            continue;
                        slotFree = !update;
                    }
                    if (!slotFree || !deferredEffects.empty())
                        stashEffects();
                    if (slotFree) {
                        if (!deferredEffects.empty())
                            model.effects.swap(deferredEffects);
                        publish(projection, model, acknowledged);
                        unpublished = false;
                    }
                    if (foreground)
                        wakeFrontend();
                    if (slotFree)
                        foreground = false;
                }
                if (reconciling) {
                    std::unique_lock lock(mutex);
                    reconcileRequested = false;
                    wake.notify_all();
                    wake.wait(lock, [&] { return stop.stop_requested(); });
                }
            }
            app->save();
        } catch (...) {
            std::lock_guard lock(mutex);
            failure = std::current_exception();
            wake.notify_all();
        }
    }

    bool drain(Model &model) {
        bool applied = false, done;
        do {
            std::optional<DesktopUpdate> next;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return update || !reconcileRequested || failure; });
                if (failure)
                    std::rethrow_exception(failure);
                next.swap(update);
                done = !reconcileRequested;
            }
            if (next) {
                wake.notify_all();
                frontend.apply(model, std::move(*next));
                applied = true;
            }
        } while (!done);
        return applied;
    }

    void stop() {
        if (!worker.joinable())
            return;
        credentialStop.request_stop();
        {
            std::lock_guard lock(mutex);
            worker.request_stop();
        }
        wake.notify_all();
        worker.join();
    }
};

DesktopCore::DesktopCore(std::function<void()> wakeFrontend)
    : impl_(std::make_unique<Impl>(std::move(wakeFrontend))) {}
DesktopCore::~DesktopCore() { impl_->stop(); }

double DesktopCore::now() const { return impl_->now(); }

bool DesktopCore::exchange(Model &model, bool preload, bool foreground) {
    auto &core = *impl_;
    auto input = core.ready ? core.frontend.collect(model) : DesktopInput{};
    std::optional<DesktopUpdate> update;
    {
        std::lock_guard lock(core.mutex);
        if (core.failure)
            std::rethrow_exception(core.failure);
        if (!input.empty()) {
            core.pending.push_back(std::move(input));
            core.foregroundPending |= foreground;
        }
        core.preload = core.ready && preload;
        update.swap(core.update);
    }
    if (foreground || update)
        core.wake.notify_one();
    if (update) {
        core.frontend.apply(model, std::move(*update));
        core.ready = true;
    }
    return core.ready;
}

void DesktopCore::finish(Model &model, std::function<void()> reconcile) {
    auto &core = *impl_;
    // Reconciliation can wait for an in-flight tick, so cancel keyring work before draining.
    core.credentialStop.request_stop();
    try {
        if (core.worker.joinable() && core.ready) {
            auto input = core.frontend.collect(model);
            {
                std::lock_guard lock(core.mutex);
                if (!input.empty())
                    core.pending.push_back(std::move(input));
                core.reconcileRequested = static_cast<bool>(reconcile);
            }
            if (reconcile) {
                core.wake.notify_all();
                if (core.drain(model)) {
                    reconcile();
                    auto edits = core.frontend.collect(model);
                    if (!edits.empty()) {
                        std::lock_guard lock(core.mutex);
                        core.pending.push_back(std::move(edits));
                    }
                }
            }
        }
    } catch (...) {
        core.stop();
        throw;
    }
    core.stop();
    if (core.failure)
        std::rethrow_exception(core.failure);
}
} // namespace blast

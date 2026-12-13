#include "prx/libSceAgcDriver/Execution/include/Driver/Dispatch/DispatchPreparer.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>

namespace AgcDriver::DriverDetail {

namespace {

constexpr std::size_t DefaultThreads = 2;
constexpr std::size_t MaxThreads = 8;
constexpr std::size_t MaxWaiting = 1024;

struct AtomicCounts {
    std::atomic<std::uint64_t> submitted{0};
    std::atomic<std::uint64_t> ran{0};
    std::atomic<std::uint64_t> ready{0};
    std::atomic<std::uint64_t> waited{0};
    std::atomic<std::uint64_t> notStarted{0};
    std::atomic<std::uint64_t> failed{0};
    std::atomic<std::uint64_t> ranUs{0};
    std::atomic<std::uint64_t> waitedUs{0};
};

AtomicCounts& counts() {
    static AtomicCounts totals;
    return totals;
}

std::uint64_t microsecondsSince(std::chrono::steady_clock::time_point start) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
}

}

void EarlyPreparation::Run() {
    auto expected = State::Waiting;
    if (!state.compare_exchange_strong(expected, State::Running, std::memory_order_acq_rel)) return;
    const auto start = std::chrono::steady_clock::now();
    try {
        result = work();
    } catch (...) {
        result.reset();
        counts().failed.fetch_add(1, std::memory_order_relaxed);
    }
    counts().ranUs.fetch_add(microsecondsSince(start), std::memory_order_relaxed);
    state.store(State::Done, std::memory_order_release);
    counts().ran.fetch_add(1, std::memory_order_relaxed);
    state.notify_all();
}

bool EarlyPreparation::waitForRun() {
    auto expected = State::Waiting;
    if (state.compare_exchange_strong(expected, State::Withdrawn, std::memory_order_acq_rel)) return false;
    while (expected == State::Running) {
        state.wait(State::Running, std::memory_order_acquire);
        expected = state.load(std::memory_order_acquire);
    }
    return expected == State::Done;
}

std::shared_ptr<PreparedDispatch> EarlyPreparation::Take() {
    const bool running = state.load(std::memory_order_acquire) == State::Running;
    const auto start = std::chrono::steady_clock::now();
    if (!waitForRun()) {
        counts().notStarted.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (running) {
        counts().waited.fetch_add(1, std::memory_order_relaxed);
        counts().waitedUs.fetch_add(microsecondsSince(start), std::memory_order_relaxed);
    } else {
        counts().ready.fetch_add(1, std::memory_order_relaxed);
    }
    return std::move(result);
}

void EarlyPreparation::Withdraw() {
    if (waitForRun()) result.reset();
}

DispatchPreparer& DispatchPreparer::Get() {
    static auto& preparer = *new DispatchPreparer;
    return preparer;
}

std::size_t DispatchPreparer::Threads() {
    static const std::size_t threads = [] {
        const char* text = std::getenv("APS5_DISPATCH_PREPARERS");
        return text == nullptr ? DefaultThreads : std::min<std::size_t>(std::strtoull(text, nullptr, 10), MaxThreads);
    }();
    return threads;
}

DispatchPreparer::Counts DispatchPreparer::Totals() {
    const auto load = [](const std::atomic<std::uint64_t>& counter) { return counter.load(std::memory_order_relaxed); };
    const auto& totals = counts();
    return {load(totals.submitted), load(totals.ran), load(totals.ready), load(totals.waited), load(totals.notStarted), load(totals.failed), load(totals.ranUs), load(totals.waitedUs)};
}

std::shared_ptr<EarlyPreparationTicket> DispatchPreparer::Submit(EarlyPreparation::Work work) {
    if (Threads() == 0) return nullptr;
    auto preparation = std::make_shared<EarlyPreparation>(std::move(work));
    {
        std::lock_guard lock(mutex);
        if (stopping || waiting.size() >= MaxWaiting) return nullptr;
        while (threads.size() < Threads()) threads.emplace_back([this] { run(); });
        waiting.push_back(preparation);
    }
    wake.notify_one();
    counts().submitted.fetch_add(1, std::memory_order_relaxed);
    return std::make_shared<EarlyPreparationTicket>(std::move(preparation));
}

void DispatchPreparer::run() {
    NameDriverThread("dispatch-prep");
    for (;;) {
        std::shared_ptr<EarlyPreparation> next;
        {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return stopping || !waiting.empty(); });
            if (waiting.empty()) return;
            next = std::move(waiting.front());
            waiting.pop_front();
        }
        next->Run();
    }
}

void DispatchPreparer::Stop() {
    std::vector<std::thread> stopped;
    {
        std::lock_guard lock(mutex);
        stopping = true;
        waiting.clear();
        stopped = std::move(threads);
        threads.clear();
    }
    wake.notify_all();
    for (auto& thread : stopped) thread.join();
    std::lock_guard lock(mutex);
    stopping = false;
}

}

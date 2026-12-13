#pragma once
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace AgcDriver {

struct PreparedDispatch;

}

namespace AgcDriver::DriverDetail {

class EarlyPreparation {
public:
    using Work = std::function<std::shared_ptr<PreparedDispatch>()>;

    explicit EarlyPreparation(Work work) : work(std::move(work)) {}

    void Run();
    std::shared_ptr<PreparedDispatch> Take();
    void Withdraw();

private:
    enum class State : std::uint8_t { Waiting, Running, Done, Withdrawn };

    bool waitForRun();

    Work work;
    std::shared_ptr<PreparedDispatch> result;
    std::atomic<State> state{State::Waiting};
};

class EarlyPreparationTicket {
public:
    explicit EarlyPreparationTicket(std::shared_ptr<EarlyPreparation> preparation) : preparation(std::move(preparation)) {}
    ~EarlyPreparationTicket() { preparation->Withdraw(); }
    EarlyPreparationTicket(const EarlyPreparationTicket&) = delete;
    EarlyPreparationTicket& operator=(const EarlyPreparationTicket&) = delete;

    std::shared_ptr<PreparedDispatch> Take() const { return preparation->Take(); }

private:
    std::shared_ptr<EarlyPreparation> preparation;
};

class DispatchPreparer {
public:
    struct Counts {
        std::uint64_t submitted = 0;
        std::uint64_t ran = 0;
        std::uint64_t ready = 0;
        std::uint64_t waited = 0;
        std::uint64_t notStarted = 0;
        std::uint64_t failed = 0;
        std::uint64_t ranUs = 0;
        std::uint64_t waitedUs = 0;
    };

    static DispatchPreparer& Get();
    static std::size_t Threads();
    static Counts Totals();

    std::shared_ptr<EarlyPreparationTicket> Submit(EarlyPreparation::Work work);
    void Stop();

private:
    void run();

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::shared_ptr<EarlyPreparation>> waiting;
    std::vector<std::thread> threads;
    bool stopping = false;
};

}

#include "Heartbeat.hpp"
#include "ChildProcess.hpp"
#include "ModuleSlice.hpp"
#include "prx/libSceAgcDriver/Precompile/include/RecordCodec.hpp"
#include <algorithm>
#include <charconv>
#include <format>
#include <iterator>
#include <stdexcept>

namespace AgcDriver::Precompile {

namespace {

constexpr std::chrono::milliseconds SamplePause{20};
constexpr std::chrono::seconds BeatPause{1};
constexpr std::string_view ReasonField = "reason=";

std::string_view TakeWord(std::string_view& rest) {
    const std::size_t end = std::min(rest.find(' '), rest.size());
    const std::string_view word = rest.substr(0, end);
    rest.remove_prefix(std::min(end + 1, rest.size()));
    return word;
}

void ApplyField(HeartbeatLine& line, std::string_view field) {
    const std::size_t equals = field.find('=');
    if (equals == std::string_view::npos) {
        return;
    }
    const std::string_view name = field.substr(0, equals);
    const std::string_view value = field.substr(equals + 1);
    if (name == "module") {
        line.module = ParseModuleIdentity(value);
    } else if (name == "peak") {
        std::from_chars(value.data(), value.data() + value.size(), line.peakBytes);
    }
}

}

HeartbeatLine ParseHeartbeatLine(std::string_view text) {
    HeartbeatLine line;
    line.kind = TakeWord(text);
    while (!text.empty()) {
        if (text.starts_with(ReasonField)) {
            line.reason = text.substr(ReasonField.size());
            break;
        }
        ApplyField(line, TakeWord(text));
    }
    return line;
}

HeartbeatReader::HeartbeatReader(std::filesystem::path file) : file(std::move(file)) {}

std::vector<HeartbeatLine> HeartbeatReader::Read() {
    std::ifstream input(file, std::ios::binary);
    if (!input || !input.seekg(offset)) {
        return {};
    }
    const std::string added{std::istreambuf_iterator<char>(input),
                            std::istreambuf_iterator<char>()};
    offset += static_cast<std::streamoff>(added.size());
    partial += added;
    std::vector<HeartbeatLine> lines;
    std::size_t start = 0;
    for (std::size_t end = partial.find('\n'); end != std::string::npos;
         end = partial.find('\n', start)) {
        std::string_view text(partial.data() + start, end - start);
        if (!text.empty() && text.back() == '\r') {
            text.remove_suffix(1);
        }
        lines.push_back(ParseHeartbeatLine(text));
        start = end + 1;
    }
    partial.erase(0, start);
    return lines;
}

Heartbeat::Heartbeat(const std::filesystem::path& file)
        : output(file, std::ios::binary | std::ios::app) {
    if (!output) {
        throw std::runtime_error("cannot open the heartbeat file " + Utf8Path(file));
    }
}

void Heartbeat::Write(std::string_view line) {
    const std::lock_guard lock(mutex);
    if (!output.is_open()) {
        return;
    }
    output << line << '\n' << std::flush;
    if (!output) {
        throw std::runtime_error("cannot write the heartbeat file");
    }
}

MemoryWatch::MemoryWatch(Heartbeat& heartbeat, std::string subject)
        : heartbeat(heartbeat), subject(std::move(subject)),
          started(std::chrono::steady_clock::now()),
          processPeakAtStart(PeakPrivateMemoryBytes()) {
    sample();
    sampler = std::jthread([this](const std::stop_token& stop) { run(stop); });
}

std::uint64_t MemoryWatch::Finish() {
    sampler.request_stop();
    if (sampler.joinable()) {
        sampler.join();
    }
    sample();
    const std::uint64_t processPeak = PeakPrivateMemoryBytes();
    return processPeak > processPeakAtStart ? std::max(peak, processPeak) : peak;
}

void MemoryWatch::sample() {
    peak = std::max(peak, PrivateMemoryBytes());
}

void MemoryWatch::run(const std::stop_token& stop) {
    auto beat = started + BeatPause;
    std::unique_lock lock(mutex);
    while (!wake.wait_for(lock, stop, SamplePause, [&] { return stop.stop_requested(); })) {
        sample();
        const auto now = std::chrono::steady_clock::now();
        if (now < beat) {
            continue;
        }
        beat = now + BeatPause;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - started);
        try {
            heartbeat.Write(std::format("beat {} elapsed_ms={} private={} peak={}", subject,
                                        elapsed.count(), PrivateMemoryBytes(), peak));
        } catch (const std::exception&) {
            return;
        }
    }
}

}

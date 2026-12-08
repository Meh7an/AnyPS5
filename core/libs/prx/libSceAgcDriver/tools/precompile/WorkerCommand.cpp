#include "Commands.hpp"
#include "CompileWorker.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include <string>

namespace AgcDriver::Precompile {

namespace {

constexpr std::string_view Usage =
        "usage: worker --slice <file> --translated <folder> --store <folder>\n"
        "              --heartbeat <file> [--pipeline-cache]\n"
        "       worker --verify --slice <file> --translated <folder> --store <folder>\n"
        "              [--heartbeat <file>]";

struct WorkerOptions {
    std::filesystem::path slice;
    std::filesystem::path translated;
    std::filesystem::path store;
    std::filesystem::path heartbeat;
    bool pipelineCacheOnly = false;
    bool verify = false;
};

void ApplyArgument(WorkerOptions& options, std::string_view flag, std::string_view value) {
    if (flag == "--slice") {
        options.slice = PathFromUtf8(value);
    } else if (flag == "--translated") {
        options.translated = PathFromUtf8(value);
    } else if (flag == "--store") {
        options.store = PathFromUtf8(value);
    } else if (flag == "--heartbeat") {
        options.heartbeat = PathFromUtf8(value);
    } else {
        throw UsageError(std::string(Usage));
    }
}

WorkerOptions Parse(std::span<const std::string_view> arguments) {
    WorkerOptions options;
    std::string_view flag;
    for (const std::string_view argument : arguments) {
        if (argument == "--verify") {
            options.verify = true;
        } else if (argument == "--pipeline-cache") {
            options.pipelineCacheOnly = true;
        } else if (argument.starts_with("--")) {
            flag = argument;
        } else {
            ApplyArgument(options, flag, argument);
            flag = {};
        }
    }
    if (options.slice.empty() || options.translated.empty() || options.store.empty()
        || !flag.empty() || (!options.verify && options.heartbeat.empty())) {
        throw UsageError(std::string(Usage));
    }
    return options;
}

}

void RunWorker(std::span<const std::string_view> arguments) {
    const WorkerOptions options = Parse(arguments);
    PrepareWorkerEnvironment();
    std::vector<ModuleIdentity> modules = ReadSlice(options.slice);
    const TranslationDirectory translated(options.translated);
    VulkanDevice device(nullptr, VulkanDevice::PipelineBinaries{true});
    Heartbeat heartbeat = options.heartbeat.empty() ? Heartbeat() : Heartbeat(options.heartbeat);
    const WorkerSlice slice{device, translated, options.store, std::move(modules)};
    const bool complete = options.verify
                                  ? VerifySlice(slice, heartbeat).missed == 0
                                  : CompileSlice(slice, options.pipelineCacheOnly, heartbeat)
                                                    .failed
                                            == 0;
    if (!complete) {
        throw ExitRequest{1};
    }
}

}

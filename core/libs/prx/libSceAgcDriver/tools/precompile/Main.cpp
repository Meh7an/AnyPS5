#include "Commands.hpp"
#include "prx/libc/include/general/LogMacros.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

using AgcDriver::Precompile::UsageError;

struct Command {
    std::string_view name;
    std::string_view summary;
    void (*run)(std::span<const std::string_view> arguments);
};

constexpr std::array Commands{
        Command{"identity", "print the GPU, driver and translator version results are stamped with",
                &AgcDriver::Precompile::RunIdentity},
        Command{"inventory", "list or count the recorded shaders (list|stats <directory>)",
                &AgcDriver::Precompile::RunInventory},
        Command{"manifest", "build or show the list of pipelines to compile (build|list|stats)",
                &AgcDriver::Precompile::RunManifest},
        Command{"graphics", "build or show the list of recorded graphics pipelines (build|list|stats)",
                &AgcDriver::Precompile::RunGraphics},
        Command{"translate", "translate recorded shaders to SPIR-V (<output> ...|list <output>)",
                &AgcDriver::Precompile::RunTranslate},
        Command{"worker", "compile or check a slice of the translated modules (--slice <file>)",
                &AgcDriver::Precompile::RunWorker},
        Command{"compile", "compile the translated modules into the store in worker processes",
                &AgcDriver::Precompile::RunCompile},
        Command{"run", "do the whole precompile", nullptr},
};

void WriteHelp(std::ostream& output) {
    output << "agc_precompile <command>\n"
              "agc_precompile --help\n\n"
              "Commands:\n";
    for (const Command& command : Commands) {
        output << "  " << std::left << std::setw(11) << command.name << command.summary;
        if (command.run == nullptr) {
            output << " (not built yet)";
        }
        output << '\n';
    }
}

int WriteLogToStandardError(std::FILE*, const char* text, std::size_t length) {
    std::fwrite(text, 1, length, stderr);
    return std::fflush(stderr);
}

void Run(std::span<const std::string_view> arguments) {
    if (arguments.empty()) {
        throw UsageError("no command given");
    }
    const auto command = std::ranges::find(Commands, arguments.front(), &Command::name);
    if (command == Commands.end()) {
        throw UsageError("unknown command: " + std::string(arguments.front()));
    }
    if (command->run == nullptr) {
        throw UsageError("command not built yet: " + std::string(command->name));
    }
    command->run(arguments.subspan(1));
}

#ifdef _WIN32
std::string Utf8Argument(const wchar_t* argument) {
    const std::u8string text = std::filesystem::path(argument).u8string();
    return std::string(text.begin(), text.end());
}
#else
std::string Utf8Argument(const char* argument) {
    return argument;
}
#endif

}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    LogSink().store(&WriteLogToStandardError, std::memory_order_release);
    std::vector<std::string> text;
    for (int index = 1; index < argc; ++index) {
        text.push_back(Utf8Argument(argv[index]));
    }
    const std::vector<std::string_view> arguments(text.begin(), text.end());
    const bool help = std::ranges::any_of(arguments, [](std::string_view argument) {
        return argument == "--help" || argument == "-h";
    });
    if (help) {
        WriteHelp(std::cout);
        return 0;
    }
    try {
        Run(arguments);
        return 0;
    } catch (const AgcDriver::Precompile::ExitRequest& request) {
        return request.code;
    } catch (const UsageError& error) {
        std::cerr << "agc_precompile: " << error.what() << "\n\n";
        WriteHelp(std::cerr);
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "agc_precompile: " << error.what() << '\n';
        return 1;
    }
}

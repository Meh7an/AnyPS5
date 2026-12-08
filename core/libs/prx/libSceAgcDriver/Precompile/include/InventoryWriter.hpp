#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_INVENTORYWRITER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_INVENTORYWRITER_HPP

#include "prx/libSceAgcDriver/Precompile/include/GraphicsRecords.hpp"
#include "prx/libSceAgcDriver/Precompile/include/Inventory.hpp"
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <variant>

namespace AgcDriver::Precompile {

struct InventoryWriteSummary {
    std::size_t shadersWritten = 0;
    std::size_t shadersPresent = 0;
    std::size_t shadersRepeated = 0;
    std::size_t formsWritten = 0;
    std::size_t formsPresent = 0;
    std::size_t failures = 0;
    std::size_t declarationsWritten = 0;
    std::size_t declarationsPresent = 0;
    std::size_t modulesWritten = 0;
    std::size_t modulesPresent = 0;
    std::size_t pipelinesWritten = 0;
    std::size_t pipelinesPresent = 0;

    bool operator==(const InventoryWriteSummary&) const = default;
};

class InventoryWriter {
public:
    using ErrorHandler = std::function<void(std::string_view message)>;

    InventoryWriter(std::filesystem::path inventory, ErrorHandler firstError);
    ~InventoryWriter();
    InventoryWriter(const InventoryWriter&) = delete;
    InventoryWriter& operator=(const InventoryWriter&) = delete;

    void Add(ShaderRecord record);
    void Add(IndirectThreadsForm form);
    void Add(GraphicsDeclaration declaration);
    void Add(GraphicsModuleRecord record, std::string request);
    void Add(GraphicsPipelineRecord record);
    InventoryWriteSummary Close();

private:
    struct PendingModule {
        GraphicsModuleRecord record;
        std::string request;
    };

    using Job = std::variant<ShaderRecord, IndirectThreadsForm, GraphicsDeclaration,
                             PendingModule, GraphicsPipelineRecord>;

    void enqueue(Job job);
    void run();
    void write(ShaderRecord& record);
    void write(const IndirectThreadsForm& form);
    void write(const GraphicsDeclaration& declaration);
    void write(PendingModule& module);
    void write(const GraphicsPipelineRecord& record);
    void writeUnlessValid(const std::filesystem::path& target, bool valid,
                          std::span<const std::byte> bytes, std::size_t& written,
                          std::size_t& present);
    void writeAtomically(const std::filesystem::path& target, std::span<const std::byte> bytes);

    const std::filesystem::path directory;
    const ErrorHandler reportFirstError;
    const std::uint64_t writerId;
    std::mutex mutex;
    std::condition_variable pending;
    std::deque<Job> jobs;
    bool closing = false;
    InventoryWriteSummary summary;
    std::unordered_set<std::uint64_t> recordedHashes;
    std::set<std::filesystem::path> recordedGraphics;
    std::uint64_t temporaryFiles = 0;
    std::thread worker;
};

}

#endif

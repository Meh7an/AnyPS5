#include "prx/libSceAgcDriver/Precompile/include/InventoryWriter.hpp"
#include "prx/libc/include/HostThread.hpp"
#include <chrono>
#include <exception>
#include <format>

namespace AgcDriver::Precompile {

namespace {

template<typename TValue, typename TRead>
bool HoldsValidFile(const std::filesystem::path& file, const TValue& wanted, TRead read) {
    if (!std::filesystem::exists(file)) {
        return false;
    }
    try {
        return read(file).codeHash == wanted.codeHash;
    } catch (const InventoryError&) {
        return false;
    }
}

template<typename TRead, typename TMatches>
bool HoldsRecord(const std::filesystem::path& file, TRead read, TMatches matches) {
    if (!std::filesystem::exists(file)) {
        return false;
    }
    try {
        return matches(read(file));
    } catch (const RecordError&) {
        return false;
    }
}

}

InventoryWriter::InventoryWriter(std::filesystem::path inventory, ErrorHandler firstError)
        : directory(std::move(inventory)),
          reportFirstError(std::move(firstError)),
          writerId(static_cast<std::uint64_t>(
                  std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(ShaderRecordDirectory(directory));
    std::filesystem::create_directories(IndirectThreadsFormDirectory(directory));
    worker = Libc::StartHostThread([this] { run(); });
}

InventoryWriter::~InventoryWriter() {
    Close();
}

void InventoryWriter::Add(ShaderRecord record) {
    enqueue(std::move(record));
}

void InventoryWriter::Add(IndirectThreadsForm form) {
    enqueue(form);
}

void InventoryWriter::Add(GraphicsDeclaration declaration) {
    enqueue(std::move(declaration));
}

void InventoryWriter::Add(GraphicsModuleRecord record, std::string request) {
    enqueue(PendingModule{std::move(record), std::move(request)});
}

void InventoryWriter::Add(GraphicsPipelineRecord record) {
    enqueue(std::move(record));
}

InventoryWriteSummary InventoryWriter::Close() {
    {
        const std::lock_guard lock(mutex);
        closing = true;
    }
    pending.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
    return summary;
}

void InventoryWriter::enqueue(Job job) {
    {
        const std::lock_guard lock(mutex);
        if (closing) {
            return;
        }
        jobs.push_back(std::move(job));
    }
    pending.notify_one();
}

void InventoryWriter::run() {
    for (;;) {
        std::unique_lock lock(mutex);
        pending.wait(lock, [this] { return closing || !jobs.empty(); });
        if (jobs.empty()) {
            return;
        }
        Job job = std::move(jobs.front());
        jobs.pop_front();
        lock.unlock();
        try {
            std::visit([this](auto& value) { write(value); }, job);
        } catch (const std::exception& error) {
            if (summary.failures++ == 0 && reportFirstError) {
                reportFirstError(error.what());
            }
        }
    }
}

void InventoryWriter::write(ShaderRecord& record) {
    record.codeHash = CodeHash(record.code);
    if (recordedHashes.contains(record.codeHash)) {
        ++summary.shadersRepeated;
        return;
    }
    const auto target = ShaderRecordPath(directory, record.codeHash);
    if (HoldsValidFile(target, record, ReadShaderRecord)) {
        ++summary.shadersPresent;
    } else {
        writeAtomically(target, Serialize(record));
        ++summary.shadersWritten;
    }
    recordedHashes.insert(record.codeHash);
}

void InventoryWriter::write(const IndirectThreadsForm& form) {
    const auto target = IndirectThreadsFormPath(directory, form.codeHash, form.waveSize);
    if (HoldsValidFile(target, form, ReadIndirectThreadsForm)) {
        ++summary.formsPresent;
        return;
    }
    writeAtomically(target, Serialize(form));
    ++summary.formsWritten;
}

void InventoryWriter::write(const GraphicsDeclaration& declaration) {
    const std::uint64_t key = DeclarationKey(declaration);
    const auto target = GraphicsDeclarationPath(directory, key);
    if (!recordedGraphics.insert(target).second) {
        return;
    }
    const bool valid = HoldsRecord(target, ReadGraphicsDeclaration,
                                   [&](const auto& found) { return DeclarationKey(found) == key; });
    writeUnlessValid(target, valid, Serialize(declaration), summary.declarationsWritten,
                     summary.declarationsPresent);
}

void InventoryWriter::write(PendingModule& module) {
    const auto target = GraphicsModulePath(directory, module.record.identity);
    if (!recordedGraphics.insert(target).second) {
        return;
    }
    const bool valid = HoldsRecord(target, ReadGraphicsModuleRecord, [&](const auto& found) {
        return found.identity == module.record.identity;
    });
    if (!valid) {
        PackRequest(module.record, module.request);
    }
    writeUnlessValid(target, valid,
                     valid ? std::vector<std::byte>() : Serialize(module.record),
                     summary.modulesWritten, summary.modulesPresent);
}

void InventoryWriter::write(const GraphicsPipelineRecord& record) {
    const std::uint64_t key = PipelineKey(record);
    const auto target = GraphicsPipelinePath(directory, key);
    if (!recordedGraphics.insert(target).second) {
        return;
    }
    const bool valid = HoldsRecord(target, ReadGraphicsPipelineRecord,
                                   [&](const auto& found) { return PipelineKey(found) == key; });
    writeUnlessValid(target, valid, Serialize(record), summary.pipelinesWritten,
                     summary.pipelinesPresent);
}

void InventoryWriter::writeUnlessValid(const std::filesystem::path& target, bool valid,
                                       std::span<const std::byte> bytes, std::size_t& written,
                                       std::size_t& present) {
    if (valid) {
        ++present;
        return;
    }
    std::filesystem::create_directories(target.parent_path());
    writeAtomically(target, bytes);
    ++written;
}

void InventoryWriter::writeAtomically(const std::filesystem::path& target,
                                      std::span<const std::byte> bytes) {
    auto temporary = target;
    temporary += std::format(".{:x}-{}.tmp", writerId, temporaryFiles++);
    WriteThenRename(temporary, target, bytes);
}

}

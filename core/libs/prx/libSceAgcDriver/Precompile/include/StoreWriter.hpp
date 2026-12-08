#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_STOREWRITER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_PRECOMPILE_INCLUDE_STOREWRITER_HPP

#include "prx/libSceAgcDriver/Precompile/include/Store.hpp"
#include <filesystem>

namespace AgcDriver::Precompile {

class PipelineStoreWriter {
public:
    PipelineStoreWriter(std::filesystem::path directory, const StoreHeader& header);

    void Write(const ModuleEntry& entry) const;

private:
    std::filesystem::path directory;
    DeviceStamps device;
};

}

#endif

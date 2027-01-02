#include "build_record.h"

#include "runtime_config.h"

#include <fstream>
#include <iterator>

namespace RuntimeBuild {

const BuildRecord& Current() {
    static const BuildRecord record = [] {
        const auto directory = RuntimeConfigFile::ExecutableDirectory();
        if (!directory) return BuildRecord{};
        std::ifstream input(*directory / kFileName, std::ios::binary);
        if (!input) return BuildRecord{};
        return BuildRecord::Parse(std::string(std::istreambuf_iterator<char>(input), {}));
    }();
    return record;
}

} // namespace RuntimeBuild

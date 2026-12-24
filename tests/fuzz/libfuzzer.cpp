#include "targets.h"

#include <cstdlib>
#include <cstring>
#include <fstream>

// CHORA_FUZZ_SEEDS=DIR writes the seeds there and exits.
extern "C" int LLVMFuzzerInitialize(int*, char***) {
    if (const char* dir = std::getenv("CHORA_FUZZ_SEEDS")) {
        int n = 0;
        for (const std::string& s : fuzzSeeds(CHORA_FUZZ_TARGET)) std::ofstream(std::string(dir) + "/seed" + std::to_string(n++), std::ios::binary) << s;
        std::exit(0);
    }
    return 0;
}
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    fuzzOne(CHORA_FUZZ_TARGET, data, size);
    return 0;
}

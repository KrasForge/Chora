// One libFuzzer program per target, chosen at compile time.
#include "Targets.h"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    chora::fuzz::once(chora::fuzz::CHORA_FUZZ_TARGET, data, size);
    return 0;
}

// The same targets as a guest of Laplace (docs/testing/fuzzing.md there): Laplace pins the machine at
// the first snapshot call, hands over one input per iteration and records the one that crashes.
// Any other kernel answers ENOSYS; then the files named on the command line are run once each,
// which is how a crash found elsewhere is replayed and how the corpus is checked in the test suite.
//
//   chora_fuzz_guest <target> [file or folder...]
#include "Targets.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#if defined(__linux__)
#include <unistd.h>
#endif

namespace {

constexpr long kSnapshot = 0x1F00, kDone = 0x1F01; // LP_NR_FUZZ_SNAPSHOT, LP_NR_FUZZ_DONE
constexpr int kOk = 0;
std::uint8_t g_input[65536];

int replay(chora::fuzz::Target target, const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    const std::string data((std::istreambuf_iterator<char>(in)), {});
    if (!in.good() && !in.eof()) return 0;
    chora::fuzz::once(target, reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    const auto target = argc > 1 ? chora::fuzz::find(argv[1]) : nullptr;
    if (!target) {
        std::fprintf(stderr, "usage: chora_fuzz_guest <target> [file or folder...]\n");
        return 2;
    }
#if defined(__linux__)
    if (argc == 2) {
        chora::fuzz::once(target, g_input, 0); // warm up before the machine is pinned
        for (;;) {
            const long n = syscall(kSnapshot, g_input, sizeof g_input);
            if (n < 0) break;
            chora::fuzz::once(target, g_input, static_cast<std::size_t>(n));
            syscall(kDone, kOk);
        }
        std::fprintf(stderr, "not running in Laplace with fuzzing on; name files to replay\n");
        return 3;
    }
#endif
    int ran = 0;
    for (int i = 2; i < argc; ++i) {
        if (!std::filesystem::is_directory(argv[i])) {
            ran += replay(target, argv[i]);
            continue;
        }
        for (const auto& e : std::filesystem::directory_iterator(argv[i])) ran += replay(target, e.path());
    }
    std::printf("%s: %d inputs\n", argv[1], ran);
    return ran > 0 ? 0 : 1;
}

// Replays every seed and simple mutations of it, in every build and on every system.
// With `--dump-seeds TARGET DIR`, writes the canonical seeds for TARGET into DIR and exits.
#include "targets.h"

#include "chora/core/rng.h"
#include "check.h"

#include <algorithm>
#include <fstream>

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--dump-seeds") {
        const auto known = fuzzTargets();
        const std::string target = argv[2];
        if (std::find(known.begin(), known.end(), target) == known.end()) {
            std::fprintf(stderr, "unknown fuzz target: %s\n", target.c_str());
            return 2;
        }
        const auto seeds = fuzzSeeds(target);
        for (std::size_t i = 0; i < seeds.size(); ++i) {
            std::ofstream out(std::string(argv[3]) + "/seed" + std::to_string(i), std::ios::binary);
            if (!out) return 2;
            out.write(seeds[i].data(), static_cast<std::streamsize>(seeds[i].size()));
            if (!out) return 2;
        }
        return 0;
    }
    for (const std::string& target : fuzzTargets()) {
        const auto seeds = fuzzSeeds(target);
        for (std::size_t s = 0; s < seeds.size(); ++s)
            for (std::uint64_t round = 0; round < 1500; ++round) {
                std::string input = seeds[s];
                chora::Rng r(1, chora::streamId(target), s, round);
                for (std::uint64_t k = 0; round && k < 1 + round % 5; ++k) input[r.next() % input.size()] = static_cast<char>(r.next());
                if (round % 7 == 3) input.resize(r.next() % input.size());
                fuzzOne(target, reinterpret_cast<const std::uint8_t*>(input.data()), input.size());
            }
        std::printf("%s: %zu seeds\n", target.c_str(), seeds.size());
    }
    return finish("fuzz corpus");
}

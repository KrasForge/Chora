// Replays every seed and simple mutations of it, in every build and on every system.
#include "targets.h"

#include "chora/core/rng.h"
#include "check.h"

int main() {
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

#pragma once

#include <cmath>
#include <cstdint>

namespace IKore::sim {

class DeterministicRng {
public:
    explicit DeterministicRng(std::uint64_t seedVal = 0) : state_(seedVal) {}

    void seed(std::uint64_t seedVal) { state_ = seedVal; }
    std::uint64_t state() const { return state_; }
    void setState(std::uint64_t rawState) { state_ = rawState; }

    // SplitMix64 step
    std::uint64_t nextU64() {
        state_ += 0x9E3779B97F4A7C15ULL;
        std::uint64_t x = state_;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
        return x ^ (x >> 31);
    }

    double nextDouble() {
        constexpr double kInv2Pow53 = 1.0 / 9007199254740992.0;
        return static_cast<double>(nextU64() >> 11) * kInv2Pow53;
    }

    float nextFloat() { return static_cast<float>(nextDouble()); }

    int nextInt(int lo, int hi) {
        if (hi <= lo) return lo;
        const auto span = static_cast<std::uint64_t>(hi - lo) + 1ULL;
        return lo + static_cast<int>(nextU64() % span);
    }

private:
    std::uint64_t state_ = 0;
};

struct FixedTimestep {
    double fixedDelta = 1.0 / 60.0;
    double accumulator = 0.0;
    int maxSteps = 8;

    int stepsFor(double frameDt) {
        if (fixedDelta <= 0.0) return 0;
        accumulator += frameDt;
        int ran = 0;
        while (accumulator >= fixedDelta && ran < maxSteps) {
            accumulator -= fixedDelta;
            ++ran;
        }
        if (accumulator >= fixedDelta) accumulator = std::fmod(accumulator, fixedDelta);
        return ran;
    }

    double alpha() const { return fixedDelta > 0.0 ? accumulator / fixedDelta : 0.0; }
};

class Simulation {
public:
    explicit Simulation(std::uint64_t seed = 0, double fixedDelta = 1.0 / 60.0, int maxSteps = 8)
        : clock_{fixedDelta, 0.0, maxSteps}, rng_(seed) {}

    void reset(std::uint64_t seed) {
        rng_.seed(seed);
        tick_ = 0;
        clock_.accumulator = 0.0;
    }

    template <typename StepFn>
    int advance(double frameDt, StepFn&& onStep) {
        const int count = clock_.stepsFor(frameDt);
        for (int i = 0; i < count; ++i) {
            onStep(tick_, rng_);
            ++tick_;
        }
        return count;
    }

    std::uint64_t tick() const { return tick_; }
    double fixedDelta() const { return clock_.fixedDelta; }
    double alpha() const { return clock_.alpha(); }
    DeterministicRng& rng() { return rng_; }

private:
    FixedTimestep clock_;
    DeterministicRng rng_;
    std::uint64_t tick_ = 0;
};

} // namespace IKore::sim

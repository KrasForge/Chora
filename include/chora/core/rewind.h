#pragma once

#include "chora/core/state.h"
#include "chora/core/xxhash.h"

#include <deque>
#include <vector>

namespace chora {

// Ring buffer over the states of consecutive ticks: one keyframe per segment, then for each tick only the
// cells that changed. Any tick that is still held comes back bit for bit. Old history leaves a whole
// segment at a time.
class RingBufferRewind {
public:
    explicit RingBufferRewind(std::uint64_t capacityTicks = 1u << 20, std::uint32_t keyframeEvery = 128)
        : capacity_(capacityTicks ? capacityTicks : 1), every_(keyframeEvery ? keyframeEvery : 1) {}

    void push(std::uint64_t tick, const Cells& state) {
        if (!empty() && (tick != newest() + 1 || state.size() != last_.size())) throw Error("rewind.gap", "ticks must be consecutive and of one layout");
        if (empty() || segments_.back().deltas.size() + 1 >= every_) segments_.push_back({tick, state, {}});
        else segments_.back().deltas.push_back(diff(last_, state));
        last_ = state;
        while (segments_.size() > 1 && newest() - segments_[1].first + 1 >= capacity_) segments_.pop_front();
    }
    bool empty() const { return segments_.empty(); }
    std::uint64_t oldest() const { return segments_.front().first; }
    std::uint64_t newest() const { return segments_.back().first + segments_.back().deltas.size(); }
    bool holds(std::uint64_t tick) const { return !empty() && tick >= oldest() && tick <= newest(); }

    Cells at(std::uint64_t tick) const {
        const Segment& s = segments_[find(tick)];
        Cells state = s.key;
        for (std::size_t i = 0; i < static_cast<std::size_t>(tick - s.first); ++i) apply(state, s.deltas[i]);
        return state;
    }
    // Forgets everything after the tick and returns the state there.
    Cells truncate(std::uint64_t tick) {
        const std::size_t i = find(tick);
        last_ = at(tick);
        segments_.resize(i + 1);
        segments_.back().deltas.resize(static_cast<std::size_t>(tick - segments_.back().first));
        return last_;
    }
    // A history of its own that begins at the tick, for a run that goes on differently from there.
    RingBufferRewind fork(std::uint64_t tick) const {
        RingBufferRewind out(capacity_, every_);
        out.push(tick, at(tick));
        return out;
    }
    std::size_t bytes() const {
        std::size_t n = last_.size() * 8;
        for (const Segment& s : segments_) {
            n += s.key.size() * 8;
            for (const auto& d : s.deltas) n += d.size() * 8;
        }
        return n;
    }

private:
    using Words = std::vector<std::uint64_t>;
    struct Segment {
        std::uint64_t first = 0;
        Cells key;
        std::vector<Words> deltas;
    };
    std::size_t find(std::uint64_t tick) const {
        if (!holds(tick)) throw Error("rewind.out_of_range", "tick " + std::to_string(tick) + " is not held");
        std::size_t lo = 0, hi = segments_.size();
        while (hi - lo > 1) {
            const std::size_t mid = (lo + hi) / 2;
            (segments_[mid].first <= tick ? lo : hi) = mid;
        }
        return lo;
    }
    static std::uint64_t word(const double& d) {
        std::uint64_t u;
        std::memcpy(&u, &d, 8);
        return u;
    }
    // Runs of changed cells: (start << 32 | length), then the exclusive-or of old and new.
    static Words diff(const Cells& from, const Cells& to) {
        Words out;
        for (std::size_t i = 0; i < to.size();) {
            if (word(from[i]) == word(to[i])) {
                ++i;
                continue;
            }
            const std::size_t head = out.size(), start = i;
            out.push_back(0);
            for (; i < to.size() && word(from[i]) != word(to[i]); ++i) out.push_back(word(from[i]) ^ word(to[i]));
            out[head] = static_cast<std::uint64_t>(start) << 32 | (i - start);
        }
        return out;
    }
    static void apply(Cells& state, const Words& delta) {
        for (std::size_t i = 0; i < delta.size();) {
            const auto start = static_cast<std::size_t>(delta[i] >> 32), n = static_cast<std::size_t>(delta[i] & 0xffffffffu);
            for (std::size_t k = 0; k < n; ++k) {
                const std::uint64_t u = word(state[start + k]) ^ delta[i + 1 + k];
                std::memcpy(&state[start + k], &u, 8);
            }
            i += 1 + n;
        }
    }

    std::uint64_t capacity_;
    std::uint32_t every_;
    std::deque<Segment> segments_;
    Cells last_;
};

inline std::uint64_t stateXxh64(const Cells& cells, std::uint64_t tick) { return xxh64(cells.data(), cells.size() * 8, tick); }
inline std::string hex64(std::uint64_t v) {
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i, v >>= 4) out[static_cast<std::size_t>(i)] = "0123456789abcdef"[v & 15];
    return out;
}

} // namespace chora

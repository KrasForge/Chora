#pragma once

#include "ecs_rewind/WorldCodec.h"

#include <deque>

namespace chora {

// Ring buffer of world states: one keyframe per segment, then exact byte deltas. Any retained tick
// is reconstructed bit for bit. Old history is dropped a whole segment at a time.
class TickLog {
public:
    explicit TickLog(std::uint64_t capacityTicks = 1u << 20, std::uint32_t keyframeEvery = 256)
        : capacity_(capacityTicks), every_(keyframeEvery ? keyframeEvery : 1) {}

    void push(std::uint64_t tick, const Bytes& state) {
        if (!segments_.empty() && tick != newest() + 1) throw Error("rewind.gap", "ticks must be consecutive");
        if (segments_.empty() || segments_.back().deltas.size() + 1 >= every_) {
            segments_.push_back({tick, state, {}});
        } else {
            segments_.back().deltas.push_back(diff(last_, state));
        }
        last_ = state;
        while (segments_.size() > 1 && newest() - segments_[1].first + 1 >= capacity_) segments_.pop_front();
    }

    bool empty() const { return segments_.empty(); }
    std::uint64_t oldest() const { return segments_.front().first; }
    std::uint64_t newest() const { return segments_.back().first + segments_.back().deltas.size(); }
    bool holds(std::uint64_t tick) const { return !empty() && tick >= oldest() && tick <= newest(); }

    Bytes at(std::uint64_t tick) const {
        const Segment& s = segments_[find(tick)];
        Bytes state = s.key;
        for (std::uint64_t i = 0; i < tick - s.first; ++i) apply(state, s.deltas[static_cast<std::size_t>(i)]);
        return state;
    }

    // Forgets everything after `tick` and returns the state there.
    Bytes truncate(std::uint64_t tick) {
        Bytes state = at(tick);
        const std::size_t i = find(tick);
        segments_.resize(i + 1);
        segments_.back().deltas.resize(static_cast<std::size_t>(tick - segments_.back().first));
        last_ = state;
        return state;
    }

    std::size_t bytes() const {
        std::size_t n = last_.size();
        for (const Segment& s : segments_) {
            n += s.key.size();
            for (const Bytes& d : s.deltas) n += d.size();
        }
        return n;
    }

private:
    struct Segment {
        std::uint64_t first = 0;
        Bytes key;
        std::vector<Bytes> deltas;
    };

    std::size_t find(std::uint64_t tick) const {
        if (!holds(tick)) throw Error("rewind.out_of_range", "tick " + std::to_string(tick) + " is not in the log");
        std::size_t lo = 0, hi = segments_.size();
        while (hi - lo > 1) {
            const std::size_t mid = (lo + hi) / 2;
            (segments_[mid].first <= tick ? lo : hi) = mid;
        }
        return lo;
    }

    // New size, then (skip, length, bytes) runs. Runs closer than a header are merged.
    static Bytes diff(const Bytes& from, const Bytes& to) {
        Bytes out;
        Writer w(out);
        w(static_cast<std::uint32_t>(to.size()));
        const auto same = [&](std::size_t i) { return i < from.size() && from[i] == to[i]; };
        std::size_t i = 0, last = 0;
        while (i < to.size()) {
            if (same(i)) {
                ++i;
                continue;
            }
            std::size_t end = i + 1, quiet = 0;
            for (std::size_t j = end; j < to.size() && quiet < 8; ++j) {
                if (same(j)) {
                    ++quiet;
                } else {
                    quiet = 0;
                    end = j + 1;
                }
            }
            w(static_cast<std::uint32_t>(i - last));
            w(static_cast<std::uint32_t>(end - i));
            out.insert(out.end(), to.begin() + static_cast<std::ptrdiff_t>(i),
                       to.begin() + static_cast<std::ptrdiff_t>(end));
            last = i = end;
        }
        return out;
    }

    static void apply(Bytes& state, const Bytes& delta) {
        Reader r(delta.data(), delta.size());
        std::uint32_t size;
        r(size);
        state.resize(size);
        std::size_t read = 4, pos = 0;
        while (read < delta.size()) {
            std::uint32_t skip, len;
            Reader h(delta.data() + read, delta.size() - read);
            h(skip);
            h(len);
            read += 8;
            pos += skip;
            std::copy_n(delta.begin() + static_cast<std::ptrdiff_t>(read), len,
                        state.begin() + static_cast<std::ptrdiff_t>(pos));
            read += len;
            pos += len;
        }
    }

    std::uint64_t capacity_;
    std::uint32_t every_;
    std::deque<Segment> segments_;
    Bytes last_;
};

} // namespace chora

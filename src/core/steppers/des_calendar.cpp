#include "chora/core/steppers.h"

#include <utility>

namespace chora::core {

bool DesCalendarHeap::less(const DesEvent& a, const DesEvent& b) {
    if (a.timestamp_ns != b.timestamp_ns) return a.timestamp_ns < b.timestamp_ns;
    if (a.priority != b.priority) return a.priority < b.priority;
    return a.event_id < b.event_id;
}

void DesCalendarHeap::push(const DesEvent& ev) {
    heap_.push_back(ev);
    std::size_t i = heap_.size() - 1;
    while (i > 0) {
        const std::size_t parent = (i - 1) / 2;
        if (!less(heap_[i], heap_[parent])) break;
        std::swap(heap_[i], heap_[parent]);
        i = parent;
    }
}

DesEvent DesCalendarHeap::pop() {
    if (heap_.empty()) throw Error("des.empty", "pop from empty DES calendar heap");
    DesEvent out = heap_.front();
    if (heap_.size() == 1) {
        heap_.pop_back();
        return out;
    }
    heap_.front() = heap_.back();
    heap_.pop_back();
    std::size_t i = 0;
    const std::size_t n = heap_.size();
    while (true) {
        const std::size_t left = 2 * i + 1;
        const std::size_t right = 2 * i + 2;
        std::size_t best = i;
        if (left < n && less(heap_[left], heap_[best])) best = left;
        if (right < n && less(heap_[right], heap_[best])) best = right;
        if (best == i) break;
        std::swap(heap_[i], heap_[best]);
        i = best;
    }
    return out;
}

} // namespace chora::core

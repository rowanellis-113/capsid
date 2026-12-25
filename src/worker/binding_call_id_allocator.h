#ifndef WORKERLET_BINDING_CALL_ID_ALLOCATOR_H
#define WORKERLET_BINDING_CALL_ID_ALLOCATOR_H

#include <cstddef>
#include <cstdint>
#include <limits>

namespace workerlet {

// Disjoint 64-bit Binding call_id spaces (single-worker-cdp.md §7.4.6
// [G-P3-DisjointCallIdSpaces]):
//   - Ordinary Binding RPCs:  [1, (1ULL << 63) - 1]
//   - Idle Binding CDP evals: [1ULL << 63, UINT64_MAX]
struct BindingCallIdAllocator {
    static constexpr uint64_t kOrdinaryMax = (uint64_t{1} << 63) - 1;
    static constexpr uint64_t kSynthMin = uint64_t{1} << 63;

    uint64_t next_ordinary = 1;
    uint64_t next_synth = kSynthMin;

    template <typename IsActiveFn>
    uint64_t allocate_ordinary(size_t active_count, IsActiveFn&& is_active) {
        for (size_t probe = 0; probe <= active_count; ++probe) {
            const uint64_t candidate = next_ordinary;
            next_ordinary = candidate >= kOrdinaryMax ? 1 : candidate + 1;
            if (candidate != 0 && candidate <= kOrdinaryMax && !is_active(candidate)) {
                return candidate;
            }
        }
        return 0;
    }

    template <typename IsActiveFn>
    uint64_t allocate_synth(size_t active_count, IsActiveFn&& is_active) {
        const uint64_t max_u64 = (std::numeric_limits<uint64_t>::max)();
        for (size_t probe = 0; probe <= active_count; ++probe) {
            const uint64_t candidate = next_synth;
            next_synth = candidate == max_u64 ? kSynthMin : candidate + 1;
            if (candidate >= kSynthMin && !is_active(candidate)) {
                return candidate;
            }
        }
        return 0;
    }
};

} // namespace workerlet

#endif

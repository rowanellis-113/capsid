#ifndef WORKERLET_SRC_BOUNDED_ID_SET_H_
#define WORKERLET_SRC_BOUNDED_ID_SET_H_

#include "common/flat_u64_map.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace workerlet {

// Bounded FIFO ring + 256-bit sliding window (with automatic fallback to an
// open-addressed hash table for heavily out-of-order sequences). Normal
// monotonic / bounded-concurrency traffic runs in O(1) with zero hash-table
// allocation or L1-thrashing random probes while preserving exact FIFO-set
// semantics for arbitrary uint64_t request ID sequences.
//
// The ring starts empty (0 B cold), allocates kInitialCapacity slots (512 B) on
// first insert, and doubles geometrically up to kCapacity (2,048 slots = 16 KiB)
// before switching to FIFO eviction so low-concurrency pooled workers do not
// eagerly dirty 16 KiB per set on their first request.
class BoundedIdSet {
  public:
    enum : size_t {
        kInitialCapacity = 64,
        kCapacity = 2048,
        kTableSize = kCapacity * 2,
        kWindowBits = 256,
    };
    static_assert((kInitialCapacity & (kInitialCapacity - 1)) == 0,
                  "kInitialCapacity must be power of two");
    static_assert((kCapacity & (kCapacity - 1)) == 0, "kCapacity must be power of two");
    static_assert(kInitialCapacity <= kCapacity, "kInitialCapacity must not exceed kCapacity");
    static_assert((kTableSize & (kTableSize - 1)) == 0, "kTableSize must be power of two");

    BoundedIdSet() : head_(0), count_(0), window_hi_(0), slow_ops_(0), use_table_(false) {
        recent_bits_[0] = 0;
        recent_bits_[1] = 0;
        recent_bits_[2] = 0;
        recent_bits_[3] = 0;
    }

    size_t size() const noexcept { return count_; }
    size_t ring_capacity() const noexcept { return ring_.size(); }
    bool using_table() const noexcept { return use_table_; }

    bool contains(uint64_t id) const {
        if (id == 0 || count_ == 0 || id > window_hi_) {
            return false;
        }
        if (use_table_) {
            return contains_in_table(id);
        }
        const uint64_t d = window_hi_ - id;
        if (d < kWindowBits) {
            return (recent_bits_[d >> 6] & (uint64_t(1) << (d & 63))) != 0;
        }
        const size_t mask = ring_.size() - 1;
        for (size_t i = 0; i < count_; ++i) {
            if (ring_[(head_ + i) & mask] == id) {
                return true;
            }
        }
        return false;
    }

    void insert(uint64_t id) {
        if (id == 0) {
            return;
        }
        if (use_table_) {
            insert_with_table(id);
            return;
        }
        if (id > window_hi_) {
            const uint64_t shift = id - window_hi_;
            if (count_ == 0 || shift >= kWindowBits) {
                recent_bits_[0] = 1ULL;
                recent_bits_[1] = 0;
                recent_bits_[2] = 0;
                recent_bits_[3] = 0;
            } else {
                shift_recent_left(shift);
                recent_bits_[0] |= 1ULL;
            }
            window_hi_ = id;
            push_ring_no_table(id);
            return;
        }
        const uint64_t d = window_hi_ - id;
        if (d < kWindowBits) {
            const uint64_t bit = uint64_t(1) << (d & 63);
            if ((recent_bits_[d >> 6] & bit) != 0) {
                return;
            }
            recent_bits_[d >> 6] |= bit;
            push_ring_no_table(id);
            return;
        }
        if (++slow_ops_ >= 4) {
            promote_to_table();
            insert_with_table(id);
            return;
        }
        const size_t mask = ring_.size() - 1;
        for (size_t i = 0; i < count_; ++i) {
            if (ring_[(head_ + i) & mask] == id) {
                return;
            }
        }
        push_ring_no_table(id);
    }

  private:
    void shift_recent_left(uint64_t shift) {
        const size_t word_shift = static_cast<size_t>(shift >> 6);
        const unsigned bit_shift = static_cast<unsigned>(shift & 63);
        if (bit_shift == 0) {
            for (int w = 3; w >= 0; --w) {
                recent_bits_[w] =
                    (w >= static_cast<int>(word_shift)) ? recent_bits_[w - word_shift] : 0;
            }
        } else {
            const unsigned inv = 64u - bit_shift;
            for (int w = 3; w >= 0; --w) {
                const int src = w - static_cast<int>(word_shift);
                uint64_t v = 0;
                if (src >= 0) {
                    v = recent_bits_[src] << bit_shift;
                    if (src - 1 >= 0) {
                        v |= recent_bits_[src - 1] >> inv;
                    }
                }
                recent_bits_[w] = v;
            }
        }
    }

    void evict_from_window(uint64_t evicted) {
        if (evicted <= window_hi_) {
            const uint64_t d = window_hi_ - evicted;
            if (d < kWindowBits) {
                recent_bits_[d >> 6] &= ~(uint64_t(1) << (d & 63));
            }
        }
    }

    void ensure_ring_space() {
        if (ring_.empty()) {
            ring_.assign(kInitialCapacity, 0);
            return;
        }
        if (count_ == ring_.size() && ring_.size() < kCapacity) {
            const size_t old_cap = ring_.size();
            const size_t new_cap = std::min<size_t>(kCapacity, old_cap * 2);
            std::vector<uint64_t> next(new_cap, 0);
            const size_t old_mask = old_cap - 1;
            for (size_t i = 0; i < count_; ++i) {
                next[i] = ring_[(head_ + i) & old_mask];
            }
            ring_.swap(next);
            head_ = 0;
        }
    }

    void push_ring_no_table(uint64_t id) {
        ensure_ring_space();
        const size_t mask = ring_.size() - 1;
        if (count_ == kCapacity) {
            const uint64_t evicted = ring_[head_];
            evict_from_window(evicted);
            ring_[head_] = id;
            head_ = (head_ + 1) & mask;
        } else {
            ring_[(head_ + count_) & mask] = id;
            ++count_;
        }
    }

    void promote_to_table() {
        table_.assign(kTableSize, 0);
        if (count_ > 0) {
            const size_t mask = ring_.size() - 1;
            for (size_t i = 0; i < count_; ++i) {
                insert_into_table(ring_[(head_ + i) & mask]);
            }
        }
        use_table_ = true;
    }

    bool contains_in_table(uint64_t id) const {
        const size_t mask = kTableSize - 1;
        size_t idx = static_cast<size_t>(mix_u64(id)) & mask;
        while (table_[idx] != 0) {
            if (table_[idx] == id) {
                return true;
            }
            idx = (idx + 1) & mask;
        }
        return false;
    }

    void insert_with_table(uint64_t id) {
        const size_t mask = kTableSize - 1;
        size_t idx = static_cast<size_t>(mix_u64(id)) & mask;
        while (table_[idx] != 0) {
            if (table_[idx] == id) {
                return;
            }
            idx = (idx + 1) & mask;
        }
        if (id > window_hi_) {
            window_hi_ = id;
        }
        ensure_ring_space();
        const size_t ring_mask = ring_.size() - 1;
        if (count_ == kCapacity) {
            const uint64_t evicted = ring_[head_];
            erase_from_table(evicted);
            ring_[head_] = id;
            head_ = (head_ + 1) & ring_mask;
            insert_into_table(id);
        } else {
            ring_[(head_ + count_) & ring_mask] = id;
            ++count_;
            table_[idx] = id;
        }
    }

    void insert_into_table(uint64_t id) {
        const size_t mask = kTableSize - 1;
        size_t idx = static_cast<size_t>(mix_u64(id)) & mask;
        while (table_[idx] != 0) {
            idx = (idx + 1) & mask;
        }
        table_[idx] = id;
    }

    void erase_from_table(uint64_t id) {
        const size_t mask = kTableSize - 1;
        size_t idx = static_cast<size_t>(mix_u64(id)) & mask;
        while (table_[idx] != 0) {
            if (table_[idx] == id) {
                size_t hole = idx;
                size_t next = (hole + 1) & mask;
                while (table_[next] != 0) {
                    const size_t home = static_cast<size_t>(mix_u64(table_[next])) & mask;
                    if (((hole - home) & mask) < ((next - home) & mask)) {
                        table_[hole] = table_[next];
                        hole = next;
                    }
                    next = (next + 1) & mask;
                }
                table_[hole] = 0;
                return;
            }
            idx = (idx + 1) & mask;
        }
    }

    std::vector<uint64_t> ring_;
    std::vector<uint64_t> table_;
    size_t head_;
    size_t count_;
    uint64_t window_hi_;
    uint64_t recent_bits_[4];
    uint8_t slow_ops_;
    bool use_table_;
};

} // namespace workerlet

#endif // WORKERLET_SRC_BOUNDED_ID_SET_H_

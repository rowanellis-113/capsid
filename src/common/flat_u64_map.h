#ifndef WORKERLET_FLAT_U64_MAP_H
#define WORKERLET_FLAT_U64_MAP_H

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace workerlet {

inline uint64_t mix_u64(uint64_t x) noexcept {
    x ^= x >> 30;
    x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64_C(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

// Open-addressed power-of-2 flat hash map keyed by uint64_t (accepts full
// 64-bit key space including 0) with backward-shift deletion and zero
// per-request node allocations after initial reserve(). C++11 compatible so
// both workerlet-core and workerlet_runtime share one implementation.
template <typename V, size_t MaxLoadPercent = 50> class FlatU64Map {
  public:
    struct Entry {
        uint64_t first;
        V second;
        bool occupied;

        Entry() : first(0), second(), occupied(false) {}
    };

    class iterator {
      public:
        iterator() : cur_(NULL), end_(NULL) {}
        iterator(Entry* cur, Entry* end) : cur_(cur), end_(end) { advance_to_occupied(); }

        Entry& operator*() const { return *cur_; }
        Entry* operator->() const { return cur_; }
        iterator& operator++() {
            ++cur_;
            advance_to_occupied();
            return *this;
        }
        bool operator==(const iterator& other) const { return cur_ == other.cur_; }
        bool operator!=(const iterator& other) const { return cur_ != other.cur_; }

      private:
        friend class FlatU64Map;
        void advance_to_occupied() {
            while (cur_ != end_ && !cur_->occupied) {
                ++cur_;
            }
        }
        Entry* cur_;
        Entry* end_;
    };

    class const_iterator {
      public:
        const_iterator() : cur_(NULL), end_(NULL) {}
        const_iterator(const Entry* cur, const Entry* end) : cur_(cur), end_(end) {
            advance_to_occupied();
        }
        const_iterator(const iterator& it) : cur_(it.cur_), end_(it.end_) {}

        const Entry& operator*() const { return *cur_; }
        const Entry* operator->() const { return cur_; }
        const_iterator& operator++() {
            ++cur_;
            advance_to_occupied();
            return *this;
        }
        bool operator==(const const_iterator& other) const { return cur_ == other.cur_; }
        bool operator!=(const const_iterator& other) const { return cur_ != other.cur_; }

      private:
        void advance_to_occupied() {
            while (cur_ != end_ && !cur_->occupied) {
                ++cur_;
            }
        }
        const Entry* cur_;
        const Entry* end_;
    };

    FlatU64Map() : slots_(), size_(0) {}

    bool empty() const noexcept { return size_ == 0; }
    size_t size() const noexcept { return size_; }

    iterator begin() {
        Entry* data = slots_.empty() ? NULL : slots_.data();
        return iterator(data, data + slots_.size());
    }
    iterator end() {
        Entry* data = slots_.empty() ? NULL : slots_.data();
        return iterator(data + slots_.size(), data + slots_.size());
    }
    const_iterator begin() const {
        const Entry* data = slots_.empty() ? NULL : slots_.data();
        return const_iterator(data, data + slots_.size());
    }
    const_iterator end() const {
        const Entry* data = slots_.empty() ? NULL : slots_.data();
        return const_iterator(data + slots_.size(), data + slots_.size());
    }

    std::vector<Entry>& raw_slots() noexcept { return slots_; }
    const std::vector<Entry>& raw_slots() const noexcept { return slots_; }

    void reserve(size_t expected) {
        size_t cap = 16;
        const size_t min_cap = expected > (std::numeric_limits<size_t>::max() / 2)
                                   ? std::numeric_limits<size_t>::max()
                                   : expected * 2;
        while (cap < min_cap) {
            cap <<= 1;
        }
        if (cap > slots_.size()) {
            rehash(cap);
        }
    }

    void clear() {
        if (size_ == 0) {
            return;
        }
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].occupied) {
                slots_[i].occupied = false;
                slots_[i].first = 0;
                slots_[i].second = V();
            }
        }
        size_ = 0;
    }

    V* find_ptr(uint64_t key) noexcept {
        if (size_ == 0 || slots_.empty()) {
            return NULL;
        }
        const size_t mask = slots_.size() - 1;
        size_t idx = static_cast<size_t>(mix_u64(key)) & mask;
        while (slots_[idx].occupied) {
            if (slots_[idx].first == key) {
                return &slots_[idx].second;
            }
            idx = (idx + 1) & mask;
        }
        return NULL;
    }

    const V* find_ptr(uint64_t key) const noexcept {
        if (size_ == 0 || slots_.empty()) {
            return NULL;
        }
        const size_t mask = slots_.size() - 1;
        size_t idx = static_cast<size_t>(mix_u64(key)) & mask;
        while (slots_[idx].occupied) {
            if (slots_[idx].first == key) {
                return &slots_[idx].second;
            }
            idx = (idx + 1) & mask;
        }
        return NULL;
    }

    bool contains(uint64_t key) const noexcept { return find_ptr(key) != NULL; }

    iterator find(uint64_t key) {
        if (size_ == 0 || slots_.empty()) {
            return end();
        }
        const size_t mask = slots_.size() - 1;
        size_t idx = static_cast<size_t>(mix_u64(key)) & mask;
        while (slots_[idx].occupied) {
            if (slots_[idx].first == key) {
                return iterator(slots_.data() + idx, slots_.data() + slots_.size());
            }
            idx = (idx + 1) & mask;
        }
        return end();
    }

    const_iterator find(uint64_t key) const {
        if (size_ == 0 || slots_.empty()) {
            return end();
        }
        const size_t mask = slots_.size() - 1;
        size_t idx = static_cast<size_t>(mix_u64(key)) & mask;
        while (slots_[idx].occupied) {
            if (slots_[idx].first == key) {
                return const_iterator(slots_.data() + idx, slots_.data() + slots_.size());
            }
            idx = (idx + 1) & mask;
        }
        return end();
    }

    size_t count(uint64_t key) const noexcept { return contains(key) ? 1u : 0u; }

    V& operator[](uint64_t key) {
        ensure_capacity_for_insert();
        const size_t mask = slots_.size() - 1;
        size_t idx = static_cast<size_t>(mix_u64(key)) & mask;
        while (slots_[idx].occupied) {
            if (slots_[idx].first == key) {
                return slots_[idx].second;
            }
            idx = (idx + 1) & mask;
        }
        slots_[idx].occupied = true;
        slots_[idx].first = key;
        ++size_;
        return slots_[idx].second;
    }

    std::pair<iterator, bool> emplace(uint64_t key, V value) {
        ensure_capacity_for_insert();
        const size_t mask = slots_.size() - 1;
        size_t idx = static_cast<size_t>(mix_u64(key)) & mask;
        while (slots_[idx].occupied) {
            if (slots_[idx].first == key) {
                return std::make_pair(iterator(slots_.data() + idx, slots_.data() + slots_.size()),
                                      false);
            }
            idx = (idx + 1) & mask;
        }
        slots_[idx].occupied = true;
        slots_[idx].first = key;
        slots_[idx].second = std::move(value);
        ++size_;
        return std::make_pair(iterator(slots_.data() + idx, slots_.data() + slots_.size()), true);
    }

    void erase(iterator it) {
        if (it.cur_ == NULL || it.cur_ == it.end_ || !it.cur_->occupied) {
            return;
        }
        erase_index(static_cast<size_t>(it.cur_ - slots_.data()));
    }

    size_t erase(uint64_t key) {
        iterator it = find(key);
        if (it == end()) {
            return 0;
        }
        erase(it);
        return 1;
    }

  private:
    void ensure_capacity_for_insert() {
        if (slots_.empty()) {
            rehash(32);
        } else if ((size_ + 1) * 100 > slots_.size() * MaxLoadPercent) {
            rehash(slots_.size() * 2);
        }
    }

    void rehash(size_t new_cap) {
        std::vector<Entry> next(new_cap);
        const size_t mask = new_cap - 1;
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (!slots_[i].occupied) {
                continue;
            }
            size_t idx = static_cast<size_t>(mix_u64(slots_[i].first)) & mask;
            while (next[idx].occupied) {
                idx = (idx + 1) & mask;
            }
            next[idx].occupied = true;
            next[idx].first = slots_[i].first;
            next[idx].second = std::move(slots_[i].second);
        }
        slots_.swap(next);
    }

    void erase_index(size_t idx) {
        const size_t mask = slots_.size() - 1;
        size_t hole = idx;
        size_t next = (hole + 1) & mask;
        while (slots_[next].occupied) {
            const size_t home = static_cast<size_t>(mix_u64(slots_[next].first)) & mask;
            if (((hole - home) & mask) < ((next - home) & mask)) {
                slots_[hole].first = slots_[next].first;
                slots_[hole].second = std::move(slots_[next].second);
                hole = next;
            }
            next = (next + 1) & mask;
        }
        slots_[hole].occupied = false;
        slots_[hole].first = 0;
        slots_[hole].second = V();
        --size_;
    }

    std::vector<Entry> slots_;
    size_t size_;
};

} // namespace workerlet

#endif

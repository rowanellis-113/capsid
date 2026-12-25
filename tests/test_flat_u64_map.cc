#include "common/flat_u64_map.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

void require(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "test_flat_u64_map FAILED: %s\n", msg);
        std::abort();
    }
}

uint64_t next_rng(uint64_t* state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

void test_edge_keys_and_basic_ops() {
    workerlet::FlatU64Map<int, 50> map;
    require(map.empty() && map.size() == 0, "empty initial state");
    require(map.find_ptr(0) == NULL, "find_ptr(0) on empty");
    require(map.find(0) == map.end(), "find(0) on empty");
    require(map.erase(0) == 0, "erase(0) on empty");

    const uint64_t edge_keys[] = {
        0u,
        1u,
        2u,
        31u,
        32u,
        UINT64_C(0x7fffffffffffffff),
        std::numeric_limits<uint64_t>::max() - 1u,
        std::numeric_limits<uint64_t>::max(),
    };
    int val = 100;
    for (uint64_t k : edge_keys) {
        auto res = map.emplace(k, val);
        require(res.second, "first emplace succeeds");
        require(res.first->first == k && res.first->second == val, "emplace iterator matches");
        auto dup = map.emplace(k, val + 999);
        require(!dup.second && dup.first->second == val, "duplicate emplace preserves old value");
        require(map.contains(k) && map.count(k) == 1u, "contains/count match");
        require(map.find_ptr(k) != NULL && *map.find_ptr(k) == val, "find_ptr matches");
        ++val;
    }
    require(map.size() == sizeof(edge_keys) / sizeof(edge_keys[0]), "size matches edge keys");

    // Erase key 0 and UINT64_MAX, verify remaining keys stay intact.
    require(map.erase(0u) == 1u, "erase key 0");
    require(map.erase(0u) == 0u, "erase key 0 again");
    require(map.erase(std::numeric_limits<uint64_t>::max()) == 1u, "erase UINT64_MAX");
    require(!map.contains(0u) && !map.contains(std::numeric_limits<uint64_t>::max()),
            "erased edge keys absent");
    require(map[1u] == 101, "key 1 preserved");
    map[1u] = 777;
    require(*map.find_ptr(1u) == 777, "operator[] update");

    // Iterate const and non-const views.
    const auto& cmap = map;
    size_t iterated = 0;
    for (auto it = cmap.begin(); it != cmap.end(); ++it) {
        require(it->first != 0u && it->first != std::numeric_limits<uint64_t>::max(),
                "const iteration skips erased keys");
        ++iterated;
    }
    require(iterated == map.size(), "const iteration count matches size");

    map.clear();
    require(map.empty() && map.size() == 0, "clear resets map");
    require(map.begin() == map.end(), "begin == end after clear");
    require(map.find_ptr(1u) == NULL, "key 1 absent after clear");
}

void test_backward_shift_wraparound_cluster() {
    // Force multiple keys to hash into the last bucket of a 32-slot table so
    // linear probing wraps around index 31 -> 0 -> 1 -> 2, then erase in every
    // position to exercise backward-shift wrap-around logic.
    workerlet::FlatU64Map<uint64_t, 50> map;
    map.reserve(16); // allocates 32 slots
    const size_t cap = map.raw_slots().size();
    require(cap == 32u, "reserve(16) yields 32 slots");
    const size_t target_bucket = cap - 1u;

    std::vector<uint64_t> colliding;
    for (uint64_t k = 1; colliding.size() < 6; ++k) {
        if ((static_cast<size_t>(workerlet::mix_u64(k)) & (cap - 1u)) == target_bucket) {
            colliding.push_back(k);
        }
    }
    for (size_t i = 0; i < colliding.size(); ++i) {
        map[colliding[i]] = colliding[i] * 3u;
    }
    require(map.raw_slots().size() == 32u, "no rehash during cluster fill");

    // Erase the first colliding key (at bucket 31), forcing wrap-around shift from slot 0..4.
    require(map.erase(colliding[0]) == 1u, "erase cluster head");
    // Erase a middle key after the wrap-around.
    require(map.erase(colliding[3]) == 1u, "erase cluster middle");
    // Erase the tail key.
    require(map.erase(colliding[5]) == 1u, "erase cluster tail");

    require(!map.contains(colliding[0]) && !map.contains(colliding[3]) &&
                !map.contains(colliding[5]),
            "erased cluster keys gone");
    for (size_t idx : {size_t{1}, size_t{2}, size_t{4}}) {
        const uint64_t k = colliding[idx];
        const uint64_t* p = map.find_ptr(k);
        require(p != NULL && *p == k * 3u, "surviving cluster key reachable after wrap shift");
    }
}

template <size_t LoadPct> void test_randomized_oracle() {
    workerlet::FlatU64Map<std::string, LoadPct> map;
    std::unordered_map<uint64_t, std::string> oracle;
    uint64_t rng = UINT64_C(0x9e3779b97f4a7c15) ^ static_cast<uint64_t>(LoadPct);

    // Keep key space small enough (~512) to induce heavy insert/erase/re-insert churn
    // while also mixing in 0 and UINT64_MAX.
    for (int step = 0; step < 10000; ++step) {
        const uint64_t r = next_rng(&rng);
        uint64_t key = r % 512u;
        if ((r & 0x3ffu) == 0u) {
            key = 0u;
        } else if ((r & 0x3ffu) == 1u) {
            key = std::numeric_limits<uint64_t>::max();
        }
        const unsigned op = static_cast<unsigned>((r >> 12) % 5u);
        if (op == 0u) {
            const std::string v = "v-" + std::to_string(step);
            map[key] = v;
            oracle[key] = v;
        } else if (op == 1u) {
            const std::string v = "e-" + std::to_string(step);
            auto mr = map.emplace(key, v);
            auto orr = oracle.emplace(key, v);
            require(mr.second == orr.second, "emplace inserted flag matches oracle");
            require(mr.first->second == orr.first->second, "emplace value matches oracle");
        } else if (op == 2u) {
            const size_t me = map.erase(key);
            const size_t oe = oracle.erase(key);
            require(me == oe, "erase(key) count matches oracle");
        } else if (op == 3u) {
            auto mit = map.find(key);
            auto oit = oracle.find(key);
            require((mit == map.end()) == (oit == oracle.end()), "find presence matches oracle");
            if (mit != map.end()) {
                require(mit->second == oit->second, "find value matches oracle");
                map.erase(mit);
                oracle.erase(oit);
            }
        } else {
            const std::string* mp = map.find_ptr(key);
            auto oit = oracle.find(key);
            require((mp == NULL) == (oit == oracle.end()), "find_ptr presence matches oracle");
            if (mp != NULL) {
                require(*mp == oit->second, "find_ptr value matches oracle");
            }
        }
        require(map.size() == oracle.size(), "size matches oracle");
    }

    size_t visited = 0;
    for (const auto& entry : map) {
        auto oit = oracle.find(entry.first);
        require(oit != oracle.end() && oit->second == entry.second, "final map matches oracle");
        ++visited;
    }
    require(visited == oracle.size(), "final iteration visits all oracle entries");
}

void test_move_only_values() {
    workerlet::FlatU64Map<std::unique_ptr<int>, 50> map;
    for (uint64_t i = 0; i < 200; ++i) {
        auto res = map.emplace(i, std::make_unique<int>(static_cast<int>(i * 7)));
        require(res.second && *res.first->second == static_cast<int>(i * 7), "move-only emplace");
    }
    for (uint64_t i = 0; i < 200; i += 2) {
        require(map.erase(i) == 1u, "move-only erase");
    }
    require(map.size() == 100u, "move-only remaining count");
    for (uint64_t i = 1; i < 200; i += 2) {
        auto* p = map.find_ptr(i);
        require(p != NULL && *p != nullptr && **p == static_cast<int>(i * 7),
                "move-only surviving value");
    }
    map.clear();
    require(map.empty(), "move-only clear");
}

} // namespace

int main() {
    test_edge_keys_and_basic_ops();
    test_backward_shift_wraparound_cluster();
    test_randomized_oracle<50>();
    test_randomized_oracle<70>();
    test_move_only_values();
    std::printf("test_flat_u64_map: PASS\n");
    return 0;
}

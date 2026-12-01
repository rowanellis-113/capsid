#ifndef CAPSID_FETCH_HELPERS_H
#define CAPSID_FETCH_HELPERS_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" {
#include "quickjs.h"
}

namespace capsid {

// Native storage shared between lazy Response header bags and Headers instances.
// Owned strictly by one single-threaded JSRuntime; freed when ref_count hits 0.
struct HeaderBagData {
    struct Entry {
        std::string key;
        std::string value;
    };

    uint32_t ref_count = 1;
    bool immutable = false;
    bool has_non_ascii_key = false;
    std::vector<Entry> entries;
    std::unordered_map<std::string, size_t> index;
    std::vector<std::string> cookies;

    void retain() { ++ref_count; }
    void release() {
        if (--ref_count == 0) {
            delete this;
        }
    }

    size_t find_index(const std::string& key) const;
    const std::string* get(const std::string& key) const;
    bool has(const std::string& key) const;
    bool has_content_length() const;
    void append_normalized(const std::string& key, const std::string& value, bool non_ascii_key);
    void set_normalized(const std::string& key, const std::string& value, bool non_ascii_key);
    void delete_normalized(const std::string& key);
    HeaderBagData* clone() const;
    size_t wire_count() const;

  private:
    void promote_index_if_needed();
    void rebuild_index();
};

// Installs Fetch/Headers native helpers onto `core` (`tjs:internal/core`) for
// the given context (used by both User and Binding runtimes).
bool install_fetch_helpers(JSContext* ctx, JSValueConst core);

// Returns the underlying HeaderBagData if `val` is a native Capsid Headers or
// HeaderBag object belonging to `ctx`'s runtime, or nullptr otherwise.
const HeaderBagData* get_header_bag(JSContext* ctx, JSValueConst val);

} // namespace capsid

#endif // CAPSID_FETCH_HELPERS_H

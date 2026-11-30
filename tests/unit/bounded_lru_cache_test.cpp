// Unit tests for BoundedLruCache, the central-auth lookup cache (NMC-G04).
// The old cache was cleared completely at 1024 entries, so random tokens
// could evict every valid session; these checks pin the LRU behaviour and
// show that a flood in one cache leaves the other untouched.

#include "../../nmc_server/src/Core/BoundedLruCache.h"

#include <iostream>
#include <string>

namespace {
    int failures = 0;

    void check(bool condition, const std::string& name) {
        std::cout << (condition ? "ok   " : "FAIL ") << name << "\n";
        if (!condition) {
            ++failures;
        }
    }
} // namespace

int main() {
    using NMC::Server::BoundedLruCache;

    BoundedLruCache<int> cache(3);
    cache.put("a", 1);
    cache.put("b", 2);
    cache.put("c", 3);
    check(cache.get("a").value_or(0) == 1, "stored value is returned");
    cache.put("d", 4); // evicts the least recently used entry, "b"
    check(!cache.get("b").has_value(), "least recently used entry is evicted");
    check(cache.get("a").has_value() && cache.get("c").has_value() && cache.get("d").has_value(),
          "recently used entries survive");
    check(cache.size() == 3, "size never exceeds capacity");
    cache.put("a", 10);
    check(cache.get("a").value_or(0) == 10 && cache.size() == 3, "replacing a key keeps one entry");
    cache.erase("a");
    check(!cache.get("a").has_value() && cache.size() == 2, "erase removes the entry");

    // Accepted and refused tokens live in separate caches: a flood of
    // refused tokens cannot evict an accepted session.
    BoundedLruCache<int> accepted(64);
    BoundedLruCache<int> refused(64);
    accepted.put("valid-session", 1);
    for (int i = 0; i < 10000; ++i) {
        refused.put("random-" + std::to_string(i), 0);
    }
    check(accepted.get("valid-session").has_value(), "a refused-token flood leaves valid sessions cached");
    check(refused.size() == 64, "the refused cache stays bounded under a flood");

    BoundedLruCache<int> tiny(0);
    tiny.put("x", 1);
    tiny.put("y", 2);
    check(tiny.size() == 1 && tiny.get("y").has_value(), "zero capacity is treated as one");

    if (failures > 0) {
        std::cerr << failures << " BoundedLruCache check(s) failed\n";
        return 1;
    }
    std::cout << "BoundedLruCache checks passed\n";
    return 0;
}

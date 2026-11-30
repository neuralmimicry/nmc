// BoundedLruCache.h
// A small, non-thread-safe LRU map with a fixed capacity.
//
// Used for central-auth lookups (NMC-G04). The previous cache was cleared
// entirely once it held 1024 entries, so a caller sending random bearer
// tokens could evict every valid session and force a remote lookup for each
// of them. An LRU bound evicts only the least recently used entry, and the
// caller keeps separate caches for accepted and refused tokens so a flood of
// bad tokens can only churn the refused cache.
#pragma once

#include <cstddef>
#include <list>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace NMC::Server {

    template <typename Value>
    class BoundedLruCache {
    public:
        explicit BoundedLruCache(size_t capacity = 1024) : capacity_(capacity == 0 ? 1 : capacity) {}

        void setCapacity(size_t capacity) {
            capacity_ = capacity == 0 ? 1 : capacity;
            evictToCapacity();
        }

        /// Returns a copy of the value and marks it most recently used.
        std::optional<Value> get(const std::string& key) {
            const auto it = index_.find(key);
            if (it == index_.end()) {
                return std::nullopt;
            }
            order_.splice(order_.begin(), order_, it->second);
            return it->second->second;
        }

        /// Inserts or replaces @p key and marks it most recently used,
        /// evicting the least recently used entry when full.
        void put(const std::string& key, Value value) {
            const auto it = index_.find(key);
            if (it != index_.end()) {
                it->second->second = std::move(value);
                order_.splice(order_.begin(), order_, it->second);
                return;
            }
            order_.emplace_front(key, std::move(value));
            index_[key] = order_.begin();
            evictToCapacity();
        }

        void erase(const std::string& key) {
            const auto it = index_.find(key);
            if (it == index_.end()) {
                return;
            }
            order_.erase(it->second);
            index_.erase(it);
        }

        size_t size() const { return index_.size(); }
        size_t capacity() const { return capacity_; }

    private:
        void evictToCapacity() {
            while (index_.size() > capacity_) {
                index_.erase(order_.back().first);
                order_.pop_back();
            }
        }

        size_t capacity_;
        std::list<std::pair<std::string, Value>> order_;
        std::unordered_map<std::string, typename std::list<std::pair<std::string, Value>>::iterator> index_;
    };

} // namespace NMC::Server

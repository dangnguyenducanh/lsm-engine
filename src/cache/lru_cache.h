// Sharded LRU cache (SPEC 4.8): 16 shards chosen by the high bits of a hash of the key, each with
// its own mutex, hash map and LRU list. Entry charge is caller-defined (block bytes, or 1 per open
// table); a shard evicts from the cold end while it is over capacity / 16.
// Values are shared_ptr<V>: an evicted entry stays alive for readers that still hold it.
#pragma once
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "util/hash.h"

namespace lsm {

template <class V>
class LruCache {
 public:
  static constexpr int kShards = 16;
  explicit LruCache(size_t capacity) : per_shard_(capacity / kShards) {}

  // Returns null on a miss; a hit moves the entry to the hot end.
  std::shared_ptr<V> Lookup(uint64_t k1, uint64_t k2) {
    Shard& s = ShardFor(k1, k2);
    std::lock_guard<std::mutex> l(s.mu);
    auto it = s.map.find(Key{k1, k2});
    if (it == s.map.end()) return nullptr;
    s.lru.splice(s.lru.begin(), s.lru, it->second);  // iterator stays valid
    return it->second->value;
  }

  // Replaces an existing entry. An entry larger than the shard capacity is not kept (evicted at once).
  void Insert(uint64_t k1, uint64_t k2, std::shared_ptr<V> value, size_t charge) {
    Shard& s = ShardFor(k1, k2);
    std::lock_guard<std::mutex> l(s.mu);
    auto it = s.map.find(Key{k1, k2});
    if (it != s.map.end()) {
      s.usage -= it->second->charge;
      s.lru.erase(it->second);
      s.map.erase(it);
    }
    s.lru.push_front(Entry{Key{k1, k2}, std::move(value), charge});
    s.map[Key{k1, k2}] = s.lru.begin();
    s.usage += charge;
    while (s.usage > per_shard_ && !s.lru.empty()) {
      Entry& cold = s.lru.back();
      s.usage -= cold.charge;
      s.map.erase(cold.key);
      s.lru.pop_back();
    }
  }

  void Erase(uint64_t k1, uint64_t k2) {
    Shard& s = ShardFor(k1, k2);
    std::lock_guard<std::mutex> l(s.mu);
    auto it = s.map.find(Key{k1, k2});
    if (it == s.map.end()) return;
    s.usage -= it->second->charge;
    s.lru.erase(it->second);
    s.map.erase(it);
  }

  size_t TotalCharge() const {
    size_t t = 0;
    for (auto& s : shards_) {
      std::lock_guard<std::mutex> l(s.mu);
      t += s.usage;
    }
    return t;
  }
  size_t PerShardCapacity() const { return per_shard_; }

 private:
  struct Key {
    uint64_t a, b;
    bool operator==(const Key& o) const { return a == o.a && b == o.b; }
  };
  struct KeyHash {
    size_t operator()(const Key& k) const { return static_cast<size_t>(Mix(k.a, k.b)); }
  };
  struct Entry {
    Key key;
    std::shared_ptr<V> value;
    size_t charge;
  };
  struct Shard {
    mutable std::mutex mu;
    std::list<Entry> lru;  // front = hot
    std::unordered_map<Key, typename std::list<Entry>::iterator, KeyHash> map;
    size_t usage = 0;
  };

  static uint64_t Mix(uint64_t a, uint64_t b) {
    // Only shard choice and bucket index depend on this (nothing is persisted), so host byte order does not matter.
    const uint64_t words[2] = {a, b};
    return Hash64(reinterpret_cast<const char*>(words), sizeof words);
  }
  Shard& ShardFor(uint64_t a, uint64_t b) {
    // Top 4 bits pick the shard; the map inside uses the full hash again, which is fine (cheap).
    return shards_[Mix(a, b) >> 60];
  }

  size_t per_shard_;
  Shard shards_[kShards];
};

}  // namespace lsm

// Bloom filter (Bloom, "Space/time trade-offs in hash coding with allowable errors", CACM 1970) with
// double hashing (Kirsch and Mitzenmacher, "Less hashing, same performance", RSA 2008): one 64-bit
// hash per key, k probes derived from it. SPEC 4.7 pins the exact probe sequence.
//
// Filter bytes: bit array (nbytes) | u8 k. nbits = nbytes * 8.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "lsm/slice.h"

namespace lsm {

class BloomBuilder {
 public:
  explicit BloomBuilder(int bits_per_key) : bits_per_key_(bits_per_key) {}
  void AddKey(const Slice& user_key);  // caller dedupes consecutive equal keys (not required for correctness)
  size_t num_keys() const { return hashes_.size(); }
  std::string Finish() const;

 private:
  int bits_per_key_;
  std::vector<uint64_t> hashes_;
};

// False means definitely absent; true means maybe present.
bool BloomMayContain(const Slice& filter, const Slice& user_key);
int BloomNumProbes(int bits_per_key);

}  // namespace lsm

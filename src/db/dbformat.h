// Internal key layout and ordering (SPEC 4.2).
//   internal_key = user_key ++ fixed64(seq << 8 | type)
//   order: user key ascending (unsigned memcmp), then trailer DESCENDING, i.e. newest version first.
// "Newest version wins" therefore falls out of iteration order: a seek to (key, snapshot_seq) lands on
// the newest entry visible at that snapshot.
#pragma once
#include <cstdint>
#include <string>

#include "lsm/slice.h"
#include "util/coding.h"

namespace lsm {

constexpr int kNumLevels = 7;
constexpr size_t kMaxKeySize = 4096;
constexpr size_t kMaxValueSize = 16u << 20;
constexpr size_t kMaxBatchSize = 64u << 20;
constexpr uint64_t kMaxSequence = (1ull << 56) - 1;

enum ValueType : uint8_t { kTypeDeletion = 0, kTypeValue = 1 };

inline uint64_t PackSeqAndType(uint64_t seq, ValueType t) { return (seq << 8) | t; }

struct ParsedInternalKey {
  Slice user_key;
  uint64_t seq = 0;
  ValueType type = kTypeValue;
};

inline void AppendInternalKey(std::string* dst, const Slice& user_key, uint64_t seq, ValueType t) {
  dst->append(user_key.data(), user_key.size());
  PutFixed64(dst, PackSeqAndType(seq, t));
}

inline bool ParseInternalKey(const Slice& ikey, ParsedInternalKey* out) {
  if (ikey.size() < 8) return false;
  uint64_t tr = DecodeFixed64(ikey.data() + ikey.size() - 8);
  uint8_t t = static_cast<uint8_t>(tr & 0xFF);
  if (t > kTypeValue) return false;
  out->user_key = Slice(ikey.data(), ikey.size() - 8);
  out->seq = tr >> 8;
  out->type = static_cast<ValueType>(t);
  return true;
}

inline Slice ExtractUserKey(const Slice& ikey) { return Slice(ikey.data(), ikey.size() - 8); }

inline int BytewiseCompare(const Slice& a, const Slice& b) { return a.compare(b); }

inline int InternalKeyCompare(const Slice& a, const Slice& b) {
  // Well-formed internal keys are >= 8 bytes. Corrupt on-disk data (fuzzing, bit flips) can hand us
  // shorter ones; compare those bytewise rather than underflow the user-key length.
  if (a.size() < 8 || b.size() < 8) return a.compare(b);
  int r = ExtractUserKey(a).compare(ExtractUserKey(b));
  if (r != 0) return r;
  uint64_t ta = DecodeFixed64(a.data() + a.size() - 8);
  uint64_t tb = DecodeFixed64(b.data() + b.size() - 8);
  return ta > tb ? -1 : (ta < tb ? 1 : 0);  // larger trailer (newer) sorts first
}

// Key used to look up the newest entry visible at `snapshot_seq`. kTypeValue is the larger type, so
// (seq, kTypeValue) sorts before every real entry with seq' <= seq for that user key.
class LookupKey {
 public:
  LookupKey(const Slice& user_key, uint64_t snapshot_seq) {
    PutVarint32(&buf_, static_cast<uint32_t>(user_key.size() + 8));
    kstart_ = buf_.size();
    AppendInternalKey(&buf_, user_key, snapshot_seq, kTypeValue);
  }
  Slice memtable_key() const { return Slice(buf_); }                                  // varint len | internal key
  Slice internal_key() const { return Slice(buf_.data() + kstart_, buf_.size() - kstart_); }
  Slice user_key() const { return Slice(buf_.data() + kstart_, buf_.size() - kstart_ - 8); }

 private:
  std::string buf_;
  size_t kstart_ = 0;
};

}  // namespace lsm

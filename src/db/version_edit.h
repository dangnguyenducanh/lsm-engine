// VersionEdit: a delta of the file set, appended to the MANIFEST as one log record (SPEC 4.9 rule 6).
//   edit := (varint32 tag | fields)*
//   1 log_number(varint64)  2 next_file_number(varint64)  3 last_sequence(varint64)
//   4 add_file(varint32 level, varint64 number, varint64 file_size, varint64 num_entries,
//              lenprefixed smallest_internal_key, lenprefixed largest_internal_key)
//   5 delete_file(varint32 level, varint64 number)
//   6 compact_pointer(varint32 level, lenprefixed internal_key)
// Unknown tags are Corruption: a reader that skipped them could silently lose a file.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "db/dbformat.h"
#include "lsm/env.h"
#include "lsm/status.h"

namespace lsm {

struct FileInfo {  // what the MANIFEST stores about a table
  uint64_t number = 0;
  uint64_t file_size = 0;
  uint64_t num_entries = 0;
  std::string smallest, largest;  // internal keys
};

// A live table file as held by Versions. Shared ownership implements "the last owner of an obsolete
// file unlinks it": a compaction marks inputs obsolete, and the file disappears when the last Version
// or iterator that references it is gone (SPEC decision 6).
struct FileMeta : FileInfo {
  Env* env = nullptr;
  std::string path;
  std::atomic<bool> obsolete{false};
  ~FileMeta() {
    if (obsolete.load() && env) (void)env->DeleteFile(path);
  }
};

class VersionEdit {
 public:
  void Clear() { *this = VersionEdit(); }
  void SetLogNumber(uint64_t n) { log_number_ = n; has_log_number_ = true; }
  void SetNextFile(uint64_t n) { next_file_ = n; has_next_file_ = true; }
  void SetLastSequence(uint64_t s) { last_seq_ = s; has_last_seq_ = true; }
  void AddFile(int level, const FileInfo& f) { added_.emplace_back(level, f); }
  void DeleteFile(int level, uint64_t number) { deleted_.emplace_back(level, number); }
  void SetCompactPointer(int level, const std::string& ikey) { compact_ptrs_.emplace_back(level, ikey); }

  void EncodeTo(std::string* dst) const;
  Status DecodeFrom(const Slice& src);  // fully validates; never reads out of bounds

  bool has_log_number_ = false, has_next_file_ = false, has_last_seq_ = false;
  uint64_t log_number_ = 0, next_file_ = 0, last_seq_ = 0;
  std::vector<std::pair<int, FileInfo>> added_;
  std::vector<std::pair<int, uint64_t>> deleted_;
  std::vector<std::pair<int, std::string>> compact_ptrs_;
};

}  // namespace lsm

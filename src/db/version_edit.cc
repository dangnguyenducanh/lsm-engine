#include "db/version_edit.h"

#include "util/coding.h"

namespace lsm {

namespace {
enum Tag : uint32_t { kLogNumber = 1, kNextFile = 2, kLastSequence = 3, kAddFile = 4, kDeleteFile = 5, kCompactPointer = 6 };
}

void VersionEdit::EncodeTo(std::string* dst) const {
  if (has_log_number_) {
    PutVarint32(dst, kLogNumber);
    PutVarint64(dst, log_number_);
  }
  if (has_next_file_) {
    PutVarint32(dst, kNextFile);
    PutVarint64(dst, next_file_);
  }
  if (has_last_seq_) {
    PutVarint32(dst, kLastSequence);
    PutVarint64(dst, last_seq_);
  }
  for (const auto& [level, f] : added_) {
    PutVarint32(dst, kAddFile);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutVarint64(dst, f.number);
    PutVarint64(dst, f.file_size);
    PutVarint64(dst, f.num_entries);
    PutLengthPrefixed(dst, f.smallest);
    PutLengthPrefixed(dst, f.largest);
  }
  for (const auto& [level, number] : deleted_) {
    PutVarint32(dst, kDeleteFile);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutVarint64(dst, number);
  }
  for (const auto& [level, key] : compact_ptrs_) {
    PutVarint32(dst, kCompactPointer);
    PutVarint32(dst, static_cast<uint32_t>(level));
    PutLengthPrefixed(dst, key);
  }
}

Status VersionEdit::DecodeFrom(const Slice& src) {
  Clear();
  Slice in = src;
  auto bad = [](const char* what) { return Status::Corruption(std::string("bad version edit: ") + what); };
  while (!in.empty()) {
    uint32_t tag;
    if (!GetVarint32(&in, &tag)) return bad("tag");
    uint32_t level;
    switch (tag) {
      case kLogNumber:
        if (!GetVarint64(&in, &log_number_)) return bad("log number");
        has_log_number_ = true;
        break;
      case kNextFile:
        if (!GetVarint64(&in, &next_file_)) return bad("next file");
        has_next_file_ = true;
        break;
      case kLastSequence:
        if (!GetVarint64(&in, &last_seq_)) return bad("last sequence");
        has_last_seq_ = true;
        break;
      case kAddFile: {
        FileInfo f;
        Slice sm, lg;
        if (!GetVarint32(&in, &level) || level >= static_cast<uint32_t>(kNumLevels) || !GetVarint64(&in, &f.number) ||
            !GetVarint64(&in, &f.file_size) || !GetVarint64(&in, &f.num_entries) || !GetLengthPrefixed(&in, &sm) ||
            !GetLengthPrefixed(&in, &lg))
          return bad("add file");
        if (sm.size() < 8 || lg.size() < 8) return bad("file key too short");
        f.smallest = sm.ToString();
        f.largest = lg.ToString();
        added_.emplace_back(static_cast<int>(level), std::move(f));
        break;
      }
      case kDeleteFile: {
        uint64_t number;
        if (!GetVarint32(&in, &level) || level >= static_cast<uint32_t>(kNumLevels) || !GetVarint64(&in, &number))
          return bad("delete file");
        deleted_.emplace_back(static_cast<int>(level), number);
        break;
      }
      case kCompactPointer: {
        Slice key;
        if (!GetVarint32(&in, &level) || level >= static_cast<uint32_t>(kNumLevels) || !GetLengthPrefixed(&in, &key) ||
            key.size() < 8)
          return bad("compact pointer");
        compact_ptrs_.emplace_back(static_cast<int>(level), key.ToString());
        break;
      }
      default:
        return bad("unknown tag");
    }
  }
  return Status::OK();
}

}  // namespace lsm

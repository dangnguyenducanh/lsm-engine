// Status: result of an operation. Cheap when ok (empty message).
#pragma once
#include <string>
#include <utility>

#include "lsm/slice.h"

namespace lsm {

class Status {
 public:
  Status() = default;  // ok
  static Status OK() { return Status(); }
  static Status NotFound(const Slice& m = Slice()) { return Status(kNotFound, m); }
  static Status Corruption(const Slice& m) { return Status(kCorruption, m); }
  static Status IOError(const Slice& m) { return Status(kIOError, m); }
  static Status InvalidArgument(const Slice& m) { return Status(kInvalidArgument, m); }
  static Status NotSupported(const Slice& m) { return Status(kNotSupported, m); }

  bool ok() const { return code_ == kOk; }
  bool IsNotFound() const { return code_ == kNotFound; }
  bool IsCorruption() const { return code_ == kCorruption; }
  bool IsIOError() const { return code_ == kIOError; }
  bool IsInvalidArgument() const { return code_ == kInvalidArgument; }
  bool IsNotSupported() const { return code_ == kNotSupported; }

  std::string ToString() const {
    const char* n = "OK";
    switch (code_) {
      case kOk: return "OK";
      case kNotFound: n = "NotFound"; break;
      case kCorruption: n = "Corruption"; break;
      case kIOError: n = "IOError"; break;
      case kInvalidArgument: n = "InvalidArgument"; break;
      case kNotSupported: n = "NotSupported"; break;
    }
    return msg_.empty() ? std::string(n) : std::string(n) + ": " + msg_;
  }

 private:
  enum Code { kOk = 0, kNotFound, kCorruption, kIOError, kInvalidArgument, kNotSupported };
  Status(Code c, const Slice& m) : code_(c), msg_(m.ToString()) {}
  Code code_ = kOk;
  std::string msg_;
};

}  // namespace lsm

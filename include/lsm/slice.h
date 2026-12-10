// Slice: a non-owning view of bytes. Ordering is unsigned-byte memcmp, shorter prefix first.
#pragma once
#include <cstddef>
#include <cstring>
#include <string>

namespace lsm {

class Slice {
 public:
  Slice() : data_(""), size_(0) {}
  Slice(const char* d, size_t n) : data_(d), size_(n) {}
  Slice(const std::string& s) : data_(s.data()), size_(s.size()) {}  // NOLINT implicit on purpose
  Slice(const char* s) : data_(s), size_(std::strlen(s)) {}          // NOLINT implicit on purpose

  const char* data() const { return data_; }
  size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  char operator[](size_t i) const { return data_[i]; }
  void clear() { data_ = ""; size_ = 0; }
  void remove_prefix(size_t n) { data_ += n; size_ -= n; }
  std::string ToString() const { return std::string(data_, size_); }

  // <0, 0, >0. memcmp on the common prefix compares unsigned bytes, which is the order we want.
  int compare(const Slice& b) const {
    const size_t m = size_ < b.size_ ? size_ : b.size_;
    int r = m == 0 ? 0 : std::memcmp(data_, b.data_, m);
    if (r == 0) r = size_ < b.size_ ? -1 : (size_ > b.size_ ? 1 : 0);
    return r;
  }
  bool starts_with(const Slice& p) const {
    return size_ >= p.size_ && (p.size_ == 0 || std::memcmp(data_, p.data_, p.size_) == 0);
  }

 private:
  const char* data_;
  size_t size_;
};

inline bool operator==(const Slice& a, const Slice& b) { return a.compare(b) == 0; }
inline bool operator!=(const Slice& a, const Slice& b) { return a.compare(b) != 0; }
inline bool operator<(const Slice& a, const Slice& b) { return a.compare(b) < 0; }
inline bool operator>(const Slice& a, const Slice& b) { return a.compare(b) > 0; }
inline bool operator<=(const Slice& a, const Slice& b) { return a.compare(b) <= 0; }
inline bool operator>=(const Slice& a, const Slice& b) { return a.compare(b) >= 0; }

}  // namespace lsm

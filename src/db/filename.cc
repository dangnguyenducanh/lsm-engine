#include "db/filename.h"

#include <cstdio>
#include <cstdlib>

namespace lsm {

std::string MakeFileName(const std::string& dir, uint64_t number, const char* ext) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "/%06llu.%s", static_cast<unsigned long long>(number), ext);
  return dir + buf;
}
std::string LogFileName(const std::string& dir, uint64_t n) { return MakeFileName(dir, n, "log"); }
std::string ManifestFileName(const std::string& dir, uint64_t n) {
  char buf[40];
  std::snprintf(buf, sizeof buf, "/MANIFEST-%06llu", static_cast<unsigned long long>(n));
  return dir + buf;
}
std::string CurrentFileName(const std::string& dir) { return dir + "/CURRENT"; }
std::string CurrentTmpFileName(const std::string& dir) { return dir + "/CURRENT.tmp"; }
std::string LockFileName(const std::string& dir) { return dir + "/LOCK"; }

namespace {
// Parses an all-digit string (at most 18 digits so it fits in uint64).
bool ParseNumber(const std::string& s, uint64_t* n) {
  if (s.empty() || s.size() > 18) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<uint64_t>(c - '0');
  }
  *n = v;
  return true;
}
bool EndsWith(const std::string& s, const char* suf) {
  size_t n = std::char_traits<char>::length(suf);
  return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}
}  // namespace

FileType ParseFileName(const std::string& name, uint64_t* number) {
  if (name == "CURRENT") return FileType::kCurrent;
  if (name == "LOCK") return FileType::kLock;
  if (name == "CURRENT.tmp" || EndsWith(name, ".tmp")) return FileType::kTemp;
  if (name.rfind("MANIFEST-", 0) == 0) {
    return ParseNumber(name.substr(9), number) ? FileType::kManifest : FileType::kUnknown;
  }
  if (EndsWith(name, ".log") && ParseNumber(name.substr(0, name.size() - 4), number)) return FileType::kLog;
  if (EndsWith(name, ".sst") && ParseNumber(name.substr(0, name.size() - 4), number)) return FileType::kTable;
  return FileType::kUnknown;
}

}  // namespace lsm

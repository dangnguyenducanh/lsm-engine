// File names inside a DB directory:
//   NNNNNN.log WAL | NNNNNN.sst table | MANIFEST-NNNNNN | CURRENT | CURRENT.tmp | LOCK
#pragma once
#include <cstdint>
#include <string>

namespace lsm {

enum class FileType { kLog, kTable, kManifest, kCurrent, kTemp, kLock, kUnknown };

std::string MakeFileName(const std::string& dir, uint64_t number, const char* ext);  // dir/%06llu.ext
std::string LogFileName(const std::string& dir, uint64_t n);
std::string ManifestFileName(const std::string& dir, uint64_t n);
std::string CurrentFileName(const std::string& dir);
std::string CurrentTmpFileName(const std::string& dir);
std::string LockFileName(const std::string& dir);

// Classifies a bare file name (no directory). number is set for log/table/manifest.
FileType ParseFileName(const std::string& name, uint64_t* number);

}  // namespace lsm

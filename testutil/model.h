// std::map oracle with the engine's semantics, for model-based tests (SPEC M1).
#pragma once
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "lsm/slice.h"

namespace lsm::testutil {

class Model {
 public:
  void Put(const std::string& k, const std::string& v) { m_[k] = v; }
  void Delete(const std::string& k) { m_.erase(k); }
  bool Get(const std::string& k, std::string* v) const {
    auto it = m_.find(k);
    if (it == m_.end()) return false;
    *v = it->second;
    return true;
  }
  // [start, end) with end empty = unbounded, limit 0 = unlimited; start empty = from the first key.
  std::vector<std::pair<std::string, std::string>> Scan(const std::string& start, const std::string& end,
                                                        size_t limit) const {
    std::vector<std::pair<std::string, std::string>> out;
    for (auto it = m_.lower_bound(start); it != m_.end(); ++it) {
      if (!end.empty() && it->first >= end) break;
      out.emplace_back(it->first, it->second);
      if (limit != 0 && out.size() >= limit) break;
    }
    return out;
  }
  const std::map<std::string, std::string>& all() const { return m_; }
  size_t size() const { return m_.size(); }

 private:
  std::map<std::string, std::string> m_;  // std::string compares as unsigned bytes via char_traits<char>
};

}  // namespace lsm::testutil

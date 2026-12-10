#include "db/compaction.h"

#include <algorithm>

namespace lsm {
namespace {

using FileList = std::vector<std::shared_ptr<FileMeta>>;

Slice UserSmallest(const FileMeta& f) { return ExtractUserKey(Slice(f.smallest)); }
Slice UserLargest(const FileMeta& f) { return ExtractUserKey(Slice(f.largest)); }

// A closed user-key interval whose ends may be open ("unbounded").
struct Range {
  bool has_lo = false, has_hi = false;
  std::string lo, hi;

  bool Overlaps(const FileMeta& f) const {
    if (has_lo && UserLargest(f).compare(Slice(lo)) < 0) return false;
    if (has_hi && UserSmallest(f).compare(Slice(hi)) > 0) return false;
    return true;
  }
  // Grow to include `f`. An unbounded end stays unbounded.
  void Cover(const FileMeta& f) {
    if (has_lo && UserSmallest(f).compare(Slice(lo)) < 0) lo = UserSmallest(f).ToString();
    if (has_hi && UserLargest(f).compare(Slice(hi)) > 0) hi = UserLargest(f).ToString();
  }
  static Range Of(const FileList& files) {
    Range r;
    r.has_lo = r.has_hi = true;
    r.lo = UserSmallest(*files[0]).ToString();
    r.hi = UserLargest(*files[0]).ToString();
    for (auto& f : files) r.Cover(*f);
    return r;
  }
};

// Files of `level` overlapping `r`. Level 0 files overlap each other, so the range is grown until no L0
// file touches it any more: compacting only some of a set of overlapping L0 files would let an older
// version in a left-behind file get above (shadow) a newer version we pushed down.
FileList Overlapping(const Version& v, int level, Range r) {
  FileList out;
  if (level > 0) {
    for (auto& f : v.files_[level])
      if (r.Overlaps(*f)) out.push_back(f);
    return out;
  }
  std::vector<bool> taken(v.files_[0].size(), false);
  for (bool grew = true; grew;) {
    grew = false;
    for (size_t i = 0; i < v.files_[0].size(); i++) {
      if (taken[i] || !r.Overlaps(*v.files_[0][i])) continue;
      taken[i] = true;
      grew = true;
      r.Cover(*v.files_[0][i]);
      out.push_back(v.files_[0][i]);
    }
  }
  return out;
}

uint64_t TotalBytes(const FileList& fs) {
  uint64_t t = 0;
  for (auto& f : fs) t += f->file_size;
  return t;
}

// Fills inputs[1], the grandparents, the compact pointer key and the trivial-move flag.
void SetupOtherInputs(const Options& opt, Compaction* c) {
  Range r0 = Range::Of(c->inputs[0]);
  c->inputs[1] = Overlapping(*c->version, c->level + 1, r0);
  FileList all = c->inputs[0];
  all.insert(all.end(), c->inputs[1].begin(), c->inputs[1].end());
  if (c->level + 2 < kNumLevels) c->grandparents = Overlapping(*c->version, c->level + 2, Range::Of(all));
  c->largest_input = c->inputs[0][0]->largest;
  for (auto& f : c->inputs[0])
    if (InternalKeyCompare(Slice(f->largest), Slice(c->largest_input)) > 0) c->largest_input = f->largest;
  // Moving a file down with no rewrite is only safe when it merges with nothing; and it must not set up a
  // huge future merge for the level below (LevelDB's rule: grandparent overlap <= 10 target files).
  c->trivial_move = opt.allow_trivial_move && c->inputs[0].size() == 1 && c->inputs[1].empty() &&
                    TotalBytes(c->grandparents) <= 10 * static_cast<uint64_t>(opt.target_file_size);
}

}  // namespace

uint64_t MaxBytesForLevel(const Options& opt, int level) {
  uint64_t b = opt.level1_max_bytes;
  for (int l = 1; l < level; l++) b *= static_cast<uint64_t>(opt.level_multiplier);
  return b;
}

double CompactionScore(const Options& opt, const Version& v, int* level) {
  double best = -1;
  for (int l = 0; l < kNumLevels - 1; l++) {
    const double score = l == 0 ? static_cast<double>(v.NumFiles(0)) / opt.l0_compaction_trigger
                                : static_cast<double>(v.LevelBytes(l)) / static_cast<double>(MaxBytesForLevel(opt, l));
    if (score > best) {
      best = score;
      *level = l;
    }
  }
  return best;
}

std::unique_ptr<Compaction> PickCompaction(const Options& opt, const std::shared_ptr<const Version>& v,
                                           const std::string compact_pointer[kNumLevels]) {
  int level = 0;
  if (CompactionScore(opt, *v, &level) < 1.0) return nullptr;
  auto c = std::make_unique<Compaction>();
  c->level = level;
  c->version = v;
  if (level == 0) {
    // Start from the OLDEST L0 file (last in the newest-first list) and pull in everything it overlaps.
    c->inputs[0] = Overlapping(*v, 0, Range::Of({v->files_[0].back()}));
  } else {
    const FileList& fs = v->files_[level];
    const FileMeta* pick = nullptr;
    if (opt.compaction_pick == CompactionPick::kMinOverlap) {
      // RocksDB's kMinOverlappingRatio idea: the file whose next-level overlap is smallest per byte of its
      // own size is the cheapest to push down (lowest write amplification for that step).
      double best = 0;
      for (auto& f : fs) {
        FileList o = Overlapping(*v, level + 1, Range::Of({f}));
        const double ratio = static_cast<double>(TotalBytes(o)) / static_cast<double>(std::max<uint64_t>(f->file_size, 1));
        if (!pick || ratio < best) {
          pick = f.get();
          best = ratio;
        }
      }
    } else {
      // Round robin: the first file that starts after where the previous compaction at this level ended,
      // wrapping to the beginning. Every part of the key space is visited in turn.
      for (auto& f : fs) {
        if (compact_pointer[level].empty() || InternalKeyCompare(Slice(f->largest), Slice(compact_pointer[level])) > 0) {
          pick = f.get();
          break;
        }
      }
      if (!pick) pick = fs.front().get();
    }
    for (auto& f : fs)
      if (f.get() == pick) c->inputs[0].push_back(f);
  }
  SetupOtherInputs(opt, c.get());
  return c;
}

std::unique_ptr<Compaction> PickRangeCompaction(const Options& opt, const std::shared_ptr<const Version>& v, int level,
                                                const Slice* begin, const Slice* end) {
  if (level < 0 || level >= kNumLevels - 1) return nullptr;
  Range r;
  if (begin) {
    r.has_lo = true;
    r.lo = begin->ToString();
  }
  if (end) {
    r.has_hi = true;
    r.hi = end->ToString();
  }
  FileList in = Overlapping(*v, level, r);
  if (in.empty()) return nullptr;
  auto c = std::make_unique<Compaction>();
  c->level = level;
  c->version = v;
  c->inputs[0] = std::move(in);
  SetupOtherInputs(opt, c.get());
  return c;
}

bool IsBaseLevelForKey(const Version& v, int output_level, const Slice& user_key) {
  for (int l = output_level + 1; l < kNumLevels; l++) {
    const auto& fs = v.files_[l];
    // Files are sorted and disjoint: the only candidate is the first file whose largest key >= user_key.
    auto it = std::lower_bound(fs.begin(), fs.end(), user_key, [](const std::shared_ptr<FileMeta>& f, const Slice& k) {
      return UserLargest(*f).compare(k) < 0;
    });
    if (it != fs.end() && UserSmallest(**it).compare(user_key) <= 0) return false;
  }
  return true;
}

}  // namespace lsm

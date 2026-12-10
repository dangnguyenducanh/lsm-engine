#!/usr/bin/env python3
"""Mutation check: deliberately break the engine in a known way and confirm the tests notice.

For each mutation: edit one source line, rebuild (preset dev), run the named test binaries and expect
a FAILING exit status; then restore the file with `git checkout`. A mutation the tests do not catch
is printed as SURVIVED and the script exits non-zero. Requires a clean `git status` for the files it
touches. Usage: PYTHONNOUSERSITE=1 $E/bin/python scripts/mutation_check.py [name-substring ...]
"""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CORES = os.environ.get("LSM_CORES", "14")

# (name, file, old text, new text, test binaries expected to fail)
MUTATIONS = [
    ("wal_crc_not_checked", "src/wal/log_reader.cc",
     "if (crc32c::Unmask(DecodeFixed32(p)) != crc) {", "if (false) {", ["wal_test"]),
    ("varint32_overflow_accepted", "src/util/coding.h",
     "if (shift == 28 && b > 0x0F) return nullptr;", "", ["util_test"]),
    ("batch_count_not_checked", "src/db/write_batch.cc",
     "if (found != n) return", "if (found == 0xFFFFFFFFu) return", ["wal_test"]),
    ("block_restart_interval_off_by_one", "src/table/block_builder.cc",
     "if (counter_ < interval_) {", "if (counter_ <= interval_) {", ["table_test"]),
    ("bloom_forgets_last_key", "src/table/bloom.cc",
     "for (uint64_t h : hashes_) {", "for (size_t hi = 0; hi + 1 < hashes_.size(); hi++) { uint64_t h = hashes_[hi];",
     ["block_bloom_test"]),
    ("bloom_wrong_probe_count", "src/table/bloom.cc",
     "return std::clamp(k, 1, 30);", "return std::clamp(k - 1, 1, 30);", ["block_bloom_test"]),
    ("footer_crc_skipped", "src/table/table_reader.cc",
     "if (crc32c::Unmask(DecodeFixed32(f.data() + 44)) != crc32c::Value(f.data(), 44)) return Status::Corruption(\"footer checksum mismatch\");",
     "", ["table_test"]),
    ("lru_does_not_promote_on_hit", "src/cache/lru_cache.h",
     "s.lru.splice(s.lru.begin(), s.lru, it->second);  // iterator stays valid", "", ["cache_test"]),
    ("get_reads_l0_oldest_first", "src/db/version.cc",
     "for (auto& f : files_[0]) {\n    if (ExtractUserKey(Slice(f->smallest)) > user_key",
     "for (auto it0 = files_[0].rbegin(); it0 != files_[0].rend(); ++it0) {\n    auto& f = *it0;\n    if (ExtractUserKey(Slice(f->smallest)) > user_key",
     ["db_test", "version_test", "model_test"]),
    ("iterator_does_not_hide_older_versions_of_deleted_key", "src/db/db_iter.cc",
     "skipping = true;  // hide every older version of this key", "", ["db_test", "model_test"]),
    ("lookup_key_uses_deletion_type", "src/db/dbformat.h",
     "AppendInternalKey(&buf_, user_key, snapshot_seq, kTypeValue);", "AppendInternalKey(&buf_, user_key, snapshot_seq, kTypeDeletion);",
     ["db_test", "wal_test"]),
    ("recovery_skips_the_last_wal", "src/db/db_impl.cc",
     "RecoverWal(logs[i], i + 1 == logs.size(), mem.get(), &max_seq);", "(i + 1 == logs.size()) ? Status::OK() : RecoverWal(logs[i], false, mem.get(), &max_seq);",
     ["db_test", "model_test"]),
    ("flush_deletes_the_live_wal", "src/db/db_impl.cc",
     "num < keep_from) (void)env_->DeleteFile", "num <= keep_from) (void)env_->DeleteFile", ["db_test", "model_test"]),
    ("sequence_not_resumed_after_wal_replay", "src/db/db_impl.cc",
     "last_sequence_ = max_seq;", "last_sequence_ = versions_->last_sequence();", ["db_test"]),
    ("recovery_ignores_torn_tail_rule", "src/db/version_set.cc",
     "if (reader.dropped_bytes() > 0 && !reader.dropped_is_tail() && opt_.strict_recovery)", "if (false)", ["version_test"]),
    ("orphan_tables_kept_at_open", "src/db/db_impl.cc",
     "case FileType::kTable: remove = live.count(num) == 0; break;", "case FileType::kTable: remove = false; break;", ["db_test"]),
    # ---- step 2: compaction ----
    ("tombstone_dropped_without_base_check", "src/db/db_compaction.cc",
     "if (p.type == kTypeDeletion && IsBaseLevelForKey(*c->version, out_level, p.user_key)) continue;",
     "if (p.type == kTypeDeletion) continue;", ["compaction_test", "model_test"]),
    ("shadowed_versions_kept_by_compaction", "src/db/db_compaction.cc",
     "if (has_last && p.user_key == Slice(last_user_key)) continue;", "if (false && has_last && p.user_key == Slice(last_user_key)) continue;", ["compaction_test"]),
    ("l0_compaction_does_not_pull_in_overlapping_files", "src/db/compaction.cc",
     "  if (level > 0) {\n    for (auto& f : v.files_[level])", "  if (true) {\n    for (auto& f : v.files_[level])",
     ["compaction_test", "model_test"]),
    ("trivial_move_makes_a_second_filemeta", "src/db/version_set.cc",
     "if (prev != moved.end()) {", "if (false) {", ["compaction_test"]),
    ("round_robin_ignores_compact_pointer", "src/db/compaction.cc",
     "InternalKeyCompare(Slice(f->largest), Slice(compact_pointer[level])) > 0) {", "InternalKeyCompare(Slice(f->largest), Slice(compact_pointer[level])) < 0) {",
     ["compaction_test"]),
    ("l0_stop_never_stalls", "src/db/db_impl.cc",
     "if (imm_ || versions_->current()->NumFiles(0) >= opt_.l0_stop) {", "if (imm_) {", ["compaction_test"]),
    ("compaction_inputs_not_deleted_from_manifest", "src/db/db_compaction.cc",
     "for (auto& f : c->inputs[which]) edit.DeleteFile(c->level + which, f->number);", "{}",
     ["compaction_test", "model_test", "db_test"]),
    ("missing_current_always_corruption", "src/db/version_set.cc",
     "if (size > 0) return Status::Corruption", "if (true) return Status::Corruption", ["db_test"]),
    # ---- step 3: mmap reads ----
    ("mapped_block_checks_skipped", "src/table/table_reader.cc",
     "    Status s = CheckTrailer(h, r, ro.verify_checksums);\n    if (!s.ok()) return s;\n    if (stats_) Stats::Add(stats_->data_block_reads);",
     "    Status s = Status::OK();\n    if (stats_) Stats::Add(stats_->data_block_reads);", ["table_test"]),
    ("mapped_view_not_pinned_by_keepalive", "src/env/posix_env.cc",
     "    *keep = map_;\n", "    (void)keep;\n", ["table_test"]),
]


def run(cmd, **kw):
    return subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True, **kw)


def main():
    want = sys.argv[1:]
    env = dict(os.environ)
    survived = []
    for name, path, old, new, tests in MUTATIONS:
        if want and not any(w in name for w in want):
            continue
        full = os.path.join(ROOT, path)
        src = open(full).read()
        if src.count(old) != 1:
            print(f"SKIP {name}: pattern found {src.count(old)} times in {path}")
            survived.append(name)
            continue
        open(full, "w").write(src.replace(old, new))
        try:
            b = run(["scripts/build.sh", "dev"], env=dict(env, LSM_CORES=CORES, LSM_JOBS="1"))
            if b.returncode != 0:
                print(f"BUILD-ERROR {name}: mutation does not compile\n{b.stdout[-600:]}{b.stderr[-600:]}")
                survived.append(name)
                continue
            failed_by = []
            for t in tests:
                e = dict(env, LSM_MODEL_SEEDS="6")
                r = run(["taskset", "-c", CORES, f"build/dev/{t}"], env=e, timeout=900)
                if r.returncode != 0:
                    failed_by.append(t)
            status = "KILLED " if failed_by else "SURVIVED"
            print(f"{status} {name:55s} caught by: {', '.join(failed_by) or '-'}", flush=True)
            if not failed_by:
                survived.append(name)
        finally:
            open(full, "w").write(src)
    run(["scripts/build.sh", "dev"], env=dict(env, LSM_CORES=CORES, LSM_JOBS="1"))
    print(f"{len(survived)} survived: {survived}" if survived else "all mutations were caught")
    sys.exit(1 if survived else 0)


if __name__ == "__main__":
    main()

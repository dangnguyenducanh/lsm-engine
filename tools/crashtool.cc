// crashtool: the two halves of the kill -9 campaign (scripts/run_crash.py drives them).
//
//   crashtool write  --db D --seed S --threads T --policy never|every|interval [--small-options] [--max-seconds N]
//     Runs the crash workload (testutil/workload.h) until it is killed. After every write that RETURNED OK it
//     does one write(2) of "<thread> <op index> <bg-state>\n" to stdout. The parent owns the pipe, so the
//     lines it received are exactly the acknowledged prefix of each thread; they survive the kill.
//     Threads resume at counter+1, so one directory can be reused through a chain of crashes.
//   crashtool verify --db D --seed S --threads T --policy P --acked 0:123,1:77 [--small-options]
//     Opens the directory (recovery), then checks, per thread: counter M_t >= acked_t (no acknowledged write
//     lost) and M_t <= acked_t + 1 (only the one in-flight op may have landed unacknowledged); the whole
//     database equals the model of operations 1..M_t of every thread; VerifyIntegrity; the directory holds
//     exactly the live files; and the database accepts a new write. Prints one JSON line; exit 0 = no violation.
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <thread>

#include "db/filename.h"
#include "lsm/db.h"
#include "testutil/workload.h"
#include "util/failpoint.h"

using namespace lsm;

namespace {

struct Args {
  std::string cmd, db, policy = "never", acked;
  uint64_t seed = 1;
  int threads = 1;
  bool small = false;
  int max_seconds = 0;
};

Args Parse(int argc, char** argv) {
  Args a;
  if (argc < 2) {
    std::fprintf(stderr, "usage: crashtool write|verify --db D --seed S --threads T --policy never|every|interval [--acked t:i,...] [--small-options]\n");
    std::exit(2);
  }
  a.cmd = argv[1];
  for (int i = 2; i < argc; i++) {
    std::string k = argv[i];
    auto val = [&]() -> std::string {
      if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", k.c_str()); std::exit(2); }
      return argv[++i];
    };
    if (k == "--db") a.db = val();
    else if (k == "--seed") a.seed = std::stoull(val());
    else if (k == "--threads") a.threads = std::stoi(val());
    else if (k == "--policy") a.policy = val();
    else if (k == "--acked") a.acked = val();
    else if (k == "--small-options") a.small = true;
    else if (k == "--max-seconds") a.max_seconds = std::stoi(val());
    else { std::fprintf(stderr, "unknown argument %s\n", k.c_str()); std::exit(2); }
  }
  if (a.db.empty() || a.threads < 1 || a.threads > 64) { std::fprintf(stderr, "bad --db or --threads\n"); std::exit(2); }
  return a;
}

Options MakeOptions(const Args& a) {
  Options o;
  if (a.small) {  // flushes and compactions run constantly, so a kill lands on them often
    o.write_buffer_size = 256 << 10;
    o.target_file_size = 128 << 10;
    o.level1_max_bytes = 1 << 20;
  }
  if (a.policy == "every") o.sync_policy = SyncPolicy::kEveryWrite;
  else if (a.policy == "interval") o.sync_policy = SyncPolicy::kInterval, o.sync_interval_ms = 100;
  else if (a.policy == "never") o.sync_policy = SyncPolicy::kNever;
  else { std::fprintf(stderr, "bad --policy\n"); std::exit(2); }
  return o;
}

int Write(const Args& a) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(MakeOptions(a), a.db, &db);
  if (!s.ok()) {
    std::fprintf(stderr, "OPEN FAILED: %s\n", s.ToString().c_str());
    return 2;
  }
  std::vector<uint64_t> start;
  s = testutil::ReadCounters(db.get(), a.threads, &start);
  if (!s.ok()) {
    std::fprintf(stderr, "READ COUNTERS FAILED: %s\n", s.ToString().c_str());
    return 2;
  }
  testutil::CrashProfile prof;
  std::atomic<bool> stop{false};
  std::atomic<int> failed{0};
  std::vector<std::thread> th;
  for (int t = 0; t < a.threads; t++) {
    th.emplace_back([&, t] {
      WriteBatch b;
      for (uint64_t i = start[static_cast<size_t>(t)] + 1; !stop; i++) {
        testutil::FillCrashBatch(&b, a.seed, t, a.threads, i, prof);
        Status ws = db->Write(WriteOptions(), &b);
        if (!ws.ok()) {
          std::fprintf(stderr, "WRITE FAILED: %s\n", ws.ToString().c_str());
          failed = 1;
          stop = true;
          return;
        }
        char line[96];
        int n = std::snprintf(line, sizeof line, "%d %llu %s\n", t, static_cast<unsigned long long>(i), db->GetProperty("lsm.bg-state").c_str());
        if (::write(1, line, static_cast<size_t>(n)) < 0) { failed = 1; stop = true; return; }  // parent gone
      }
    });
  }
  if (a.max_seconds > 0) {
    std::this_thread::sleep_for(std::chrono::seconds(a.max_seconds));
    stop = true;
  }
  for (auto& t : th) t.join();
#ifdef LSM_FAILPOINTS
  FailpointReport();
#endif
  return failed ? 3 : 0;
}

std::string Esc(const std::string& s) {
  std::string o;
  for (char c : s) o += (c == '"' || c == '\\') ? std::string("\\") + c : (c == '\n' ? std::string("\\n") : std::string(1, c));
  return o;
}

int Verify(const Args& a) {
  std::vector<std::string> errs;
  std::vector<uint64_t> ms(static_cast<size_t>(a.threads), 0), acked(static_cast<size_t>(a.threads), 0);
  // --acked "0:123,1:77"
  for (size_t pos = 0; pos < a.acked.size();) {
    size_t comma = a.acked.find(',', pos);
    std::string item = a.acked.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    size_t colon = item.find(':');
    if (colon != std::string::npos) {
      size_t t = std::stoul(item.substr(0, colon));
      if (t < acked.size()) acked[t] = std::stoull(item.substr(colon + 1));
    }
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  auto finish = [&]() {
    std::printf("{\"ok\":%s,\"m\":[", errs.empty() ? "true" : "false");
    for (size_t t = 0; t < ms.size(); t++) std::printf("%s%llu", t ? "," : "", static_cast<unsigned long long>(ms[t]));
    std::printf("],\"errors\":[");
    for (size_t i = 0; i < errs.size(); i++) std::printf("%s\"%s\"", i ? "," : "", Esc(errs[i]).c_str());
    std::printf("]}\n");
    return errs.empty() ? 0 : 1;
  };

  std::unique_ptr<DB> db;
  Status s = DB::Open(MakeOptions(a), a.db, &db);
  if (!s.ok()) {
    errs.push_back("Open (recovery) failed: " + s.ToString());
    return finish();
  }
  s = testutil::ReadCounters(db.get(), a.threads, &ms);
  if (!s.ok()) {
    errs.push_back("reading counters: " + s.ToString());
    return finish();
  }
  for (size_t t = 0; t < ms.size(); t++) {
    if (ms[t] < acked[t])
      errs.push_back("LOST acknowledged writes: thread " + std::to_string(t) + " recovered " + std::to_string(ms[t]) + " < acknowledged " + std::to_string(acked[t]));
    if (ms[t] > acked[t] + 1)
      errs.push_back("thread " + std::to_string(t) + " recovered " + std::to_string(ms[t]) + " > acknowledged " + std::to_string(acked[t]) + " + 1 in flight");
  }
  testutil::CrashProfile prof;
  std::string diff = testutil::CompareWithModel(db.get(), a.seed, a.threads, ms, prof, [](const std::string& k) { return k == "!probe"; });
  if (!diff.empty()) errs.push_back("state differs from the model: " + diff);
  s = db->VerifyIntegrity();
  if (!s.ok()) errs.push_back("VerifyIntegrity: " + s.ToString());

  // The directory must hold exactly the live files: no missing table, no orphan, one MANIFEST, no temp.
  db->WaitForBackgroundIdle();
  std::set<uint64_t> live;
  {
    const std::string text = db->GetProperty("lsm.sstables");
    size_t pos = 0;
    while (pos < text.size()) {
      size_t nl = text.find('\n', pos);
      std::string line = text.substr(pos, nl - pos);
      pos = nl + 1;
      if (!line.empty() && line[0] == ' ') live.insert(std::stoull(line.substr(1)));
    }
  }
  std::set<uint64_t> on_disk;
  int manifests = 0, temps = 0;
  for (auto& e : std::filesystem::directory_iterator(a.db)) {
    uint64_t n;
    switch (ParseFileName(e.path().filename().string(), &n)) {
      case FileType::kTable: on_disk.insert(n); break;
      case FileType::kManifest: manifests++; break;
      case FileType::kTemp: temps++; break;
      default: break;
    }
  }
  if (live != on_disk) errs.push_back("table files on disk (" + std::to_string(on_disk.size()) + ") differ from the live set (" + std::to_string(live.size()) + ")");
  if (manifests != 1) errs.push_back(std::to_string(manifests) + " MANIFEST files after Open");
  if (temps != 0) errs.push_back("temp files left after Open");

  // It must take new writes.
  s = db->Put(WriteOptions(), "!probe", "ok");
  std::string v;
  if (s.ok()) s = db->Get(ReadOptions(), "!probe", &v);
  if (!s.ok() || v != "ok") errs.push_back("new write after recovery failed: " + s.ToString());
  return finish();
}

}  // namespace

int main(int argc, char** argv) {
  Args a = Parse(argc, argv);
  if (a.cmd == "write") return Write(a);
  if (a.cmd == "verify") return Verify(a);
  std::fprintf(stderr, "unknown command %s\n", a.cmd.c_str());
  return 2;
}

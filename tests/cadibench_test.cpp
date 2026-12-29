// Tests for cadibench: helpers, report rendering, configuration and small runs.

#include <atomic>
#include <boost/json.hpp>
#include <boost/test/unit_test.hpp>
#include <cmath>
#include <filesystem>
#include <sstream>

#include "server_test_util.h"
#include "test_util.h"
#include "tools/cadibench/bench.h"

using namespace cadibench;
using std::chrono::nanoseconds;
namespace json = boost::json;

namespace {

Config SmallConfig(const std::string& sub, int n, int c, int value_size, const std::string& dir, int tables = 4) {
  Config cfg;
  cfg.subcommand = sub;
  cfg.n = n;
  cfg.c = c;
  cfg.value_size = value_size;
  cfg.sync = lsm::SyncMode::kNever;
  cfg.sync_name = "never";
  cfg.dir = dir;
  cfg.tables = tables;
  cfg.seed = 1;
  return cfg;
}

bool DirEmpty(const std::string& dir) { return std::filesystem::is_empty(dir); }

void CheckPhase(const std::string& name, const Phase& p, int64_t ops) {
  BOOST_TEST(p.ops == ops, name);
  BOOST_TEST(p.errors == 0, name);
  BOOST_TEST(p.ops_per_sec > 0, name);
  BOOST_TEST((p.p50_us <= p.p99_us && p.p99_us <= p.max_us), name << ": percentiles not ordered");
}

Report SampleReport() {
  Report rep;
  rep.timestamp = "2026-01-02T03:04:05Z";
  rep.compiler = "clang 16.0.0";
  rep.os = "linux";
  rep.arch = "amd64";
  rep.num_cpu = 8;
  rep.config.subcommand = "all";
  rep.config.n = 200000;
  rep.config.c = 8;
  rep.config.value_size = 100;
  rep.config.sync_name = "interval";
  rep.config.seed = 1;
  rep.config.tables = 16;
  rep.engine = EngineSection{{200000, 1.2341, 162074.4, 3.14, 9.8, 25, 2100.44, 0}, {200000, 0.5, 400000, 1.2, 4.5, 8.25, 900.1, 1}};
  rep.http = HttpSection{kInProcessLabel, {50000, 2, 25000, 40, 80, 120, 3000, 0}, {50000, 1, 50000, 20, 35, 60, 1500, 0}};
  BloomSection b;
  b.keys = 3000;
  b.tables = 4;
  b.lookups = 1500;
  b.negative.off = {{1500, 0, 1000, 100, 0, 300, 0, 0}, 3.5, 0, 0, 0};
  b.negative.on = {{1500, 0, 7420, 12.5, 0, 40, 0, 0}, 0.125, 1500, 1480, 20};
  b.negative.speedup = 7.42;
  b.positive.off = {{1500, 0, 2000, 50, 0, 90, 0, 0}, 2, 0, 0, 0};
  b.positive.on = {{1500, 0, 2100, 48, 0, 88, 0, 3}, 2, 1500, 0, 0};
  b.positive.speedup = 1.05;
  rep.bloom = b;
  return rep;
}

const std::string kSampleHeader =
    "# cadibench all (n=200000, c=8, value=100B, sync=interval, quick=false, compiler=clang 16.0.0, linux/amd64, "
    "cpus=8)\n";

bool Contains(const std::string& s, const std::string& sub) { return s.find(sub) != std::string::npos; }

}  // namespace

BOOST_AUTO_TEST_SUITE(cadibench_common)

BOOST_AUTO_TEST_CASE(percentile) {
  BOOST_TEST(Percentile({}, 50).count() == 0);
  std::vector<nanoseconds> seq;
  for (int i = 1; i <= 100; i++) seq.push_back(nanoseconds(i));
  BOOST_TEST(Percentile(seq, 50).count() == 50);
  BOOST_TEST(Percentile(seq, 95).count() == 95);
  BOOST_TEST(Percentile(seq, 99).count() == 99);
  BOOST_TEST(Percentile(seq, 100).count() == 100);
  std::vector<nanoseconds> one{nanoseconds(42)};
  BOOST_TEST(Percentile(one, 50).count() == 42);
  BOOST_TEST(Percentile(one, 99).count() == 42);
  std::vector<nanoseconds> ten;
  for (int i = 1; i <= 10; i++) ten.push_back(nanoseconds(i));
  BOOST_TEST(Percentile(ten, 95).count() == 10);
  BOOST_TEST(Percentile(ten, 50).count() == 5);
}

BOOST_AUTO_TEST_CASE(summarize) {
  std::vector<nanoseconds> lats{std::chrono::microseconds(300), std::chrono::microseconds(100),
                                std::chrono::microseconds(200)};
  Phase ph = Summarize(10, std::chrono::seconds(2), lats, 4);
  BOOST_TEST(ph.ops == 10);
  BOOST_TEST(ph.errors == 4);
  BOOST_TEST(ph.seconds == 2);
  BOOST_TEST(ph.ops_per_sec == 5);
  BOOST_TEST(ph.p50_us == 200);
  BOOST_TEST(ph.max_us == 300);
  std::vector<nanoseconds> one{std::chrono::milliseconds(1)};
  Phase zero = Summarize(5, nanoseconds(0), one, 0);
  BOOST_TEST(zero.ops_per_sec == 0);
  BOOST_TEST(std::isfinite(zero.seconds));
}

BOOST_AUTO_TEST_CASE(run_phase_visits_each_index_once) {
  const int total = 1000, c = 7;
  std::vector<std::atomic<int>> counts(total);
  std::vector<int> worker_of(total);
  lsm::Status first;
  Phase ph = RunPhase(total, c, [&](int w, int64_t i) {
    counts[i]++;
    worker_of[i] = w;
    return lsm::Status::OK();
  }, &first);
  BOOST_TEST(first.ok());
  BOOST_TEST(ph.ops == total);
  BOOST_TEST(ph.errors == 0);
  for (int i = 0; i < total; i++) {
    BOOST_REQUIRE(counts[i].load() == 1);
    int w = worker_of[i];
    BOOST_REQUIRE((i >= w * total / c && i < (w + 1) * total / c));
  }
}

BOOST_AUTO_TEST_CASE(run_phase_errors) {
  lsm::Status first;
  Phase ph = RunPhase(1000, 7, [](int, int64_t i) {
    return i % 10 == 0 ? lsm::Status::IOError("boom " + std::to_string(i)) : lsm::Status::OK();
  }, &first);
  BOOST_TEST(!first.ok());
  BOOST_TEST(first.ToString().find("boom 0") != std::string::npos);  // lowest worker, earliest index
  BOOST_TEST(ph.errors == 100);
  BOOST_TEST(ph.ops == 1000);
}

BOOST_AUTO_TEST_CASE(run_phase_small_and_empty) {
  std::atomic<int> n{0};
  lsm::Status first;
  Phase ph = RunPhase(3, 8, [&](int, int64_t) {
    n++;
    return lsm::Status::OK();
  }, &first);
  BOOST_TEST(first.ok());
  BOOST_TEST(n.load() == 3);
  BOOST_TEST(ph.ops == 3);
  bool called = false;
  ph = RunPhase(0, 4, [&](int, int64_t) {
    called = true;
    return lsm::Status::OK();
  }, &first);
  BOOST_TEST(!called);
  BOOST_TEST(first.ok());
  BOOST_TEST(ph.ops == 0);
  BOOST_TEST(ph.errors == 0);
}

BOOST_AUTO_TEST_CASE(key_names) {
  BOOST_TEST(KeyName(42) == "key0000000000000042");
  auto keys = MakeKeys("p/", 3);
  BOOST_REQUIRE(keys.size() == 3u);
  BOOST_TEST(keys[2] == "p/key0000000000000002");
}

BOOST_AUTO_TEST_CASE(kv_target) {
  BOOST_TEST(KvTarget("a/b") == "/v1/kv/a%2Fb");
  BOOST_TEST(KvTarget(".") == "/v1/kv?key=.");
  BOOST_TEST(KvTarget("..") == "/v1/kv?key=..");
  BOOST_TEST(KvTarget("key0000000000000001") == "/v1/kv/key0000000000000001");
  BOOST_TEST(KvTarget("a b") == "/v1/kv/a%20b");
}

BOOST_AUTO_TEST_CASE(value_pool) {
  ValuePool p(1, 100), q(1, 100), other(2, 100);
  bool differs = false;
  for (int i = 0; i < kValuePoolSize; i++) {
    BOOST_REQUIRE(p.Get(i).size() == 100u);
    BOOST_REQUIRE(p.Get(i) == q.Get(i));
    BOOST_REQUIRE(p.Get(i) == p.Get(i + kValuePoolSize));
    if (p.Get(i) != other.Get(i)) differs = true;
  }
  BOOST_TEST(differs);
  ValuePool z(1, 0);
  for (int i = 0; i < kValuePoolSize; i++) BOOST_REQUIRE(z.Get(i).empty());
}

BOOST_AUTO_TEST_CASE(perm_and_rng) {
  auto p = Perm(1, 1000);
  auto sorted = p;
  std::sort(sorted.begin(), sorted.end());
  for (int i = 0; i < 1000; i++) BOOST_REQUIRE(sorted[i] == i);
  BOOST_TEST((p == Perm(1, 1000)));
  BOOST_TEST((p != Perm(2, 1000)));
  auto a = NewRng(1, 2, 3), b = NewRng(1, 2, 3), c = NewRng(1, 3, 3);
  BOOST_TEST(a() == b());
  BOOST_TEST(b() != c());
  for (int i = 0; i < 1000; i++) {
    int v = Intn(a, 7);
    BOOST_REQUIRE((v >= 0 && v < 7));
  }
}

BOOST_AUTO_TEST_CASE(section_errors) {
  Report rep;
  rep.engine = EngineSection{};
  rep.engine->read.errors = 2;
  rep.bloom = BloomSection{};
  rep.bloom->positive.on.phase.errors = 3;
  BOOST_TEST(SectionErrors(rep) == 5);
  BOOST_TEST(SectionErrors(Report{}) == 0);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(cadibench_report)

BOOST_AUTO_TEST_CASE(markdown_full) {
  std::ostringstream buf;
  RenderMarkdown(buf, SampleReport());
  std::string out = buf.str();
  BOOST_TEST(out.rfind(kSampleHeader + "\n", 0) == 0, out);
  BOOST_TEST(Contains(out,
                      "| phase | ops | seconds | ops/s | p50 \xc2\xb5s | p95 \xc2\xb5s | p99 \xc2\xb5s | max \xc2\xb5s | "
                      "errors |\n|---|---|---|---|---|---|---|---|---|\n"));
  BOOST_TEST(Contains(out, "| write | 200000 | 1.234 | 162074 | 3.1 | 9.8 | 25.0 | 2100.4 | 0 |\n"), out);
  BOOST_TEST(Contains(out, "## http (in-process)\n"));
  BOOST_TEST(Contains(out, "## bloom (keys=3000, tables=4, lookups=1500)\n"));
  BOOST_TEST(Contains(out, "| negative | on | 7420 | 12.5 | 40.0 | 0.125 | 1500 | 1480 | 20 | 0 |\n"), out);
  BOOST_TEST(Contains(out, "| lookup | speedup (on vs off) |\n|---|---|\n"));
  BOOST_TEST(Contains(out, "| negative | 7.42x |\n"));
  BOOST_TEST(Contains(out, "| positive | 1.05x |\n"));
  size_t e = out.find("## engine"), h = out.find("## http"), b = out.find("## bloom");
  BOOST_REQUIRE((e != std::string::npos && h != std::string::npos && b != std::string::npos));
  BOOST_TEST((e < h && h < b));
}

BOOST_AUTO_TEST_CASE(markdown_bloom_only) {
  Report rep = SampleReport();
  rep.engine.reset();
  rep.http.reset();
  std::ostringstream buf;
  RenderMarkdown(buf, rep);
  BOOST_TEST(!Contains(buf.str(), "## engine"));
  BOOST_TEST(!Contains(buf.str(), "## http"));
  BOOST_TEST(Contains(buf.str(), "## bloom (keys=3000, tables=4, lookups=1500)"));
}

BOOST_AUTO_TEST_CASE(markdown_no_sections) {
  Report rep = SampleReport();
  rep.engine.reset();
  rep.http.reset();
  rep.bloom.reset();
  std::ostringstream buf;
  RenderMarkdown(buf, rep);
  BOOST_TEST(buf.str() == kSampleHeader + "\n");
}

BOOST_AUTO_TEST_CASE(json_sections_and_format) {
  Report rep = SampleReport();
  std::string full = ReportJson(rep);
  BOOST_TEST(full.rfind("{\n  \"version\": 1,", 0) == 0, full.substr(0, 40));
  BOOST_TEST(full.back() == '\n');
  json::object m = json::parse(full).as_object();
  for (const char* k : {"version", "timestamp", "compiler", "os", "arch", "num_cpu", "config", "engine", "http", "bloom"}) {
    BOOST_TEST(m.contains(k), k);
  }
  BOOST_TEST(m["engine"].at("write").at("ops").to_number<int64_t>() == 200000);
  BOOST_TEST(m["config"].at("sync").as_string() == "interval");
  json::object on = m["bloom"].at("negative").at("on").as_object();
  for (const char* k : {"ops", "seconds", "ops_per_sec", "p50_us", "p95_us", "p99_us", "max_us", "errors",
                        "block_reads_per_lookup", "bloom_checks", "bloom_negatives", "false_positives"}) {
    BOOST_TEST(on.contains(k), k);
  }
  BOOST_TEST(!on.contains("phase"));

  rep.http.reset();
  rep.bloom.reset();
  json::object e = json::parse(ReportJson(rep)).as_object();
  BOOST_TEST(e.contains("engine"));
  BOOST_TEST(!e.contains("http"));
  BOOST_TEST(!e.contains("bloom"));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(cadibench_cli)

namespace {
Config MustParse(const std::vector<std::string>& args) {
  Config cfg;
  std::string msg;
  std::ostringstream err;
  BOOST_REQUIRE_MESSAGE(ParseConfig(args, err, &cfg, &msg) == ParseResult::kOk, msg);
  return cfg;
}
}  // namespace

BOOST_AUTO_TEST_CASE(parse_defaults) {
  Config c = MustParse({});
  BOOST_TEST(c.subcommand == "all");
  BOOST_TEST(c.n == 200000);
  BOOST_TEST(c.c == 8);
  BOOST_TEST(c.value_size == 100);
  BOOST_TEST(c.sync_name == "interval");
  BOOST_TEST(c.tables == 16);
  BOOST_TEST(c.seed == 1);
}

BOOST_AUTO_TEST_CASE(parse_quick) {
  Config c = MustParse({"-quick"});
  BOOST_TEST(c.subcommand == "all");
  BOOST_TEST(c.n == 20000);
  BOOST_TEST(c.quick);
  Config d = MustParse({"engine", "-quick", "-n", "500"});
  BOOST_TEST(d.n == 500);
  BOOST_TEST(d.subcommand == "engine");
}

BOOST_AUTO_TEST_CASE(parse_url_and_sync) {
  BOOST_TEST(MustParse({"http", "-url", "http://x:1/"}).url == "http://x:1");
  BOOST_TEST(MustParse({"bloom", "-sync", "NEVER"}).sync_name == "never");
}

BOOST_AUTO_TEST_CASE(parse_usage_errors) {
  for (auto args : std::vector<std::vector<std::string>>{{"bogus"},
                                                         {"engine", "-sync", "weird"},
                                                         {"-c", "0"},
                                                         {"-n", "0"},
                                                         {"-tables", "0"},
                                                         {"-value-size", "-1"},
                                                         {"-nosuchflag"},
                                                         {"engine", "extra"}}) {
    Config cfg;
    std::string msg;
    std::ostringstream err;
    BOOST_TEST((ParseConfig(args, err, &cfg, &msg) == ParseResult::kUsage), args[0]);
  }
}

BOOST_AUTO_TEST_CASE(main_exit_codes) {
  std::ostringstream out, err;
  BOOST_TEST(Main({"bogus"}, out, err) == 2);
  BOOST_TEST(Main({"-c", "0"}, out, err) == 2);
  BOOST_TEST(Main({"-h"}, out, err) == 0);
}

BOOST_AUTO_TEST_CASE(parse_purge_defaults) {
  Config c = MustParse({"purge"});
  BOOST_TEST(c.n == 2000000);
  BOOST_TEST(c.value_size == 500);
  Config q = MustParse({"purge", "-quick"});
  BOOST_TEST(q.n == 100000);
  BOOST_TEST(q.value_size == 500);
  Config d = MustParse({"purge", "-n", "700", "-value-size", "9"});
  BOOST_TEST(d.n == 700);
  BOOST_TEST(d.value_size == 9);
}

BOOST_AUTO_TEST_CASE(main_purge_small) {
  testutil::TempDir dir, jdir;
  std::string json_path = jdir.path() + "/p.json";
  std::ostringstream out, err;
  int code = Main({"purge", "-n", "20000", "-value-size", "100", "-dir", dir.path(), "-json",
                   json_path},
                  out, err);
  BOOST_REQUIRE_MESSAGE(code == 0, err.str());
  BOOST_TEST(Contains(out.str(), "## purge (keys=20000, value=100B"), out.str());
  BOOST_TEST(Contains(out.str(), "| delete + compact | 3 | 1 |"), out.str());
  BOOST_TEST(!Contains(out.str(), "## engine"));
  json::object rep = json::parse(testutil::ReadFile(json_path)).as_object();
  BOOST_TEST(!rep.contains("engine"));
  json::object p = rep["purge"].as_object();
  BOOST_TEST(p["keys"].to_number<int64_t>() == 20000);
  BOOST_TEST(p["table_bytes"].to_number<int64_t>() > 0);
  BOOST_TEST(p["purge_one"].at("calls").to_number<int64_t>() == 20);
  BOOST_TEST(p["purge_batch"].at("keys_per_call").to_number<int64_t>() == 100);
  BOOST_TEST(p["purge_each"].at("calls").to_number<int64_t>() == 100);
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(main_all_small) {
  testutil::TempDir dir, jdir;
  std::string json_path = jdir.path() + "/b.json";
  std::ostringstream out, err;
  int code = Main({"all", "-n", "3000", "-c", "4", "-tables", "4", "-dir", dir.path(), "-json", json_path}, out, err);
  BOOST_REQUIRE_MESSAGE(code == 0, err.str());
  for (const char* want : {"## engine", "## http (in-process)", "## bloom (keys=3000"}) {
    BOOST_TEST(Contains(out.str(), want), want);
  }
  json::object rep = json::parse(testutil::ReadFile(json_path)).as_object();
  BOOST_TEST(rep["engine"].at("write").at("ops").to_number<int64_t>() == 3000);
  BOOST_TEST(rep["http"].at("write").at("ops").to_number<int64_t>() == 1000);
  BOOST_TEST(rep["bloom"].at("lookups").to_number<int64_t>() == 1500);
  BOOST_TEST(rep["config"].at("subcommand").as_string() == "all");
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(main_engine_only) {
  testutil::TempDir dir;
  std::ostringstream out, err;
  BOOST_REQUIRE_MESSAGE(Main({"engine", "-n", "500", "-c", "2", "-dir", dir.path()}, out, err) == 0, err.str());
  BOOST_TEST(!Contains(out.str(), "## http"));
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(cadibench_workloads)

BOOST_AUTO_TEST_CASE(engine) {
  testutil::TempDir dir;
  EngineSection sec;
  BOOST_REQUIRE(RunEngine(SmallConfig("engine", 2000, 4, 32, dir.path()), &sec).ok());
  CheckPhase("write", sec.write, 2000);
  CheckPhase("read", sec.read, 2000);
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(engine_more_workers_than_keys) {
  testutil::TempDir dir;
  EngineSection sec;
  BOOST_REQUIRE(RunEngine(SmallConfig("engine", 3, 8, 32, dir.path()), &sec).ok());
  CheckPhase("write", sec.write, 3);
  CheckPhase("read", sec.read, 3);
}

BOOST_AUTO_TEST_CASE(http_in_process) {
  testutil::TempDir dir;
  HttpSection sec;
  BOOST_REQUIRE(RunHttp(SmallConfig("http", 4000, 4, 32, dir.path()), &sec).ok());
  BOOST_TEST(sec.target == "in-process");
  CheckPhase("write", sec.write, 1000);
  CheckPhase("read", sec.read, 1000);
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(http_external) {
  testutil::TempDir dir, dbdir;
  auto db = testutil::OpenDB(dbdir.path(), [] {
    lsm::Options o;
    o.sync_mode = lsm::SyncMode::kNever;
    return o;
  }());
  cadicont::DBStore store(db.get());
  cadicont::Config sc;
  sc.token = "s3cret";
  {
    stest::Server srv(sc, &store);
    Config cfg = SmallConfig("http", 4000, 4, 32, dir.path());
    cfg.url = "http://127.0.0.1:" + std::to_string(srv.port());
    cfg.token = "s3cret";
    HttpSection sec;
    BOOST_REQUIRE(RunHttp(cfg, &sec).ok());
    BOOST_TEST(sec.target == cfg.url);
    CheckPhase("write", sec.write, 1000);
    CheckPhase("read", sec.read, 1000);

    cfg.token = "wrong";  // every request gets 401
    HttpSection bad;
    BOOST_REQUIRE(RunHttp(cfg, &bad).ok());
    BOOST_TEST(bad.write.errors == 1000);
    BOOST_TEST(bad.read.errors == 1000);
  }
  lsm::ScanOptions so;
  so.prefix = "bench/";
  so.limit = 10;
  lsm::ScanResult res;
  BOOST_REQUIRE(db->Scan(so, &res).ok());
  BOOST_TEST(!res.items.empty());
  BOOST_TEST(db->Close().ok());
}

BOOST_AUTO_TEST_CASE(bloom) {
  testutil::TempDir dir;
  BloomSection sec;
  BOOST_REQUIRE(RunBloom(SmallConfig("bloom", 4000, 4, 16, dir.path()), &sec).ok());
  BOOST_TEST(sec.keys == 4000);
  BOOST_TEST(sec.tables == 4);
  BOOST_TEST(sec.lookups == 2000);
  for (const BloomRun* r : {&sec.negative.off, &sec.negative.on, &sec.positive.off, &sec.positive.on}) {
    BOOST_TEST(r->phase.ops == 2000);
    BOOST_TEST(r->phase.errors == 0);
  }
  BOOST_TEST(sec.negative.off.bloom_checks == 0u);
  BOOST_TEST(sec.negative.off.block_reads_per_lookup >= 3.9);
  BOOST_TEST(sec.negative.on.bloom_checks > 0u);
  BOOST_TEST(sec.negative.on.bloom_negatives > 0u);
  BOOST_TEST(sec.negative.on.block_reads_per_lookup < sec.negative.off.block_reads_per_lookup);
  BOOST_TEST(sec.positive.on.block_reads_per_lookup >= 1);
  BOOST_TEST(sec.positive.off.bloom_checks == 0u);
  BOOST_TEST(sec.negative.speedup > 0);
  BOOST_TEST(sec.positive.speedup > 0);
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(bloom_more_tables_than_keys) {
  testutil::TempDir dir;
  BloomSection sec;
  BOOST_REQUIRE(RunBloom(SmallConfig("bloom", 3, 4, 16, dir.path(), 8), &sec).ok());
  BOOST_TEST(sec.lookups == 1000);
  BOOST_TEST((sec.tables >= 1 && sec.tables <= 3));
  for (const BloomPair* p : {&sec.negative, &sec.positive}) {
    BOOST_TEST(p->off.phase.errors == 0);
    BOOST_TEST(p->on.phase.errors == 0);
  }
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(purge) {
  testutil::TempDir dir;
  PurgeSection sec;
  BOOST_REQUIRE(RunPurge(SmallConfig("purge", 30000, 1, 200, dir.path()), &sec).ok());
  BOOST_TEST(sec.keys == 30000);
  BOOST_TEST(sec.tables >= 1);
  for (const PurgeRun* r : {&sec.delete_compact, &sec.purge_one, &sec.purge_batch,
                            &sec.purge_each}) {
    BOOST_TEST(r->errors == 0);
    BOOST_TEST(r->median_ms > 0);
    BOOST_TEST(r->median_bytes_written > 0);
    BOOST_TEST((r->median_ms <= r->p95_ms && r->p95_ms <= r->total_ms));
  }
  // A full compaction rewrites everything; a purge only the tables that hold the key.
  BOOST_TEST(sec.delete_compact.median_bytes_written > sec.purge_one.median_bytes_written);
  BOOST_TEST(sec.purge_one.median_tables_rewritten >= 1);
  // Plus the small table that the purge's own flush writes for the mark.
  BOOST_TEST(sec.purge_batch.median_tables_rewritten <= sec.tables + 1);
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(purge_tiny_and_errors_count) {
  testutil::TempDir dir;
  PurgeSection sec;
  BOOST_REQUIRE(RunPurge(SmallConfig("purge", 5, 1, 8, dir.path()), &sec).ok());
  BOOST_TEST(sec.purge_one.calls == 5);
  BOOST_TEST(sec.purge_batch.keys_per_call == 1);
  Report rep;
  rep.purge = sec;
  BOOST_TEST(SectionErrors(rep) == 0);
  rep.purge->purge_each.errors = 2;
  BOOST_TEST(SectionErrors(rep) == 2);
  BOOST_TEST(!RunPurge(SmallConfig("purge", 2, 1, 8, dir.path()), &sec).ok());
  BOOST_TEST(DirEmpty(dir.path()));
}

BOOST_AUTO_TEST_CASE(bloom_deterministic) {
  testutil::TempDir d1, d2;
  BloomSection a, b;
  BOOST_REQUIRE(RunBloom(SmallConfig("bloom", 4000, 4, 16, d1.path()), &a).ok());
  BOOST_REQUIRE(RunBloom(SmallConfig("bloom", 4000, 4, 16, d2.path()), &b).ok());
  BOOST_TEST(a.negative.on.bloom_checks == b.negative.on.bloom_checks);
  BOOST_TEST(a.negative.on.bloom_negatives == b.negative.on.bloom_negatives);
}

BOOST_AUTO_TEST_SUITE_END()

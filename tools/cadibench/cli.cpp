// Command-line parsing and the top-level driver of cadibench.

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <thread>

#include "tools/cadibench/bench.h"
#include "tools/common/flags.h"

namespace cadibench {

namespace {

constexpr char kUsage[] =
    "usage: cadibench [engine|http|bloom|purge|all] [flags]\n\n"
    "If the subcommand is omitted (or the first argument starts with '-'), \"all\" is run.\n"
    "\"all\" leaves out purge, which needs a few GiB of disk. purge defaults to -n 2000000\n"
    "(100000 with -quick) and -value-size 500.\n";

std::string CompilerName() {
#if defined(__clang__)
  return "clang " + std::to_string(__clang_major__) + "." + std::to_string(__clang_minor__) + "." +
         std::to_string(__clang_patchlevel__);
#elif defined(__GNUC__)
  return "gcc " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__) + "." +
         std::to_string(__GNUC_PATCHLEVEL__);
#else
  return "unknown";
#endif
}

const char* OsName() {
#if defined(__APPLE__)
  return "darwin";
#elif defined(__linux__)
  return "linux";
#else
  return "unknown";
#endif
}

const char* ArchName() {
#if defined(__aarch64__) || defined(__arm64__)
  return "arm64";
#elif defined(__x86_64__)
  return "amd64";
#else
  return "unknown";
#endif
}

std::string Rfc3339Now() {
  char buf[32];
  std::time_t t = std::time(nullptr);
  std::tm tm;
  gmtime_r(&t, &tm);
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf;
}

}  // namespace

ParseResult ParseConfig(const std::vector<std::string>& args_in, std::ostream& err, Config* cfg, std::string* msg) {
  msg->clear();
  std::vector<std::string> args = args_in;
  std::string sub = "all";
  if (!args.empty() && (args[0].empty() || args[0][0] != '-')) {
    sub = args[0];
    args.erase(args.begin());
  }
  if (sub != "engine" && sub != "http" && sub != "bloom" && sub != "purge" && sub != "all") {
    err << kUsage;
    *msg = "unknown subcommand \"" + sub + "\"";
    return ParseResult::kUsage;
  }
  cadicont::FlagSet fs("cadibench " + sub, &err);
  fs.SetUsage([&] {
    err << kUsage;
    fs.PrintDefaults();
  });
  int n, c, value_size, tables;
  int64_t seed;
  bool quick;
  std::string sync_name, json_path, url, token, dir;
  fs.Int("n", &n, kDefaultN, "base operation/key count (20000 with -quick unless -n is given)");
  fs.Int("c", &c, kDefaultC, "concurrent threads/clients");
  fs.Int("value-size", &value_size, kDefaultValueSize, "value size in bytes");
  fs.String("sync", &sync_name, kDefaultSync, "engine sync mode: always|interval|never");
  fs.Bool("quick", &quick, false, "smoke run with smaller sizes");
  fs.String("json", &json_path, "", "write the JSON report to this path");
  fs.String("url", &url, "", "http: target an external server (empty = in-process)");
  fs.String("token", &token, "", "bearer token for -url");
  fs.String("dir", &dir, "", "parent dir for data (empty = temp dir removed at exit)");
  fs.Int("tables", &tables, kDefaultTables, "bloom: number of overlapping SSTables");
  fs.Int64("seed", &seed, kDefaultSeed, "RNG seed");
  switch (fs.Parse(args)) {
    case cadicont::FlagSet::Result::kHelp:
      return ParseResult::kHelp;
    case cadicont::FlagSet::Result::kError:
      *msg = fs.Error();
      return ParseResult::kUsage;
    case cadicont::FlagSet::Result::kOk:
      break;
  }
  if (!fs.Args().empty()) {
    std::string list;
    for (const auto& a : fs.Args()) list += (list.empty() ? "" : " ") + a;
    *msg = "unexpected arguments: [" + list + "]";
    return ParseResult::kUsage;
  }
  int eff_n = quick && !fs.IsSet("n") ? kQuickN : n;
  if (sub == "purge") {
    if (!fs.IsSet("n")) eff_n = quick ? kPurgeQuickN : kPurgeDefaultN;
    if (!fs.IsSet("value-size")) value_size = kPurgeDefaultValueSize;
  }
  lsm::SyncMode mode;
  lsm::Status s = lsm::ParseSyncMode(sync_name, &mode);
  if (!s.ok()) {
    *msg = "-sync: " + s.ToString();
    return ParseResult::kUsage;
  }
  if (eff_n < 1) {
    *msg = "-n must be >= 1";
  } else if (c < 1) {
    *msg = "-c must be >= 1";
  } else if (value_size < 0) {
    *msg = "-value-size must be >= 0";
  } else if (static_cast<int64_t>(value_size) > static_cast<int64_t>(lsm::kMaxValueSize)) {
    *msg = "-value-size must be <= " + std::to_string(lsm::kMaxValueSize);
  } else if (tables < 1) {
    *msg = "-tables must be >= 1";
  }
  if (!msg->empty()) return ParseResult::kUsage;
  while (!url.empty() && url.back() == '/') url.pop_back();

  cfg->subcommand = sub;
  cfg->n = eff_n;
  cfg->c = c;
  cfg->value_size = value_size;
  cfg->sync = mode;
  cfg->sync_name = lsm::SyncModeName(mode);
  cfg->quick = quick;
  cfg->json_path = json_path;
  cfg->url = url;
  cfg->token = token;
  cfg->dir = dir;
  cfg->tables = tables;
  cfg->seed = seed;
  return ParseResult::kOk;
}

int Main(const std::vector<std::string>& args, std::ostream& out, std::ostream& err) {
  Config cfg;
  std::string msg;
  switch (ParseConfig(args, err, &cfg, &msg)) {
    case ParseResult::kHelp:
      return 0;
    case ParseResult::kUsage:
      err << "cadibench: usage error: " << msg << "\n";
      return 2;
    case ParseResult::kOk:
      break;
  }
  cfg.log = &err;

  std::string temp_root;
  if (cfg.dir.empty()) {
    const char* base = std::getenv("TMPDIR");
    std::string tmpl = std::string(base && *base ? base : "/tmp") + "/cadibench-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (mkdtemp(buf.data()) == nullptr) {
      err << "cadibench: create temp dir: " << std::strerror(errno) << "\n";
      return 1;
    }
    temp_root = buf.data();
    cfg.dir = temp_root;
  } else {
    std::error_code ec;
    std::filesystem::create_directories(cfg.dir, ec);
    if (ec) {
      err << "cadibench: -dir: " << ec.message() << "\n";
      return 1;
    }
  }
  struct Cleanup {
    std::string d;
    ~Cleanup() {
      if (!d.empty()) RemoveAll(d);
    }
  } cleanup{temp_root};

  Report rep;
  rep.timestamp = Rfc3339Now();
  rep.compiler = CompilerName();
  rep.os = OsName();
  rep.arch = ArchName();
  rep.num_cpu = static_cast<int>(std::thread::hardware_concurrency());
  rep.config = cfg;

  bool failed = false;
  auto fatal = [&](const char* section, const lsm::Status& s) {
    failed = true;
    Logf(cfg, std::string(section) + ": " + s.ToString());
  };
  auto want = [&](const char* s) { return cfg.subcommand == "all" || cfg.subcommand == s; };

  if (want("engine")) {
    Logf(cfg, "running engine (n=" + std::to_string(cfg.n) + ", c=" + std::to_string(cfg.c) + ")");
    rep.engine.emplace();
    lsm::Status s = RunEngine(cfg, &*rep.engine);
    if (!s.ok()) fatal("engine", s);
  }
  if (want("http")) {
    Logf(cfg, "running http (ops=" + std::to_string(std::max(cfg.n / 4, 1000)) + ", c=" + std::to_string(cfg.c) +
                  ")");
    rep.http.emplace();
    lsm::Status s = RunHttp(cfg, &*rep.http);
    if (!s.ok()) fatal("http", s);
  }
  if (want("bloom")) {
    Logf(cfg, "running bloom (keys=" + std::to_string(cfg.n) + ", tables=" + std::to_string(cfg.tables) +
                  ", c=" + std::to_string(cfg.c) + ")");
    rep.bloom.emplace();
    lsm::Status s = RunBloom(cfg, &*rep.bloom);
    if (!s.ok()) fatal("bloom", s);
  }
  if (cfg.subcommand == "purge") {
    Logf(cfg, "running purge (keys=" + std::to_string(cfg.n) +
                  ", value=" + std::to_string(cfg.value_size) + "B)");
    rep.purge.emplace();
    lsm::Status s = RunPurge(cfg, &*rep.purge);
    if (!s.ok()) fatal("purge", s);
  }

  RenderMarkdown(out, rep);
  if (!cfg.json_path.empty()) {
    std::ofstream f(cfg.json_path, std::ios::binary | std::ios::trunc);
    f << ReportJson(rep);
    f.close();
    if (!f) {
      Logf(cfg, "write json: " + cfg.json_path + ": write failed");
      failed = true;
    }
  }
  if (int64_t n = SectionErrors(rep); n > 0) {
    Logf(cfg, std::to_string(n) + " benchmark operation errors");
    failed = true;
  }
  return failed ? 1 : 0;
}

}  // namespace cadibench

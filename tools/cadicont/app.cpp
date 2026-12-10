#include "tools/cadicont/app.h"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>

#include "server/http_server.h"
#include "server/store.h"
#include "server/util.h"
#include "tools/common/flags.h"
#include "tools/common/http_client.h"

#ifndef CADICONT_VERSION
#define CADICONT_VERSION "dev"
#endif

namespace cadicont {

const char* const kVersion = CADICONT_VERSION;

namespace {

bool EnvInt(const Getenv& getenv, const std::string& name, int def, int* out, std::string* err) {
  std::string v = getenv(name);
  if (v.empty()) {
    *out = def;
    return true;
  }
  char* end = nullptr;
  errno = 0;
  long long n = std::strtoll(v.c_str(), &end, 10);
  if (errno != 0 || *end != '\0' || n < INT32_MIN || n > INT32_MAX) {
    *err = "invalid " + name + "=\"" + v + "\": strconv.Atoi: parsing \"" + v + "\": invalid syntax";
    return false;
  }
  *out = static_cast<int>(n);
  return true;
}

std::string EnvString(const Getenv& getenv, const std::string& name, const std::string& def) {
  std::string v = getenv(name);
  return v.empty() ? def : v;
}

}  // namespace

ParseResult ParseConfig(const std::vector<std::string>& args, const Getenv& getenv,
                        std::ostream& stderr_out, AppConfig* cfg, std::string* err) {
  err->clear();
  // Environment defaults are parsed before the flags so that a malformed variable is
  // reported even when the flag is given explicitly.
  std::string sync_def = EnvString(getenv, "CADICONT_SYNC", "always");
  std::chrono::nanoseconds interval_def = std::chrono::milliseconds(100);
  if (std::string v = getenv("CADICONT_SYNC_INTERVAL"); !v.empty()) {
    std::string perr;
    if (!ParseDuration(v, &interval_def, &perr)) {
      *err = "invalid CADICONT_SYNC_INTERVAL=\"" + v + "\": " + perr;
      return ParseResult::kError;
    }
  }
  int memtable_def, bloom_def, fanout_def, body_def;
  if (!EnvInt(getenv, "CADICONT_MEMTABLE_MB", 4, &memtable_def, err) ||
      !EnvInt(getenv, "CADICONT_BLOOM_BITS", 10, &bloom_def, err) ||
      !EnvInt(getenv, "CADICONT_FANOUT", 4, &fanout_def, err) ||
      !EnvInt(getenv, "CADICONT_MAX_BODY_MB", 16, &body_def, err)) {
    return ParseResult::kError;
  }

  AppConfig c;
  std::string sync_str;
  FlagSet fs("cadicont", &stderr_out);
  fs.String("addr", &c.addr, EnvString(getenv, "CADICONT_ADDR", ":7070"), "listen address (env CADICONT_ADDR)");
  fs.String("data", &c.data, EnvString(getenv, "CADICONT_DATA", "./data"), "data directory (env CADICONT_DATA)");
  fs.String("token", &c.token, EnvString(getenv, "CADICONT_TOKEN", ""),
            "bearer token; empty disables auth (env CADICONT_TOKEN)");
  fs.String("sync", &sync_str, sync_def, "WAL sync mode: always, interval or never (env CADICONT_SYNC)");
  fs.Duration("sync-interval", &c.sync_interval, interval_def,
              "background fsync period for -sync interval (env CADICONT_SYNC_INTERVAL)");
  fs.Int("memtable-mb", &c.memtable_mb, memtable_def, "memtable size in MiB, must be >= 1 (env CADICONT_MEMTABLE_MB)");
  fs.Int("bloom-bits", &c.bloom_bits, bloom_def, "bloom filter bits per key; 0 disables filters (env CADICONT_BLOOM_BITS)");
  fs.Int("fanout", &c.fanout, fanout_def, "compaction tier fanout, must be >= 2 (env CADICONT_FANOUT)");
  fs.Int("max-body-mb", &c.max_body_mb, body_def, "maximum request body in MiB, must be >= 1 (env CADICONT_MAX_BODY_MB)");
  fs.Bool("healthcheck", &c.healthcheck, false, "probe the local /health endpoint and exit 0 if it returns 200");
  fs.Bool("version", &c.show_version, false, "print the version and exit");

  switch (fs.Parse(args)) {
    case FlagSet::Result::kHelp:
      return ParseResult::kHelp;
    case FlagSet::Result::kError:
      *err = fs.Error();
      return ParseResult::kError;
    case FlagSet::Result::kOk:
      break;
  }
  if (!fs.Args().empty()) {
    std::string list;
    for (const auto& a : fs.Args()) list += (list.empty() ? "" : " ") + a;
    *err = "unexpected arguments: [" + list + "]";
    return ParseResult::kError;
  }
  lsm::Status s = lsm::ParseSyncMode(sync_str, &c.sync_mode);
  if (!s.ok()) {
    *err = "invalid -sync: " + s.ToString();
    return ParseResult::kError;
  }
  if (c.sync_interval.count() <= 0) {
    *err = "-sync-interval must be > 0, got " + FormatDuration(c.sync_interval);
  } else if (c.memtable_mb < 1) {
    *err = "-memtable-mb must be >= 1, got " + std::to_string(c.memtable_mb);
  } else if (c.bloom_bits < 0) {
    *err = "-bloom-bits must be >= 0, got " + std::to_string(c.bloom_bits);
  } else if (c.fanout < 2) {
    *err = "-fanout must be >= 2, got " + std::to_string(c.fanout);
  } else if (c.max_body_mb < 1) {
    *err = "-max-body-mb must be >= 1, got " + std::to_string(c.max_body_mb);
  }
  if (!err->empty()) return ParseResult::kError;
  *cfg = c;
  return ParseResult::kOk;
}

lsm::Options LsmOptions(const AppConfig& c, lsm::Logger logger) {
  lsm::Options o;
  o.memtable_size = static_cast<int64_t>(c.memtable_mb) << 20;
  o.sync_mode = c.sync_mode;
  o.sync_interval = c.sync_interval;
  o.bloom_bits_per_key = c.bloom_bits == 0 ? -1 : c.bloom_bits;  // lsm treats 0 as "default"
  o.tier_fanout = c.fanout;
  o.logger = std::move(logger);
  return o;
}

Config ServerConfig(const AppConfig& c, std::function<void(const std::string&)> logger) {
  Config sc;
  sc.token = c.token;
  sc.max_body_bytes = static_cast<int64_t>(c.max_body_mb) << 20;
  sc.version = kVersion;
  sc.logger = std::move(logger);
  return sc;
}

bool HealthUrl(const std::string& addr, std::string* url) {
  std::string host, port;
  if (!addr.empty() && addr[0] == '[') {
    size_t close = addr.find(']');
    if (close == std::string::npos || close + 1 >= addr.size() || addr[close + 1] != ':') return false;
    host = addr.substr(1, close - 1);
    port = addr.substr(close + 2);
  } else {
    size_t colon = addr.rfind(':');
    if (colon == std::string::npos) return false;
    host = addr.substr(0, colon);
    if (host.find(':') != std::string::npos) return false;  // IPv6 needs brackets
    port = addr.substr(colon + 1);
  }
  if (port.empty()) return false;
  if (host.empty() || host == "0.0.0.0" || host == "::") host = "127.0.0.1";
  bool v6 = host.find(':') != std::string::npos;
  *url = "http://" + (v6 ? "[" + host + "]" : host) + ":" + port + "/health";
  return true;
}

int RunHealthcheck(const std::string& addr, std::chrono::milliseconds timeout) {
  std::string url, host, port, path;
  if (!HealthUrl(addr, &url) || !ParseHttpUrl(url, &host, &port, &path)) return 1;
  HttpClient client(host, port, timeout);
  HttpResult res;
  if (!client.Do("GET", path, nullptr, {}, &res).ok()) return 1;
  return res.status == 200 ? 0 : 1;
}

std::function<void(const std::string&)> MakeLogger(std::ostream& os) {
  auto mu = std::make_shared<std::mutex>();
  return [mu, &os](const std::string& msg) {
    char buf[32];
    std::time_t t = std::time(nullptr);
    std::tm tm;
    localtime_r(&t, &tm);
    std::strftime(buf, sizeof buf, "%Y/%m/%d %H:%M:%S ", &tm);
    std::lock_guard l(*mu);
    os << buf << msg << "\n";
    os.flush();
  };
}

int Run(const AppConfig& cfg, std::function<void(const std::string&)> log, const std::function<bool()>& stop,
        const std::function<void(const std::string&)>& ready) {
  std::unique_ptr<lsm::DB> db;
  lsm::Status s = lsm::DB::Open(cfg.data, LsmOptions(cfg, log), &db);
  if (!s.ok()) {
    log("open " + cfg.data + ": " + s.ToString());
    return 1;
  }
  DBStore store(db.get());
  Handler handler(&store, ServerConfig(cfg, log));
  HttpServerOptions hopts;
  hopts.error_log = log;
  HttpServer srv(&handler, hopts);
  s = srv.Listen(cfg.addr);
  if (!s.ok()) {
    log("listen: " + s.ToString());
    (void)db->Close();
    return 1;
  }
  log(std::string("cadicont ") + kVersion + " listening on " + srv.Addr() + " data=" + cfg.data +
      " sync=" + lsm::SyncModeName(cfg.sync_mode));
  if (ready) ready(srv.Addr());

  std::thread serve([&] { (void)srv.Serve(); });
  while (!stop()) std::this_thread::sleep_for(std::chrono::milliseconds(50));

  log("shutting down");
  if (!srv.Shutdown(std::chrono::seconds(15))) log("shutdown: context deadline exceeded");
  serve.join();
  s = db->Close();
  if (!s.ok()) log("close db: " + s.ToString());
  return 0;
}

int RealMain(const std::vector<std::string>& args, const Getenv& getenv, std::ostream& out, std::ostream& err,
             const std::function<bool()>& stop) {
  AppConfig cfg;
  std::string msg;
  switch (ParseConfig(args, getenv, err, &cfg, &msg)) {
    case ParseResult::kHelp:
      return 0;
    case ParseResult::kError:
      err << "cadicont: " << msg << "\n";
      return 2;
    case ParseResult::kOk:
      break;
  }
  if (cfg.show_version) {
    out << "cadicont " << kVersion << "\n";
    return 0;
  }
  if (cfg.healthcheck) return RunHealthcheck(cfg.addr, std::chrono::seconds(3));
  return Run(cfg, MakeLogger(err), stop, nullptr);
}

}  // namespace cadicont

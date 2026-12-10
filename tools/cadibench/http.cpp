// The http workload: PUT then GET through the HTTP API. Without -url it serves a
// fresh in-process database on 127.0.0.1; with -url it targets that server using a
// unique "bench/<nanos>/" key prefix. Each worker keeps one keep-alive connection.

#include <thread>

#include "server/handler.h"
#include "server/http_server.h"
#include "server/store.h"
#include "tools/cadibench/bench.h"
#include "tools/common/http_client.h"

namespace cadibench {

lsm::Status RunHttp(const Config& cfg, HttpSection* out) {
  const int ops = std::max(cfg.n / 4, 1000);

  std::string dir, host, port, prefix, token;
  std::unique_ptr<lsm::DB> db;
  std::unique_ptr<cadicont::DBStore> store;
  std::unique_ptr<cadicont::Handler> handler;
  std::unique_ptr<cadicont::HttpServer> srv;
  std::thread serve;
  struct Cleanup {
    std::string d;
    ~Cleanup() {
      if (!d.empty()) RemoveAll(d);
    }
  } cleanup;

  if (cfg.url.empty()) {
    if (!NewDataDir(cfg, "http", &dir)) return lsm::Status::IOError("create data dir in " + cfg.dir);
    cleanup.d = dir;
    lsm::Options opts;
    opts.sync_mode = cfg.sync;
    lsm::Status s = lsm::DB::Open(dir, opts, &db);
    if (!s.ok()) return s.WithContext("open");
    store = std::make_unique<cadicont::DBStore>(db.get());
    handler = std::make_unique<cadicont::Handler>(store.get(), cadicont::Config{});
    srv = std::make_unique<cadicont::HttpServer>(handler.get());
    s = srv->Listen("127.0.0.1:0");
    if (!s.ok()) {
      (void)db->Close();
      return s.WithContext("listen");
    }
    serve = std::thread([&] { (void)srv->Serve(); });
    host = "127.0.0.1";
    port = std::to_string(srv->Port());
    out->target = kInProcessLabel;
  } else {
    std::string path;
    if (!cadicont::ParseHttpUrl(cfg.url, &host, &port, &path)) {
      return lsm::Status::InvalidArgument("-url: want http://host:port, got " + cfg.url);
    }
    out->target = cfg.url;
    prefix = "bench/" + std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::system_clock::now().time_since_epoch())
                                           .count()) +
             "/";
    token = cfg.token;
  }

  std::vector<std::string> keys = MakeKeys(prefix, ops);
  std::vector<std::string> targets(ops);
  for (int j = 0; j < ops; j++) targets[j] = KvTarget(keys[j]);
  ValuePool vals(cfg.seed, cfg.value_size);
  std::vector<int> perm = Perm(cfg.seed, ops);

  std::vector<std::unique_ptr<cadicont::HttpClient>> clients;
  for (int w = 0; w < cfg.c; w++) {
    clients.push_back(std::make_unique<cadicont::HttpClient>(host, port, std::chrono::seconds(30)));
  }
  std::map<std::string, std::string> put_headers = {{"Content-Type", "application/octet-stream"}};
  std::map<std::string, std::string> get_headers;
  if (!token.empty()) {
    put_headers["Authorization"] = "Bearer " + token;
    get_headers["Authorization"] = "Bearer " + token;
  }

  lsm::Status first;
  out->write = RunPhase(ops, cfg.c, [&](int w, int64_t i) {
    int k = perm[i];
    cadicont::HttpResult res;
    lsm::Status s = clients[w]->Do("PUT", targets[k], &vals.Get(k), put_headers, &res);
    if (!s.ok()) return s;
    if (res.status != 204) {
      return lsm::Status::IOError("PUT " + keys[k] + ": status " + std::to_string(res.status));
    }
    return lsm::Status::OK();
  }, &first);
  if (!first.ok()) {
    Logf(cfg, "http write: " + std::to_string(out->write.errors) + " errors, first: " + first.ToString());
  }

  std::vector<std::mt19937_64> rngs;
  for (int w = 0; w < cfg.c; w++) rngs.push_back(NewRng(cfg.seed, 3, w));
  out->read = RunPhase(ops, cfg.c, [&](int w, int64_t) {
    int k = Intn(rngs[w], ops);
    cadicont::HttpResult res;
    lsm::Status s = clients[w]->Do("GET", targets[k], nullptr, get_headers, &res);
    if (!s.ok()) return s;
    if (res.status != 200) {
      return lsm::Status::IOError("GET " + keys[k] + ": status " + std::to_string(res.status));
    }
    if (res.body != vals.Get(k)) return lsm::Status::Corrupt("GET " + keys[k] + ": value mismatch");
    return lsm::Status::OK();
  }, &first);
  if (!first.ok()) {
    Logf(cfg, "http read: " + std::to_string(out->read.errors) + " errors, first: " + first.ToString());
  }

  // Teardown: client connections, then the server, then the database.
  clients.clear();
  if (srv) {
    if (!srv->Shutdown(std::chrono::seconds(5))) Logf(cfg, "http server shutdown: timed out");
    serve.join();
  }
  if (db) {
    lsm::Status s = db->Close();
    if (!s.ok()) return s.WithContext("close");
  }
  return lsm::Status::OK();
}

}  // namespace cadibench

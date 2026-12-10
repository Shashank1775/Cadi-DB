// Markdown and JSON rendering of the benchmark report.

#include <cstdarg>
#include <cstdio>

#include "server/json.h"
#include "tools/cadibench/bench.h"

namespace cadibench {

namespace {

constexpr char kUs[] = "\xc2\xb5s";  // micro sign + "s" in UTF-8

std::string Fmt(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
std::string Fmt(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  return buf;
}

std::string PhaseHeader() {
  return std::string("| phase | ops | seconds | ops/s | p50 ") + kUs + " | p95 " + kUs + " | p99 " + kUs +
         " | max " + kUs + " | errors |\n|---|---|---|---|---|---|---|---|---|\n";
}

std::string BloomHeader() {
  return std::string("| lookup | bloom | ops/s | p50 ") + kUs + " | p99 " + kUs +
         " | block reads/lookup | bloom checks | bloom negatives | false positives | errors |\n"
         "|---|---|---|---|---|---|---|---|---|---|\n";
}

std::string PhaseRow(const char* name, const Phase& p) {
  return Fmt("| %s | %lld | %.3f | %.0f | %.1f | %.1f | %.1f | %.1f | %lld |", name, static_cast<long long>(p.ops),
             p.seconds, p.ops_per_sec, p.p50_us, p.p95_us, p.p99_us, p.max_us, static_cast<long long>(p.errors));
}

std::string BloomRow(const char* kind, const char* mode, const BloomRun& r) {
  return Fmt("| %s | %s | %.0f | %.1f | %.1f | %.3f | %llu | %llu | %llu | %lld |", kind, mode, r.phase.ops_per_sec,
             r.phase.p50_us, r.phase.p99_us, r.block_reads_per_lookup,
             static_cast<unsigned long long>(r.bloom_checks), static_cast<unsigned long long>(r.bloom_negatives),
             static_cast<unsigned long long>(r.false_positives), static_cast<long long>(r.phase.errors));
}

void WritePhase(cadicont::JsonWriter& w, const Phase& p) {
  w.Key("ops").Int(p.ops);
  w.Key("seconds").Double(p.seconds);
  w.Key("ops_per_sec").Double(p.ops_per_sec);
  w.Key("p50_us").Double(p.p50_us);
  w.Key("p95_us").Double(p.p95_us);
  w.Key("p99_us").Double(p.p99_us);
  w.Key("max_us").Double(p.max_us);
  w.Key("errors").Int(p.errors);
}

void WriteBloomRun(cadicont::JsonWriter& w, const BloomRun& r) {
  w.BeginObject();
  WritePhase(w, r.phase);
  w.Key("block_reads_per_lookup").Double(r.block_reads_per_lookup);
  w.Key("bloom_checks").Uint(r.bloom_checks);
  w.Key("bloom_negatives").Uint(r.bloom_negatives);
  w.Key("false_positives").Uint(r.false_positives);
  w.EndObject();
}

void WritePair(cadicont::JsonWriter& w, const BloomPair& p) {
  w.BeginObject();
  w.Key("off");
  WriteBloomRun(w, p.off);
  w.Key("on");
  WriteBloomRun(w, p.on);
  w.Key("speedup").Double(p.speedup);
  w.EndObject();
}

}  // namespace

void RenderMarkdown(std::ostream& w, const Report& rep) {
  const Config& c = rep.config;
  w << "# cadibench " << c.subcommand << " (n=" << c.n << ", c=" << c.c << ", value=" << c.value_size
    << "B, sync=" << c.sync_name << ", quick=" << (c.quick ? "true" : "false") << ", compiler=" << rep.compiler
    << ", " << rep.os << "/" << rep.arch << ", cpus=" << rep.num_cpu << ")\n\n";
  if (rep.engine) {
    w << "## engine\n" << PhaseHeader();
    w << PhaseRow("write", rep.engine->write) << "\n" << PhaseRow("read", rep.engine->read) << "\n\n";
  }
  if (rep.http) {
    w << "## http (" << rep.http->target << ")\n" << PhaseHeader();
    w << PhaseRow("write", rep.http->write) << "\n" << PhaseRow("read", rep.http->read) << "\n\n";
  }
  if (rep.bloom) {
    const BloomSection& b = *rep.bloom;
    w << "## bloom (keys=" << b.keys << ", tables=" << b.tables << ", lookups=" << b.lookups << ")\n";
    w << BloomHeader();
    w << BloomRow("negative", "off", b.negative.off) << "\n";
    w << BloomRow("negative", "on", b.negative.on) << "\n";
    w << BloomRow("positive", "off", b.positive.off) << "\n";
    w << BloomRow("positive", "on", b.positive.on) << "\n\n";
    w << "| lookup | speedup (on vs off) |\n|---|---|\n";
    w << Fmt("| negative | %.2fx |\n", b.negative.speedup);
    w << Fmt("| positive | %.2fx |\n", b.positive.speedup);
    w << "\n";
  }
  w.flush();
}

std::string ReportJson(const Report& rep) {
  cadicont::JsonWriter w(true);
  w.BeginObject();
  w.Key("version").Int(rep.version);
  w.Key("timestamp").String(rep.timestamp);
  w.Key("compiler").String(rep.compiler);
  w.Key("os").String(rep.os);
  w.Key("arch").String(rep.arch);
  w.Key("num_cpu").Int(rep.num_cpu);
  const Config& c = rep.config;
  w.Key("config").BeginObject();
  w.Key("subcommand").String(c.subcommand);
  w.Key("n").Int(c.n);
  w.Key("c").Int(c.c);
  w.Key("value_size").Int(c.value_size);
  w.Key("sync").String(c.sync_name);
  w.Key("quick").Bool(c.quick);
  w.Key("seed").Int(c.seed);
  w.Key("tables").Int(c.tables);
  w.EndObject();
  if (rep.engine) {
    w.Key("engine").BeginObject();
    w.Key("write").BeginObject();
    WritePhase(w, rep.engine->write);
    w.EndObject();
    w.Key("read").BeginObject();
    WritePhase(w, rep.engine->read);
    w.EndObject();
    w.EndObject();
  }
  if (rep.http) {
    w.Key("http").BeginObject();
    w.Key("target").String(rep.http->target);
    w.Key("write").BeginObject();
    WritePhase(w, rep.http->write);
    w.EndObject();
    w.Key("read").BeginObject();
    WritePhase(w, rep.http->read);
    w.EndObject();
    w.EndObject();
  }
  if (rep.bloom) {
    const BloomSection& b = *rep.bloom;
    w.Key("bloom").BeginObject();
    w.Key("keys").Int(b.keys);
    w.Key("tables").Int(b.tables);
    w.Key("lookups").Int(b.lookups);
    w.Key("negative");
    WritePair(w, b.negative);
    w.Key("positive");
    WritePair(w, b.positive);
    w.EndObject();
  }
  w.EndObject();
  return w.Take() + "\n";
}

}  // namespace cadibench

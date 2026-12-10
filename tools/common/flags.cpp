#include "tools/common/flags.h"

#include <cerrno>
#include <cstdlib>
#include <limits>

#include "server/util.h"

namespace cadicont {

namespace {

bool ParseInt64(const std::string& s, int64_t* out) {
  if (s.empty()) return false;
  errno = 0;
  char* end = nullptr;
  long long v = std::strtoll(s.c_str(), &end, 0);
  if (errno != 0 || end == s.c_str() || *end != '\0' || std::isspace(static_cast<unsigned char>(s[0]))) {
    return false;
  }
  *out = v;
  return true;
}

bool ParseBool(const std::string& s, bool* out) {
  if (s == "1" || s == "t" || s == "T" || s == "true" || s == "TRUE" || s == "True") {
    *out = true;
    return true;
  }
  if (s == "0" || s == "f" || s == "F" || s == "false" || s == "FALSE" || s == "False") {
    *out = false;
    return true;
  }
  return false;
}

std::string Quote(const std::string& s) { return "\"" + s + "\""; }

}  // namespace

void FlagSet::String(const std::string& name, std::string* p, const std::string& def,
                     const std::string& usage) {
  *p = def;
  flags_[name] = Flag{usage, def.empty() ? "" : Quote(def), "string", false, [p](const std::string& v) {
                        *p = v;
                        return true;
                      }};
}

void FlagSet::Int(const std::string& name, int* p, int def, const std::string& usage) {
  *p = def;
  flags_[name] = Flag{usage, def == 0 ? "" : std::to_string(def), "int", false, [p](const std::string& v) {
                        int64_t x;
                        if (!ParseInt64(v, &x) || x < std::numeric_limits<int>::min() ||
                            x > std::numeric_limits<int>::max()) {
                          return false;
                        }
                        *p = static_cast<int>(x);
                        return true;
                      }};
}

void FlagSet::Int64(const std::string& name, int64_t* p, int64_t def, const std::string& usage) {
  *p = def;
  flags_[name] = Flag{usage, def == 0 ? "" : std::to_string(def), "int", false,
                      [p](const std::string& v) { return ParseInt64(v, p); }};
}

void FlagSet::Bool(const std::string& name, bool* p, bool def, const std::string& usage) {
  *p = def;
  flags_[name] = Flag{usage, def ? "true" : "", "", true, [p](const std::string& v) { return ParseBool(v, p); }};
}

void FlagSet::Duration(const std::string& name, std::chrono::nanoseconds* p, std::chrono::nanoseconds def,
                       const std::string& usage) {
  *p = def;
  flags_[name] = Flag{usage, def.count() == 0 ? "" : FormatDuration(def), "duration", false,
                      [p](const std::string& v) {
                        std::string err;
                        return ParseDuration(v, p, &err);
                      }};
}

void FlagSet::PrintDefaults() const {
  for (const auto& [name, f] : flags_) {
    std::string line = "  -" + name;
    if (!f.type_name.empty()) line += " " + f.type_name;
    *err_ << line << "\n    \t" << f.usage;
    if (!f.def_text.empty()) *err_ << " (default " << f.def_text << ")";
    *err_ << "\n";
  }
}

FlagSet::Result FlagSet::Fail(const std::string& msg) {
  error_ = msg;
  *err_ << msg << "\n";
  if (usage_) {
    usage_();
  } else {
    *err_ << "Usage of " << name_ << ":\n";
    PrintDefaults();
  }
  return Result::kError;
}

FlagSet::Result FlagSet::Parse(const std::vector<std::string>& args) {
  rest_.clear();
  size_t i = 0;
  for (; i < args.size(); i++) {
    const std::string& a = args[i];
    if (a.size() < 2 || a[0] != '-') break;
    size_t dashes = a[1] == '-' ? 2 : 1;
    if (dashes == 2 && a.size() == 2) {
      i++;
      break;  // "--"
    }
    std::string name = a.substr(dashes);
    if (name.empty() || name[0] == '-' || name[0] == '=') return Fail("bad flag syntax: " + a);
    std::string value;
    bool has_value = false;
    size_t eq = name.find('=');
    if (eq != std::string::npos) {
      value = name.substr(eq + 1);
      name = name.substr(0, eq);
      has_value = true;
    }
    auto it = flags_.find(name);
    if (it == flags_.end()) {
      if (name == "h" || name == "help") {
        if (usage_) {
          usage_();
        } else {
          *err_ << "Usage of " << name_ << ":\n";
          PrintDefaults();
        }
        return Result::kHelp;
      }
      return Fail("flag provided but not defined: -" + name);
    }
    Flag& f = it->second;
    if (f.is_bool) {
      if (!has_value) value = "true";
      if (!f.set(value)) return Fail("invalid boolean value \"" + value + "\" for -" + name + ": parse error");
    } else {
      if (!has_value) {
        if (i + 1 >= args.size()) return Fail("flag needs an argument: -" + name);
        value = args[++i];
      }
      if (!f.set(value)) return Fail("invalid value \"" + value + "\" for flag -" + name + ": parse error");
    }
    set_[name] = true;
  }
  rest_.assign(args.begin() + static_cast<long>(i), args.end());
  return Result::kOk;
}

}  // namespace cadicont

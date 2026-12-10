// FlagSet parses command-line flags in the usual single-dash style:
// -name value, -name=value, --name, boolean flags as -name or -name=false, "--"
// ends the flags, and parsing stops at the first non-flag argument.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <ostream>
#include <string>
#include <vector>

namespace cadicont {

class FlagSet {
 public:
  enum class Result { kOk, kHelp, kError };

  FlagSet(std::string name, std::ostream* err) : name_(std::move(name)), err_(err) {}

  void String(const std::string& name, std::string* p, const std::string& def, const std::string& usage);
  void Int(const std::string& name, int* p, int def, const std::string& usage);
  void Int64(const std::string& name, int64_t* p, int64_t def, const std::string& usage);
  void Bool(const std::string& name, bool* p, bool def, const std::string& usage);
  void Duration(const std::string& name, std::chrono::nanoseconds* p, std::chrono::nanoseconds def,
                const std::string& usage);

  // Usage replaces the default usage printer (called for -h and on errors).
  void SetUsage(std::function<void()> f) { usage_ = std::move(f); }

  // Parse parses args. kHelp means -h/-help was given (usage already printed);
  // kError means a bad flag (message and usage already printed).
  Result Parse(const std::vector<std::string>& args);

  // Args returns the arguments left after the flags.
  const std::vector<std::string>& Args() const { return rest_; }
  // IsSet reports whether the flag was given on the command line.
  bool IsSet(const std::string& name) const { return set_.count(name) > 0; }
  // Error returns the message of the last kError.
  const std::string& Error() const { return error_; }

  // PrintDefaults writes every flag with its usage and default, sorted by name.
  void PrintDefaults() const;

 private:
  struct Flag {
    std::string usage, def_text, type_name;
    bool is_bool = false;
    std::function<bool(const std::string&)> set;  // false on a parse error
  };
  Result Fail(const std::string& msg);

  std::string name_;
  std::ostream* err_;
  std::map<std::string, Flag> flags_;
  std::map<std::string, bool> set_;
  std::vector<std::string> rest_;
  std::function<void()> usage_;
  std::string error_;
};

}  // namespace cadicont

#include "lsm/memtable.h"

#include <chrono>
#include <cstring>
#include <mutex>
#include <new>

#include "lsm/coding.h"

namespace lsm {

char* Arena::Allocate(size_t bytes) {
  bytes = (bytes + 7) & ~size_t{7};
  if (bytes > remaining_) {
    if (bytes > kBlockSize / 4) {
      // Big items get their own block so the current block's tail is not wasted.
      blocks_.emplace_back(new char[bytes]);
      usage_.fetch_add(bytes, std::memory_order_relaxed);
      return blocks_.back().get();
    }
    blocks_.emplace_back(new char[kBlockSize]);
    usage_.fetch_add(kBlockSize, std::memory_order_relaxed);
    ptr_ = blocks_.back().get();
    remaining_ = kBlockSize;
  }
  char* p = ptr_;
  ptr_ += bytes;
  remaining_ -= bytes;
  return p;
}

struct MemTable::Value {
  uint64_t len;
  uint8_t kind;
  const char* data() const { return reinterpret_cast<const char*>(this + 1); }
  std::string_view view() const { return std::string_view(data(), len); }
};

struct MemTable::Node {
  const char* key_data;
  size_t key_len;
  std::atomic<const Value*> value;
  int height;
  std::atomic<Node*> next[1];  // really `height` entries

  std::string_view key() const { return std::string_view(key_data, key_len); }
  Node* Next(int level) const { return next[level].load(std::memory_order_acquire); }
  void SetNext(int level, Node* n) { next[level].store(n, std::memory_order_release); }
};

MemTable::MemTable() {
  rnd_ = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) |
         1;
  head_ = NewNode({}, kSkiplistMaxHeight, nullptr);
}

MemTable::Node* MemTable::NewNode(std::string_view key, int height, const Value* v) {
  size_t sz = sizeof(Node) + sizeof(std::atomic<Node*>) * (height - 1);
  char* mem = arena_.Allocate(sz);
  char* kd = nullptr;
  if (!key.empty()) {
    kd = arena_.Allocate(key.size());
    std::memcpy(kd, key.data(), key.size());
  }
  Node* n = new (mem) Node;
  n->key_data = kd;
  n->key_len = key.size();
  n->value.store(v, std::memory_order_relaxed);
  n->height = height;
  for (int i = 0; i < height; i++) {
    new (&n->next[i]) std::atomic<Node*>(nullptr);
  }
  return n;
}

const MemTable::Value* MemTable::NewValue(uint8_t kind, std::string_view value) {
  char* mem = arena_.Allocate(sizeof(Value) + value.size());
  Value* v = new (mem) Value;
  v->len = value.size();
  v->kind = kind;
  if (!value.empty()) std::memcpy(mem + sizeof(Value), value.data(), value.size());
  return v;
}

int MemTable::RandomHeight() {
  int h = 1;
  for (;;) {
    rnd_ ^= rnd_ << 13;
    rnd_ ^= rnd_ >> 7;
    rnd_ ^= rnd_ << 17;
    if (h >= kSkiplistMaxHeight || (rnd_ & 3) != 0) break;
    h++;
  }
  return h;
}

MemTable::Node* MemTable::FindGE(std::string_view key, Node** prev) const {
  Node* x = head_;
  int level = max_height_.load(std::memory_order_relaxed) - 1;
  for (;;) {
    Node* nx = x->Next(level);
    if (nx != nullptr && nx->key().compare(key) < 0) {
      x = nx;
      continue;
    }
    if (prev != nullptr) prev[level] = x;
    if (level == 0) return nx;
    level--;
  }
}

Status MemTable::Apply(std::string_view payload) {
  if (!ValidBatchPayload(payload)) return Status::Corrupt("invalid batch payload");
  std::unique_lock lock(apply_mu_);
  const char* p = payload.data();
  const char* end = p + payload.size();
  Node* prev[kSkiplistMaxHeight];
  DecodedEntry e;
  while (p < end) {
    DecodeEntry(&p, end, &e);  // validated above
    Node* x = FindGE(e.key, prev);
    uint8_t kind = e.kind;
    if (kind == kKindPurge) {
      purge_keys_.emplace(e.key);
      kind = kKindDelete;
    }
    const Value* v = NewValue(kind, e.value);
    if (x != nullptr && x->key() == e.key) {
      const Value* old = x->value.load(std::memory_order_relaxed);
      size_.fetch_add(static_cast<int64_t>(e.value.size()) - static_cast<int64_t>(old->len),
                      std::memory_order_relaxed);
      x->value.store(v, std::memory_order_release);
      continue;
    }
    int h = RandomHeight();
    int cur = max_height_.load(std::memory_order_relaxed);
    if (h > cur) {
      for (int i = cur; i < h; i++) prev[i] = head_;
      max_height_.store(h, std::memory_order_relaxed);
    }
    Node* n = NewNode(e.key, h, v);
    for (int i = 0; i < h; i++) {
      n->next[i].store(prev[i]->next[i].load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
      prev[i]->SetNext(i, n);
    }
    size_.fetch_add(static_cast<int64_t>(e.key.size() + e.value.size() + 32),
                    std::memory_order_relaxed);
    count_.fetch_add(1, std::memory_order_relaxed);
  }
  return Status::OK();
}

bool MemTable::Get(std::string_view key, std::string* value, uint8_t* kind) const {
  Node* x = FindGE(key, nullptr);
  if (x == nullptr || x->key() != key) return false;
  const Value* v = x->value.load(std::memory_order_acquire);
  *kind = v->kind;
  if (value != nullptr && v->kind == kKindPut) value->assign(v->data(), v->len);
  return true;
}

void MemTable::Collect(std::string_view start, std::string_view end, size_t max,
                       std::vector<MemEntry>* out, bool* truncated, std::string* next) const {
  out->clear();
  *truncated = false;
  std::shared_lock lock(apply_mu_);
  Node* x = start.empty() ? head_->Next(0) : FindGE(start, nullptr);
  for (; x != nullptr; x = x->Next(0)) {
    if (!end.empty() && x->key().compare(end) >= 0) break;
    if (out->size() == max) {
      *truncated = true;
      next->assign(x->key());
      return;
    }
    const Value* v = x->value.load(std::memory_order_acquire);
    out->push_back(MemEntry{x->key(), v->view(), v->kind});
  }
}

namespace {

class MemIterator final : public InternalIterator {
 public:
  explicit MemIterator(const MemTable::Node* n) { Load(n); }

  bool Valid() const override { return node_ != nullptr; }
  std::string_view key() const override { return key_; }
  std::string_view value() const override { return value_; }
  uint8_t kind() const override { return kind_; }
  void Next() override {
    if (node_ != nullptr) Load(NextOf(node_));
  }
  Status status() const override { return Status::OK(); }
  Status Close() override {
    Load(nullptr);
    return Status::OK();
  }

  static const MemTable::Node* NextOf(const MemTable::Node* n);

 private:
  void Load(const MemTable::Node* n);

  const MemTable::Node* node_ = nullptr;
  std::string_view key_;
  std::string_view value_;
  uint8_t kind_ = 0;
};

}  // namespace

// These live outside the anonymous namespace's class body because Node is only
// complete in this file.
const MemTable::Node* MemIterator::NextOf(const MemTable::Node* n) { return n->Next(0); }

void MemIterator::Load(const MemTable::Node* n) {
  node_ = n;
  if (n == nullptr) {
    key_ = {};
    value_ = {};
    kind_ = 0;
    return;
  }
  const MemTable::Value* v = n->value.load(std::memory_order_acquire);
  key_ = n->key();
  value_ = v->view();
  kind_ = v->kind;
}

std::unique_ptr<InternalIterator> MemTable::NewIterator(std::string_view start) const {
  const Node* x = start.empty() ? head_->Next(0) : FindGE(start, nullptr);
  return std::make_unique<MemIterator>(x);
}

}  // namespace lsm

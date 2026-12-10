#include "lsm/iterator.h"

#include <utility>

namespace lsm {

namespace {

class SliceIterator final : public InternalIterator {
 public:
  explicit SliceIterator(std::vector<MemEntry> entries) : entries_(std::move(entries)) {}

  bool Valid() const override { return !closed_ && pos_ < entries_.size(); }
  std::string_view key() const override { return Valid() ? entries_[pos_].key : std::string_view(); }
  std::string_view value() const override {
    return Valid() ? entries_[pos_].value : std::string_view();
  }
  uint8_t kind() const override { return Valid() ? entries_[pos_].kind : 0; }
  void Next() override {
    if (Valid()) pos_++;
  }
  Status status() const override { return Status::OK(); }
  Status Close() override {
    closed_ = true;
    return Status::OK();
  }

 private:
  std::vector<MemEntry> entries_;
  size_t pos_ = 0;
  bool closed_ = false;
};

class MergeIterator final : public InternalIterator {
 public:
  explicit MergeIterator(std::vector<std::unique_ptr<InternalIterator>> children)
      : children_(std::move(children)) {
    for (size_t i = 0; i < children_.size(); i++) {
      if (children_[i]->Valid()) {
        heap_.push_back(i);
      } else if (Status s = children_[i]->status(); !s.ok() && err_.ok()) {
        err_ = s;
      }
    }
    for (int i = static_cast<int>(heap_.size()) / 2 - 1; i >= 0; i--) Down(i);
  }

  ~MergeIterator() override { (void)Close(); }

  bool Valid() const override { return err_.ok() && !heap_.empty(); }
  std::string_view key() const override {
    return Valid() ? children_[heap_[0]]->key() : std::string_view();
  }
  std::string_view value() const override {
    return Valid() ? children_[heap_[0]]->value() : std::string_view();
  }
  uint8_t kind() const override { return Valid() ? children_[heap_[0]]->kind() : 0; }

  // Next advances past the current key in every child that holds it.
  void Next() override {
    if (!Valid()) return;
    // Copy: advancing the owning child may invalidate its key memory.
    cur_.assign(children_[heap_[0]]->key());
    while (!heap_.empty() && children_[heap_[0]]->key() == cur_) {
      InternalIterator* c = children_[heap_[0]].get();
      c->Next();
      if (c->Valid()) {
        Down(0);
        continue;
      }
      if (Status s = c->status(); !s.ok() && err_.ok()) err_ = s;
      Pop();
    }
  }

  Status status() const override { return err_; }

  Status Close() override {
    if (closed_) return close_res_;
    closed_ = true;
    Status first = err_;
    for (auto& c : children_) {
      Status s = c->Close();
      if (!s.ok() && first.ok()) first = s;
    }
    heap_.clear();
    close_res_ = first;
    return first;
  }

 private:
  bool Less(size_t i, size_t j) const {
    size_t a = heap_[i], b = heap_[j];
    int c = children_[a]->key().compare(children_[b]->key());
    return c < 0 || (c == 0 && a < b);
  }

  void Down(size_t i) {
    size_t n = heap_.size();
    for (;;) {
      size_t l = 2 * i + 1;
      if (l >= n) return;
      size_t m = l;
      if (size_t r = l + 1; r < n && Less(r, l)) m = r;
      if (!Less(m, i)) return;
      std::swap(heap_[i], heap_[m]);
      i = m;
    }
  }

  void Pop() {
    size_t n = heap_.size() - 1;
    heap_[0] = heap_[n];
    heap_.pop_back();
    if (n > 0) Down(0);
  }

  std::vector<std::unique_ptr<InternalIterator>> children_;
  std::vector<size_t> heap_;  // indexes of valid children, min-heap by (key, index)
  Status err_;                // first child error seen
  std::string cur_;
  bool closed_ = false;
  Status close_res_;
};

}  // namespace

std::unique_ptr<InternalIterator> NewSliceIterator(std::vector<MemEntry> entries) {
  return std::make_unique<SliceIterator>(std::move(entries));
}

std::unique_ptr<InternalIterator> NewMergeIterator(
    std::vector<std::unique_ptr<InternalIterator>> children) {
  return std::make_unique<MergeIterator>(std::move(children));
}

}  // namespace lsm

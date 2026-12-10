#include <boost/test/unit_test.hpp>

#include "lsm/coding.h"
#include "lsm/iterator.h"

using namespace lsm;

namespace {

MemEntry E(std::string_view key, uint8_t kind, std::string_view value) {
  if (kind == kKindDelete) value = {};
  return MemEntry{key, value, kind};
}

// CountIter wraps an iterator, counts Close calls and reports err once exhausted.
class CountIter final : public InternalIterator {
 public:
  CountIter(std::unique_ptr<InternalIterator> inner, Status err, int* closes)
      : inner_(std::move(inner)), err_(std::move(err)), closes_(closes) {}
  bool Valid() const override { return inner_->Valid(); }
  std::string_view key() const override { return inner_->key(); }
  std::string_view value() const override { return inner_->value(); }
  uint8_t kind() const override { return inner_->kind(); }
  void Next() override { inner_->Next(); }
  Status status() const override {
    if (inner_->Valid()) return Status::OK();
    return err_.ok() ? inner_->status() : err_;
  }
  Status Close() override {
    if (closes_) ++*closes_;
    return inner_->Close();
  }

 private:
  std::unique_ptr<InternalIterator> inner_;
  Status err_;
  int* closes_;
};

struct Drained {
  std::vector<std::string> keys, values;
  std::vector<uint8_t> kinds;
};

Drained Drain(InternalIterator* it) {
  Drained d;
  for (; it->Valid(); it->Next()) {
    d.keys.emplace_back(it->key());
    d.values.emplace_back(it->value());
    d.kinds.push_back(it->kind());
  }
  return d;
}

std::vector<std::unique_ptr<InternalIterator>> Children(
    std::vector<std::unique_ptr<InternalIterator>>&& v) {
  return std::move(v);
}

}  // namespace

BOOST_AUTO_TEST_SUITE(iterator)

BOOST_AUTO_TEST_CASE(slice_basics) {
  auto it = NewSliceIterator({E("a", kKindPut, "1"), E("b", kKindDelete, ""), E("c", kKindPut, "3")});
  Drained d = Drain(it.get());
  BOOST_TEST((d.keys == std::vector<std::string>{"a", "b", "c"}));
  BOOST_TEST(d.values[0] == "1");
  BOOST_TEST(d.values[2] == "3");
  BOOST_TEST(d.kinds[1] == kKindDelete);
  BOOST_TEST(it->status().ok());
  BOOST_TEST(it->Close().ok());
  BOOST_TEST(it->Close().ok());
  BOOST_TEST(!it->Valid());
}

BOOST_AUTO_TEST_CASE(slice_empty) {
  auto it = NewSliceIterator({});
  BOOST_TEST(!it->Valid());
  BOOST_TEST(it->key().empty());
  BOOST_TEST(it->Close().ok());
}

BOOST_AUTO_TEST_CASE(merge_precedence_and_order) {
  std::vector<std::unique_ptr<InternalIterator>> c;
  c.push_back(NewSliceIterator({E("a", kKindPut, "0"), E("c", kKindDelete, "")}));
  c.push_back(NewSliceIterator({E("a", kKindPut, "1"), E("b", kKindPut, "1"), E("d", kKindPut, "1")}));
  c.push_back(NewSliceIterator({E("a", kKindDelete, ""), E("b", kKindPut, "old"),
                                E("c", kKindPut, "old"), E("e", kKindPut, "2")}));
  auto it = NewMergeIterator(std::move(c));
  Drained d = Drain(it.get());
  BOOST_TEST((d.keys == std::vector<std::string>{"a", "b", "c", "d", "e"}));
  BOOST_TEST((d.values == std::vector<std::string>{"0", "1", "", "1", "2"}));
  BOOST_TEST((d.kinds == std::vector<uint8_t>{kKindPut, kKindPut, kKindDelete, kKindPut, kKindPut}));
  BOOST_TEST(it->Close().ok());
}

BOOST_AUTO_TEST_CASE(merge_empty_children) {
  auto it = NewMergeIterator({});
  BOOST_TEST(!it->Valid());
  BOOST_TEST(it->status().ok());
  BOOST_TEST(it->Close().ok());
  std::vector<std::unique_ptr<InternalIterator>> c;
  for (int i = 0; i < 3; i++) c.push_back(NewSliceIterator({}));
  it = NewMergeIterator(std::move(c));
  BOOST_TEST(!it->Valid());
  it->Next();
  BOOST_TEST(it->Close().ok());
}

BOOST_AUTO_TEST_CASE(merge_child_error) {
  Status boom = Status::IOError("boom");
  {
    std::vector<std::unique_ptr<InternalIterator>> c;
    c.push_back(NewSliceIterator({E("a", kKindPut, "1")}));
    c.push_back(std::make_unique<CountIter>(NewSliceIterator({}), boom, nullptr));
    auto it = NewMergeIterator(std::move(c));
    BOOST_TEST(!it->Valid());
    BOOST_TEST(it->status().ToString() == "boom");
    BOOST_TEST(it->Close().ToString() == "boom");
  }
  {
    std::vector<std::unique_ptr<InternalIterator>> c;
    c.push_back(std::make_unique<CountIter>(
        NewSliceIterator({E("a", kKindPut, "1"), E("b", kKindPut, "2")}), boom, nullptr));
    auto it = NewMergeIterator(std::move(c));
    Drained d = Drain(it.get());
    BOOST_TEST(d.keys.size() == 2u);
    BOOST_TEST(it->status().ToString() == "boom");
    BOOST_TEST(!it->Valid());
    BOOST_TEST(it->Close().ToString() == "boom");
  }
}

BOOST_AUTO_TEST_CASE(merge_close_once) {
  int a = 0, b = 0, c = 0;
  std::vector<std::unique_ptr<InternalIterator>> ch;
  ch.push_back(std::make_unique<CountIter>(NewSliceIterator({E("a", kKindPut, "1")}), Status(), &a));
  ch.push_back(std::make_unique<CountIter>(
      NewSliceIterator({E("a", kKindPut, "2"), E("b", kKindPut, "2")}), Status(), &b));
  ch.push_back(std::make_unique<CountIter>(NewSliceIterator({}), Status(), &c));
  auto it = NewMergeIterator(Children(std::move(ch)));
  it->Next();
  BOOST_TEST(it->Close().ok());
  BOOST_TEST(it->Close().ok());
  BOOST_TEST(a == 1);
  BOOST_TEST(b == 1);
  BOOST_TEST(c == 1);
  BOOST_TEST(!it->Valid());
}

BOOST_AUTO_TEST_SUITE_END()

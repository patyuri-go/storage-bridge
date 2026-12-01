#include "storage/adapters.hpp"
#include "storage/source.hpp"
#include "support/assertions.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

namespace sb::storage {
namespace {

class StringReader final : public IObjectReader {
public:
  explicit StringReader(std::string data) : data_(std::move(data)) {}

  Result<std::size_t> read_at(std::int64_t offset, void* buf, std::size_t len) override {
    if (offset < 0) {
      return err(ErrorCode::InvalidArgument, "offset 不能为负");
    }
    if (static_cast<std::size_t>(offset) >= data_.size()) {
      return std::size_t{0};
    }
    const std::size_t n =
        std::min(len, data_.size() - static_cast<std::size_t>(offset));
    std::memcpy(buf, data_.data() + offset, n);
    return n;
  }

private:
  std::string data_;
};

TEST(UnitSourceAdapters, ReaderStreamReadsSequentially) {
  auto stream =
      ReaderStream(std::make_unique<StringReader>("abcdef"));
  char buf[3] = {};
  auto got = stream.read(buf, 3);
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(*got, 3u);
  EXPECT_EQ(std::string(buf, 3), "abc");

  auto rest = stream.read(buf, sizeof(buf));
  ASSERT_TRUE(rest.ok());
  EXPECT_EQ(*rest, 3u);
  EXPECT_EQ(std::string(buf, 3), "def");

  auto eof = stream.read(buf, sizeof(buf));
  ASSERT_TRUE(eof.ok());
  EXPECT_EQ(*eof, 0u);
}

TEST(UnitSourceAdapters, ReaderStreamSkipsForward) {
  auto stream = ReaderStream(std::make_unique<StringReader>("0123456789"));

  auto skipped = stream.skip(4);
  ASSERT_TRUE(skipped.ok());
  EXPECT_EQ(*skipped, 4);

  char buf[4] = {};
  auto got = stream.read(buf, 4);
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(*got, 4u);
  EXPECT_EQ(std::string(buf, 4), "4567");

  auto beyond = stream.skip(100);
  ASSERT_TRUE(beyond.ok());
  EXPECT_EQ(*beyond, 2); // 只剩 "89"

  expect_error(stream.skip(-1), ErrorCode::InvalidArgument);
}

TEST(UnitSourceAdapters, ReaderStreamZeroLengthReadDoesNotMove) {
  auto stream = ReaderStream(std::make_unique<StringReader>("xy"));
  auto got = stream.read(nullptr, 0);
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(*got, 0u);

  char buf[1] = {};
  auto next = stream.read(buf, 1);
  ASSERT_TRUE(next.ok());
  EXPECT_EQ(std::string(buf, 1), "x");
}

} // namespace
} // namespace sb::storage

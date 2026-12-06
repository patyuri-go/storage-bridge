#include "io/cache_file.hpp"
#include "support/assertions.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>

namespace sb::io {
namespace {

namespace fs = std::filesystem;

class UnitCacheFileTest : public ::testing::Test {
protected:
  void SetUp() override {
    static std::atomic<unsigned> sequence{0};
    std::error_code ec;
    dir_ = fs::temp_directory_path(ec) /
           ("sb_cache_file_test_" + std::to_string(::getpid()) + "_" +
            std::to_string(sequence.fetch_add(1)));
    fs::remove_all(dir_, ec);
    fs::create_directories(dir_, ec);
    ASSERT_FALSE(ec) << ec.message();
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  std::unique_ptr<ICacheFile> make_cache(
      std::optional<std::uint64_t> max_bytes = std::nullopt) {
    auto created = FileCache::create(dir_, max_bytes);
    if (!created.ok()) {
      ADD_FAILURE() << created.error().message;
      return nullptr;
    }
    return std::move(*created);
  }

  std::size_t file_count() const {
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator(dir_)) {
      (void)entry;
      ++count;
    }
    return count;
  }

  std::string read_all(IByteReader& reader) {
    std::string out;
    char buf[7];
    while (true) {
      auto n = reader.read(buf, sizeof(buf));
      EXPECT_TRUE(n.ok()) << (n.ok() ? "" : n.error().message);
      if (!n.ok() || *n == 0) {
        break;
      }
      out.append(buf, *n);
    }
    return out;
  }

  fs::path dir_;
};

TEST_F(UnitCacheFileTest, CreatesAndRemovesFile) {
  auto cache = make_cache(8);
  ASSERT_NE(cache, nullptr);
  EXPECT_EQ(cache->size(), 0u);
  EXPECT_EQ(file_count(), 1u);

  cache.reset();
  EXPECT_EQ(file_count(), 0u);
}

TEST_F(UnitCacheFileTest, WriteFinishReadRoundTrip) {
  auto cache = make_cache(16);
  ASSERT_NE(cache, nullptr);

  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);

  ASSERT_TRUE(writer->write("hello ", 6).ok());
  EXPECT_EQ(cache->size(), 6u);
  ASSERT_TRUE(writer->write("world", 5).ok());
  EXPECT_EQ(cache->size(), 11u);

  ASSERT_TRUE(writer->finish().ok());
  EXPECT_TRUE(writer->finish().ok());

  auto first = cache->open_reader();
  ASSERT_TRUE(first.ok()) << first.error().message;
  auto first_reader = first->lock();
  ASSERT_NE(first_reader, nullptr);
  EXPECT_EQ(read_all(*first_reader), "hello world");

  auto second = cache->open_reader();
  ASSERT_TRUE(second.ok()) << second.error().message;
  auto second_reader = second->lock();
  ASSERT_NE(second_reader, nullptr);
  EXPECT_EQ(read_all(*second_reader), "hello world");
}

TEST_F(UnitCacheFileTest, OpenReaderBeforeFinishReturnsConflict) {
  auto cache = make_cache();
  ASSERT_NE(cache, nullptr);
  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok());
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);

  expect_error(cache->open_reader(), ErrorCode::Conflict, "尚未完成写入");
}

TEST_F(UnitCacheFileTest, OpenWriterReturnsSameAndRejectsAfterFinish) {
  auto cache = make_cache();
  ASSERT_NE(cache, nullptr);

  auto first = cache->open_writer();
  auto second = cache->open_writer();
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  auto first_writer = first->lock();
  auto second_writer = second->lock();
  ASSERT_NE(first_writer, nullptr);
  ASSERT_NE(second_writer, nullptr);
  EXPECT_EQ(first_writer.get(), second_writer.get());

  ASSERT_TRUE(first_writer->finish().ok());
  expect_error(cache->open_writer(), ErrorCode::Conflict, "不能再次打开写流");
}

TEST_F(UnitCacheFileTest, WriteAfterFinishReturnsInvalidArgument) {
  auto cache = make_cache();
  ASSERT_NE(cache, nullptr);
  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok());
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);
  ASSERT_TRUE(writer->finish().ok());

  expect_error(writer->write("x", 1), ErrorCode::InvalidArgument, "不能再写");
  expect_error(writer->write("", 0), ErrorCode::InvalidArgument, "不能再写");
}

TEST_F(UnitCacheFileTest, RejectsOverLimitChunkWithoutWritingIt) {
  auto cache = make_cache(4);
  ASSERT_NE(cache, nullptr);
  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok());
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);

  ASSERT_TRUE(writer->write("abc", 3).ok());
  expect_error(writer->write("de", 2), ErrorCode::InvalidArgument, "超过缓存文件大小上限");
  EXPECT_EQ(cache->size(), 3u);

  ASSERT_TRUE(writer->finish().ok());
  auto reader = cache->open_reader();
  ASSERT_TRUE(reader.ok());
  auto locked = reader->lock();
  ASSERT_NE(locked, nullptr);
  EXPECT_EQ(read_all(*locked), "abc");
}

TEST_F(UnitCacheFileTest, ZeroMaxBytesAllowsOnlyEmptyFile) {
  auto cache = make_cache(0);
  ASSERT_NE(cache, nullptr);
  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok());
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);

  expect_error(writer->write("x", 1), ErrorCode::InvalidArgument, "超过缓存文件大小上限");
  EXPECT_EQ(cache->size(), 0u);
  ASSERT_TRUE(writer->finish().ok());

  auto reader = cache->open_reader();
  ASSERT_TRUE(reader.ok());
  auto locked = reader->lock();
  ASSERT_NE(locked, nullptr);
  char buf[1];
  auto n = locked->read(buf, sizeof(buf));
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(*n, 0u);
}

TEST_F(UnitCacheFileTest, ZeroLengthWriteAndReadAreNoOps) {
  auto cache = make_cache();
  ASSERT_NE(cache, nullptr);
  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok());
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);

  auto written = writer->write(nullptr, 0);
  ASSERT_TRUE(written.ok());
  EXPECT_EQ(*written, 0u);
  ASSERT_TRUE(writer->finish().ok());

  auto reader = cache->open_reader();
  ASSERT_TRUE(reader.ok());
  auto locked = reader->lock();
  ASSERT_NE(locked, nullptr);
  char buf[1];
  auto read = locked->read(buf, 0);
  ASSERT_TRUE(read.ok());
  EXPECT_EQ(*read, 0u);
}

TEST_F(UnitCacheFileTest, NullBufferIsRejectedWhenLengthPositive) {
  auto cache = make_cache();
  ASSERT_NE(cache, nullptr);
  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok());
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);
  expect_error(writer->write(nullptr, 1), ErrorCode::InvalidArgument, "写入缓冲区为空");
  ASSERT_TRUE(writer->finish().ok());

  auto reader = cache->open_reader();
  ASSERT_TRUE(reader.ok());
  auto locked = reader->lock();
  ASSERT_NE(locked, nullptr);
  expect_error(locked->read(nullptr, 1), ErrorCode::InvalidArgument, "读取缓冲区为空");
}

TEST_F(UnitCacheFileTest, ReadersHaveIndependentOffsets) {
  auto cache = make_cache();
  ASSERT_NE(cache, nullptr);
  auto opened = cache->open_writer();
  ASSERT_TRUE(opened.ok());
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);
  ASSERT_TRUE(writer->write("abcdef", 6).ok());
  ASSERT_TRUE(writer->finish().ok());

  auto first = cache->open_reader();
  auto second = cache->open_reader();
  ASSERT_TRUE(first.ok());
  ASSERT_TRUE(second.ok());
  auto first_reader = first->lock();
  auto second_reader = second->lock();
  ASSERT_NE(first_reader, nullptr);
  ASSERT_NE(second_reader, nullptr);

  char buf[3];
  auto n = first_reader->read(buf, sizeof(buf));
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(*n, 3u);
  EXPECT_EQ(std::string(buf, *n), "abc");

  n = second_reader->read(buf, sizeof(buf));
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(*n, 3u);
  EXPECT_EQ(std::string(buf, *n), "abc");

  n = first_reader->read(buf, sizeof(buf));
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(*n, 3u);
  EXPECT_EQ(std::string(buf, *n), "def");

  n = first_reader->read(buf, sizeof(buf));
  ASSERT_TRUE(n.ok());
  EXPECT_EQ(*n, 0u);
}

TEST_F(UnitCacheFileTest, UnfinishedCacheIsStillRemoved) {
  {
    auto cache = make_cache();
    ASSERT_NE(cache, nullptr);
    auto opened = cache->open_writer();
    ASSERT_TRUE(opened.ok());
    auto writer = opened->lock();
    ASSERT_NE(writer, nullptr);
    ASSERT_TRUE(writer->write("partial", 7).ok());
    EXPECT_EQ(file_count(), 1u);
  }
  EXPECT_EQ(file_count(), 0u);
}

TEST_F(UnitCacheFileTest, MissingDirectoryReturnsIo) {
  const auto missing = dir_ / "missing";
  auto created = FileCache::create(missing);
  expect_error(created, ErrorCode::Io, "缓存目录不可用");
}

} // namespace
} // namespace sb::io

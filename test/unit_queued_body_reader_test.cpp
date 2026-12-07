#include "drogon-patch/queued_body_reader.hpp"

#include "result.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace sb {
namespace {

class FakeRequestStream final : public drogon::RequestStream {
public:
  void setStreamReader(drogon::RequestStreamReaderPtr reader) override {
    reader_ = std::move(reader);
  }

  void pause() override {
    ++pause_calls;
  }

  void resume() override {
    ++resume_calls;
  }

  void deliver(std::string_view bytes) {
    reader_->onStreamData(bytes.data(), bytes.size());
  }

  void finish(std::exception_ptr error = {}) {
    reader_->onStreamFinish(std::move(error));
  }

  drogon::RequestStreamReaderPtr reader_;
  int pause_calls{0};
  int resume_calls{0};
};

struct Fixture {
  explicit Fixture(std::size_t max_buffered_bytes) {
    reader = std::make_shared<web::QueuedBodyReader>(stream, max_buffered_bytes);
    stream->setStreamReader(reader->make_reader());
  }

  std::shared_ptr<FakeRequestStream> stream = std::make_shared<FakeRequestStream>();
  std::shared_ptr<web::QueuedBodyReader> reader;
};

std::string read_string(web::QueuedBodyReader& reader, std::size_t len) {
  std::string out(len, '\0');
  const Result<std::size_t> result = reader.read(out.data(), len);
  EXPECT_TRUE(result.ok());
  out.resize(result.ok() ? result.value() : 0);
  return out;
}

TEST(UnitQueuedBodyReader, PausesAtHighWaterMarkAndResumesAtHalf) {
  Fixture fixture(8);
  fixture.stream->deliver("12345678");
  EXPECT_EQ(fixture.stream->pause_calls, 1);

  fixture.stream->deliver("x");
  EXPECT_EQ(fixture.stream->pause_calls, 1);

  EXPECT_EQ(read_string(*fixture.reader, 5), "12345");
  EXPECT_EQ(fixture.stream->resume_calls, 1);

  fixture.stream->finish();
  EXPECT_EQ(read_string(*fixture.reader, 10), "678x");
  EXPECT_EQ(read_string(*fixture.reader, 10), "");
}

TEST(UnitQueuedBodyReader, ResumeUsesHysteresis) {
  Fixture fixture(8);
  fixture.stream->deliver("12345678");
  ASSERT_EQ(fixture.stream->pause_calls, 1);

  EXPECT_EQ(read_string(*fixture.reader, 3), "123");
  EXPECT_EQ(fixture.stream->resume_calls, 0);

  EXPECT_EQ(read_string(*fixture.reader, 1), "4");
  EXPECT_EQ(fixture.stream->resume_calls, 1);
}

TEST(UnitQueuedBodyReader, ConcatenatesChunksAcrossReads) {
  Fixture fixture(64);
  fixture.stream->deliver("abc");
  fixture.stream->deliver("defgh");

  EXPECT_EQ(read_string(*fixture.reader, 4), "abcd");
  EXPECT_EQ(read_string(*fixture.reader, 4), "efgh");

  fixture.stream->deliver("ij");
  fixture.stream->finish();
  EXPECT_EQ(read_string(*fixture.reader, 10), "ij");
  EXPECT_EQ(read_string(*fixture.reader, 10), "");
}

TEST(UnitQueuedBodyReader, DeliversQueuedDataBeforeEof) {
  Fixture fixture(64);
  fixture.stream->deliver("abc");
  fixture.stream->finish();

  EXPECT_EQ(read_string(*fixture.reader, 10), "abc");
  EXPECT_EQ(read_string(*fixture.reader, 10), "");
  EXPECT_EQ(read_string(*fixture.reader, 10), "");
}

TEST(UnitQueuedBodyReader, ReportsDisconnectedAfterQueuedData) {
  Fixture fixture(64);
  fixture.stream->deliver("abc");
  fixture.stream->finish(std::make_exception_ptr(
      drogon::StreamError(drogon::StreamErrorCode::kConnectionBroken, "connection closed")));

  EXPECT_EQ(read_string(*fixture.reader, 10), "abc");

  const Result<std::size_t> result = fixture.reader->read(nullptr, 0);
  ASSERT_TRUE(result.ok());
  EXPECT_EQ(result.value(), 0u);

  std::string buffer(8, '\0');
  const Result<std::size_t> error = fixture.reader->read(buffer.data(), buffer.size());
  ASSERT_FALSE(error.ok());
  EXPECT_EQ(error.error().code, ErrorCode::Disconnected);
  EXPECT_STREQ(to_string(ErrorCode::Disconnected), "disconnected");
}

TEST(UnitQueuedBodyReader, MapsOtherStreamErrorsToIo) {
  Fixture fixture(64);
  fixture.stream->finish(std::make_exception_ptr(
      drogon::StreamError(drogon::StreamErrorCode::kBadRequest, "bad body")));

  std::string buffer(8, '\0');
  const Result<std::size_t> result = fixture.reader->read(buffer.data(), buffer.size());
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Io);
}

TEST(UnitQueuedBodyReader, AbortDropsDataAndReturnsConflict) {
  Fixture fixture(64);
  fixture.stream->deliver("abc");
  fixture.reader->abort();

  std::string buffer(8, '\0');
  const Result<std::size_t> result = fixture.reader->read(buffer.data(), buffer.size());
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Conflict);

  fixture.stream->deliver("ignored");
  const Result<std::size_t> again = fixture.reader->read(buffer.data(), buffer.size());
  ASSERT_FALSE(again.ok());
  EXPECT_EQ(again.error().code, ErrorCode::Conflict);
}

TEST(UnitQueuedBodyReader, AbortUnblocksBlockedRead) {
  Fixture fixture(64);
  std::atomic<int> error_code{-1};

  std::thread consumer([&fixture, &error_code] {
    std::string buffer(8, '\0');
    const Result<std::size_t> result = fixture.reader->read(buffer.data(), buffer.size());
    error_code.store(result.ok() ? 0 : static_cast<int>(result.error().code));
  });

  fixture.reader->abort();
  consumer.join();

  EXPECT_EQ(error_code.load(), static_cast<int>(ErrorCode::Conflict));
}

TEST(UnitQueuedBodyReader, RejectsSecondConsumerThread) {
  Fixture fixture(64);
  fixture.stream->deliver("abc");
  EXPECT_EQ(read_string(*fixture.reader, 8), "abc");

  std::atomic<int> error_code{-1};
  std::thread other([&fixture, &error_code] {
    std::string buffer(8, '\0');
    const Result<std::size_t> result = fixture.reader->read(buffer.data(), buffer.size());
    error_code.store(result.ok() ? 0 : static_cast<int>(result.error().code));
  });
  other.join();

  EXPECT_EQ(error_code.load(), static_cast<int>(ErrorCode::InvalidArgument));
}

TEST(UnitQueuedBodyReader, ZeroLengthAndNullBuffer) {
  Fixture fixture(64);
  EXPECT_EQ(fixture.reader->read(nullptr, 0).value(), 0u);

  std::string buffer(8, '\0');
  const Result<std::size_t> null_buffer = fixture.reader->read(nullptr, buffer.size());
  ASSERT_FALSE(null_buffer.ok());
  EXPECT_EQ(null_buffer.error().code, ErrorCode::InvalidArgument);
}

TEST(UnitQueuedBodyReader, DefaultHighWaterMarkIs256KiB) {
  EXPECT_EQ(web::QueuedBodyReader::kDefaultMaxBufferedBytes, std::size_t{256} * 1024);
}

} // namespace
} // namespace sb

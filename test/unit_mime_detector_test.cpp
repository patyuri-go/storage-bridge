#include "mime/mime_detector.hpp"

#include "support/assertions.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace sb {
namespace {

class StringReader final : public io::IByteReader {
public:
  explicit StringReader(std::string data, std::size_t chunk = 0)
      : data_(std::move(data)), chunk_(chunk) {}

  Result<std::size_t> read(void* buf, std::size_t len) override {
    if (len == 0) {
      return 0;
    }
    if (pos_ >= data_.size()) {
      return 0;
    }
    std::size_t n = std::min(len, data_.size() - pos_);
    if (chunk_ != 0) {
      n = std::min(n, chunk_);
    }
    std::memcpy(buf, data_.data() + pos_, n);
    pos_ += n;
    consumed_ += n;
    return n;
  }

  std::size_t consumed() const { return consumed_; }

private:
  std::string data_;
  std::size_t chunk_ = 0;
  std::size_t pos_ = 0;
  std::size_t consumed_ = 0;
};

class ErrorReader final : public io::IByteReader {
public:
  Result<std::size_t> read(void*, std::size_t) override {
    return err(ErrorCode::Io, "read failed");
  }
};

std::string bytes(const unsigned char* data, std::size_t size) {
  return std::string(reinterpret_cast<const char*>(data), size);
}

bool has_extension(const mime::MimeInfo& info, const std::string& ext) {
  return std::find(info.extensions.begin(), info.extensions.end(), ext) !=
         info.extensions.end();
}

std::unique_ptr<mime::LibmagicMimeDetector> make_detector() {
  auto detector = mime::LibmagicMimeDetector::create();
  EXPECT_TRUE(detector.ok()) << (detector.ok() ? "" : detector.error().to_string());
  return detector.ok() ? std::move(*detector) : nullptr;
}

TEST(UnitMimeDetector, EmptyStreamReturnsOctetStream) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  StringReader reader("");
  auto info = detector->detect(reader);
  ASSERT_TRUE(info.ok()) << info.error().to_string();
  EXPECT_EQ(info->mimeType, "application/octet-stream");
  EXPECT_TRUE(has_extension(*info, "bin"));
}

TEST(UnitMimeDetector, DetectsPngAndExtensions) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  const unsigned char png[] = {
      0x89, 'P',  'N',  'G',  '\r', '\n', 0x1A, '\n', 0x00, 0x00, 0x00, 0x0D,
      'I',  'H',  'D',  'R',  0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 'w',  'S',  'D',  'E'};
  StringReader reader(bytes(png, sizeof(png)));
  auto info = detector->detect(reader);
  ASSERT_TRUE(info.ok()) << info.error().to_string();
  EXPECT_EQ(info->mimeType, "image/png");
  EXPECT_TRUE(has_extension(*info, "png"));
}

TEST(UnitMimeDetector, DetectsPdfAndJpeg) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  StringReader pdf_reader("%PDF-1.4\n1 0 obj\n<<>>\nendobj\n");
  auto pdf = detector->detect(pdf_reader);
  ASSERT_TRUE(pdf.ok()) << pdf.error().to_string();
  EXPECT_EQ(pdf->mimeType, "application/pdf");
  EXPECT_TRUE(has_extension(*pdf, "pdf"));

  const unsigned char jpeg[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J',
                                'F',  'I',  'F',  0x00, 0x01, 0x01, 0x00,
                                0x00, 0x01, 0x00, 0x01, 0x00, 0x00};
  StringReader jpeg_reader(bytes(jpeg, sizeof(jpeg)));
  auto image = detector->detect(jpeg_reader);
  ASSERT_TRUE(image.ok()) << image.error().to_string();
  EXPECT_EQ(image->mimeType, "image/jpeg");
  EXPECT_TRUE(has_extension(*image, "jfif"));
  EXPECT_EQ(std::count(image->extensions.begin(), image->extensions.end(), "jpg"), 1);
}

TEST(UnitMimeDetector, FallsBackForFlacAndText) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  const unsigned char flac[] = {
      'f', 'L', 'a', 'C', 0x00, 0x00, 0x00, 0x22, 0x10, 0x00, 0x10, 0x00,
      0x00, 0x00, 0x0E, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  StringReader flac_reader(bytes(flac, sizeof(flac)));
  auto audio = detector->detect(flac_reader);
  ASSERT_TRUE(audio.ok()) << audio.error().to_string();
  EXPECT_EQ(audio->mimeType, "audio/flac");
  EXPECT_TRUE(has_extension(*audio, "flac"));

  StringReader text_reader("hello world\n");
  auto text = detector->detect(text_reader);
  ASSERT_TRUE(text.ok()) << text.error().to_string();
  EXPECT_EQ(text->mimeType, "text/plain");
  EXPECT_TRUE(has_extension(*text, "txt"));
}

TEST(UnitMimeDetector, ReadsAtMost64KiBWithShortReads) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  StringReader reader(std::string(128 * 1024, 'a'), 1024);
  auto info = detector->detect(reader);
  ASSERT_TRUE(info.ok()) << info.error().to_string();
  EXPECT_EQ(info->mimeType, "text/plain");
  EXPECT_EQ(reader.consumed(), 64 * 1024);
}

TEST(UnitMimeDetector, PropagatesReaderError) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  ErrorReader reader;
  expect_error(detector->detect(reader), ErrorCode::Io, "read failed");
}

TEST(UnitMimeDetector, BufferDetectsPng) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  const unsigned char png[] = {
      0x89, 'P',  'N',  'G',  '\r', '\n', 0x1A, '\n', 0x00, 0x00, 0x00, 0x0D,
      'I',  'H',  'D',  'R',  0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 'w',  'S',  'D',  'E'};
  auto info = detector->detect(png, sizeof(png));
  ASSERT_TRUE(info.ok()) << info.error().to_string();
  EXPECT_EQ(info->mimeType, "image/png");
  EXPECT_TRUE(has_extension(*info, "png"));
}

TEST(UnitMimeDetector, BufferEmptyReturnsOctetStream) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  auto info = detector->detect(nullptr, 0);
  ASSERT_TRUE(info.ok()) << info.error().to_string();
  EXPECT_EQ(info->mimeType, "application/octet-stream");
  EXPECT_TRUE(has_extension(*info, "bin"));
}

TEST(UnitMimeDetector, BufferNullWithLengthIsRejected) {
  auto detector = make_detector();
  ASSERT_NE(detector, nullptr);

  expect_error(detector->detect(nullptr, 16), ErrorCode::InvalidArgument,
               "缓冲区为空");
}

} // namespace
} // namespace sb

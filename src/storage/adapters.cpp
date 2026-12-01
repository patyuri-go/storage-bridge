#include "storage/adapters.hpp"

#include <algorithm>
#include <array>

namespace sb::storage {

ReaderStream::ReaderStream(std::unique_ptr<IObjectReader> reader) : reader_(std::move(reader)) {}

Result<std::size_t> ReaderStream::read(void* buf, std::size_t len) {
  if (len == 0) {
    return 0;
  }
  auto n = reader_->read_at(pos_, buf, len);
  if (!n) {
    return n.error();
  }
  pos_ += static_cast<std::int64_t>(*n);
  return *n;
}

Result<std::int64_t> ReaderStream::skip(std::int64_t n) {
  if (n < 0) {
    return err(ErrorCode::InvalidArgument, "skip 不能为负");
  }

  std::array<char, 8192> scratch{};
  std::int64_t skipped = 0;
  while (skipped < n) {
    const std::size_t want =
        static_cast<std::size_t>(std::min<std::int64_t>(n - skipped, scratch.size()));
    auto got = reader_->read_at(pos_, scratch.data(), want);
    if (!got) {
      return got.error();
    }
    if (*got == 0) {
      break;
    }
    pos_ += static_cast<std::int64_t>(*got);
    skipped += static_cast<std::int64_t>(*got);
  }
  return skipped;
}

} // namespace sb::storage

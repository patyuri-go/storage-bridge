#pragma once

#include "storage/source.hpp"

#include <memory>

namespace sb::storage {

// 用 IObjectReader 适配出顺序流；供只实现 IReadable 的源使用。
class ReaderStream final : public IObjectStream {
public:
  explicit ReaderStream(std::unique_ptr<IObjectReader> reader);

  Result<std::size_t> read(void* buf, std::size_t len) override;
  Result<std::int64_t> skip(std::int64_t n) override;

private:
  std::unique_ptr<IObjectReader> reader_;
  std::int64_t pos_ = 0;
};

} // namespace sb::storage

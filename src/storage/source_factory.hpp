#pragma once

#include "storage/source.hpp"
#include "storage/spec.hpp"

#include <memory>

namespace sb::storage {

// 按 type 构建源对象。注册表只依赖这个接口，不 include 具体源实现。
class ISourceFactory {
public:
  virtual ~ISourceFactory() = default;
  virtual Result<std::shared_ptr<IStorageSource>> create(const StorageSpec& spec) = 0;
};

} // namespace sb::storage

#pragma once

#include "storage/source.hpp"
#include "storage/spec.hpp"

#include <memory>

namespace sb::storage {

// 按 type 构建源对象。注册表只依赖这个接口，不 include 具体源实现。
class ISourceFactory {
public:
  virtual ~ISourceFactory() = default;
  // 写库前的纯校验：类型/endpoint/config/能力是否自洽；不建立连接。
  virtual Status validate(const StorageSpec& spec) = 0;
  virtual Result<std::shared_ptr<IStorageSource>> create(const StorageSpec& spec) = 0;
};

} // namespace sb::storage

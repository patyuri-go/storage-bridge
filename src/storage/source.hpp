#pragma once

#include "result.hpp"
#include "util.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace sb::storage {

// 所有源类型的基类。只描述“是谁”，不包含读取能力。
class IStorageSource {
public:
  virtual ~IStorageSource() = default;
  virtual std::string id() const = 0;   // storage_id
  virtual std::string type() const = 0; // "webdav" / 未来的 "s3"
  virtual std::string name() const = 0; // 展示名
};

// 列目录。S3 不实现；以后需要前缀列举时加独立 IPrefixListable。
class IListable {
public:
  virtual ~IListable() = default;
  virtual Status list(const std::string& key,
                      const std::function<Status(const ObjectRef&)>& cb) = 0;
};

// 单对象元数据。
class IStatable {
public:
  virtual ~IStatable() = default;
  virtual Result<ObjectRef> stat(const std::string& key) = 0;
};

// 随机读取句柄。
class IObjectReader {
public:
  virtual ~IObjectReader() = default;
  virtual Result<std::size_t> read_at(std::int64_t offset, void* buf,
                                      std::size_t len) = 0;
};

// 打开随机读取句柄。打开时负责拒绝目录。
class IReadable {
public:
  virtual ~IReadable() = default;
  virtual Result<std::unique_ptr<IObjectReader>> open(const std::string& key) = 0;
};

// 顺序流句柄。
class IObjectStream {
public:
  virtual ~IObjectStream() = default;
  virtual Result<std::size_t> read(void* buf, std::size_t len) = 0;
  // 只能向前；n < 0 -> InvalidArgument；返回实际跳过字节数，越过 EOF 返回实际值。
  virtual Result<std::int64_t> skip(std::int64_t n) = 0;
};

// 从 offset 开始打开顺序流。content 优先使用它。
class IStreamable {
public:
  virtual ~IStreamable() = default;
  virtual Result<std::unique_ptr<IObjectStream>> open_stream(
      const std::string& key, std::int64_t offset = 0) = 0;
};

// 能算出最终直链的类型能力；redirect_enabled() 是节点配置开关。
class IRedirectable {
public:
  virtual ~IRedirectable() = default;
  virtual bool redirect_enabled() const = 0;
  virtual Result<std::string> redirect_target(const std::string& key) = 0;
};

// 兼容 file API 的 path/uri 字段，不参与读取能力判断。
// WebDAV：display_path -> base_path + key；uri -> 完整 http(s) URL。
class ILocatable {
public:
  virtual ~ILocatable() = default;
  virtual std::string display_path(const std::string& key) const = 0;
  virtual std::string uri(const std::string& key) const = 0;
};

} // namespace sb::storage

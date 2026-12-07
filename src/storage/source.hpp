#pragma once

#include "io/byte_io.hpp"
#include "result.hpp"
#include "util.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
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
  virtual Result<std::size_t> read_at(std::int64_t offset, void* buf, std::size_t len) = 0;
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

// 可选能力：顺序流能报告底层对象的实际总大小（Content-Length /
// Content-Range 的 total）。拿不到时返回 nullopt，调用方可回退 IStatable。
class ISizedStream : public IObjectStream {
public:
  ~ISizedStream() override = default;
  virtual std::optional<std::int64_t> total_size() const = 0;
};

// 从 offset 开始打开顺序流。content 优先使用它。
class IStreamable {
public:
  virtual ~IStreamable() = default;
  virtual Result<std::unique_ptr<IObjectStream>> open_stream(const std::string& key,
                                                             std::int64_t offset = 0) = 0;
};

struct UploadOptions {
  // 已知对象总大小时由实现校验；未知用 nullopt。
  std::optional<std::uint64_t> size;
  bool overwrite = false;
  bool create_parents = false;
  // 调用方显式传入的 key 是临时对象；允许覆盖同名残留临时对象。
  // 不表示目录语义，也不在 finish() 时发布。
  bool temporary = false;
};

// 同 storage 内移动的选项。
struct MoveOptions {
  bool overwrite = false;
  bool create_parents = false;
};

// 流式写入能力。key 语义与读取接口一致：存储根相对路径。
class IUploadable {
public:
  virtual ~IUploadable() = default;
  // 目标已存在且 !overwrite -> Conflict；父目录不存在且 !create_parents ->
  // NotFound；create_parents=true 时由实现尽力创建父目录。
  virtual Result<std::unique_ptr<io::IByteWriter>> open_write(const std::string& key,
                                                              const UploadOptions& options) = 0;

  // 同 storage 内移动。源不存在 -> NotFound；目标存在且 !overwrite ->
  // Conflict；overwrite=true 时直接替换。create_parents=true 时实现会尽力
  // 创建目标父目录。
  virtual Status move(const std::string& from, const std::string& to,
                      const MoveOptions& options = MoveOptions{}) = 0;

  // 删除单个对象。key 不存在视为成功（幂等）。
  virtual Status remove(const std::string& key) = 0;
};

struct RedirectTarget {
  std::string url;                  // 跟随重定向后的最终直链
  std::optional<std::int64_t> size; // 探测响应里看到的对象总大小
};

// 能算出最终直链的类型能力；redirect_enabled() 是节点配置开关。
class IRedirectable {
public:
  virtual ~IRedirectable() = default;
  virtual bool redirect_enabled() const = 0;
  // 发一次 GET + Range: bytes=0-(probe_bytes-1)，跟随重定向、读满 probe_bytes
  // 字节，并返回最终 URL 与响应头里的大小；probe_bytes 由调用方决定。
  virtual Result<RedirectTarget> redirect_target(const std::string& key,
                                                 std::size_t probe_bytes) = 0;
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

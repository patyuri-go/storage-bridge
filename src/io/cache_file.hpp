#pragma once

#include "io/byte_io.hpp"
#include "result.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace sb::io {

// 本地缓存文件：把一次上传先落到临时文件，再交给后续任务慢慢消费。
// 缓存对象拥有唯一的写流和所有读流；调用方只借用 weak_ptr，必须 lock() 后使用。
// 缓存对象销毁后，未 lock 的 weak_ptr 过期；已 lock 的流可继续使用，但写流会因
// 缓存状态销毁而返回错误。
class ICacheFile {
public:
  virtual ~ICacheFile() = default;

  // 首次调用创建唯一写流；之后返回同一个 weak_ptr；finish() 后再调用返回 Conflict。
  virtual Result<std::weak_ptr<IByteWriter>> open_writer() = 0;

  // 只能在写流 finish() 成功后调用；每次返回一个从 0 开始的独立读流。
  // 返回的读流由缓存对象持有，调用方通过 weak_ptr 借用。
  virtual Result<std::weak_ptr<IByteReader>> open_reader() = 0;

  // 当前已写入的字节数，写入过程中也可调用。
  virtual std::uint64_t size() const = 0;
};

// 具体的临时文件实现。create() 只创建文件，不创建目录；
// 调用方需保证 dir 已存在且可写。
class FileCache final : public ICacheFile {
public:
  // max_bytes 为空表示不限制；超过上限的整个 write 会失败，不会写半截。
  static Result<std::unique_ptr<ICacheFile>> create(
      const std::filesystem::path& dir,
      std::optional<std::uint64_t> max_bytes = std::nullopt);

  ~FileCache() override;

  FileCache(const FileCache&) = delete;
  FileCache& operator=(const FileCache&) = delete;

  Result<std::weak_ptr<IByteWriter>> open_writer() override;
  Result<std::weak_ptr<IByteReader>> open_reader() override;
  std::uint64_t size() const override;

private:
  struct Impl;
  class Writer;
  explicit FileCache(std::shared_ptr<Impl> impl);

  std::shared_ptr<Impl> impl_;
};

} // namespace sb::io

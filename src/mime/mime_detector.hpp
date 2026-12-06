#pragma once

#include "io/byte_io.hpp"
#include "result.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace sb::mime {

// 一次 MIME 探测的结果。extensions 不带前导点，按优先级去重。
struct MimeInfo {
  std::string mimeType;                // "image/jpeg"
  std::vector<std::string> extensions; // {"jpg", "jpeg", "jpe"}
};

// 从顺序字节流探测 MIME。detect() 会消费流的前缀（最多 64 KiB）；
// 调用方如果还要从头读，需要自行重新打开流或 seek。
class IMimeDetector {
public:
  virtual ~IMimeDetector() = default;
  virtual Result<MimeInfo> detect(io::IByteReader& reader) = 0;

  // 直接探测一段前缀字节（上传流边收边攒，最多 64 KiB）。
  // len == 0 时返回 application/octet-stream。
  virtual Result<MimeInfo> detect(const void* data, std::size_t len) = 0;
};

// libmagic 的封装。每个实例持有独立的 magic cookie，detect() 串行使用；
// 可在多线程环境中共享同一实例，但探测本身会串行化。
class LibmagicMimeDetector final : public IMimeDetector {
public:
  // 初始化 magic.mgc；失败返回 Internal。
  static Result<std::unique_ptr<LibmagicMimeDetector>> create();

  ~LibmagicMimeDetector() override;
  LibmagicMimeDetector(const LibmagicMimeDetector&) = delete;
  LibmagicMimeDetector& operator=(const LibmagicMimeDetector&) = delete;

  Result<MimeInfo> detect(io::IByteReader& reader) override;
  Result<MimeInfo> detect(const void* data, std::size_t len) override;

private:
  struct Impl;
  explicit LibmagicMimeDetector(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

} // namespace sb::mime

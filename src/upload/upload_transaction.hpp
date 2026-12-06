#pragma once

#include "io/byte_io.hpp"
#include "result.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace sb::upload {

struct UploadRequest {
  std::string storage_id; // 必填，只传 storage_id
  std::string mime_type;  // 必填；未知 MIME 由工厂返回 InvalidArgument
};

enum class UploadAction {
  Uploaded, // 本次真正上传并写入了 location
  Reused,   // 同 storage 同 SHA 已有 location，直接复用
};

struct UploadResult {
  UploadAction action = UploadAction::Uploaded;
  std::string entity_id;
  std::string sha256;
  std::uint64_t size = 0;
};

// 一次上传的事务视图：写入本地缓存并算哈希，提交时上传临时对象、取得实体 id、
// 移动到最终 key 并写 location。调用方只关心 entity_id，不接触 storage key。
class IUploadTransaction {
public:
  virtual ~IUploadTransaction() = default;

  // 只能成功打开一次。返回非拥有指针，调用方不得 delete。
  // 指针在事务析构前有效；commit()/abort() 后不得继续使用。
  virtual Result<io::IByteWriter*> open_writer() = 0;

  // 必须在 writer.finish() 成功后调用。
  // 成功后可重复调用，返回同一个 UploadResult。
  virtual Result<UploadResult> commit() = 0;

  // 幂等；commit() 成功后是 no-op。清理失败只记日志，不改变返回值。
  virtual Status abort() = 0;
};

class IUploadTransactionFactory {
public:
  virtual ~IUploadTransactionFactory() = default;

  virtual Result<std::unique_ptr<IUploadTransaction>>
  create(const UploadRequest& request) = 0;
};

} // namespace sb::upload

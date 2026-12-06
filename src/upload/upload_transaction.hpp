#pragma once

#include "io/byte_io.hpp"
#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>

namespace sb {

class IEntityRepository;
class StorageRegistry;

} // namespace sb

namespace sb::upload {

struct UploadRequest {
  std::string storage_id; // 必填，只传 storage_id
  std::string mime_type;  // 必填；未知 MIME 由管理器返回 InvalidArgument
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

enum class UploadTaskState {
  Created,    // 已创建，尚未打开写流
  Writing,    // 写流已打开
  Written,    // 写流已 finish，等待 commit
  Committing, // 已提交到线程池
  Committed,  // 成功
  Failed,     // 失败，资源已清理
  Aborted,    // 已中止
};

using UploadFuture = std::shared_future<Result<UploadResult>>;

// 一个上传任务：负责本地缓存写入和一次提交。
// open_writer()/abort()/state() 同步；commit() 把远端上传和写库交给管理器线程池。
class IUploadTask {
public:
  virtual ~IUploadTask() = default;

  // 只能成功打开一次。事务内部持有 writer 的 shared_ptr，这里返回 weak_ptr；
  // 调用方必须 lock() 后使用，lock() 为空表示任务已销毁/中止。
  virtual Result<std::weak_ptr<io::IByteWriter>> open_writer() = 0;

  // 必须在 writer.finish() 成功后调用；返回的 future 携带最终结果。
  // 重复调用返回同一个 shared_future。
  virtual Result<UploadFuture> commit() = 0;

  // 幂等；提交开始后返回 Conflict。清理失败只记日志，不改变返回值。
  virtual Status abort() = 0;

  virtual UploadTaskState state() const = 0;
};

// 上传任务管理器：create() 返回 task id，之后用 id 取任务或提交。
// 任务在 remove() 前一直保留；线程池只执行 commit 的远端上传、MOVE 和写库。
class IUploadTransaction {
public:
  virtual ~IUploadTransaction() = default;

  virtual Result<std::string> create(const UploadRequest& request) = 0;

  virtual Result<std::shared_ptr<IUploadTask>> get(const std::string& task_id) = 0;

  // 等价于 get(task_id)->commit()；id 不存在返回 NotFound。
  virtual Result<UploadFuture> commit(const std::string& task_id) = 0;

  virtual Status remove(const std::string& task_id) = 0;
};

// 创建基于本地缓存 + 内部线程池的上传任务管理器。
// registry/repository 由调用方保证生命周期；repository 的线程/连接归属也由调用方保证。
Result<std::unique_ptr<IUploadTransaction>> make_file_upload_transaction(
    StorageRegistry& registry, IEntityRepository& repository,
    std::filesystem::path cache_dir,
    std::optional<std::uint64_t> max_bytes = std::nullopt,
    std::size_t threads = 2);

} // namespace sb::upload

#pragma once

#include "io/byte_io.hpp"
#include "mime/mime_detector.hpp"
#include "result.hpp"

#include <chrono>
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
  std::string storage_id; // 必填，只传 storage_id；MIME 由服务端探测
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
using UploadWriteFuture = std::shared_future<Status>;

// 一个上传任务：负责本地缓存写入和一次提交。
// open_writer()/write_from()/abort()/state() 同步；commit()/write_from()
// 的耗时工作交给管理器线程池。
class IUploadTask {
public:
  virtual ~IUploadTask() = default;

  // 只能成功打开一次；第二次返回 Conflict。
  // 事务内部持有 writer 的 shared_ptr，这里返回 weak_ptr；调用方必须 lock() 后使用。
  virtual Result<std::weak_ptr<io::IByteWriter>> open_writer() = 0;

  // 由内部线程池从 reader 拉取数据写缓存，立即返回 future（成功后任务进入 Written，可 commit）。
  // 与 open_writer() 互斥：只能二选一，且只能在 Created 状态调用。
  virtual Result<UploadWriteFuture> write_from(std::shared_ptr<io::IByteReader> reader) = 0;

  // 写流 finish 后才有值；未完成时返回 nullopt，探测失败返回错误。
  virtual Result<std::optional<mime::MimeInfo>> mime_info() = 0;

  // 必须在 writer.finish() 成功后调用；返回的 future 携带最终结果。
  // 重复调用返回同一个 shared_future。
  // 非图片/未知 MIME 在入线程池前直接返回 NotSupported。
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

  // 停止接收新任务、中止所有未终结任务并清空任务表；幂等。
  // 关停顺序：先 shutdown()，再让调用方关闭其它组件。
  virtual void shutdown() {}
};

// 管理器构造参数。
struct UploadTransactionOptions {
  std::filesystem::path cache_dir;
  std::optional<std::uint64_t> max_bytes;
  std::size_t threads = 2;
  // 请求体消费线程数（与 commit 池分开，避免慢上传饿死提交）。
  std::size_t write_threads = 4;
  // 后台清理扫描间隔。
  std::chrono::milliseconds sweep_interval{30000};
  // 非终态任务空闲多久后 abort + remove。
  std::chrono::milliseconds idle_ttl{600000};
  // 终态任务保留多久后 remove。
  std::chrono::milliseconds terminal_ttl{600000};
  // 实体文件的散列存储根（存储根相对路径）。最终 key 形如
  // <entity_hash_dir>/<id[0:2]>/<id[2:4]>/<id>.<ext>。
  std::string entity_hash_dir = "/data";
};

// 创建基于本地缓存 + 内部线程池的上传任务管理器。
// registry/repository/detector 由调用方保证生命周期；repository 的线程/连接归属也由调用方保证。
Result<std::unique_ptr<IUploadTransaction>>
make_file_upload_transaction(StorageRegistry& registry, IEntityRepository& repository,
                             std::shared_ptr<mime::IMimeDetector> detector,
                             UploadTransactionOptions options);

} // namespace sb::upload

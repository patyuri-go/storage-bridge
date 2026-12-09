#include "upload/upload_transaction.hpp"

#include "db/entity_repository.hpp"
#include "hasher.hpp"
#include "io/cache_file.hpp"
#include "storage/source.hpp"
#include "storage_registry/storage_registry.hpp"
#include "upload/mime.hpp"
#include "util.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <trantor/utils/Logger.h>

#include <utility>
#include <vector>

namespace sb::upload {

namespace {

constexpr std::size_t kCopyChunk = 256 * 1024;
// 消费请求体的读块大小；比 QueuedBodyReader 的队列上限（256 KiB）小，留出流水余量。
constexpr std::size_t kWriteChunk = 64 * 1024;
// 探测只需要文件头；与 libmagic 封装保持一致。
constexpr std::size_t kProbeBytes = 64 * 1024;

bool is_uuid(const std::string& s) {
  if (s.size() != 36) {
    return false;
  }
  for (std::size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') {
        return false;
      }
    } else if (!std::isxdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  return true;
}

// 实体文件的物理 key：<root>/<id[0:2]>/<id[2:4]>/<lowercase(id)>.<ext>。
std::string entity_key(const std::string& root, const std::string& entity_id,
                       const std::string& extension) {
  std::string id = entity_id;
  std::transform(id.begin(), id.end(), id.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const std::string first = id.substr(0, 2);
  const std::string second = id.substr(2, 2);
  return cat(root, "/", first, "/", second, "/", id, ".", extension);
}

std::string random_hex(std::size_t bytes) {
  static std::mutex mu;
  static std::mt19937_64 rng(std::random_device{}());
  std::lock_guard<std::mutex> lock(mu);
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes * 2);
  for (std::size_t i = 0; i < bytes; ++i) {
    const auto value = static_cast<unsigned>(rng() & 0xffU);
    out.push_back(kHex[value >> 4U]);
    out.push_back(kHex[value & 0x0fU]);
  }
  return out;
}

// 内部线程池只跑 commit 的远端上传/MOVE/写库；create/get/open_writer 同步。
class ThreadPool {
public:
  explicit ThreadPool(std::size_t threads) {
    if (threads == 0) {
      threads = 1;
    }
    for (std::size_t i = 0; i < threads; ++i) {
      workers_.emplace_back([this] { worker_main(); });
    }
  }

  ~ThreadPool() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      stopping_ = true;
    }
    cv_.notify_all();
    for (auto& worker : workers_) {
      if (worker.joinable()) {
        worker.join();
      }
    }
  }

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  bool submit(std::function<void()> task) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) {
        return false;
      }
      tasks_.push_back(std::move(task));
    }
    cv_.notify_one();
    return true;
  }

private:
  void worker_main() {
    for (;;) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [this] { return stopping_ || !tasks_.empty(); });
        if (stopping_ && tasks_.empty()) {
          return;
        }
        task = std::move(tasks_.front());
        tasks_.pop_front();
      }
      task();
    }
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> tasks_;
  std::vector<std::thread> workers_;
  bool stopping_ = false;
};

struct TaskState;
class TaskWriter;

using Clock = std::chrono::steady_clock;

struct TaskState {
  TaskState(std::shared_ptr<io::ICacheFile> cache_file,
            std::shared_ptr<mime::IMimeDetector> detector,
            std::shared_ptr<storage::IUploadable> upload, std::string storage,
            IEntityRepository& repo, std::weak_ptr<ThreadPool> commit_pool,
            std::weak_ptr<ThreadPool> write_pool, std::string entity_hash_dir)
      : cache(std::move(cache_file)), mime_detector(std::move(detector)),
        uploadable(std::move(upload)), storage_id(std::move(storage)), repository(&repo),
        thread_pool(std::move(commit_pool)), write_thread_pool(std::move(write_pool)),
        entity_hash_dir(std::move(entity_hash_dir)) {}

  std::mutex mu;
  std::shared_ptr<io::ICacheFile> cache;
  std::shared_ptr<io::IByteWriter> cache_writer;
  std::shared_ptr<TaskWriter> writer;
  std::shared_ptr<mime::IMimeDetector> mime_detector;
  std::shared_ptr<storage::IUploadable> uploadable;
  std::string task_id;
  std::string storage_id;
  IEntityRepository* repository = nullptr;
  std::weak_ptr<ThreadPool> thread_pool;
  std::weak_ptr<ThreadPool> write_thread_pool;
  std::string entity_hash_dir;

  Sha256 hasher;
  std::uint64_t size = 0;
  std::array<char, kProbeBytes> probe{};
  std::size_t probe_len = 0;
  std::optional<mime::MimeInfo> mime_info;

  bool finished = false;
  bool aborted = false;
  bool commit_started = false;
  bool terminal = false;
  UploadTaskState phase = UploadTaskState::Created;
  std::promise<Result<UploadResult>> promise;
  std::shared_future<Result<UploadResult>> future;

  // 请求体拉取流（write_from 用）
  std::shared_ptr<io::IByteReader> write_reader;
  bool write_started = false;
  bool write_settled = false;
  std::promise<Status> write_promise;
  std::shared_future<Status> write_future;

  // 失败日志里带上已取得的 entity_id；提交线程独占写，其他失败出口只读。
  std::string log_entity_id;
  Clock::time_point created_at = Clock::now();
  Clock::time_point last_active = Clock::now();

  void touch() {
    last_active = Clock::now();
  }
};

class TaskWriter final : public io::IByteWriter {
public:
  explicit TaskWriter(std::weak_ptr<TaskState> state) : state_(std::move(state)) {}

  Result<std::size_t> write(const void* buf, std::size_t len) override {
    auto state = state_.lock();
    if (!state) {
      return err(ErrorCode::Conflict, "上传任务已销毁，不能再写");
    }
    std::lock_guard<std::mutex> lock(state->mu);
    if (state->aborted) {
      return err(ErrorCode::Conflict, "上传任务已中止，不能再写");
    }
    if (state->finished) {
      return err(ErrorCode::InvalidArgument, "缓存文件已完成写入，不能再写");
    }
    if (!state->cache_writer) {
      return err(ErrorCode::Io, "缓存文件已销毁，不能再写");
    }
    auto written = state->cache_writer->write(buf, len);
    if (!written) {
      return written;
    }
    if (*written > 0) {
      Status updated = state->hasher.update(buf, *written);
      if (!updated) {
        return updated.error();
      }
      state->size += *written;

      const std::size_t remaining = kProbeBytes - state->probe_len;
      if (remaining > 0) {
        const std::size_t take = std::min(*written, remaining);
        std::memcpy(state->probe.data() + state->probe_len, buf, take);
        state->probe_len += take;
      }
      state->phase = UploadTaskState::Writing;
      state->touch();
    }
    return written;
  }

  Status finish() override {
    auto state = state_.lock();
    if (!state) {
      return err(ErrorCode::Conflict, "上传任务已销毁，不能完成写入");
    }
    std::lock_guard<std::mutex> lock(state->mu);
    if (state->aborted) {
      return err(ErrorCode::Conflict, "上传任务已中止，不能完成写入");
    }
    if (state->finished) {
      return {};
    }
    if (!state->cache_writer) {
      return err(ErrorCode::Io, "缓存文件已销毁，不能完成写入");
    }
    Status finished = state->cache_writer->finish();
    if (!finished) {
      return finished;
    }
    if (!state->mime_detector) {
      return err(ErrorCode::Internal, "缺少 MIME 探测器");
    }
    auto detected = state->mime_detector->detect(state->probe.data(), state->probe_len);
    if (!detected) {
      return detected.error();
    }
    state->mime_info = std::move(*detected);
    state->finished = true;
    state->phase = UploadTaskState::Written;
    state->touch();
    return {};
  }

private:
  std::weak_ptr<TaskState> state_;
};

// 写 future 只兑现一次；失败时把任务直接作废并清掉缓存。
void settle_write(const std::shared_ptr<TaskState>& state, Status status) {
  std::string failure;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    if (state->write_settled) {
      return;
    }
    state->write_settled = true;
    if (!status) {
      failure = status.error().to_string();
      state->terminal = true;
      state->phase = UploadTaskState::Aborted;
      state->cache.reset();
      state->cache_writer.reset();
      state->writer.reset();
      state->write_reader.reset();
    }
    state->touch();
    state->write_promise.set_value(std::move(status));
  }
  if (!failure.empty()) {
    LOG_WARN << cat("上传任务失败: task_id=", state->task_id, " storage_id=", state->storage_id,
                    " stage=write entity_id=",
                    state->log_entity_id.empty() ? std::string("-") : state->log_entity_id,
                    " error=", failure);
  }
}

// 写池线程：从 reader 拉取请求体，按 TaskWriter 的节奏落缓存。
void run_write(std::shared_ptr<TaskState> state) {
  std::shared_ptr<io::IByteReader> reader;
  std::shared_ptr<io::IByteWriter> writer;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    if (state->aborted || state->write_settled) {
      return; // abort() 已经兑现过 future
    }
    reader = state->write_reader;
    writer = state->writer;
  }

  Status status;
  bool any = false;
  if (!reader || !writer) {
    status = err(ErrorCode::Internal, "上传写流未初始化");
  } else {
    std::vector<char> buffer(kWriteChunk);
    for (;;) {
      auto got = reader->read(buffer.data(), buffer.size());
      if (!got) {
        status = got.error();
        break;
      }
      if (*got == 0) {
        break;
      }
      any = true;
      std::size_t offset = 0;
      while (offset < *got) {
        auto written = writer->write(buffer.data() + offset, *got - offset);
        if (!written) {
          status = written.error();
          break;
        }
        if (*written == 0) {
          status = err(ErrorCode::Io, "缓存写入没有进展");
          break;
        }
        offset += *written;
      }
      if (!status) {
        break;
      }
    }

    if (!status) {
      // 读/写失败，保留原错误
    } else if (!any) {
      status = err(ErrorCode::InvalidArgument, "上传内容为空");
    } else {
      Status finished = writer->finish();
      if (!finished) {
        status = finished.error();
      }
    }
  }

  if (!status && reader) {
    // 中止时也要把连接排空，否则客户端可能卡在发送端
    reader->abort();
  }
  settle_write(state, std::move(status));
}

void complete_task(const std::shared_ptr<TaskState>& state, Result<UploadResult> result,
                   bool success) {
  std::lock_guard<std::mutex> lock(state->mu);
  if (state->terminal) {
    return;
  }
  state->terminal = true;
  state->phase = success ? UploadTaskState::Committed : UploadTaskState::Failed;
  state->cache.reset();
  state->cache_writer.reset();
  state->touch();
  state->promise.set_value(std::move(result));
}

long long elapsed_ms(const TaskState& state) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - state.created_at)
      .count();
}

void log_create_failure(const std::string& storage_id, const Error& error) {
  LOG_WARN << cat("上传任务创建失败: storage_id=", storage_id, " error=", error.to_string());
}

// 失败日志统一从这里出：stage 标出失败发生在哪一步，便于按 task_id 串联排查。
void fail_task(const std::shared_ptr<TaskState>& state, const char* stage, Error error) {
  LOG_WARN << cat(
      "上传任务失败: task_id=", state->task_id, " storage_id=", state->storage_id, " stage=", stage,
      " entity_id=", state->log_entity_id.empty() ? std::string("-") : state->log_entity_id,
      " error=", error.to_string());
  complete_task(state, Result<UploadResult>(std::move(error)), false);
}

// 真正在池线程里跑的部分：缓存 -> 实体记录 -> 直写最终对象 -> 登记位置。
//
// 顺序刻意做成“先拿 entity_id、再直写最终散列路径、最后发布 location”：
// 发布点从文件系统的 MOVE 变成 DB 的 upsert_location。代价是失败/崩溃可能在
// 正式目录留下半截或孤儿对象、在 entities 留下没有任何 location 的实体行；
// 同内容重试会复用同一 entity_id 与同一 final_key 并覆盖，从而自愈。
void run_commit(std::shared_ptr<TaskState> state, std::string mime_type, std::string extension) {
  std::string sha256;
  std::uint64_t size = 0;
  {
    std::lock_guard<std::mutex> lock(state->mu);
    if (state->aborted) {
      LOG_DEBUG << cat("上传任务中止: task_id=", state->task_id, " storage_id=", state->storage_id);
      complete_task(state, Result<UploadResult>(err(ErrorCode::Conflict, "上传任务已中止")), false);
      return;
    }
    auto hex = state->hasher.hex_final();
    if (!hex) {
      fail_task(state, "commit:hash", hex.error());
      return;
    }
    sha256 = *hex;
    size = state->size;
  }

  const std::shared_ptr<storage::IUploadable>& uploadable = state->uploadable;
  const std::string& storage_id = state->storage_id;
  IEntityRepository& repository = *state->repository;

  // 1. 先创建/取得实体记录，拿到 entity_id；独立事务立即提交。
  EntityRef entity;
  {
    Status tx = repository.with_transaction([&](IEntityRepository& tx_repo) -> Status {
      auto created = tx_repo.find_or_create_entity(sha256, size, mime_type);
      if (!created) {
        return created.error();
      }
      entity = *created;
      return {};
    });
    if (!tx) {
      fail_task(state, "commit:entity", tx.error());
      return;
    }
  }
  if (entity.size != size) {
    fail_task(state, "commit:entity",
              err(ErrorCode::Conflict, "同 SHA 实体大小不一致", "", storage_id));
    return;
  }
  state->log_entity_id = entity.entity_id;

  // 2. 同存储已有该内容的位置 -> 直接复用，不碰远端。
  auto existing = repository.find_location_by_sha(storage_id, sha256);
  if (!existing) {
    fail_task(state, "commit:location-check", existing.error());
    return;
  }
  if (*existing) {
    UploadResult result;
    result.action = UploadAction::Reused;
    result.entity_id = **existing;
    result.sha256 = sha256;
    result.size = size;
    LOG_INFO << cat("上传任务完成: task_id=", state->task_id, " storage_id=", storage_id,
                    " action=reused entity_id=", result.entity_id,
                    " size=", std::to_string(result.size),
                    " elapsed_ms=", std::to_string(elapsed_ms(*state)));
    complete_task(state, std::move(result), true);
    return;
  }

  // 3. 直写最终散列路径（无临时对象语义，重试可覆盖残留）。
  const std::string final_key = entity_key(state->entity_hash_dir, entity.entity_id, extension);
  storage::UploadOptions upload_options;
  upload_options.size = size;
  upload_options.overwrite = true;
  upload_options.create_parents = true;

  auto writer = uploadable->open_write(final_key, upload_options);
  if (!writer) {
    fail_task(state, "commit:open-write", writer.error());
    return;
  }

  auto reader_result = state->cache->open_reader();
  if (!reader_result) {
    fail_task(state, "commit:read-cache", reader_result.error());
    return;
  }
  auto reader = reader_result->lock();
  if (!reader) {
    fail_task(state, "commit:read-cache", err(ErrorCode::Io, "缓存读流已失效", "", storage_id));
    return;
  }

  std::array<char, kCopyChunk> buffer{};
  for (;;) {
    auto got = reader->read(buffer.data(), buffer.size());
    if (!got) {
      fail_task(state, "commit:copy", got.error());
      return;
    }
    if (*got == 0) {
      break;
    }
    std::size_t offset = 0;
    while (offset < *got) {
      auto written = (*writer)->write(buffer.data() + offset, *got - offset);
      if (!written) {
        fail_task(state, "commit:copy", written.error());
        return;
      }
      if (*written == 0) {
        fail_task(state, "commit:copy", err(ErrorCode::Io, "最终对象写入没有进展", "", storage_id));
        return;
      }
      offset += *written;
    }
  }
  Status finished = (*writer)->finish();
  if (!finished) {
    fail_task(state, "commit:finish", finished.error());
    return;
  }

  // 4. 发布位置。失败时不删除已写对象，只报错；重试会覆盖并重新登记。
  Status published = repository.upsert_location(entity.entity_id, storage_id, final_key);
  if (!published) {
    fail_task(state, "commit:publish", published.error());
    return;
  }

  UploadResult result;
  result.action = UploadAction::Uploaded;
  result.entity_id = entity.entity_id;
  result.sha256 = sha256;
  result.size = size;
  LOG_INFO << cat("上传任务完成: task_id=", state->task_id, " storage_id=", storage_id,
                  " action=uploaded entity_id=", result.entity_id,
                  " size=", std::to_string(result.size),
                  " elapsed_ms=", std::to_string(elapsed_ms(*state)));
  complete_task(state, std::move(result), true);
}

class FileUploadTask final : public IUploadTask {
public:
  FileUploadTask(std::shared_ptr<TaskState> state) : state_(std::move(state)) {}

  ~FileUploadTask() override {
    (void)abort();
  }

  Result<std::weak_ptr<io::IByteWriter>> open_writer() override {
    std::lock_guard<std::mutex> lock(state_->mu);
    if (state_->aborted) {
      return err(ErrorCode::Conflict, "上传任务已中止");
    }
    if (state_->terminal) {
      return err(ErrorCode::Conflict, "上传任务已结束");
    }
    if (state_->write_started) {
      return err(ErrorCode::Conflict, "上传任务已经以流方式写入");
    }
    if (state_->writer) {
      return err(ErrorCode::Conflict, "上传任务已经打开过写流");
    }
    Status opened = open_cache_writer_locked();
    if (!opened) {
      return opened.error();
    }
    return std::weak_ptr<io::IByteWriter>(state_->writer);
  }

  Result<UploadWriteFuture> write_from(std::shared_ptr<io::IByteReader> reader) override {
    if (!reader) {
      return err(ErrorCode::InvalidArgument, "读取流不能为空");
    }

    std::unique_lock<std::mutex> lock(state_->mu);
    if (state_->aborted) {
      return err(ErrorCode::Conflict, "上传任务已中止");
    }
    if (state_->terminal) {
      return err(ErrorCode::Conflict, "上传任务已结束");
    }
    if (state_->write_started) {
      return err(ErrorCode::Conflict, "上传任务已经以流方式写入");
    }
    if (state_->writer) {
      return err(ErrorCode::Conflict, "上传任务已经打开过写流");
    }
    auto pool = state_->write_thread_pool.lock();
    if (!pool) {
      state_->terminal = true;
      state_->phase = UploadTaskState::Failed;
      state_->cache.reset();
      state_->cache_writer.reset();
      return err(ErrorCode::Internal, "上传写线程池已停止");
    }

    Status opened = open_cache_writer_locked();
    if (!opened) {
      return opened.error();
    }
    state_->write_started = true;
    state_->write_reader = std::move(reader);
    state_->write_future = state_->write_promise.get_future().share();
    auto future = state_->write_future;
    auto state = state_;
    lock.unlock();

    if (!pool->submit([state] { run_write(state); })) {
      settle_write(state, err(ErrorCode::Internal, "上传写线程池已停止"));
    }
    return future;
  }

  Result<std::optional<mime::MimeInfo>> mime_info() override {
    std::lock_guard<std::mutex> lock(state_->mu);
    if (!state_->finished) {
      return std::optional<mime::MimeInfo>{};
    }
    return state_->mime_info;
  }

  Result<UploadFuture> commit() override {
    std::unique_lock<std::mutex> lock(state_->mu);
    if (state_->aborted) {
      return err(ErrorCode::Conflict, "上传任务已中止");
    }
    if (state_->terminal) {
      if (state_->phase == UploadTaskState::Aborted) {
        return err(ErrorCode::Conflict, "上传任务已中止");
      }
      return state_->future;
    }
    if (!state_->finished || !state_->mime_info) {
      return err(ErrorCode::Conflict, "写流尚未完成");
    }
    if (!is_allowed_image_mime(state_->mime_info->mimeType)) {
      return err(ErrorCode::NotSupported, "只接受图片上传", state_->mime_info->mimeType);
    }
    auto extension = extension_for_mime(state_->mime_info->mimeType);
    if (!extension) {
      return extension.error();
    }
    if (state_->commit_started) {
      return state_->future;
    }

    auto pool = state_->thread_pool.lock();
    if (!pool) {
      state_->terminal = true;
      state_->phase = UploadTaskState::Failed;
      state_->cache.reset();
      state_->cache_writer.reset();
      state_->future = state_->promise.get_future().share();
      state_->promise.set_value(Result<UploadResult>(err(ErrorCode::Internal, "上传线程池已停止")));
      return state_->future;
    }

    state_->commit_started = true;
    state_->phase = UploadTaskState::Committing;
    state_->touch();
    state_->future = state_->promise.get_future().share();
    auto future = state_->future;
    auto state = state_;
    const std::string mime_type = state_->mime_info->mimeType;
    const std::string ext = *extension;
    lock.unlock();

    const bool queued =
        pool->submit([state, mime_type, ext] { run_commit(state, mime_type, ext); });
    if (!queued) {
      std::lock_guard<std::mutex> relock(state_->mu);
      if (!state_->terminal) {
        state_->terminal = true;
        state_->phase = UploadTaskState::Failed;
        state_->cache.reset();
        state_->cache_writer.reset();
        state_->promise.set_value(
            Result<UploadResult>(err(ErrorCode::Internal, "上传线程池已停止")));
      }
    }
    return future;
  }

  Status abort() override {
    std::shared_ptr<io::IByteReader> reader;
    std::string task_id;
    std::string storage_id;
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      if (state_->terminal) {
        return {};
      }
      if (state_->commit_started) {
        return err(ErrorCode::Conflict, "提交已开始，不能中止");
      }
      state_->aborted = true;
      state_->terminal = true;
      state_->phase = UploadTaskState::Aborted;
      state_->cache.reset();
      state_->cache_writer.reset();
      state_->writer.reset();
      reader = std::move(state_->write_reader);
      task_id = state_->task_id;
      storage_id = state_->storage_id;
      state_->touch();
      if (state_->write_started && !state_->write_settled) {
        state_->write_settled = true;
        state_->write_promise.set_value(err(ErrorCode::Conflict, "上传任务已中止"));
      }
    }
    // 客户端断连/关停导致的中止是常态噪声，只在 debug 级别留痕。
    LOG_DEBUG << cat("上传任务中止: task_id=", task_id, " storage_id=", storage_id);
    // 唤醒可能阻塞在 read() 里的写线程；不能持锁调用（会 resume 连接）
    if (reader) {
      reader->abort();
    }
    return {};
  }

  UploadTaskState state() const override {
    std::lock_guard<std::mutex> lock(state_->mu);
    return state_->phase;
  }

  Clock::time_point last_active() const {
    std::lock_guard<std::mutex> lock(state_->mu);
    return state_->last_active;
  }

  bool terminal() const {
    std::lock_guard<std::mutex> lock(state_->mu);
    return state_->terminal;
  }

private:
  // 调用方必须持有 state_->mu
  Status open_cache_writer_locked() {
    auto opened = state_->cache->open_writer();
    if (!opened) {
      return opened.error();
    }
    auto cache_writer = opened->lock();
    if (!cache_writer) {
      return err(ErrorCode::Io, "缓存写流已失效");
    }
    state_->cache_writer = std::move(cache_writer);
    state_->writer = std::make_shared<TaskWriter>(state_);
    state_->phase = UploadTaskState::Writing;
    state_->touch();
    return {};
  }

  std::shared_ptr<TaskState> state_;
};

class FileUploadTransaction final : public IUploadTransaction {
public:
  FileUploadTransaction(StorageRegistry& registry, IEntityRepository& repository,
                        std::shared_ptr<mime::IMimeDetector> detector,
                        UploadTransactionOptions options)
      : pool_(std::make_shared<ThreadPool>(options.threads)),
        write_pool_(std::make_shared<ThreadPool>(options.write_threads)), registry_(registry),
        repository_(repository), detector_(std::move(detector)), options_(std::move(options)) {
    sweeper_ = std::thread([this] { sweep_loop(); });
  }

  ~FileUploadTransaction() override {
    shutdown();
  }

  Result<std::string> create(const UploadRequest& request) override {
    if (!is_uuid(request.storage_id)) {
      Error e = err(ErrorCode::InvalidArgument, "storage_id 不是合法 UUID", "", request.storage_id);
      log_create_failure(request.storage_id, e);
      return e;
    }

    auto source = registry_.get(request.storage_id);
    if (!source) {
      log_create_failure(request.storage_id, source.error());
      return source.error();
    }
    auto uploadable = std::dynamic_pointer_cast<storage::IUploadable>(*source);
    if (!uploadable) {
      Error e = err(ErrorCode::NotSupported, "该存储库不支持上传", "", request.storage_id);
      log_create_failure(request.storage_id, e);
      return e;
    }

    auto created = io::FileCache::create(options_.cache_dir, options_.max_bytes);
    if (!created) {
      log_create_failure(request.storage_id, created.error());
      return created.error();
    }
    auto cache = std::shared_ptr<io::ICacheFile>(std::move(*created));

    auto state = std::make_shared<TaskState>(std::move(cache), detector_, std::move(uploadable),
                                             request.storage_id, repository_, pool_, write_pool_,
                                             options_.entity_hash_dir);

    std::string task_id;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) {
        Error e = err(ErrorCode::Internal, "上传服务已关闭");
        log_create_failure(request.storage_id, e);
        return e;
      }
      do {
        task_id = random_hex(16);
      } while (tasks_.find(task_id) != tasks_.end());

      state->task_id = task_id;
      tasks_[task_id] = std::make_shared<FileUploadTask>(std::move(state));
    }
    return task_id;
  }

  Result<std::shared_ptr<IUploadTask>> get(const std::string& task_id) override {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = tasks_.find(task_id);
    if (it == tasks_.end()) {
      return err(ErrorCode::NotFound, "上传任务不存在", "", task_id);
    }
    return std::shared_ptr<IUploadTask>(it->second);
  }

  Result<UploadFuture> commit(const std::string& task_id) override {
    auto task = get(task_id);
    if (!task) {
      return task.error();
    }
    return (*task)->commit();
  }

  Status remove(const std::string& task_id) override {
    std::lock_guard<std::mutex> lock(mu_);
    tasks_.erase(task_id);
    return {};
  }

  void shutdown() override {
    std::vector<std::shared_ptr<FileUploadTask>> tasks;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
      for (const auto& [id, task] : tasks_) {
        tasks.push_back(task);
      }
    }
    LOG_INFO << cat("上传服务关停: 中止 ", std::to_string(tasks.size()), " 个任务");
    cv_.notify_all();
    if (sweeper_.joinable()) {
      sweeper_.join();
    }
    // 先中止任务：唤醒阻塞在 read() 里的写线程，池才能顺利 join
    for (const auto& task : tasks) {
      (void)task->abort();
    }
    std::lock_guard<std::mutex> lock(mu_);
    tasks_.clear();
  }

private:
  void sweep_loop() {
    std::unique_lock<std::mutex> lock(mu_);
    while (!stopping_) {
      cv_.wait_for(lock, options_.sweep_interval, [this] { return stopping_; });
      if (stopping_) {
        return;
      }
      const auto now = Clock::now();
      std::vector<std::pair<std::string, std::shared_ptr<FileUploadTask>>> expired;
      for (const auto& [id, task] : tasks_) {
        const auto idle = now - task->last_active();
        if (task->terminal()) {
          if (idle >= options_.terminal_ttl) {
            expired.emplace_back(id, task);
          }
        } else if (idle >= options_.idle_ttl) {
          expired.emplace_back(id, task);
        }
      }
      for (const auto& [id, task] : expired) {
        if (!task->terminal()) {
          LOG_DEBUG << cat("清理空闲上传任务: task_id=", id);
          (void)task->abort();
        } else {
          LOG_DEBUG << cat("清理已结束上传任务: task_id=", id);
        }
        tasks_.erase(id);
      }
    }
  }

  std::shared_ptr<ThreadPool> pool_;
  std::shared_ptr<ThreadPool> write_pool_;
  StorageRegistry& registry_;
  IEntityRepository& repository_;
  std::shared_ptr<mime::IMimeDetector> detector_;
  UploadTransactionOptions options_;

  std::mutex mu_;
  std::condition_variable cv_;
  bool stopping_ = false;
  std::thread sweeper_;
  std::map<std::string, std::shared_ptr<FileUploadTask>> tasks_;
};

} // namespace

Result<std::unique_ptr<IUploadTransaction>>
make_file_upload_transaction(StorageRegistry& registry, IEntityRepository& repository,
                             std::shared_ptr<mime::IMimeDetector> detector,
                             UploadTransactionOptions options) {
  if (options.cache_dir.empty()) {
    return err(ErrorCode::InvalidArgument, "缓存目录不能为空");
  }
  if (!detector) {
    return err(ErrorCode::InvalidArgument, "缺少 MIME 探测器");
  }
  const std::string& root = options.entity_hash_dir;
  bool root_ok = root.size() > 1 && root.front() == '/' && root.back() != '/';
  if (root_ok) {
    std::size_t i = 1;
    while (i < root.size() && root_ok) {
      const std::size_t slash = root.find('/', i);
      const std::size_t end = (slash == std::string::npos) ? root.size() : slash;
      const std::string seg = root.substr(i, end - i);
      if (seg.empty() || seg == "." || seg == "..") {
        root_ok = false;
      }
      i = end + 1;
    }
  }
  if (!root_ok) {
    return err(ErrorCode::InvalidArgument,
               "entity_hash_dir 必须是以 / 开头、不以 / 结尾且不含 . / .. 的相对路径", "", root);
  }
  return std::unique_ptr<IUploadTransaction>(
      new FileUploadTransaction(registry, repository, std::move(detector), std::move(options)));
}

} // namespace sb::upload

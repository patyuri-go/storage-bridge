#include "scan_job.hpp"

#include "hasher.hpp"
#include "job_worker.hpp"
#include "db/database.hpp"
#include "mime/mime_detector.hpp"
#include "util.hpp"

#include <trantor/utils/Logger.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

namespace sb {

namespace {

constexpr std::size_t kReadChunk = 256 * 1024;
// 与上传侧一致：只把前缀交给 libmagic，更大的内容不会提高判定质量。
constexpr std::size_t kProbeBytes = 64 * 1024;

// 把 key 按 '/' 切成非空段（key 形如 /a/b/c.flac）
std::vector<std::string> key_segments(const std::string& key) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i < key.size()) {
    while (i < key.size() && key[i] == '/') {
      ++i;
    }
    const std::size_t begin = i;
    while (i < key.size() && key[i] != '/') {
      ++i;
    }
    if (i > begin) {
      out.push_back(key.substr(begin, i - begin));
    }
  }
  return out;
}

} // namespace

const char* to_string(ScanMode mode) {
  switch (mode) {
  case ScanMode::Verify:
    return "verify";
  case ScanMode::Full:
  default:
    return "full";
  }
}

std::string two_level_key(const std::string& key) {
  const std::vector<std::string> segs = key_segments(key);
  if (segs.empty()) {
    return {};
  }
  if (segs.size() == 1) {
    return segs[0];
  }
  return cat(segs[segs.size() - 2], "/", segs.back());
}

std::string join_key(const std::string& dir, const std::string& name) {
  if (name.empty()) {
    return dir;
  }
  if (dir.empty() || dir == "/") {
    return cat("/", name);
  }
  return cat(dir, "/", name);
}

// ---------------------------------------------------------------------------
// ScanFileJob

ScanFileJob::ScanFileJob(std::shared_ptr<const ScanContext> ctx, ObjectRef ref, std::string key)
    : ctx_(std::move(ctx)), ref_(std::move(ref)), key_(std::move(key)) {}

std::string ScanFileJob::label() const {
  return cat("scan-file ", redact_uri(ref_.key));
}

Status ScanFileJob::run(JobWorker& worker) {
  if (!ctx_ || !ctx_->source) {
    return err(ErrorCode::Internal, "扫描任务缺少 storage", "", label());
  }
  if (ctx_->db == nullptr) {
    return err(ErrorCode::Internal, "扫描任务缺少 DbPool", "", label());
  }
  if (key_.empty()) {
    return err(ErrorCode::Internal, "扫描任务缺少 key", "", label());
  }
  if (worker.cancelled()) {
    return {};
  }

  // 校验模式：先按「上级目录/文件名」查已有位置，大小一致就直接认定已扫描。
  // 不读内容、不写库；查不到（或大小不一致）就回退成完整扫描。
  if (ctx_->mode == ScanMode::Verify) {
    std::uint64_t size = ref_.size;
    if (size == 0) {
      // files 数组里显式给的文件没有 size（list 出来的才有），补一次 stat
      auto* statable = dynamic_cast<storage::IStatable*>(ctx_->source.get());
      if (statable != nullptr) {
        auto info = statable->stat(ref_.key);
        if (info && !info->is_dir) {
          size = info->size;
        }
      }
    }
    const std::string probe = two_level_key(key_);
    if (!probe.empty() && size > 0) {
      auto matched = ctx_->db->submit([this, &probe, size](IDatabase& db) {
        return db.location_matches_size(ctx_->source->id(), probe,
                                        static_cast<long long>(size));
      }).get();
      if (!matched) {
        return matched.error();
      }
      if (*matched) {
        LOG_DEBUG << cat("job scan-file verify 命中，跳过: ", probe, " size=", std::to_string(size),
                         " (", redact_uri(ref_.key), ")");
        return {};
      }
    }
  }

  auto* readable = dynamic_cast<storage::IReadable*>(ctx_->source.get());
  if (readable == nullptr) {
    return err(ErrorCode::NotSupported, "该存储库不支持读取文件", "", key_);
  }
  if (!ctx_->mime_detector) {
    return err(ErrorCode::InvalidArgument, "ScanContext.mime_detector 不能为空");
  }
  auto reader = readable->open(ref_.key);
  if (!reader) {
    return reader.error();
  }

  // 读完整内容算哈希，同时统计真实字节数（entities.size 用它），
  // 并把前缀攒给 libmagic 按内容探测真实 MIME。
  Sha256 hasher;
  std::vector<char> buf(kReadChunk);
  std::vector<char> probe;
  probe.reserve(kProbeBytes);
  mime::MimeInfo mime_info;
  bool mime_detected = false;

  auto detect_mime = [&]() -> Status {
    auto detected = ctx_->mime_detector->detect(probe.data(), probe.size());
    if (!detected) {
      LOG_WARN << cat("job scan-file MIME 探测失败: ", redact_uri(ref_.key), " -> ",
                       detected.error().to_string());
      return detected.error();
    }
    mime_info = std::move(*detected);
    mime_detected = true;
    return {};
  };

  std::uint64_t total = 0;
  std::int64_t offset = 0;
  for (;;) {
    auto got = (*reader)->read_at(offset, buf.data(), buf.size());
    if (!got) {
      return got.error();
    }
    if (*got == 0) {
      break;
    }
    if (worker.cancelled()) {
      return {}; // 关闭中：丢弃这一轮，不写库
    }
    if (probe.size() < kProbeBytes) {
      const std::size_t take = std::min(kProbeBytes - probe.size(), *got);
      probe.insert(probe.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(take));
      if (probe.size() == kProbeBytes) {
        // 大文件攒满前缀就判型：探测器异常时不必把整个文件读完。
        if (Status st = detect_mime(); !st) {
          return st;
        }
      }
    }
    if (Status st = hasher.update(buf.data(), *got); !st) {
      return st;
    }
    offset += static_cast<std::int64_t>(*got);
    total += static_cast<std::uint64_t>(*got);
  }

  if (!mime_detected) {
    if (Status st = detect_mime(); !st) {
      return st;
    }
  }

  auto hex = hasher.hex_final();
  if (!hex) {
    return hex.error();
  }

  if (worker.cancelled()) {
    return {};
  }

  std::string mime_type = std::move(mime_info.mimeType);
  auto outcome = ctx_->db->submit([this, &hex, total, mime_type](IDatabase& db) {
    return db.record_file(ctx_->source->id(), key_, *hex, static_cast<long long>(total),
                          mime_type);
  }).get();
  if (!outcome) {
    LOG_WARN << cat("job scan-file 添加失败: ", key_, " -> ", outcome.error().to_string());
  }

  LOG_DEBUG << cat("job scan-file ", redact_uri(ref_.key), " sha256=", *hex,
                   " size=", std::to_string(total), " -> ",
                   to_string(outcome ? outcome->action : LocationAction::Skipped));
  return {};
}

// ---------------------------------------------------------------------------
// ScanFolderJob

ScanFolderJob::ScanFolderJob(std::shared_ptr<const ScanContext> ctx, std::string folder_key)
    : ctx_(std::move(ctx)), key_(std::move(folder_key)) {}

std::string ScanFolderJob::label() const {
  return cat("scan-folder ", redact_uri(key_));
}

Status ScanFolderJob::run(JobWorker& worker) {
  yield_ = false;
  if (!ctx_ || !ctx_->source) {
    return err(ErrorCode::Internal, "扫描任务缺少 storage", "", label());
  }
  if (worker.cancelled()) {
    return {};
  }

  auto* listable = dynamic_cast<storage::IListable*>(ctx_->source.get());
  if (listable == nullptr) {
    return err(ErrorCode::NotSupported, "该存储库不支持列目录", "", key_);
  }

  // 第一步：只列一次目录，结果留在 pending_
  if (!listed_) {
    pending_.clear();
    cursor_ = 0;
    Status listed = listable->list(key_, [this](const ObjectRef& ref) -> Status {
      if (!ref.name.empty()) {
        pending_.push_back(ref);
      }
      return {};
    });
    if (!listed) {
      return listed;
    }
    listed_ = true;
    if (pending_.empty()) {
      LOG_DEBUG << cat("job scan-folder ", redact_uri(key_), " -> 0 files, 0 dirs");
    }
  }

  if (worker.cancelled()) {
    return {};
  }

  if (cursor_ >= pending_.size()) {
    LOG_DEBUG << cat("job scan-folder ", redact_uri(key_), " -> ", std::to_string(files_),
                     " files, ", std::to_string(dirs_), " dirs");
    return {};
  }

  // 第二步：一次只提交一个子任务
  const ObjectRef ref = pending_[cursor_];
  const std::string child_key = join_key(key_, ref.name);
  Result<std::unique_ptr<Job>> child = ref.is_dir
                                           ? make_scan_folder_job(ctx_, child_key)
                                           : make_scan_file_job(ctx_, ref, child_key);
  if (!child) {
    // 单个子项建不出来（基本不会发生）就跳过它，别让整个目录失败
    LOG_WARN << cat("job scan-folder 跳过子项 ", child_key, ": ", child.error().to_string());
    ++cursor_;
    if (cursor_ < pending_.size()) {
      yield_ = true;
    }
    return {};
  }

  if (Status st = worker.spawn(std::move(*child)); !st) {
    if (st.error().code == ErrorCode::Busy) {
      // 队列满：保存现场，等队列消化掉再来。稍等一会儿，避免几个目录任务空转。
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      yield_ = true;
      return {};
    }
    return st;
  }

  ++cursor_;
  if (ref.is_dir) {
    ++dirs_;
  } else {
    ++files_;
  }

  // 让出执行权：文件任务优先，下次再回来接着提交
  if (cursor_ < pending_.size()) {
    yield_ = true;
  }
  return {};
}

// ---------------------------------------------------------------------------
// 入口

Result<std::unique_ptr<Job>> make_scan_folder_job(std::shared_ptr<const ScanContext> ctx,
                                                  std::string folder_key) {
  if (!ctx || !ctx->source) {
    return err(ErrorCode::InvalidArgument, "ScanContext.source 不能为空");
  }
  std::string key = trim(std::move(folder_key));
  if (key.empty()) {
    return err(ErrorCode::InvalidArgument, "folder_key 不能为空");
  }
  return std::unique_ptr<Job>(new ScanFolderJob(std::move(ctx), std::move(key)));
}

Result<std::unique_ptr<Job>> make_scan_file_job(std::shared_ptr<const ScanContext> ctx,
                                                ObjectRef ref, std::string file_key) {
  if (!ctx || !ctx->source) {
    return err(ErrorCode::InvalidArgument, "ScanContext.source 不能为空");
  }
  if (!ctx->mime_detector) {
    return err(ErrorCode::InvalidArgument, "ScanContext.mime_detector 不能为空");
  }

  std::string key = trim(std::move(file_key));
  if (key.empty()) {
    if (ref.name.empty()) {
      return err(ErrorCode::InvalidArgument, "file_key 不能为空");
    }
    key = cat("/", ref.name);
  }
  return std::unique_ptr<Job>(new ScanFileJob(std::move(ctx), std::move(ref), std::move(key)));
}

} // namespace sb

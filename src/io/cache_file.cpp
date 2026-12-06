#include "io/cache_file.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace sb::io {
namespace {

class CacheReader final : public IByteReader {
public:
  explicit CacheReader(int fd) : fd_(fd) {}

  ~CacheReader() override {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  Result<std::size_t> read(void* buf, std::size_t len) override {
    if (len == 0) {
      return 0;
    }
    if (buf == nullptr) {
      return err(ErrorCode::InvalidArgument, "读取缓冲区为空");
    }
    if (offset_ > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
      return err(ErrorCode::Io, "缓存文件读取偏移超出范围");
    }

    const std::size_t max_read =
        static_cast<std::size_t>(std::numeric_limits<ssize_t>::max());
    std::size_t done = 0;
    while (done < len) {
      const std::size_t want = std::min(len - done, max_read);
      const ssize_t n =
          ::pread(fd_, static_cast<char*>(buf) + done, want, static_cast<off_t>(offset_));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return err(ErrorCode::Io, "读取缓存文件失败", std::strerror(errno));
      }
      if (n == 0) {
        break;
      }
      done += static_cast<std::size_t>(n);
      offset_ += static_cast<std::uint64_t>(n);
    }
    return done;
  }

private:
  int fd_ = -1;
  std::uint64_t offset_ = 0;
};

} // namespace

struct FileCache::Impl {
  int fd = -1;
  std::filesystem::path path;
  std::optional<std::uint64_t> max_bytes;
  std::uint64_t size = 0;
  bool finished = false;
  std::shared_ptr<Writer> writer;
  std::vector<std::shared_ptr<IByteReader>> readers;

  ~Impl();

  Result<std::size_t> write(const void* buf, std::size_t len) {
    if (finished) {
      return err(ErrorCode::InvalidArgument, "缓存文件已完成写入，不能再写");
    }
    if (len == 0) {
      return 0;
    }
    if (buf == nullptr) {
      return err(ErrorCode::InvalidArgument, "写入缓冲区为空");
    }
    if (max_bytes) {
      const std::uint64_t limit = *max_bytes;
      if (size > limit || static_cast<std::uint64_t>(len) > limit - size) {
        return err(ErrorCode::InvalidArgument, "超过缓存文件大小上限",
                   "已写入 " + std::to_string(size) + " 字节，本次 " +
                       std::to_string(len) + " 字节，上限 " + std::to_string(limit) + " 字节");
      }
    }

    std::size_t done = 0;
    while (done < len) {
      const ssize_t n =
          ::write(fd, static_cast<const char*>(buf) + done, len - done);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return err(ErrorCode::Io, "写入缓存文件失败", std::strerror(errno));
      }
      if (n == 0) {
        return err(ErrorCode::Io, "写入缓存文件失败", "write 返回 0");
      }
      done += static_cast<std::size_t>(n);
      size += static_cast<std::uint64_t>(n);
    }
    return done;
  }

  Status finish() {
    if (finished) {
      return {};
    }
    finished = true;
    if (fd < 0) {
      return {};
    }
    const int closing = std::exchange(fd, -1);
    if (::close(closing) != 0) {
      return err(ErrorCode::Io, "关闭缓存文件失败", std::strerror(errno));
    }
    return {};
  }
};

class FileCache::Writer final : public IByteWriter {
public:
  explicit Writer(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

  Result<std::size_t> write(const void* buf, std::size_t len) override {
    auto impl = impl_.lock();
    if (!impl) {
      return err(ErrorCode::Conflict, "缓存文件已销毁，不能再写");
    }
    return impl->write(buf, len);
  }

  Status finish() override {
    auto impl = impl_.lock();
    if (!impl) {
      return err(ErrorCode::Conflict, "缓存文件已销毁，不能完成写入");
    }
    return impl->finish();
  }

private:
  std::weak_ptr<Impl> impl_;
};

FileCache::Impl::~Impl() {
  readers.clear();
  writer.reset();
  if (fd >= 0) {
    ::close(fd);
  }
  if (!path.empty()) {
    ::unlink(path.c_str());
  }
}

Result<std::unique_ptr<ICacheFile>> FileCache::create(
    const std::filesystem::path& dir, std::optional<std::uint64_t> max_bytes) {
  std::error_code ec;
  if (dir.empty() || !std::filesystem::is_directory(dir, ec)) {
    return err(ErrorCode::Io, "缓存目录不可用",
               ec ? ec.message() : std::string("路径不是目录"), dir.string());
  }

  std::string pattern = (dir / "sb-cache-XXXXXX").string();
  std::vector<char> name(pattern.begin(), pattern.end());
  name.push_back('\0');

  // Impl 先接管生命周期：后续任何一步失败都会关闭并删除临时文件。
  auto impl = std::make_shared<Impl>();
  const int fd = ::mkstemp(name.data());
  if (fd < 0) {
    return err(ErrorCode::Io, "创建缓存文件失败", std::strerror(errno), dir.string());
  }
  const int flags = ::fcntl(fd, F_GETFD);
  if (flags >= 0) {
    ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  }

  impl->fd = fd;
  impl->path = std::filesystem::path(name.data());
  impl->max_bytes = max_bytes;
  return std::unique_ptr<ICacheFile>(new FileCache(std::move(impl)));
}

FileCache::FileCache(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

FileCache::~FileCache() = default;

Result<std::weak_ptr<IByteWriter>> FileCache::open_writer() {
  if (impl_->finished) {
    return err(ErrorCode::Conflict, "缓存文件已完成写入，不能再次打开写流");
  }
  if (!impl_->writer) {
    impl_->writer = std::make_shared<Writer>(impl_);
  }
  return std::weak_ptr<IByteWriter>(impl_->writer);
}

Result<std::weak_ptr<IByteReader>> FileCache::open_reader() {
  if (!impl_->finished) {
    return err(ErrorCode::Conflict, "缓存文件尚未完成写入");
  }

  int flags = O_RDONLY;
#ifdef O_CLOEXEC
  flags |= O_CLOEXEC;
#endif
  const int fd = ::open(impl_->path.c_str(), flags);
  if (fd < 0) {
    return err(ErrorCode::Io, "打开缓存文件失败", std::strerror(errno));
  }

  auto reader = std::make_shared<CacheReader>(fd);
  impl_->readers.push_back(reader);
  return std::weak_ptr<IByteReader>(reader);
}

std::uint64_t FileCache::size() const {
  return impl_->size;
}

} // namespace sb::io

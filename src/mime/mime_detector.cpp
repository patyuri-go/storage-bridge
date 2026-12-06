#include "mime/mime_detector.hpp"

#include "util.hpp"

#include <magic.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sb::mime {

namespace {

// 只把文件头交给 libmagic；更大的内容不会提高类型判定质量。
constexpr std::size_t kMaxProbeBytes = 64 * 1024;

std::string magic_error_text(magic_t cookie) {
  const char* text = magic_error(cookie);
  return text != nullptr ? text : "unknown libmagic error";
}

std::string normalize_mime(std::string text) {
  text = to_lower(trim(std::move(text)));
  if (text == "application/x-empty" || text == "inode/x-empty") {
    return "application/octet-stream";
  }
  return text;
}

bool valid_extension_char(char c) {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.';
}

void append_extension(std::vector<std::string>& out, std::string ext) {
  ext = to_lower(trim(std::move(ext)));
  while (!ext.empty() && ext.front() == '.') {
    ext.erase(ext.begin());
  }
  if (ext.empty() || ext == "???" || ext == "?") {
    return;
  }
  if (!std::all_of(ext.begin(), ext.end(), valid_extension_char)) {
    return;
  }
  if (std::find(out.begin(), out.end(), ext) == out.end()) {
    out.push_back(std::move(ext));
  }
}

// libmagic 的 MAGIC_EXTENSION 返回 '/' 分隔的列表；未知时可能是 "???"。
std::vector<std::string> parse_extensions(const char* raw) {
  std::vector<std::string> out;
  if (raw == nullptr) {
    return out;
  }
  const std::string text(raw);
  std::size_t begin = 0;
  while (begin <= text.size()) {
    const std::size_t slash = text.find('/', begin);
    const std::size_t end = (slash == std::string::npos) ? text.size() : slash;
    append_extension(out, text.substr(begin, end - begin));
    if (slash == std::string::npos) {
      break;
    }
    begin = slash + 1;
  }
  return out;
}

// libmagic 的扩展名库并不覆盖所有 MIME（例如 flac、text/plain 常返回 "???"），
// 用常用类型表补足；libmagic 已给出的扩展名保持在前。
const std::vector<std::string>& fallback_extensions(const std::string& mime) {
  static const std::unordered_map<std::string, std::vector<std::string>> kTable = {
      {"application/octet-stream", {"bin"}},
      {"text/plain", {"txt", "text", "log", "asc"}},
      {"text/html", {"html", "htm"}},
      {"text/css", {"css"}},
      {"text/csv", {"csv"}},
      {"text/javascript", {"js", "mjs"}},
      {"application/json", {"json"}},
      {"application/xml", {"xml"}},
      {"application/pdf", {"pdf"}},
      {"application/epub+zip", {"epub"}},
      {"application/zip", {"zip"}},
      {"application/x-7z-compressed", {"7z"}},
      {"application/vnd.rar", {"rar"}},
      {"application/gzip", {"gz"}},
      {"application/x-tar", {"tar"}},
      {"image/jpeg", {"jpg", "jpeg", "jpe"}},
      {"image/png", {"png"}},
      {"image/gif", {"gif"}},
      {"image/webp", {"webp"}},
      {"image/bmp", {"bmp"}},
      {"image/tiff", {"tif", "tiff"}},
      {"image/svg+xml", {"svg"}},
      {"audio/flac", {"flac"}},
      {"audio/mpeg", {"mp3", "mp2"}},
      {"audio/mp4", {"m4a", "mp4"}},
      {"audio/aac", {"aac"}},
      {"audio/ogg", {"ogg", "oga"}},
      {"audio/opus", {"opus"}},
      {"audio/wav", {"wav"}},
      {"audio/x-wav", {"wav"}},
      {"audio/x-ape", {"ape"}},
      {"audio/x-wavpack", {"wv"}},
      {"audio/x-dsf", {"dsf"}},
      {"audio/x-dff", {"dff"}},
      {"application/x-cue", {"cue"}},
      {"video/mp4", {"mp4"}},
      {"video/x-matroska", {"mkv"}},
      {"video/x-msvideo", {"avi"}},
      {"video/webm", {"webm"}},
      {"video/quicktime", {"mov"}},
  };
  static const std::vector<std::string> kEmpty;
  const auto it = kTable.find(mime);
  return it == kTable.end() ? kEmpty : it->second;
}

} // namespace

struct LibmagicMimeDetector::Impl {
  magic_t mime = nullptr;
  magic_t extension = nullptr;
  std::mutex mu;

  ~Impl() {
    if (mime != nullptr) {
      magic_close(mime);
    }
    if (extension != nullptr) {
      magic_close(extension);
    }
  }

  // reader 版与 buffer 版共用：把前缀字节交给 libmagic 并归一结果。
  Result<MimeInfo> detect(const void* data, std::size_t len) {
    if (len == 0) {
      MimeInfo info;
      info.mimeType = "application/octet-stream";
      info.extensions = fallback_extensions(info.mimeType);
      return info;
    }

    std::lock_guard<std::mutex> lock(mu);
    const char* raw_mime = magic_buffer(mime, data, len);
    if (raw_mime == nullptr) {
      return err(ErrorCode::Internal, "MIME 探测失败", magic_error_text(mime));
    }

    std::string type = normalize_mime(raw_mime);
    if (type.empty() || type.find('/') == std::string::npos) {
      return err(ErrorCode::Internal, "MIME 探测结果不合法", type);
    }

    const char* raw_extensions = magic_buffer(extension, data, len);
    std::vector<std::string> extensions = parse_extensions(raw_extensions);
    for (const auto& ext : fallback_extensions(type)) {
      append_extension(extensions, ext);
    }

    MimeInfo info;
    info.mimeType = std::move(type);
    info.extensions = std::move(extensions);
    return info;
  }
};

LibmagicMimeDetector::LibmagicMimeDetector(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

LibmagicMimeDetector::~LibmagicMimeDetector() = default;

Result<std::unique_ptr<LibmagicMimeDetector>> LibmagicMimeDetector::create() {
  magic_t mime = magic_open(MAGIC_MIME_TYPE | MAGIC_ERROR);
  if (mime == nullptr) {
    return err(ErrorCode::Internal, "初始化 libmagic 失败", "magic_open 返回空");
  }
  if (magic_load(mime, nullptr) != 0) {
    const std::string detail = magic_error_text(mime);
    magic_close(mime);
    return err(ErrorCode::Internal, "加载 libmagic 数据库失败", detail);
  }

  magic_t extension = magic_open(MAGIC_EXTENSION | MAGIC_ERROR);
  if (extension == nullptr) {
    magic_close(mime);
    return err(ErrorCode::Internal, "初始化 libmagic 失败", "magic_open 返回空");
  }
  if (magic_load(extension, nullptr) != 0) {
    const std::string detail = magic_error_text(extension);
    magic_close(extension);
    magic_close(mime);
    return err(ErrorCode::Internal, "加载 libmagic 数据库失败", detail);
  }

  auto impl = std::make_unique<Impl>();
  impl->mime = mime;
  impl->extension = extension;
  return std::unique_ptr<LibmagicMimeDetector>(
      new LibmagicMimeDetector(std::move(impl)));
}

Result<MimeInfo> LibmagicMimeDetector::detect(io::IByteReader& reader) {
  std::array<char, kMaxProbeBytes> buffer{};
  std::size_t total = 0;
  while (total < buffer.size()) {
    auto got = reader.read(buffer.data() + total, buffer.size() - total);
    if (!got) {
      return got.error();
    }
    if (*got == 0) {
      break;
    }
    if (*got > buffer.size() - total) {
      return err(ErrorCode::Internal, "MIME 探测读取越界", "reader 返回的字节数超过请求长度");
    }
    total += *got;
  }

  return impl_->detect(buffer.data(), total);
}

Result<MimeInfo> LibmagicMimeDetector::detect(const void* data, std::size_t len) {
  if (data == nullptr && len > 0) {
    return err(ErrorCode::InvalidArgument, "MIME 探测缓冲区为空");
  }
  return impl_->detect(data, len);
}

} // namespace sb::mime

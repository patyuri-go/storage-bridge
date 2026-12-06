#include "upload/mime.hpp"

#include "util.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>

namespace sb::upload {

namespace {

bool valid_token_char(char c) {
  if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
    return true;
  }
  switch (c) {
  case '!':
  case '#':
  case '$':
  case '%':
  case '&':
  case '\'':
  case '*':
  case '+':
  case '-':
  case '.':
  case '^':
  case '_':
  case '`':
  case '|':
  case '~':
    return true;
  default:
    return false;
  }
}

bool valid_mime(const std::string& mime) {
  const std::size_t slash = mime.find('/');
  if (slash == std::string::npos || slash == 0 || slash + 1 >= mime.size()) {
    return false;
  }
  if (mime.find('/', slash + 1) != std::string::npos) {
    return false;
  }
  return std::all_of(mime.begin(), mime.end(),
                     [](char c) { return c == '/' || valid_token_char(c); });
}

bool valid_extension(const std::string& ext) {
  if (ext.empty() || ext.size() > 16) {
    return false;
  }
  return std::all_of(ext.begin(), ext.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
  });
}

const std::unordered_map<std::string, std::string>& extension_table() {
  static const std::unordered_map<std::string, std::string> table = {
      {"application/octet-stream", "bin"},
      {"text/plain", "txt"},
      {"text/html", "html"},
      {"text/css", "css"},
      {"text/csv", "csv"},
      {"text/javascript", "js"},
      {"application/json", "json"},
      {"application/xml", "xml"},
      {"application/pdf", "pdf"},
      {"application/epub+zip", "epub"},
      {"application/zip", "zip"},
      {"application/x-7z-compressed", "7z"},
      {"application/vnd.rar", "rar"},
      {"application/gzip", "gz"},
      {"application/x-tar", "tar"},
      {"image/jpeg", "jpg"},
      {"image/png", "png"},
      {"image/gif", "gif"},
      {"image/webp", "webp"},
      {"image/bmp", "bmp"},
      {"image/tiff", "tif"},
      {"image/svg+xml", "svg"},
      {"audio/flac", "flac"},
      {"audio/mpeg", "mp3"},
      {"audio/mp4", "m4a"},
      {"audio/aac", "aac"},
      {"audio/ogg", "ogg"},
      {"audio/opus", "opus"},
      {"audio/wav", "wav"},
      {"audio/x-wav", "wav"},
      {"audio/x-ape", "ape"},
      {"audio/x-wavpack", "wv"},
      {"audio/x-dsf", "dsf"},
      {"audio/x-dff", "dff"},
      {"application/x-cue", "cue"},
      {"video/mp4", "mp4"},
      {"video/x-matroska", "mkv"},
      {"video/x-msvideo", "avi"},
      {"video/webm", "webm"},
      {"video/quicktime", "mov"},
  };
  return table;
}

} // namespace

Result<std::string> normalize_mime(const std::string& raw) {
  std::string mime = to_lower(trim(raw));
  const std::size_t semicolon = mime.find(';');
  if (semicolon != std::string::npos) {
    mime = trim(mime.substr(0, semicolon));
  }
  if (mime.empty()) {
    return err(ErrorCode::InvalidArgument, "MIME 类型为空");
  }
  if (!valid_mime(mime)) {
    return err(ErrorCode::InvalidArgument, "MIME 类型不合法", mime);
  }
  return mime;
}

Result<std::string> extension_for_mime(const std::string& mime) {
  auto normalized = normalize_mime(mime);
  if (!normalized) {
    return normalized.error();
  }
  const auto it = extension_table().find(*normalized);
  if (it == extension_table().end()) {
    return err(ErrorCode::InvalidArgument, "未知 MIME 类型，无法确定扩展名", *normalized);
  }
  if (!valid_extension(it->second)) {
    return err(ErrorCode::Internal, "MIME 扩展名映射不合法", it->second, *normalized);
  }
  return it->second;
}

bool is_allowed_image_mime(const std::string& mime) {
  static const std::unordered_map<std::string, bool> kAllowed = {
      {"image/jpeg", true}, {"image/png", true},  {"image/gif", true},
      {"image/webp", true}, {"image/bmp", true},  {"image/tiff", true},
  };
  return kAllowed.find(mime) != kAllowed.end();
}

} // namespace sb::upload

#include "storage/webdav/source.hpp"

#include "result.hpp"
#include "storage/webdav/config.hpp"
#include "storage/webdav/transport.hpp"
#include "util.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace sb::storage::webdav {
namespace {

// "http://h/a/b/" -> "b"（输入保持百分号编码，返回仍编码，调用方决定是否解码）
std::string last_segment(const std::string& path) {
  std::string s = path;
  while (!s.empty() && s.back() == '/') {
    s.pop_back();
  }
  const auto slash = s.find_last_of('/');
  return (slash == std::string::npos) ? s : s.substr(slash + 1);
}

std::string without_trailing_slash(const std::string& path) {
  std::string s = path;
  while (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

// PROPFIND 返回的 href 是百分号编码，请求 path 是原始字符，先解码再比。
bool same_path(const std::string& lhs, const std::string& rhs) {
  return percentDecode(without_trailing_slash(lhs)) == percentDecode(without_trailing_slash(rhs));
}

std::string join_key(const std::string& parent, const std::string& name) {
  if (parent == "/") {
    return cat("/", name);
  }
  return cat(parent, "/", name);
}

std::string header_value(const std::map<std::string, std::string>& headers,
                         const std::string& key) {
  const auto it = headers.find(key);
  return it == headers.end() ? std::string() : it->second;
}

std::optional<std::int64_t> parse_size(const std::string& text) {
  const std::string s = trim(text);
  if (s.empty()) {
    return std::nullopt;
  }
  std::int64_t value = 0;
  const char* begin = s.data();
  const char* end = s.data() + s.size();
  const auto result = std::from_chars(begin, end, value);
  if (result.ec != std::errc() || result.ptr != end || value < 0) {
    return std::nullopt;
  }
  return value;
}

// 200 看 Content-Length；206 的 Content-Length 只是分片长度，必须看
// Content-Range 的 total。取不到时返回 nullopt，调用方回退 stat()。
std::optional<std::int64_t> response_size(int status,
                                          const std::map<std::string, std::string>& headers) {
  if (status == 200) {
    return parse_size(header_value(headers, "content-length"));
  }
  if (status == 206) {
    const std::string range = header_value(headers, "content-range");
    const auto slash = range.rfind('/');
    if (slash == std::string::npos) {
      return std::nullopt;
    }
    return parse_size(range.substr(slash + 1));
  }
  return std::nullopt;
}

webdav::ClientOptions webdav_options(const Options& opts);

// 顺序流：包装 webdav::Stream，处理服务器忽略 Range 时的前导丢弃。
class WebDavStream final : public storage::ISizedStream {
public:
  WebDavStream(webdav::Stream stream, std::int64_t skip, std::optional<std::int64_t> total_size,
               std::string context)
      : stream_(std::move(stream)), skip_(skip), total_size_(total_size),
        context_(std::move(context)) {}

  ~WebDavStream() override {
    stream_.reset();
  }

  std::optional<std::int64_t> total_size() const override {
    return total_size_;
  }

  Result<std::size_t> read(void* buf, std::size_t len) override {
    if (len == 0) {
      return std::size_t{0};
    }
    if (!discard_skip()) {
      return std::size_t{0};
    }
    const long long n = stream_.read(static_cast<char*>(buf), len);
    if (n < 0) {
      return err(ErrorCode::Storage, "读取失败（连接中断）", "", context_);
    }
    return static_cast<std::size_t>(n);
  }

  Result<std::int64_t> skip(std::int64_t n) override {
    if (n < 0) {
      return err(ErrorCode::InvalidArgument, "skip 不能为负", "", context_);
    }
    std::int64_t total = 0;
    char scratch[8192];
    while (total < n) {
      // 先丢掉服务器忽略 Range 时留下的前导字节。
      if (skip_ > 0) {
        const std::int64_t want = std::min<std::int64_t>(skip_, n - total);
        const long long got = stream_.read(scratch, static_cast<std::size_t>(want));
        if (got < 0) {
          return err(ErrorCode::Storage, "跳过失败（连接中断）", "", context_);
        }
        if (got == 0) {
          return total;
        }
        skip_ -= got;
        total += got;
        continue;
      }

      const std::int64_t want =
          std::min<std::int64_t>(n - total, static_cast<std::int64_t>(sizeof(scratch)));
      const long long got = stream_.read(scratch, static_cast<std::size_t>(want));
      if (got < 0) {
        return err(ErrorCode::Storage, "跳过失败（连接中断）", "", context_);
      }
      if (got == 0) {
        return total;
      }
      total += got;
    }
    return total;
  }

private:
  // 返回 false 表示在丢弃阶段遇到 EOF。
  bool discard_skip() {
    char scratch[8192];
    while (skip_ > 0) {
      const std::int64_t want =
          std::min<std::int64_t>(skip_, static_cast<std::int64_t>(sizeof(scratch)));
      const long long got = stream_.read(scratch, static_cast<std::size_t>(want));
      if (got <= 0) {
        skip_ = 0;
        return false;
      }
      skip_ -= got;
    }
    return true;
  }

  webdav::Stream stream_;
  std::int64_t skip_ = 0;
  std::optional<std::int64_t> total_size_;
  std::string context_;
};

// 随机读取句柄：顺序读复用连接，跳跃读重新发 Range。
class WebDavReader final : public storage::IObjectReader {
public:
  WebDavReader(webdav::Url base, std::string path, Options opts,
               std::shared_ptr<webdav::IWebDavClient> client, std::string context)
      : base_(std::move(base)), path_(std::move(path)), opts_(std::move(opts)),
        client_(std::move(client)), context_(std::move(context)) {}

  ~WebDavReader() override {
    stream_.reset();
  }

  Result<std::size_t> read_at(std::int64_t offset, void* buf, std::size_t len) override {
    if (len == 0) {
      return std::size_t{0};
    }
    if (offset < 0) {
      return err(ErrorCode::InvalidArgument, "offset 不能为负", "", context_);
    }
    if (!stream_.read || offset != pos_) {
      auto opened = open_stream(offset);
      if (!opened) {
        return opened.error();
      }
    }

    auto* out = static_cast<char*>(buf);
    std::size_t total = 0;
    char scratch[8192];
    while (total < len) {
      while (skip_ > 0) {
        const std::int64_t want =
            std::min<std::int64_t>(skip_, static_cast<std::int64_t>(sizeof(scratch)));
        const long long got = stream_.read(scratch, static_cast<std::size_t>(want));
        if (got < 0) {
          return err(ErrorCode::Storage, "读取失败（连接中断）", "", context_);
        }
        if (got == 0) {
          return total;
        }
        skip_ -= got;
      }

      const long long got = stream_.read(out + total, len - total);
      if (got < 0) {
        return err(ErrorCode::Storage, "读取失败（连接中断）", "", context_);
      }
      if (got == 0) {
        break;
      }
      total += static_cast<std::size_t>(got);
      pos_ += got;
    }
    return total;
  }

private:
  Status open_stream(std::int64_t offset) {
    stream_.reset();
    skip_ = 0;
    pos_ = offset;

    std::vector<std::string> extra;
    if (offset > 0) {
      extra.push_back(cat("Range: bytes=", std::to_string(offset), "-"));
    }

    stream_ = client_->open_stream(base_, path_, extra, webdav_options(opts_));
    if (stream_.status == 0) {
      return err(ErrorCode::Network, "下载请求失败（无法连接或不完整响应）", "", context_);
    }
    if (stream_.status != 200 && stream_.status != 206) {
      return err(ErrorCode::Storage, "下载失败", cat("HTTP ", std::to_string(stream_.status)),
                 context_);
    }
    if (stream_.status == 200 && offset > 0) {
      skip_ = offset;
      pos_ = 0;
    }
    return {};
  }

  webdav::Url base_;
  std::string path_;
  Options opts_;
  std::shared_ptr<webdav::IWebDavClient> client_;
  std::string context_;
  webdav::Stream stream_;
  std::int64_t pos_ = 0;
  std::int64_t skip_ = 0;
};

webdav::ClientOptions client_options(const Options& opts) {
  webdav::ClientOptions out;
  out.timeout = opts.timeout > 0 ? opts.timeout : 60;
  out.ssl_verify = opts.ssl_verify;
  out.user_agent = opts.user_agent;
  return out;
}

webdav::ClientOptions webdav_options(const Options& opts) {
  return client_options(opts);
}

// 把请求体的 key 拆成父目录（不含结尾斜杠），根目录返回 "/"。
std::string parent_path(const std::string& path) {
  std::string s = path;
  while (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  const std::size_t slash = s.find_last_of('/');
  if (slash == std::string::npos || slash == 0) {
    return "/";
  }
  return s.substr(0, slash);
}

// 包装传输层的流式 PUT：向外暴露 io::IByteWriter。
class WebDavWriter final : public io::IByteWriter {
public:
  WebDavWriter(webdav::Upload upload, std::uint64_t size, std::string context)
      : upload_(std::move(upload)), size_(size), context_(std::move(context)) {}

  ~WebDavWriter() override {
    if (!finished_) {
      upload_.abort();
    }
  }

  Result<std::size_t> write(const void* buf, std::size_t len) override {
    if (finished_) {
      return err(ErrorCode::InvalidArgument, "writer 已结束", "", context_);
    }
    if (len == 0) {
      return std::size_t{0};
    }
    const long long n = upload_.write(static_cast<const char*>(buf), len);
    if (n < 0) {
      return err(ErrorCode::Io, "上传写入失败", "传输已中止", context_);
    }
    written_ += static_cast<std::uint64_t>(n);
    return static_cast<std::size_t>(n);
  }

  Status finish() override {
    if (finished_) {
      return finish_result_;
    }
    finished_ = true;
    const int status = upload_.finish();
    if (status == 0) {
      finish_result_ = err(ErrorCode::Network, "上传失败（无法连接或不完整响应）", "", context_);
    } else if (status == 412) {
      finish_result_ = err(ErrorCode::Conflict, "目标已存在", "HTTP 412", context_);
    } else if (status != 200 && status != 201 && status != 204) {
      finish_result_ =
          err(ErrorCode::Storage, "上传失败", cat("HTTP ", std::to_string(status)), context_);
    } else if (written_ != size_) {
      finish_result_ = err(ErrorCode::Io, "写入字节数与声明不一致",
                           cat(std::to_string(written_), " != ", std::to_string(size_)), context_);
    }
    return finish_result_;
  }

private:
  webdav::Upload upload_;
  std::uint64_t size_;
  std::string context_;
  std::uint64_t written_ = 0;
  bool finished_ = false;
  Status finish_result_;
};

} // namespace

WebDavSource::WebDavSource(storage::StorageSpec spec, Config config,
                           std::shared_ptr<webdav::IWebDavClient> client)
    : spec_(std::move(spec)), config_(std::move(config)), client_(std::move(client)) {
  opts_.user = config_.username;
  opts_.password = config_.password;
  if (!client_) {
    client_ = std::make_shared<webdav::CurlWebDavClient>();
  }
}

std::string WebDavSource::id() const {
  return spec_.storage_id;
}

std::string WebDavSource::type() const {
  return "webdav";
}

std::string WebDavSource::name() const {
  return spec_.name;
}

Result<std::string> WebDavSource::normalize_key(const std::string& key) const {
  if (key.empty()) {
    return err(ErrorCode::InvalidArgument, "key 不能为空", "", spec_.storage_id);
  }
  if (key.front() != '/') {
    return err(ErrorCode::InvalidArgument, "key 必须以 / 开头", "", key);
  }
  if (key == "/") {
    return std::string("/");
  }

  std::string out;
  std::size_t i = 1;
  while (i < key.size()) {
    const std::size_t j = key.find('/', i);
    const std::size_t end = (j == std::string::npos) ? key.size() : j;
    const std::string seg = key.substr(i, end - i);
    i = end + 1;
    if (seg.empty() || seg == ".") {
      continue;
    }
    if (seg == "..") {
      return err(ErrorCode::InvalidArgument, "key 不能包含 ..", "", key);
    }
    out += '/';
    out += seg;
  }
  return out.empty() ? std::string("/") : out;
}

std::string WebDavSource::path_for(const std::string& key) const {
  if (key == "/") {
    return config_.base_path;
  }
  return cat(config_.base_path, key.substr(1));
}

std::string WebDavSource::url_for(const std::string& key) const {
  return cat(root_url_for(spec_.endpoint), path_for(key));
}

Result<webdav::Url> WebDavSource::webdav_base(const std::string& key) const {
  webdav::Url url;
  if (!webdav::parseUrl(url_for(key), url)) {
    return err(ErrorCode::InvalidArgument, "不是合法的 http(s) URL", "", url_for(key));
  }
  if (url.user.empty() && url.pass.empty()) {
    url.user = config_.username;
    url.pass = config_.password;
  }
  if (url.path.empty()) {
    url.path = "/";
  }
  return url;
}

Status WebDavSource::list(const std::string& key,
                          const std::function<Status(const ObjectRef&)>& cb) {
  auto normalized = normalize_key(key);
  if (!normalized) {
    return normalized.error();
  }

  auto base = webdav_base(*normalized);
  if (!base) {
    return base.error();
  }

  std::string path = base->path;
  if (path.empty() || path.back() != '/') {
    path.push_back('/');
  }

  const webdav::Response resp = client_->propfind(*base, path, 1, webdav_options(opts_));
  if (resp.status != 207) {
    return err(ErrorCode::Storage, "列目录失败", cat("HTTP ", std::to_string(resp.status)),
               redact_uri(url_for(*normalized)));
  }

  const std::vector<webdav::Resource> items = webdav::parsePropfind(resp.body);
  for (const auto& item : items) {
    if (same_path(item.path, path)) {
      continue;
    }
    const std::string name = webdav::percentDecode(last_segment(item.path));
    if (name.empty()) {
      continue;
    }

    ObjectRef ref;
    ref.key = join_key(*normalized, name);
    ref.name = name;
    ref.size = item.size < 0 ? 0 : static_cast<std::uint64_t>(item.size);
    ref.mtime = item.mtime;
    ref.is_dir = item.collection;

    Status st = cb(ref);
    if (!st) {
      return st;
    }
  }
  return {};
}

Result<ObjectRef> WebDavSource::stat(const std::string& key) {
  auto normalized = normalize_key(key);
  if (!normalized) {
    return normalized.error();
  }

  auto base = webdav_base(*normalized);
  if (!base) {
    return base.error();
  }

  std::string path = base->path;
  webdav::Response resp = client_->propfind(*base, path, 0, webdav_options(opts_));
  if (resp.status == 404 && *normalized != "/") {
    std::string with_slash = path;
    if (with_slash.empty() || with_slash.back() != '/') {
      with_slash.push_back('/');
    }
    resp = client_->propfind(*base, with_slash, 0, webdav_options(opts_));
    if (resp.status == 207) {
      path = with_slash;
    }
  }
  if (resp.status != 207) {
    return err(ErrorCode::Storage, "stat 失败", cat("HTTP ", std::to_string(resp.status)),
               redact_uri(url_for(*normalized)));
  }

  const std::vector<webdav::Resource> items = webdav::parsePropfind(resp.body);
  if (items.empty()) {
    return err(ErrorCode::Storage, "stat 失败", "PROPFIND 没有返回任何 response 元素",
               redact_uri(url_for(*normalized)));
  }

  const webdav::Resource* hit = &items.front();
  for (const auto& item : items) {
    if (same_path(item.path, path)) {
      hit = &item;
      break;
    }
  }

  ObjectRef ref;
  ref.key = *normalized;
  ref.name = webdav::percentDecode(last_segment(hit->path));
  ref.size = hit->size < 0 ? 0 : static_cast<std::uint64_t>(hit->size);
  ref.mtime = hit->mtime;
  ref.is_dir = hit->collection;
  return ref;
}

Result<std::unique_ptr<storage::IObjectReader>> WebDavSource::open(const std::string& key) {
  auto normalized = normalize_key(key);
  if (!normalized) {
    return normalized.error();
  }

  auto info = stat(*normalized);
  if (!info) {
    return info.error();
  }
  if (info->is_dir) {
    return err(ErrorCode::InvalidArgument, "目标是目录，不能按文件读取", "",
               redact_uri(url_for(*normalized)));
  }

  auto base = webdav_base(*normalized);
  if (!base) {
    return base.error();
  }

  return std::unique_ptr<storage::IObjectReader>(
      new WebDavReader(*base, base->path, opts_, client_, redact_uri(url_for(*normalized))));
}

Result<std::unique_ptr<storage::IObjectStream>> WebDavSource::open_stream(const std::string& key,
                                                                          std::int64_t offset) {
  auto normalized = normalize_key(key);
  if (!normalized) {
    return normalized.error();
  }
  if (offset < 0) {
    return err(ErrorCode::InvalidArgument, "offset 不能为负", "", *normalized);
  }

  auto base = webdav_base(*normalized);
  if (!base) {
    return base.error();
  }

  std::vector<std::string> extra;
  if (offset > 0) {
    extra.push_back(cat("Range: bytes=", std::to_string(offset), "-"));
  }

  webdav::Stream stream = client_->open_stream(*base, base->path, extra, webdav_options(opts_));
  const int status = stream.status;
  const std::string context = redact_uri(url_for(*normalized));
  if (status == 0) {
    return err(ErrorCode::Network, "下载请求失败（无法连接或不完整响应）", "", context);
  }
  if (status != 200 && status != 206) {
    stream.reset();
    return err(ErrorCode::Storage, "下载失败", cat("HTTP ", std::to_string(status)), context);
  }

  const auto size = response_size(status, stream.headers);
  const std::int64_t skip = (status == 200 && offset > 0) ? offset : 0;
  return std::unique_ptr<storage::IObjectStream>(
      new WebDavStream(std::move(stream), skip, size, context));
}

bool WebDavSource::redirect_enabled() const {
  return config_.redirect;
}

Result<storage::RedirectTarget> WebDavSource::redirect_target(const std::string& key,
                                                              std::size_t probe_bytes) {
  if (probe_bytes == 0) {
    return err(ErrorCode::InvalidArgument, "probe_bytes 不能为 0", "", key);
  }

  auto normalized = normalize_key(key);
  if (!normalized) {
    return normalized.error();
  }

  auto base = webdav_base(*normalized);
  if (!base) {
    return base.error();
  }

  const std::vector<std::string> extra = {cat("Range: bytes=0-", std::to_string(probe_bytes - 1))};
  webdav::Stream stream = client_->open_stream(*base, base->path, extra, webdav_options(opts_));
  const int status = stream.status;
  const std::string effective = stream.effective_url;
  const std::map<std::string, std::string> headers = stream.headers;

  const std::string context = redact_uri(url_for(*normalized));
  if (status == 0) {
    stream.reset();
    return err(ErrorCode::Network, "重定向探测失败（无法连接或不完整响应）", "", context);
  }
  if (status != 200 && status != 206) {
    stream.reset();
    return err(ErrorCode::Storage, "重定向探测失败", cat("HTTP ", std::to_string(status)), context);
  }
  if (effective.empty()) {
    stream.reset();
    return err(ErrorCode::Storage, "重定向探测失败", "没有取得最终 URL", context);
  }

  webdav::Url check;
  if (!webdav::parseUrl(effective, check)) {
    stream.reset();
    return err(ErrorCode::Storage, "最终 URL 不是合法的 http(s) URL", effective, context);
  }
  if (!check.user.empty() || !check.pass.empty()) {
    stream.reset();
    return err(ErrorCode::Storage, "最终 URL 包含凭据，不能返回给客户端", "", context);
  }
  if (base->https && !check.https) {
    stream.reset();
    return err(ErrorCode::Storage, "最终 URL 从 https 降级为 http", effective, context);
  }

  if (!stream.read) {
    stream.reset();
    return err(ErrorCode::Storage, "重定向探测失败", "无法读取响应体", context);
  }
  std::string probe(probe_bytes, '\0');
  std::size_t got = 0;
  while (got < probe_bytes) {
    const long long n = stream.read(probe.data() + got, probe_bytes - got);
    if (n < 0) {
      stream.reset();
      return err(ErrorCode::Storage, "重定向探测失败（连接中断）", "", context);
    }
    if (n == 0) {
      break;
    }
    got += static_cast<std::size_t>(n);
  }
  stream.reset();
  if (got != probe_bytes) {
    return err(ErrorCode::Storage, "重定向探测失败", cat("只读到 ", std::to_string(got), " 字节"),
               context);
  }

  return storage::RedirectTarget{effective, response_size(status, headers)};
}

std::string WebDavSource::display_path(const std::string& key) const {
  auto normalized = normalize_key(key);
  return path_for(normalized.ok() ? *normalized : key);
}

std::string WebDavSource::uri(const std::string& key) const {
  auto normalized = normalize_key(key);
  return normalize_uri(url_for(normalized.ok() ? *normalized : key));
}

Status WebDavSource::ensure_collection(const std::string& collection_path) {
  if (collection_path == "/") {
    return {};
  }

  auto base = webdav_base(collection_path);
  if (!base) {
    return base.error();
  }

  std::string prefix;
  std::size_t i = 1;
  while (i <= collection_path.size()) {
    const std::size_t slash = collection_path.find('/', i);
    const std::size_t end = (slash == std::string::npos) ? collection_path.size() : slash;
    const std::string segment = collection_path.substr(i, end - i);
    i = end + 1;
    if (segment.empty()) {
      continue;
    }
    prefix += '/';
    prefix += segment;

    const std::string path = path_for(prefix);
    const webdav::Response resp =
        client_->request(*base, path, "MKCOL", {}, "", webdav_options(opts_));
    if (resp.status == 0) {
      return err(ErrorCode::Network, "创建目录失败（无法连接或不完整响应）", "",
                 redact_uri(url_for(prefix)));
    }
    if (resp.status == 201 || resp.status == 405) {
      // 201 新建成功；405 表示已存在（规范允许服务器这样返回）。
      continue;
    }
    return err(ErrorCode::Storage, "创建目录失败", cat("HTTP ", std::to_string(resp.status)),
               redact_uri(url_for(prefix)));
  }
  return {};
}

Status WebDavSource::ensure_parents(const std::string& normalized_key, bool create_parents) {
  const std::string parent = parent_path(normalized_key);
  if (create_parents) {
    return ensure_collection(parent);
  }

  auto base = webdav_base(parent);
  if (!base) {
    return base.error();
  }
  const std::string context = redact_uri(url_for(parent));
  const webdav::Response resp = client_->propfind(*base, base->path, 0, webdav_options(opts_));
  if (resp.status == 0) {
    return err(ErrorCode::Network, "父目录检查失败（无法连接或不完整响应）", "", context);
  }
  if (resp.status == 404) {
    return err(ErrorCode::NotFound, "父目录不存在", "HTTP 404", context);
  }
  if (resp.status != 207) {
    return err(ErrorCode::Storage, "父目录检查失败", cat("HTTP ", std::to_string(resp.status)),
               context);
  }
  return {};
}

Result<std::unique_ptr<io::IByteWriter>>
WebDavSource::open_write(const std::string& key, const storage::UploadOptions& options) {
  auto normalized = normalize_key(key);
  if (!normalized) {
    return normalized.error();
  }
  if (*normalized == "/") {
    return err(ErrorCode::InvalidArgument, "不能把存储根当文件写入", "",
               redact_uri(url_for(*normalized)));
  }
  if (!options.size.has_value()) {
    return err(ErrorCode::InvalidArgument, "WebDAV 上传必须提供 size", "",
               redact_uri(url_for(*normalized)));
  }

  auto base = webdav_base(*normalized);
  if (!base) {
    return base.error();
  }
  const std::string context = redact_uri(url_for(*normalized));

  auto parents = ensure_parents(*normalized, options.create_parents);
  if (!parents) {
    return parents.error();
  }

  std::vector<std::string> extra;
  if (!options.overwrite) {
    const webdav::Response probe = client_->propfind(*base, base->path, 0, webdav_options(opts_));
    if (probe.status == 0) {
      return err(ErrorCode::Network, "目标检查失败（无法连接或不完整响应）", "", context);
    }
    if (probe.status == 207) {
      return err(ErrorCode::Conflict, "目标已存在", "HTTP 207", context);
    }
    if (probe.status != 404) {
      return err(ErrorCode::Storage, "目标检查失败", cat("HTTP ", std::to_string(probe.status)),
                 context);
    }
    extra.emplace_back("If-None-Match: *");
  }

  webdav::Upload upload =
      client_->open_upload(*base, base->path, extra, *options.size, webdav_options(opts_));
  if (!upload.write || !upload.finish) {
    return err(ErrorCode::Internal, "上传句柄无效", "", context);
  }
  return std::unique_ptr<io::IByteWriter>(
      new WebDavWriter(std::move(upload), *options.size, context));
}

Status WebDavSource::move(const std::string& from, const std::string& to,
                          const storage::MoveOptions& options) {
  auto normalized_from = normalize_key(from);
  if (!normalized_from) {
    return normalized_from.error();
  }
  auto normalized_to = normalize_key(to);
  if (!normalized_to) {
    return normalized_to.error();
  }
  if (*normalized_to == "/") {
    return err(ErrorCode::InvalidArgument, "不能把存储根当移动目标", "",
               redact_uri(url_for(*normalized_to)));
  }

  auto source = webdav_base(*normalized_from);
  if (!source) {
    return source.error();
  }
  auto target = webdav_base(*normalized_to);
  if (!target) {
    return target.error();
  }
  const std::string context = redact_uri(url_for(*normalized_to));

  if (options.create_parents) {
    auto parents = ensure_collection(parent_path(*normalized_to));
    if (!parents) {
      return parents.error();
    }
  }

  std::vector<std::string> extra{
      cat("Destination: ", webdav::buildUrl(*target, webdav::encodeSpaces(target->path))),
      cat("Overwrite: ", options.overwrite ? "T" : "F")};

  const webdav::Response resp =
      client_->request(*source, source->path, "MOVE", extra, "", webdav_options(opts_));
  if (resp.status == 0) {
    return err(ErrorCode::Network, "移动失败（无法连接或不完整响应）", "", context);
  }
  if (resp.status == 201 || resp.status == 204 || resp.status == 200) {
    return {};
  }
  if (resp.status == 404) {
    return err(ErrorCode::NotFound, "移动源不存在", "HTTP 404", context);
  }
  if (resp.status == 412) {
    return err(ErrorCode::Conflict, "移动目标已存在", "HTTP 412", context);
  }
  return err(ErrorCode::Storage, "移动失败", cat("HTTP ", std::to_string(resp.status)), context);
}

Status WebDavSource::remove(const std::string& key) {
  auto normalized = normalize_key(key);
  if (!normalized) {
    return normalized.error();
  }
  if (*normalized == "/") {
    return err(ErrorCode::InvalidArgument, "不能删除存储根", "", redact_uri(url_for(*normalized)));
  }

  auto base = webdav_base(*normalized);
  if (!base) {
    return base.error();
  }
  const std::string context = redact_uri(url_for(*normalized));

  const webdav::Response resp =
      client_->request(*base, base->path, "DELETE", {}, "", webdav_options(opts_));
  if (resp.status == 0) {
    return err(ErrorCode::Network, "删除失败（无法连接或不完整响应）", "", context);
  }
  if (resp.status == 200 || resp.status == 204 || resp.status == 404) {
    return {};
  }
  return err(ErrorCode::Storage, "删除失败", cat("HTTP ", std::to_string(resp.status)), context);
}

} // namespace sb::storage::webdav

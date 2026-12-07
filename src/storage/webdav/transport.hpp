#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

// 自写 WebDAV 客户端（libcurl，HTTP/1.1，Basic 认证）。
//
// 为什么不用 davix：davix 0.8.5 的 PROPFIND body 是源码里硬编码的常量
// （src/fileops/davmeta.cpp 的 stat_listing，含
// <D:resourcetype><D:collection/></D:resourcetype>），没有任何 API 可定制；
// 而 openlist 对带这个结构的 body 直接返回 404；它的 setClientLoginPassword
// 在 libcurl 后端上也完全无效（既不预先发 Authorization 也不做 401 重试）。
// 因此 PROPFIND/GET 全部由本文件基于 libcurl 实现。

namespace sb::storage::webdav {

// 解析后的 WebDAV URL（支持在配置里指定子路径作为媒体库根）
struct Url {
  bool https = false;
  std::string host;
  std::string port;
  std::string user;
  std::string pass;
  std::string path; // 服务器绝对路径，以 '/' 开头，保持百分号编码
};

// 解析 http(s)://[user:pass@]host[:port][/path]
bool parseUrl(const std::string& url, Url& out);

// 判断字符串是否为 http/https URL
bool isWebdavUrl(const std::string& url);

// 百分号解码（用于把服务器返回的 href 还原成可读名字）
std::string percentDecode(const std::string& text);

// 由 base 的 scheme/host/port 与已编码路径拼出完整 URL
std::string buildUrl(const Url& base, const std::string& encoded_path);

// 对路径里的空格做百分号编码（libcurl 会拒绝含空格的 URL）
std::string encodeSpaces(const std::string& path);

// RFC 1123 时间（Wed, 24 Jun 2026 03:17:54 GMT）→ epoch 秒；失败返回 0
std::int64_t httpDateToEpoch(const std::string& text);

struct ClientOptions {
  int timeout = 30; // 单次请求的收发超时（秒）
  bool ssl_verify = true;
  std::string user_agent = "storage-bridge/0.1";
};

struct Response {
  int status = 0; // 0 = 连接/传输失败
  std::string body;
  std::map<std::string, std::string> headers; // key 已转小写
  std::string header(const std::string& key) const;
};

// 流式读取句柄：保持与远端的连接，逐块读响应体（不整块进内存）
struct Stream {
  std::function<long long(char* buf, std::size_t n)> read;
  std::function<void()> close;
  int status = 0;
  long redirect_count = 0;
  std::map<std::string, std::string> headers;
  std::string effective_url; // 跟随重定向后的最终 URL

  void reset() {
    if (close) {
      close();
    }
    read = nullptr;
    close = nullptr;
    status = 0;
    redirect_count = 0;
    headers.clear();
    effective_url.clear();
  }
};

// 打开一个 GET 流（透传 Range 等额外头，自动跟随 302 到签名 URL）
Stream openStream(const Url& base, const std::string& path, const std::vector<std::string>& extra,
                  const ClientOptions& opts = {});

// 流式上传句柄：后台线程执行 PUT，调用方通过 write() 逐块送入数据。
// write() 会阻塞（有界队列，满了等传输线程消费），因此不能在 Drogon IO 线程调用。
// finish() 关闭请求体、等待传输结束并返回 HTTP 状态码（0 = 连接/传输失败）。
// 未 finish() 就销毁等价于 abort()。
struct Upload {
  // 返回本次接收的字节数；<0 表示上传已中止或失败。
  std::function<long long(const char* buf, std::size_t n)> write;
  // 幂等；返回最终 HTTP 状态码，0 表示连接/传输失败。
  std::function<int()> finish;
  // 幂等中止；可在任意线程调用。
  std::function<void()> abort;
};

// 打开一个流式 PUT（Content-Length 由 content_length 决定，不使用 chunked）。
Upload openUpload(const Url& base, const std::string& path, const std::vector<std::string>& extra,
                  std::uint64_t content_length, const ClientOptions& opts = {});

// 同步 HTTP/1.1 客户端：一次请求一条连接（Connection: close）
class Client {
public:
  Client(Url base, ClientOptions opts = {}) : base_(std::move(base)), opts_(std::move(opts)) {}

  Response request(const std::string& method, const std::string& path,
                   const std::vector<std::string>& extra, const std::string& body);

  // PROPFIND；body 固定为最小集合（resourcetype + getcontentlength + getlastmodified）
  Response propfind(const std::string& path, int depth);

private:
  Url base_;
  ClientOptions opts_;
};

// WebDAV 传输层抽象：生产实现走 libcurl，测试可注入 gMock。
class IWebDavClient {
public:
  virtual ~IWebDavClient() = default;

  virtual Response propfind(const Url& base, const std::string& path, int depth,
                            const ClientOptions& opts) = 0;
  virtual Stream open_stream(const Url& base, const std::string& path,
                             const std::vector<std::string>& extra, const ClientOptions& opts) = 0;

  // 任意方法的同步请求（MKCOL/MOVE/DELETE/PUT 等）。
  virtual Response request(const Url& base, const std::string& path, const std::string& method,
                           const std::vector<std::string>& extra, const std::string& body,
                           const ClientOptions& opts) = 0;

  // 流式 PUT；实现负责后台传输与有界缓冲。
  virtual Upload open_upload(const Url& base, const std::string& path,
                             const std::vector<std::string>& extra, std::uint64_t content_length,
                             const ClientOptions& opts) = 0;
};

// 默认实现：直接调用本文件的 Client / openStream / openUpload。
class CurlWebDavClient final : public IWebDavClient {
public:
  Response propfind(const Url& base, const std::string& path, int depth,
                    const ClientOptions& opts) override {
    return Client(base, opts).propfind(path, depth);
  }

  Stream open_stream(const Url& base, const std::string& path,
                     const std::vector<std::string>& extra, const ClientOptions& opts) override {
    return openStream(base, path, extra, opts);
  }

  Response request(const Url& base, const std::string& path, const std::string& method,
                   const std::vector<std::string>& extra, const std::string& body,
                   const ClientOptions& opts) override {
    return Client(base, opts).request(method, path, extra, body);
  }

  Upload open_upload(const Url& base, const std::string& path,
                     const std::vector<std::string>& extra, std::uint64_t content_length,
                     const ClientOptions& opts) override {
    return openUpload(base, path, extra, content_length, opts);
  }
};

struct Resource {
  std::string path; // 服务器绝对路径，保持百分号编码，可直接用于 Client 请求
  bool collection = false;
  std::int64_t size = 0;
  std::int64_t mtime = 0; // epoch 秒，0 = 未知
};

// 解析 PROPFIND 207 XML 响应
std::vector<Resource> parsePropfind(const std::string& xml);

} // namespace sb::storage::webdav

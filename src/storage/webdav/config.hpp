#pragma once

#include "result.hpp"

#include <string>

namespace Json {
class Value;
}

namespace sb::storage::webdav {

// storage_nodes.config 里 WebDAV 专用字段。
struct Config {
  std::string username;
  std::string password;
  std::string base_path; // 规范化：首尾都带 /
  bool redirect = false;
};

// 传输层连接选项（原 sb::StorageOptions）。
struct Options {
  std::string user;
  std::string password;
  std::string user_agent = "storage-bridge/0.1";
  bool ssl_verify = true;
  int timeout = 60; // 连接/停滞超时（秒）
};

// 去掉 scheme 前缀和尾部斜杠：storage_nodes.endpoint 只保留 host[:port]。
std::string strip_endpoint(std::string endpoint);

// endpoint 只接受 "ip:port" 或域名；路径一律放 config.base_path。
Result<std::string> normalize_endpoint(std::string endpoint);

// WebDAV 的起始目录：确保以 / 开头、以 / 结尾、折叠重复斜杠。
Result<std::string> normalize_base_path(std::string path);

// 表里没有 protocol 字段，WebDAV 固定使用 http://。
std::string root_url_for(const std::string& endpoint);

Result<Config> parse_config(const Json::Value& cfg);
Result<Config> parse_config(const std::string& config_json);

} // namespace sb::storage::webdav

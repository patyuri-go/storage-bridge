#include "storage/webdav/config.hpp"

#include "util.hpp"

#include <json/json.h>

#include <memory>
#include <string>

namespace sb::storage::webdav {
namespace {

Result<Config> parse_object(const Json::Value& cfg) {
  if (!cfg.isObject()) {
    return err(ErrorCode::InvalidArgument, "storage.config 必须是 JSON 对象");
  }

  for (const char* key : {"username", "password", "base_path"}) {
    if (!cfg.isMember(key) || !cfg[key].isString()) {
      return err(ErrorCode::InvalidArgument, cat("storage.config 缺少 ", key, "（string）"));
    }
  }

  const std::string username = trim(cfg["username"].asString());
  if (username.empty()) {
    return err(ErrorCode::InvalidArgument, "storage.config.username 不能为空");
  }

  auto base_path = normalize_base_path(cfg["base_path"].asString());
  if (!base_path) {
    return base_path.error();
  }

  Config out;
  out.username = username;
  out.password = cfg["password"].asString();
  out.base_path = *base_path;

  if (cfg.isMember("redirect") && !cfg["redirect"].isNull()) {
    if (!cfg["redirect"].isBool()) {
      return err(ErrorCode::InvalidArgument, "storage.config.redirect 必须是布尔值");
    }
    out.redirect = cfg["redirect"].asBool();
  }
  return out;
}

} // namespace

std::string strip_endpoint(std::string endpoint) {
  const auto scheme = endpoint.find("://");
  if (scheme != std::string::npos) {
    endpoint = endpoint.substr(scheme + 3);
  }
  while (!endpoint.empty() && endpoint.back() == '/') {
    endpoint.pop_back();
  }
  return endpoint;
}

Result<std::string> normalize_endpoint(std::string endpoint) {
  std::string v = strip_endpoint(trim(std::move(endpoint)));
  if (v.empty()) {
    return err(ErrorCode::InvalidArgument, "endpoint 不能为空（应为 ip:port 或域名）");
  }
  if (v.find('/') != std::string::npos) {
    return err(ErrorCode::InvalidArgument,
               "endpoint 只放 ip:port 或域名，路径请放在 config.base_path");
  }
  if (v.find(' ') != std::string::npos) {
    return err(ErrorCode::InvalidArgument, "endpoint 不能包含空格");
  }
  return v;
}

Result<std::string> normalize_base_path(std::string path) {
  std::string v = trim(std::move(path));
  if (v.empty()) {
    return err(ErrorCode::InvalidArgument, "config.base_path 不能为空（例如 /dav/tian_yi/My/BT/）");
  }
  if (v.front() != '/') {
    v.insert(v.begin(), '/');
  }
  std::string collapsed;
  collapsed.reserve(v.size() + 1);
  for (char c : v) {
    if (c == '/' && !collapsed.empty() && collapsed.back() == '/') {
      continue;
    }
    collapsed.push_back(c);
  }
  if (collapsed.back() != '/') {
    collapsed.push_back('/');
  }
  return collapsed;
}

std::string root_url_for(const std::string& endpoint) {
  return cat("http://", strip_endpoint(endpoint));
}

Result<Config> parse_config(const Json::Value& cfg) {
  return parse_object(cfg);
}

Result<Config> parse_config(const std::string& config_json) {
  Json::CharReaderBuilder builder;
  std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
  Json::Value cfg;
  std::string errs;
  if (!reader->parse(config_json.data(), config_json.data() + config_json.size(), &cfg, &errs)) {
    return err(ErrorCode::InvalidArgument, "storage.config 不是合法 JSON", trim(errs));
  }
  return parse_object(cfg);
}

} // namespace sb::storage::webdav

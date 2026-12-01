#pragma once

#include <string>

namespace sb::storage {

// 中性存储节点描述：不依赖数据库，也不包含 WebDAV 专用字段。
struct StorageSpec {
  std::string storage_id;
  std::string name;
  std::string type;     // "webdav" / 未来的 "s3"
  std::string endpoint; // host[:port]，不带 scheme
  std::string config_json;
  std::string state; // active / disabled
};

} // namespace sb::storage

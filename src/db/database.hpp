#pragma once

#include "result.hpp"

#include <map>
#include <string>
#include <vector>

namespace sb {

// storage_nodes 的一行（Web 层收到的输入）
struct StorageNodeInput {
  std::string storage_id; // 空 = 新建，非空 = 更新（不存在则按该 ID 创建）
  std::string name;
  std::string type = "webdav";
  std::string endpoint;    // ip:port 或域名（不带 scheme/path）
  std::string config_json; // JSONB 文本（目前是 username/password/base_path）
  std::string state = "active";
};

struct StorageNodeResult {
  std::string storage_id;
  bool created = false;
};

// 从 storage_nodes 读回的完整一行（列表接口用）
struct StorageNodeRecord {
  std::string storage_id;
  std::string name;
  std::string type;
  std::string endpoint;
  std::string config_json;
  std::string state;
};

// 一个实体在某个存储节点上的一份位置（下载接口用）
struct EntityLocation {
  std::string entity_id;
  std::string sha256;
  long long size = 0;
  std::string mime_type;
  std::string storage_id;
  std::string key; // 相对 base_path 的路径；存储节点信息问注册表
};

// 哈希模式下，一个文件的「库内记录」判定结果
enum class LocationAction {
  Inserted, // entities 新建 + entity_locations 新建
  Attached, // entities 已存在，但该库还没有它的记录 -> 新增 location
  Updated,  // 同 key 之前指向别的实体（文件内容变了）-> 改指向
  Skipped,  // 该库已有这个内容的记录 -> 什么都不做
};

const char* to_string(LocationAction action);

struct FileRecordOutcome {
  LocationAction action = LocationAction::Skipped;
  std::string entity_id;
  bool entity_created = false;
};

// 存储节点的增改查（管理接口用）。
class IStorageStore {
public:
  virtual ~IStorageStore() = default;

  virtual Result<StorageNodeResult> upsert_storage(const StorageNodeInput& in) = 0;
  virtual Result<StorageNodeRecord> get_storage(const std::string& storage_id) = 0;
  virtual Result<std::vector<StorageNodeRecord>> list_storages() = 0;
};

// 扫描写入口径：把远端文件登记成实体/位置。
class IScanStore {
public:
  virtual ~IScanStore() = default;

  virtual Result<FileRecordOutcome> record_file(const std::string& storage_id,
                                                const std::string& key,
                                                const std::string& sha256, long long size,
                                                const std::string& mime_type) = 0;

  virtual Result<bool> location_matches_size(const std::string& storage_id,
                                             const std::string& suffix_key,
                                             long long size) = 0;
};

// 下载 / 查找用的位置查询与记账。
class IEntityLocationStore {
public:
  virtual ~IEntityLocationStore() = default;

  virtual Result<std::vector<EntityLocation>>
  list_entity_locations(const std::string& entity_id) = 0;

  virtual Result<std::map<std::string, std::string>>
  lookup_locations(const std::string& storage_id, const std::vector<std::string>& keys) = 0;

  virtual Status mark_location_ok(const std::string& entity_id, const std::string& storage_id,
                                  const std::string& key) = 0;
  virtual Status mark_location_failed(const std::string& entity_id, const std::string& storage_id,
                                      const std::string& key) = 0;
};

// 数据库操作的抽象接口：Web 层只依赖这个接口，测试可注入 gMock 实现。
// 每个实例独占一条连接，只在持有它的那个线程里使用（由 DbPool 保证）。
class IDatabase : public IStorageStore, public IScanStore, public IEntityLocationStore {
public:
  virtual Status ping() = 0;
};

} // namespace sb

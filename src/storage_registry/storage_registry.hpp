#pragma once

#include "result.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace sb {

class IDatabase;

namespace storage {
class IStorageSource;
class ISourceFactory;
struct StorageSpec;
} // namespace storage

// 存储库注册表：按 storage_id 缓存已构建的源对象。
// 线程安全；get 返回 shared_ptr，调用方可长期持有。
class StorageRegistry {
public:
  explicit StorageRegistry(std::shared_ptr<storage::ISourceFactory> factory);

  // 从数据库重建全部源；单个节点非法记 ERROR 跳过，查询失败返回错误。
  Status reload(IDatabase& db);

  // 写库前校验：交给源工厂做纯校验，不建立连接。
  Status validate(const storage::StorageSpec& spec) const;

  Result<std::shared_ptr<storage::IStorageSource>> get(const std::string& storage_id) const;

  // 构建并替换单个源；构建失败时保留旧源。
  Status put(const storage::StorageSpec& spec);

  // 幂等：不存在也算成功。
  Status remove(const std::string& storage_id);

  void clear();

private:
  std::shared_ptr<storage::ISourceFactory> factory_;
  mutable std::mutex mu_;
  std::map<std::string, std::shared_ptr<storage::IStorageSource>> sources_;
};

} // namespace sb

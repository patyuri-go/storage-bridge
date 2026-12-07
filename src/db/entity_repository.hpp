#pragma once

#include "result.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace sb {

// 实体目录里的一条实体记录。位置（storage_id + key）由 entity_locations 单独维护。
struct EntityRef {
  std::string entity_id;
  std::uint64_t size = 0;
  std::string mime_type;
};

// 实体目录的持久化接口：只描述实体/位置的读写，不绑定上传、下载或扫描语义。
// 由 PgStore 等具体实现提供；上传事务通过它取得实体 id 并写 location。
class IEntityRepository {
public:
  virtual ~IEntityRepository() = default;

  // 同 storage 同 SHA 的 location；命中返回 entity_id，未命中返回 nullopt。
  virtual Result<std::optional<std::string>>
  find_location_by_sha(const std::string& storage_id,
                       const std::string& sha256) = 0;

  // 只读查询实体自身；不存在返回 nullopt。
  virtual Result<std::optional<EntityRef>>
  find_entity_by_sha(const std::string& sha256) = 0;

  // 事务边界：body 返回成功才 commit，否则 rollback。
  virtual Status with_transaction(
      const std::function<Status(IEntityRepository&)>& body) = 0;

  // 事务内使用：按 SHA 查/建实体，返回完整实体记录。
  virtual Result<EntityRef> find_or_create_entity(
      const std::string& sha256, std::uint64_t size,
      const std::string& mime_type) = 0;

  // 事务内使用：保证 (storage_id, key) 指向 entity_id；
  // 同一对已存在时幂等，并写入 state=available、verified_at=now()、
  // failed_at=null。若 (storage_id, key) 已指向别的实体则返回 Conflict。
  virtual Status upsert_location(const std::string& entity_id,
                                 const std::string& storage_id,
                                 const std::string& key) = 0;
};

} // namespace sb

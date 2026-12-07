#pragma once

#include "config.hpp"
#include "db/database.hpp"
#include "db/entity_repository.hpp"

#include <memory>
#include <string>
#include <vector>

namespace soci {
class session;
class soci_error;
} // namespace soci

namespace sb {

// 远端 PostgreSQL 写入端（SOCI postgresql 后端）。
// 同时实现实体目录接口，供上传事务在同一个连接上做事务。
class PgStore : public IDatabase, public IEntityRepository {
public:
  // 建立一条新连接；失败返回 Postgres 错误
  static Result<std::unique_ptr<PgStore>> connect(const DbConfig& cfg);

  explicit PgStore(std::unique_ptr<soci::session> db);
  ~PgStore() override;

  PgStore(const PgStore&) = delete;
  PgStore& operator=(const PgStore&) = delete;

  Status ping() override;

  Result<StorageNodeResult> upsert_storage(const StorageNodeInput& in) override;
  Result<StorageNodeRecord> get_storage(const std::string& storage_id) override;
  Result<std::vector<StorageNodeRecord>> list_storages() override;

  // 哈希模式写入口径（单文件、单事务）：
  //   1. entities 里按 sha256 找实体
  //   2. 找到：若该 storage 已有它的 location -> Skipped；否则补一行 location
  //   3. 找不到：先建 entities，再按 (storage_id, key) 决定 insert 还是改指向
  // key 是相对 base_path 的路径（与 file.list 的 rel_path 同款）。
  Result<FileRecordOutcome> record_file(const std::string& storage_id, const std::string& key,
                                        const std::string& sha256, long long size,
                                        const std::string& mime_type) override;

  // 校验模式用：按 (storage_id, 「上级目录/文件名」) 找已有位置，判断是否存在大小一致的实体。
  // 命中即认为「已扫描」，不需要再读内容算哈希。
  // suffix_key 是完整 key 的最后两级（如 "s1/f1.txt"）：既匹配根下的 f1.txt，
  // 也匹配任意深度的 .../s1/f1.txt。纯读，不写任何表。
  Result<bool> location_matches_size(const std::string& storage_id, const std::string& suffix_key,
                                     long long size) override;

  // 下载用：列出该实体的全部位置（含所属存储节点信息），按 storage 名 + key 排序。
  // 实体不存在或没有任何 location 时返回空数组（由调用方给 404）。
  Result<std::vector<EntityLocation>> list_entity_locations(const std::string& entity_id) override;

  // 批量判定「这些 key 在该存储上是否已有实体」：返回 key -> entity_id。
  // 内部按 500 个一批发 IN 查询；不关心 location 的 state / failed_at。
  Result<std::map<std::string, std::string>> lookup_locations(
      const std::string& storage_id, const std::vector<std::string>& keys) override;

  // 下载探测的记账：只动 failed_at，不碰 state / verified_at
  Status mark_location_ok(const std::string& entity_id, const std::string& storage_id,
                          const std::string& key) override;
  Status mark_location_failed(const std::string& entity_id, const std::string& storage_id,
                              const std::string& key) override;

  // ---- IEntityRepository ----
  Result<std::optional<std::string>> find_location_by_sha(const std::string& storage_id,
                                                          const std::string& sha256) override;
  Result<std::optional<EntityRef>> find_entity_by_sha(const std::string& sha256) override;
  Status with_transaction(const std::function<Status(IEntityRepository&)>& body) override;
  Result<EntityRef> find_or_create_entity(const std::string& sha256, std::uint64_t size,
                                          const std::string& mime_type) override;
  Status upsert_location(const std::string& entity_id, const std::string& storage_id,
                         const std::string& key) override;

private:
  PgStore() = default;

  // SOCI 异常 → Error；postgresql_soci_error 的 SQLSTATE 放进 detail
  static Error translate(const std::string& what, const soci::soci_error& e,
                         const std::string& context);

  std::unique_ptr<soci::session> db_;
  bool in_transaction_ = false;
};

} // namespace sb

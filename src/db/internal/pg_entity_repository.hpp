#pragma once

#include "config.hpp"
#include "db/entity_repository.hpp"

#include <memory>
#include <mutex>

namespace sb {

class PgStore;

// 上传提交专用的实体仓库。
// 独占一条 SOCI 连接，所有调用（含整个事务回调）由一把递归锁串行化：
// 提交里那次远端 MOVE 期间不会占用 Web 的 DbPool 线程，也不会和另一个提交交错。
class PgEntityRepository final : public IEntityRepository {
public:
  static Result<std::shared_ptr<PgEntityRepository>> create(const DbConfig& cfg);

  ~PgEntityRepository() override;

  PgEntityRepository(const PgEntityRepository&) = delete;
  PgEntityRepository& operator=(const PgEntityRepository&) = delete;

  Result<std::optional<std::string>> find_location_by_sha(const std::string& storage_id,
                                                          const std::string& sha256) override;

  Result<std::optional<EntityRef>> find_entity_by_sha(const std::string& sha256) override;

  Status with_transaction(const std::function<Status(IEntityRepository&)>& body) override;

  Result<EntityRef> find_or_create_entity(const std::string& sha256, std::uint64_t size,
                                          const std::string& mime_type) override;

  Status upsert_location(const std::string& entity_id, const std::string& storage_id,
                         const std::string& key) override;

private:
  explicit PgEntityRepository(std::unique_ptr<PgStore> store);

  std::unique_ptr<PgStore> store_;
  std::recursive_mutex mu_;
};

} // namespace sb

#include "db/internal/pg_entity_repository.hpp"

#include "db/internal/pg_store.hpp"

#include <optional>
#include <utility>

namespace sb {

Result<std::shared_ptr<PgEntityRepository>> PgEntityRepository::create(const DbConfig& cfg) {
  auto store = PgStore::connect(cfg);
  if (!store) {
    return store.error();
  }
  return std::shared_ptr<PgEntityRepository>(new PgEntityRepository(std::move(*store)));
}

PgEntityRepository::PgEntityRepository(std::unique_ptr<PgStore> store) : store_(std::move(store)) {}

PgEntityRepository::~PgEntityRepository() = default;

Result<std::optional<std::string>>
PgEntityRepository::find_location_by_sha(const std::string& storage_id,
                                         const std::string& sha256) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return store_->find_location_by_sha(storage_id, sha256);
}

Result<std::optional<EntityRef>> PgEntityRepository::find_entity_by_sha(const std::string& sha256) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return store_->find_entity_by_sha(sha256);
}

Status PgEntityRepository::with_transaction(
    const std::function<Status(IEntityRepository&)>& body) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return store_->with_transaction(body);
}

Result<EntityRef> PgEntityRepository::find_or_create_entity(const std::string& sha256,
                                                            std::uint64_t size,
                                                            const std::string& mime_type) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return store_->find_or_create_entity(sha256, size, mime_type);
}

Status PgEntityRepository::upsert_location(const std::string& entity_id,
                                           const std::string& storage_id,
                                           const std::string& key) {
  std::lock_guard<std::recursive_mutex> lock(mu_);
  return store_->upsert_location(entity_id, storage_id, key);
}

} // namespace sb

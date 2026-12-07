#pragma once

#include "db/entity_repository.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace sb::test {

// 集成测试用的内存实体目录，接口自带的 with_transaction 直接回调，不模拟回滚。
class FakeEntityRepository final : public IEntityRepository {
public:
  static constexpr const char* kNewEntityId =
      "bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb";

  Result<std::optional<std::string>>
  find_location_by_sha(const std::string& storage_id,
                       const std::string& sha256) override {
    std::lock_guard<std::mutex> lock(mu_);
    const auto entity = entities_.find(sha256);
    if (entity == entities_.end()) {
      return std::optional<std::string>{};
    }
    for (const auto& [location, entity_id] : locations_) {
      if (location.first == storage_id &&
          entity_id == entity->second.entity_id) {
        return std::optional<std::string>(entity_id);
      }
    }
    return std::optional<std::string>{};
  }

  Result<std::optional<EntityRef>>
  find_entity_by_sha(const std::string& sha256) override {
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = entities_.find(sha256);
    if (it == entities_.end()) {
      return std::optional<EntityRef>{};
    }
    return std::optional<EntityRef>(it->second);
  }

  Status with_transaction(
      const std::function<Status(IEntityRepository&)>& body) override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++transaction_calls_;
      if (fail_transaction_) {
        return err(ErrorCode::Postgres, "模拟数据库事务失败");
      }
    }
    return body(*this);
  }

  Result<EntityRef> find_or_create_entity(const std::string& sha256,
                                          std::uint64_t size,
                                          const std::string& mime_type) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (fail_create_) {
      return err(ErrorCode::Postgres, "模拟实体写入失败");
    }
    const auto it = entities_.find(sha256);
    if (it != entities_.end()) {
      return it->second;
    }
    EntityRef ref{kNewEntityId, size, mime_type};
    entities_.emplace(sha256, ref);
    return ref;
  }

  Status upsert_location(const std::string& entity_id,
                         const std::string& storage_id,
                         const std::string& key) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (fail_upsert_) {
      return err(ErrorCode::Postgres, "模拟 location 写入失败");
    }
    locations_[{storage_id, key}] = entity_id;
    return {};
  }

  void reset() {
    std::lock_guard<std::mutex> lock(mu_);
    entities_.clear();
    locations_.clear();
    fail_transaction_ = false;
    fail_create_ = false;
    fail_upsert_ = false;
    transaction_calls_ = 0;
  }

  void seed_entity(const std::string& sha256, EntityRef ref) {
    std::lock_guard<std::mutex> lock(mu_);
    entities_[sha256] = std::move(ref);
  }

  void seed_location(const std::string& storage_id, const std::string& key,
                     const std::string& entity_id) {
    std::lock_guard<std::mutex> lock(mu_);
    locations_[{storage_id, key}] = entity_id;
  }

  bool has_location(const std::string& storage_id, const std::string& key) {
    std::lock_guard<std::mutex> lock(mu_);
    return locations_.count({storage_id, key}) > 0;
  }

  int transaction_calls() {
    std::lock_guard<std::mutex> lock(mu_);
    return transaction_calls_;
  }

  std::size_t location_count() {
    std::lock_guard<std::mutex> lock(mu_);
    return locations_.size();
  }

  std::mutex mu_;
  std::map<std::string, EntityRef> entities_;
  std::map<std::pair<std::string, std::string>, std::string> locations_;
  bool fail_transaction_ = false;
  bool fail_create_ = false;
  bool fail_upsert_ = false;
  int transaction_calls_ = 0;
};

} // namespace sb::test

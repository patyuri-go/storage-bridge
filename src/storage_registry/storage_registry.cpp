#include "storage_registry/storage_registry.hpp"

#include "db/database.hpp"
#include "storage/source_factory.hpp"
#include "storage/spec.hpp"
#include "util.hpp"

#include <trantor/utils/Logger.h>

#include <utility>
#include <vector>

namespace sb {

StorageRegistry::StorageRegistry(std::shared_ptr<storage::ISourceFactory> factory)
    : factory_(std::move(factory)) {}

Status StorageRegistry::reload(IDatabase& db) {
  if (!factory_) {
    return err(ErrorCode::Internal, "存储库注册表没有源工厂");
  }

  auto records = db.list_storages();
  if (!records) {
    return records.error();
  }

  std::map<std::string, std::shared_ptr<storage::IStorageSource>> built;
  for (const auto& rec : *records) {
    storage::StorageSpec spec;
    spec.storage_id = rec.storage_id;
    spec.name = rec.name;
    spec.type = rec.type;
    spec.endpoint = rec.endpoint;
    spec.config_json = rec.config_json;
    spec.state = rec.state;

    auto source = factory_->create(spec);
    if (!source) {
      LOG_ERROR << cat("构建存储库失败，已跳过: ", rec.storage_id, " (", rec.name, "): ",
                       source.error().message);
      continue;
    }
    built[rec.storage_id] = std::move(*source);
  }

  std::lock_guard<std::mutex> lock(mu_);
  sources_.swap(built);
  return {};
}

Result<std::shared_ptr<storage::IStorageSource>> StorageRegistry::get(
    const std::string& storage_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = sources_.find(storage_id);
  if (it == sources_.end()) {
    return err(ErrorCode::NotFound, "存储库未注册", "", storage_id);
  }
  return it->second;
}

Status StorageRegistry::validate(const storage::StorageSpec& spec) const {
  if (!factory_) {
    return err(ErrorCode::Internal, "存储库注册表没有源工厂");
  }
  return factory_->validate(spec);
}

Status StorageRegistry::put(const storage::StorageSpec& spec) {
  if (!factory_) {
    return err(ErrorCode::Internal, "存储库注册表没有源工厂");
  }
  auto source = factory_->create(spec);
  if (!source) {
    return source.error();
  }

  std::lock_guard<std::mutex> lock(mu_);
  sources_[spec.storage_id] = std::move(*source);
  return {};
}

Status StorageRegistry::remove(const std::string& storage_id) {
  std::lock_guard<std::mutex> lock(mu_);
  sources_.erase(storage_id);
  return {};
}

void StorageRegistry::clear() {
  std::lock_guard<std::mutex> lock(mu_);
  sources_.clear();
}

} // namespace sb

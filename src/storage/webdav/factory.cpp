#include "storage/webdav/factory.hpp"

#include "result.hpp"
#include "storage/webdav/config.hpp"
#include "storage/webdav/source.hpp"
#include "util.hpp"

#include <memory>
#include <utility>

namespace sb::storage::webdav {

WebDavSourceFactory::WebDavSourceFactory(std::shared_ptr<IWebDavClient> client)
    : client_(std::move(client)) {}

Status WebDavSourceFactory::validate(const storage::StorageSpec& spec) {
  if (spec.type != "webdav") {
    return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type, spec.storage_id);
  }

  auto endpoint = normalize_endpoint(spec.endpoint);
  if (!endpoint) {
    return endpoint.error();
  }

  auto config = parse_config(spec.config_json);
  if (!config) {
    return config.error();
  }

  // WebDAV 恒支持 IRedirectable，所以 redirect=true 没有额外能力要求。
  return {};
}

Result<std::shared_ptr<storage::IStorageSource>> WebDavSourceFactory::create(
    const storage::StorageSpec& spec) {
  if (Status validated = validate(spec); !validated) {
    return validated.error();
  }

  auto config = parse_config(spec.config_json);
  if (!config) {
    return config.error();
  }

  return std::static_pointer_cast<storage::IStorageSource>(
      std::make_shared<WebDavSource>(spec, *config, client_));
}

} // namespace sb::storage::webdav

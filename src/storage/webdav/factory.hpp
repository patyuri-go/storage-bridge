#pragma once

#include "storage/source_factory.hpp"
#include "storage/webdav/transport.hpp"

#include <memory>

namespace sb::storage::webdav {

class WebDavSourceFactory final : public storage::ISourceFactory {
public:
  explicit WebDavSourceFactory(std::shared_ptr<IWebDavClient> client);

  Status validate(const storage::StorageSpec& spec) override;
  Result<std::shared_ptr<storage::IStorageSource>> create(
      const storage::StorageSpec& spec) override;

private:
  std::shared_ptr<IWebDavClient> client_;
};

} // namespace sb::storage::webdav

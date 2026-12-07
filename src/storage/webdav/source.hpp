#pragma once

#include "storage/source.hpp"
#include "storage/spec.hpp"
#include "storage/webdav/config.hpp"
#include "storage/webdav/transport.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace sb::storage::webdav {

// WebDAV 源实现：传输层只认 URL，本类负责把存储根相对 key 映射成
// base_path 下的实际 URL，并实现各项读取能力。
class WebDavSource final : public storage::IStorageSource,
                           public storage::IListable,
                           public storage::IStatable,
                           public storage::IReadable,
                           public storage::IStreamable,
                           public storage::IRedirectable,
                           public storage::ILocatable,
                           public storage::IUploadable {
public:
  WebDavSource(storage::StorageSpec spec, Config config,
               std::shared_ptr<webdav::IWebDavClient> client);

  std::string id() const override;
  std::string type() const override;
  std::string name() const override;

  Status list(const std::string& key, const std::function<Status(const ObjectRef&)>& cb) override;
  Result<ObjectRef> stat(const std::string& key) override;
  Result<std::unique_ptr<storage::IObjectReader>> open(const std::string& key) override;
  Result<std::unique_ptr<storage::IObjectStream>> open_stream(const std::string& key,
                                                              std::int64_t offset) override;

  bool redirect_enabled() const override;
  Result<storage::RedirectTarget> redirect_target(const std::string& key,
                                                  std::size_t probe_bytes) override;

  std::string display_path(const std::string& key) const override;
  std::string uri(const std::string& key) const override;

  Result<std::unique_ptr<io::IByteWriter>>
  open_write(const std::string& key, const storage::UploadOptions& options) override;
  Status move(const std::string& from, const std::string& to,
              const storage::MoveOptions& options) override;
  Status remove(const std::string& key) override;

private:
  Result<std::string> normalize_key(const std::string& key) const;
  std::string path_for(const std::string& key) const;
  std::string url_for(const std::string& key) const;
  Result<webdav::Url> webdav_base(const std::string& key) const;
  Status ensure_parents(const std::string& normalized_key, bool create_parents);
  Status ensure_collection(const std::string& collection_path);

  storage::StorageSpec spec_;
  Config config_;
  Options opts_;
  std::shared_ptr<webdav::IWebDavClient> client_;
};

} // namespace sb::storage::webdav

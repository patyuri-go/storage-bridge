#include "support/http_client.hpp"
#include "support/integration_test.hpp"
#include "support/json_helpers.hpp"
#include "support/mock_webdav.hpp"

#include "storage/source.hpp"
#include "storage/source_factory.hpp"
#include "storage/spec.hpp"
#include "storage_registry/storage_registry.hpp"
#include "web/app_context.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>

namespace sb::test {
namespace {

constexpr const char* kStorageId = "2bd2195e-c611-4242-a4e7-b2ffc8bdbb22";

storage::StorageSpec webdav_spec() {
  storage::StorageSpec spec;
  spec.storage_id = kStorageId;
  spec.name = "文件库";
  spec.type = "webdav";
  spec.endpoint = "127.0.0.1:1";
  spec.config_json = R"({"username":"u","password":"p","base_path":"/dav/"})";
  spec.state = "active";
  return spec;
}

std::string listing_xml() {
  return R"(<?xml version="1.0"?>
<D:multistatus xmlns:D="DAV:">
  <D:response><D:href>/dav/</D:href><D:propstat><D:prop>
    <D:resourcetype><D:collection/></D:resourcetype>
  </D:prop></D:propstat></D:response>
  <D:response><D:href>/dav/b.flac</D:href><D:propstat><D:prop>
    <D:resourcetype/><D:getcontentlength>2</D:getcontentlength>
  </D:prop></D:propstat></D:response>
  <D:response><D:href>/dav/sub/</D:href><D:propstat><D:prop>
    <D:resourcetype><D:collection/></D:resourcetype>
  </D:prop></D:propstat></D:response>
  <D:response><D:href>/dav/a%20b.flac</D:href><D:propstat><D:prop>
    <D:resourcetype/><D:getcontentlength>1</D:getcontentlength>
  </D:prop></D:propstat></D:response>
</D:multistatus>)";
}

class NoListSource final : public storage::IStorageSource {
public:
  explicit NoListSource(storage::StorageSpec spec) : spec_(std::move(spec)) {}
  std::string id() const override { return spec_.storage_id; }
  std::string type() const override { return spec_.type; }
  std::string name() const override { return spec_.name; }

private:
  storage::StorageSpec spec_;
};

class FakeFactory final : public storage::ISourceFactory {
public:
  Status validate(const storage::StorageSpec& spec) override {
    if (spec.type != "noread") {
      return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type, spec.storage_id);
    }
    return {};
  }

  Result<std::shared_ptr<storage::IStorageSource>> create(
      const storage::StorageSpec& spec) override {
    if (spec.type == "noread") {
      return std::static_pointer_cast<storage::IStorageSource>(
          std::make_shared<NoListSource>(spec));
    }
    return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type, spec.storage_id);
  }
};

class ScopedRegistry {
public:
  explicit ScopedRegistry(std::shared_ptr<StorageRegistry> replacement)
      : previous_(web::AppContext::instance().registry) {
    web::AppContext::instance().registry = std::move(replacement);
  }
  ~ScopedRegistry() { web::AppContext::instance().registry = std::move(previous_); }

private:
  std::shared_ptr<StorageRegistry> previous_;
};

TEST_F(IntegrationTest, ListFilesMapsKeysAndSortsDirectoriesFirst) {
  ASSERT_TRUE(runtime().registry().put(webdav_spec()).ok());
  EXPECT_CALL(runtime().webdav(), propfind(testing::_, "/dav/", 1, testing::_))
      .WillOnce(testing::Return(webdav::Response{207, listing_xml(), {}}));

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/storages/") + kStorageId + "/files");

  EXPECT_EQ(response.status, 200);
  const auto body = parse_json(response.body);
  EXPECT_EQ(body["name"].asString(), "文件库");
  EXPECT_EQ(body["base_path"].asString(), "/dav/");
  EXPECT_EQ(body["rel_path"].asString(), "/");
  EXPECT_EQ(body["count"].asUInt64(), 3u);

  const auto& entries = body["entries"];
  ASSERT_EQ(entries.size(), 3u);

  EXPECT_EQ(entries[0]["name"].asString(), "sub");
  EXPECT_TRUE(entries[0]["is_dir"].asBool());
  EXPECT_EQ(entries[0]["rel_path"].asString(), "/sub");
  EXPECT_EQ(entries[0]["path"].asString(), "/dav/sub");

  EXPECT_EQ(entries[1]["name"].asString(), "a b.flac");
  EXPECT_EQ(entries[1]["rel_path"].asString(), "/a b.flac");
  EXPECT_EQ(entries[1]["path"].asString(), "/dav/a b.flac");
  EXPECT_EQ(entries[1]["uri"].asString(), "http://127.0.0.1:1/dav/a b.flac");
  EXPECT_EQ(entries[1]["size"].asInt64(), 1);

  EXPECT_EQ(entries[2]["name"].asString(), "b.flac");
  EXPECT_EQ(entries[2]["rel_path"].asString(), "/b.flac");
}

TEST_F(IntegrationTest, ListFilesWithoutListCapabilityReturns501) {
  auto registry = std::make_shared<StorageRegistry>(std::make_shared<FakeFactory>());
  storage::StorageSpec spec;
  spec.storage_id = kStorageId;
  spec.name = "无目录库";
  spec.type = "noread";
  spec.endpoint = "h:1";
  spec.config_json = "{}";
  spec.state = "active";
  ASSERT_TRUE(registry->put(spec).ok());
  ScopedRegistry swap(registry);

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/storages/") + kStorageId + "/files");

  EXPECT_EQ(response.status, 501);
  const auto body = parse_json(response.body);
  EXPECT_EQ(body["error"]["code"].asString(), "not_supported");
}

} // namespace
} // namespace sb::test

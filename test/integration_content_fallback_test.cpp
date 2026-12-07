#include "support/http_client.hpp"
#include "support/integration_test.hpp"
#include "support/json_helpers.hpp"

#include "db/database.hpp"
#include "storage/source.hpp"
#include "storage/source_factory.hpp"
#include "storage/spec.hpp"
#include "storage_registry/storage_registry.hpp"
#include "web/app_context.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sb::test {
namespace {

constexpr const char* kEntityId = "e7999a44-989d-42bd-8cdd-8bfcd63fd35a";

class StringReader final : public storage::IObjectReader {
public:
  explicit StringReader(std::string data) : data_(std::move(data)) {}

  Result<std::size_t> read_at(std::int64_t offset, void* buf, std::size_t len) override {
    if (offset < 0 || static_cast<std::size_t>(offset) >= data_.size()) {
      return std::size_t{0};
    }
    const std::size_t n = std::min(len, data_.size() - static_cast<std::size_t>(offset));
    std::memcpy(buf, data_.data() + offset, n);
    return n;
  }

private:
  std::string data_;
};

class ReadableSource final : public storage::IStorageSource,
                             public storage::IReadable,
                             public storage::IStatable {
public:
  ReadableSource(storage::StorageSpec spec, std::string data)
      : spec_(std::move(spec)), data_(std::move(data)) {}

  std::string id() const override { return spec_.storage_id; }
  std::string type() const override { return spec_.type; }
  std::string name() const override { return spec_.name; }

  Result<std::unique_ptr<storage::IObjectReader>> open(const std::string&) override {
    return std::unique_ptr<storage::IObjectReader>(new StringReader(data_));
  }

  Result<ObjectRef> stat(const std::string& key) override {
    ObjectRef ref;
    ref.key = key;
    ref.name = "x.png";
    ref.size = data_.size();
    ref.is_dir = false;
    return ref;
  }

private:
  storage::StorageSpec spec_;
  std::string data_;
};

class NoReadSource final : public storage::IStorageSource {
public:
  explicit NoReadSource(storage::StorageSpec spec) : spec_(std::move(spec)) {}

  std::string id() const override { return spec_.storage_id; }
  std::string type() const override { return spec_.type; }
  std::string name() const override { return spec_.name; }

private:
  storage::StorageSpec spec_;
};

class FakeFactory final : public storage::ISourceFactory {
public:
  Status validate(const storage::StorageSpec& spec) override {
    if (spec.type != "readable" && spec.type != "short" && spec.type != "noread") {
      return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type, spec.storage_id);
    }
    return {};
  }

  Result<std::shared_ptr<storage::IStorageSource>> create(
      const storage::StorageSpec& spec) override {
    if (spec.type == "readable") {
      return std::static_pointer_cast<storage::IStorageSource>(
          std::make_shared<ReadableSource>(spec, "hello"));
    }
    if (spec.type == "short") {
      return std::static_pointer_cast<storage::IStorageSource>(
          std::make_shared<ReadableSource>(spec, "hell"));
    }
    if (spec.type == "noread") {
      return std::static_pointer_cast<storage::IStorageSource>(
          std::make_shared<NoReadSource>(spec));
    }
    return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type, spec.storage_id);
  }
};

// 请求处理时从 AppContext 取注册表；用例里临时换成 fake 源，结束后恢复。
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

storage::StorageSpec fake_spec(const std::string& id, const std::string& type,
                               const std::string& name) {
  storage::StorageSpec spec;
  spec.storage_id = id;
  spec.name = name;
  spec.type = type;
  spec.endpoint = "h:1";
  spec.config_json = "{}";
  spec.state = "active";
  return spec;
}

EntityLocation location_for(const std::string& storage_id) {
  EntityLocation loc;
  loc.entity_id = kEntityId;
  loc.sha256 = "c3abc0ac1cbc5b529e6361cdb1bc1584357571851a541504fef48ab3c7386a06";
  loc.size = 5;
  loc.mime_type = "image/png";
  loc.storage_id = storage_id;
  loc.key = "/x.png";
  return loc;
}

TEST_F(IntegrationTest, ContentEmptyFileReturns200WithoutProbing) {
  EntityLocation empty = location_for("s-read");
  empty.size = 0;
  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{empty}));

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.headers.at("content-length"), "0");
  EXPECT_TRUE(response.body.empty());
}

TEST_F(IntegrationTest, ContentFallsBackToReadableStream) {
  auto registry = std::make_shared<StorageRegistry>(std::make_shared<FakeFactory>());
  ASSERT_TRUE(registry->put(fake_spec("s-read", "readable", "可读库")).ok());
  ScopedRegistry swap(registry);

  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{location_for("s-read")}));

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.body, "hello");
  EXPECT_EQ(response.headers.at("content-length"), "5");
  EXPECT_EQ(response.headers.at("accept-ranges"), "bytes");
}

TEST_F(IntegrationTest, ContentReadableHonoursRange) {
  auto registry = std::make_shared<StorageRegistry>(std::make_shared<FakeFactory>());
  ASSERT_TRUE(registry->put(fake_spec("s-read", "readable", "可读库")).ok());
  ScopedRegistry swap(registry);

  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{location_for("s-read")}));

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content",
               {"Range: bytes=1-3"});

  EXPECT_EQ(response.status, 206);
  EXPECT_EQ(response.body, "ell");
  EXPECT_EQ(response.headers.at("content-range"), "bytes 1-3/5");
}

TEST_F(IntegrationTest, ContentReturns502WhenStreamSizeDiffers) {
  auto registry = std::make_shared<StorageRegistry>(std::make_shared<FakeFactory>());
  ASSERT_TRUE(registry->put(fake_spec("s-short", "short", "短文件库")).ok());
  ScopedRegistry swap(registry);

  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{location_for("s-short")}));

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 502);
  const auto body = parse_json(response.body);
  EXPECT_EQ(body["error"]["code"].asString(), "network");
  EXPECT_NE(body["error"]["detail"].asString().find("文件大小与数据库不一致"),
            std::string::npos);
}

TEST_F(IntegrationTest, ContentWithoutReadCapabilityReturns501) {
  auto registry = std::make_shared<StorageRegistry>(std::make_shared<FakeFactory>());
  ASSERT_TRUE(registry->put(fake_spec("s-none", "noread", "只读元数据库")).ok());
  ScopedRegistry swap(registry);

  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{location_for("s-none")}));

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 501);
  const auto body = parse_json(response.body);
  EXPECT_EQ(body["error"]["code"].asString(), "not_supported");
}

} // namespace
} // namespace sb::test

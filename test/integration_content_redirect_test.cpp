#include "support/http_client.hpp"
#include "support/integration_test.hpp"
#include "support/json_helpers.hpp"
#include "support/mock_webdav.hpp"

#include "db/database.hpp"
#include "storage/spec.hpp"
#include "storage/webdav/transport.hpp"
#include "storage_registry/storage_registry.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace sb::test {
namespace {

constexpr const char* kEntityId = "e7999a44-989d-42bd-8cdd-8bfcd63fd35a";
constexpr const char* kStorageId = "2bd2195e-c611-4242-a4e7-b2ffc8bdbb22";
constexpr const char* kSignedUrl = "https://signed.example/x.png?X-Amz-Signature=abc";

storage::StorageSpec redirect_spec() {
  storage::StorageSpec spec;
  spec.storage_id = kStorageId;
  spec.name = "img";
  spec.type = "webdav";
  spec.endpoint = "127.0.0.1:1";
  spec.config_json = R"({"username":"u","password":"p","base_path":"/dav/","redirect":true})";
  spec.state = "active";
  return spec;
}

EntityLocation redirect_location() {
  EntityLocation loc;
  loc.entity_id = kEntityId;
  loc.sha256 = "c3abc0ac1cbc5b529e6361cdb1bc1584357571851a541504fef48ab3c7386a06";
  loc.size = 10;
  loc.mime_type = "image/png";
  loc.storage_id = kStorageId;
  loc.key = "/x.png";
  return loc;
}

TEST_F(IntegrationTest, ContentReturns302ForRedirectStorage) {
  ASSERT_TRUE(runtime().registry().put(redirect_spec()).ok());
  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{redirect_location()}));

  EXPECT_CALL(runtime().webdav(),
              open_stream(testing::_, "/dav/x.png", testing::_, testing::_))
      .WillOnce([](const webdav::Url&, const std::string&,
                   const std::vector<std::string>&, const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.redirect_count = 1;
        stream.effective_url = kSignedUrl;
        stream.headers["content-length"] = "10";
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 302);
  EXPECT_EQ(response.headers.at("location"), kSignedUrl);
  EXPECT_EQ(response.headers.at("cache-control"), "no-store");
}

TEST_F(IntegrationTest, ContentReturns302EvenWithoutRedirectCount) {
  ASSERT_TRUE(runtime().registry().put(redirect_spec()).ok());
  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{redirect_location()}));

  // redirect=true 是响应策略：上游没有发生 3xx 也返回直链。
  EXPECT_CALL(runtime().webdav(),
              open_stream(testing::_, "/dav/x.png",
                          testing::ElementsAre("Range: bytes=0-0"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&,
                   const std::vector<std::string>&, const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.redirect_count = 0;
        stream.effective_url = kSignedUrl;
        stream.headers["content-length"] = "10";
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 302);
  EXPECT_EQ(response.headers.at("location"), kSignedUrl);
  EXPECT_EQ(response.headers.at("cache-control"), "no-store");
}

TEST_F(IntegrationTest, Content302RangeStillReturns302) {
  ASSERT_TRUE(runtime().registry().put(redirect_spec()).ok());
  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{redirect_location()}));

  EXPECT_CALL(runtime().webdav(),
              open_stream(testing::_, "/dav/x.png",
                          testing::ElementsAre("Range: bytes=0-0"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&,
                   const std::vector<std::string>&, const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.effective_url = kSignedUrl;
        stream.headers["content-length"] = "10";
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  const HttpResponse response = http_get(
      runtime().port(), std::string("/api/entities/") + kEntityId + "/content",
      {"Range: bytes=2-5"});

  // 客户端 Range 不改变 302 策略：客户端自行对最终 URL 重发 Range。
  EXPECT_EQ(response.status, 302);
  EXPECT_EQ(response.headers.at("location"), kSignedUrl);
}

TEST_F(IntegrationTest, ContentReturns502WhenRedirectSizeDiffers) {
  ASSERT_TRUE(runtime().registry().put(redirect_spec()).ok());
  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{redirect_location()}));

  EXPECT_CALL(runtime().webdav(),
              open_stream(testing::_, "/dav/x.png",
                          testing::ElementsAre("Range: bytes=0-0"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&,
                   const std::vector<std::string>&, const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.effective_url = kSignedUrl;
        stream.headers["content-length"] = "9";
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 502);
  const auto body = parse_json(response.body);
  EXPECT_EQ(body["error"]["code"].asString(), "network");
  EXPECT_NE(body["error"]["detail"].asString().find("文件大小与数据库不一致"),
            std::string::npos);
}

TEST_F(IntegrationTest, ContentUsesStatWhenRedirectSizeMissing) {
  ASSERT_TRUE(runtime().registry().put(redirect_spec()).ok());
  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{redirect_location()}));

  EXPECT_CALL(runtime().webdav(),
              open_stream(testing::_, "/dav/x.png",
                          testing::ElementsAre("Range: bytes=0-0"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&,
                   const std::vector<std::string>&, const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.effective_url = kSignedUrl;
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  const std::string xml = R"(<?xml version="1.0"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>/dav/x.png</D:href>
    <D:propstat><D:prop><D:resourcetype/><D:getcontentlength>10</D:getcontentlength></D:prop></D:propstat>
  </D:response>
</D:multistatus>)";
  EXPECT_CALL(runtime().webdav(), propfind(testing::_, "/dav/x.png", 0, testing::_))
      .WillOnce(testing::Return(webdav::Response{207, xml, {}}));

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 302);
  EXPECT_EQ(response.headers.at("location"), kSignedUrl);
}

} // namespace
} // namespace sb::test
#include "support/http_client.hpp"
#include "support/integration_test.hpp"
#include "support/json_helpers.hpp"
#include "support/mock_webdav.hpp"

#include "pg_store.hpp"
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
        return stream;
      });

  const HttpResponse response =
      http_get(runtime().port(), std::string("/api/entities/") + kEntityId + "/content");

  EXPECT_EQ(response.status, 302);
  EXPECT_EQ(response.headers.at("location"), kSignedUrl);
  EXPECT_EQ(response.headers.at("cache-control"), "no-store");
}

TEST_F(IntegrationTest, ContentFallsBackToStreamWhenRedirectNotFollowed) {
  ASSERT_TRUE(runtime().registry().put(redirect_spec()).ok());
  EXPECT_CALL(runtime().db(), list_entity_locations(kEntityId))
      .WillOnce(testing::Return(std::vector<EntityLocation>{redirect_location()}));

  // 第一次是 redirect_target 探测：libcurl 没跟随 3xx，不能返回 302
  EXPECT_CALL(runtime().webdav(),
              open_stream(testing::_, "/dav/x.png",
                          testing::ElementsAre("Range: bytes=0-0"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&,
                   const std::vector<std::string>&, const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.redirect_count = 0;
        return stream;
      });
  // 回退到流式读取
  EXPECT_CALL(runtime().webdav(), open_stream(testing::_, "/dav/x.png", testing::IsEmpty(),
                                             testing::_))
      .WillOnce([](const webdav::Url&, const std::string&,
                   const std::vector<std::string>&, const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        auto data = std::make_shared<std::string>("0123456789");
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

  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.body, "0123456789");
  EXPECT_EQ(response.headers.at("content-length"), "10");
}

} // namespace
} // namespace sb::test
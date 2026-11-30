#include "support/http_client.hpp"
#include "support/integration_test.hpp"
#include "support/json_helpers.hpp"
#include "support/mock_webdav.hpp"

#include "pg_store.hpp"
#include "webdav.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace sb::test {
namespace {

constexpr const char* kEntityId = "e7999a44-989d-42bd-8cdd-8bfcd63fd35a";
constexpr const char* kSignedUrl = "https://signed.example/x.png?X-Amz-Signature=abc";

EntityLocation redirect_location() {
  EntityLocation loc;
  loc.entity_id = kEntityId;
  loc.sha256 = "c3abc0ac1cbc5b529e6361cdb1bc1584357571851a541504fef48ab3c7386a06";
  loc.size = 10;
  loc.mime_type = "image/png";
  loc.storage_id = "2bd2195e-c611-4242-a4e7-b2ffc8bdbb22";
  loc.key = "/x.png";
  loc.storage_name = "img";
  loc.storage_type = "webdav";
  loc.storage_endpoint = "127.0.0.1:1";
  loc.storage_config_json =
      R"({"username":"u","password":"p","base_path":"/dav/","redirect":true})";
  loc.storage_state = "active";
  return loc;
}

TEST_F(IntegrationTest, ContentReturns302ForRedirectStorage) {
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

} // namespace
} // namespace sb::test
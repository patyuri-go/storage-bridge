#include "storage/webdav/config.hpp"
#include "support/assertions.hpp"

#include <gtest/gtest.h>

#include <string>

namespace sb::storage::webdav {
namespace {

TEST(UnitWebdavConfig, StripEndpoint) {
  EXPECT_EQ(strip_endpoint("http://h:5244/"), "h:5244");
  EXPECT_EQ(strip_endpoint("https://h"), "h");
  EXPECT_EQ(strip_endpoint("h:1"), "h:1");
}

TEST(UnitWebdavConfig, NormalizeEndpoint) {
  EXPECT_EQ(*normalize_endpoint(" http://h:5244/ "), "h:5244");
  EXPECT_EQ(*normalize_endpoint("example.com"), "example.com");

  for (const char* bad : {"", "   ", "h/dav", "h h"}) {
    SCOPED_TRACE(bad);
    expect_error(normalize_endpoint(bad), ErrorCode::InvalidArgument);
  }
}

TEST(UnitWebdavConfig, NormalizeBasePath) {
  EXPECT_EQ(*normalize_base_path("dav//tian/"), "/dav/tian/");
  EXPECT_EQ(*normalize_base_path("/"), "/");
  EXPECT_EQ(*normalize_base_path("  /a//b  "), "/a/b/");
  expect_error(normalize_base_path("   "), ErrorCode::InvalidArgument);
}

TEST(UnitWebdavConfig, RootUrlFor) {
  EXPECT_EQ(root_url_for("h:5244"), "http://h:5244");
  EXPECT_EQ(root_url_for("http://h:5244/"), "http://h:5244");
  EXPECT_EQ(root_url_for("example.com"), "http://example.com");
}

TEST(UnitWebdavConfig, ParseConfig) {
  auto config = parse_config(R"({"username":"u","password":"p","base_path":"/dav"})");
  ASSERT_TRUE(config.ok());
  EXPECT_EQ(config->username, "u");
  EXPECT_EQ(config->password, "p");
  EXPECT_EQ(config->base_path, "/dav/");
  EXPECT_FALSE(config->redirect);

  auto redirected =
      parse_config(R"({"username":"u","password":"p","base_path":"/dav","redirect":true})");
  ASSERT_TRUE(redirected.ok());
  EXPECT_TRUE(redirected->redirect);

  auto null_redirect =
      parse_config(R"({"username":"u","password":"p","base_path":"/dav","redirect":null})");
  ASSERT_TRUE(null_redirect.ok());
  EXPECT_FALSE(null_redirect->redirect);

  auto redirect_bad =
      parse_config(R"({"username":"u","password":"p","base_path":"/dav","redirect":"yes"})");
  expect_error(redirect_bad, ErrorCode::InvalidArgument, "redirect");

  expect_error(parse_config(R"({"password":"p","base_path":"/dav"})"),
               ErrorCode::InvalidArgument, "username");
  expect_error(parse_config(R"({"username":"u","base_path":"/dav"})"),
               ErrorCode::InvalidArgument, "password");
  expect_error(parse_config(R"({"username":"u","password":"p"})"),
               ErrorCode::InvalidArgument, "base_path");
  expect_error(parse_config("not-json"), ErrorCode::InvalidArgument, "JSON");
}

} // namespace
} // namespace sb::storage::webdav

#include "storage/webdav/factory.hpp"
#include "storage/webdav/source.hpp"
#include "support/assertions.hpp"
#include "support/mock_webdav.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace sb::storage::webdav {
namespace {

storage::StorageSpec make_spec() {
  storage::StorageSpec spec;
  spec.storage_id = "sid";
  spec.name = "测试库";
  spec.type = "webdav";
  spec.endpoint = "h:1";
  spec.config_json = R"({"username":"u","password":"p","base_path":"/dav/"})";
  spec.state = "active";
  return spec;
}

Config make_config(bool redirect = false) {
  Config config;
  config.username = "u";
  config.password = "p";
  config.base_path = "/dav/";
  config.redirect = redirect;
  return config;
}

std::string propfind_xml() {
  return R"(<?xml version="1.0"?>
<D:multistatus xmlns:D="DAV:">
  <D:response>
    <D:href>/dav/</D:href>
    <D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav/a%20b.flac</D:href>
    <D:propstat><D:prop><D:resourcetype/><D:getcontentlength>1234</D:getcontentlength></D:prop></D:propstat>
  </D:response>
  <D:response>
    <D:href>/dav/sub/</D:href>
    <D:propstat><D:prop><D:resourcetype><D:collection/></D:resourcetype></D:prop></D:propstat>
  </D:response>
</D:multistatus>)";
}

webdav::Stream string_stream(std::shared_ptr<std::string> data) {
  webdav::Stream stream;
  stream.status = 200;
  stream.read = [data](char* buf, std::size_t n) -> long long {
    // 用 stream 自身无法保存游标，借助 GMock 每次返回新对象时把数据整块吐出。
    const std::size_t len = std::min(n, data->size());
    std::memcpy(buf, data->data(), len);
    data->erase(0, len);
    return static_cast<long long>(len);
  };
  return stream;
}

TEST(UnitWebdavSource, AdvertisesAllReadCapabilities) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  EXPECT_EQ(source.id(), "sid");
  EXPECT_EQ(source.type(), "webdav");
  EXPECT_EQ(source.name(), "测试库");
  EXPECT_NE(dynamic_cast<storage::IListable*>(&source), nullptr);
  EXPECT_NE(dynamic_cast<storage::IStatable*>(&source), nullptr);
  EXPECT_NE(dynamic_cast<storage::IReadable*>(&source), nullptr);
  EXPECT_NE(dynamic_cast<storage::IStreamable*>(&source), nullptr);
  EXPECT_NE(dynamic_cast<storage::IRedirectable*>(&source), nullptr);
  EXPECT_NE(dynamic_cast<storage::ILocatable*>(&source), nullptr);
}

TEST(UnitWebdavSource, ListMapsKeysAndSkipsSelf) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  EXPECT_CALL(*mock, propfind(testing::_, "/dav/", 1, testing::_))
      .WillOnce(testing::Return(webdav::Response{207, propfind_xml(), {}}));

  std::vector<ObjectRef> refs;
  Status listed = source.list("/", [&](const ObjectRef& ref) {
    refs.push_back(ref);
    return Status{};
  });
  ASSERT_TRUE(listed.ok());
  ASSERT_EQ(refs.size(), 2u);

  EXPECT_EQ(refs[0].key, "/a b.flac");
  EXPECT_EQ(refs[0].name, "a b.flac");
  EXPECT_EQ(refs[0].size, 1234u);
  EXPECT_FALSE(refs[0].is_dir);

  EXPECT_EQ(refs[1].key, "/sub");
  EXPECT_EQ(refs[1].name, "sub");
  EXPECT_TRUE(refs[1].is_dir);
}

TEST(UnitWebdavSource, ListRejectsBadKeysAndHttpErrors) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  expect_error(source.list("a", [](const ObjectRef&) { return Status{}; }),
               ErrorCode::InvalidArgument, "/");
  expect_error(source.list("/a/../b", [](const ObjectRef&) { return Status{}; }),
               ErrorCode::InvalidArgument, "..");

  EXPECT_CALL(*mock, propfind(testing::_, "/dav/", 1, testing::_))
      .WillOnce(testing::Return(webdav::Response{404, "", {}}));
  expect_error(source.list("/", [](const ObjectRef&) { return Status{}; }),
               ErrorCode::Storage, "列目录失败");
}

TEST(UnitWebdavSource, StatMapsKeyAndRetriesTrailingSlash) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  const std::string file_xml = R"(<D:multistatus xmlns:D="DAV:">
<D:response><D:href>/dav/a%20b.flac</D:href><D:propstat><D:prop>
<D:resourcetype/><D:getcontentlength>9</D:getcontentlength>
</D:prop></D:propstat></D:response></D:multistatus>)";
  EXPECT_CALL(*mock, propfind(testing::_, "/dav/a b.flac", 0, testing::_))
      .WillOnce(testing::Return(webdav::Response{207, file_xml, {}}));

  auto file = source.stat("/a b.flac");
  ASSERT_TRUE(file.ok());
  EXPECT_EQ(file->key, "/a b.flac");
  EXPECT_EQ(file->name, "a b.flac");
  EXPECT_EQ(file->size, 9u);
  EXPECT_FALSE(file->is_dir);

  const std::string dir_xml = R"(<D:multistatus xmlns:D="DAV:">
<D:response><D:href>/dav/dir/</D:href><D:propstat><D:prop>
<D:resourcetype><D:collection/></D:resourcetype>
</D:prop></D:propstat></D:response></D:multistatus>)";
  EXPECT_CALL(*mock, propfind(testing::_, "/dav/dir", 0, testing::_))
      .WillOnce(testing::Return(webdav::Response{404, "", {}}));
  EXPECT_CALL(*mock, propfind(testing::_, "/dav/dir/", 0, testing::_))
      .WillOnce(testing::Return(webdav::Response{207, dir_xml, {}}));

  auto dir = source.stat("/dir");
  ASSERT_TRUE(dir.ok());
  EXPECT_EQ(dir->key, "/dir");
  EXPECT_TRUE(dir->is_dir);
}

TEST(UnitWebdavSource, OpenRejectsDirectories) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  const std::string dir_xml = R"(<D:multistatus xmlns:D="DAV:">
<D:response><D:href>/dav/dir</D:href><D:propstat><D:prop>
<D:resourcetype><D:collection/></D:resourcetype>
</D:prop></D:propstat></D:response></D:multistatus>)";
  EXPECT_CALL(*mock, propfind(testing::_, "/dav/dir", 0, testing::_))
      .WillOnce(testing::Return(webdav::Response{207, dir_xml, {}}));

  expect_error(source.open("/dir"), ErrorCode::InvalidArgument, "目录");
}

TEST(UnitWebdavSource, OpenReadsThroughReader) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  const std::string file_xml = R"(<D:multistatus xmlns:D="DAV:">
<D:response><D:href>/dav/a.flac</D:href><D:propstat><D:prop>
<D:resourcetype/><D:getcontentlength>5</D:getcontentlength>
</D:prop></D:propstat></D:response></D:multistatus>)";
  EXPECT_CALL(*mock, propfind(testing::_, "/dav/a.flac", 0, testing::_))
      .WillOnce(testing::Return(webdav::Response{207, file_xml, {}}));
  EXPECT_CALL(*mock, open_stream(testing::_, "/dav/a.flac", testing::IsEmpty(), testing::_))
      .WillOnce(testing::Return(string_stream(std::make_shared<std::string>("hello"))));

  auto reader = source.open("/a.flac");
  ASSERT_TRUE(reader.ok());

  char buf[5] = {};
  auto got = (*reader)->read_at(0, buf, sizeof(buf));
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(*got, 5u);
  EXPECT_EQ(std::string(buf, 5), "hello");
}

TEST(UnitWebdavSource, OpenStreamSkipsWhenServerIgnoresRange) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  EXPECT_CALL(*mock,
              open_stream(testing::_, "/dav/a.flac",
                          testing::ElementsAre("Range: bytes=2-"), testing::_))
      .WillOnce(testing::Return(string_stream(std::make_shared<std::string>("0123456789"))));

  auto stream = source.open_stream("/a.flac", 2);
  ASSERT_TRUE(stream.ok());

  char buf[4] = {};
  auto got = (*stream)->read(buf, sizeof(buf));
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(*got, 4u);
  EXPECT_EQ(std::string(buf, 4), "2345");
}

TEST(UnitWebdavSource, RedirectReturnsEffectiveUrlEvenWithout3xx) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(true), mock);

  EXPECT_CALL(*mock,
              open_stream(testing::_, "/dav/a.flac",
                          testing::ElementsAre("Range: bytes=0-0"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&, const std::vector<std::string>&,
                   const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.redirect_count = 0;
        stream.effective_url = "https://x/a.flac";
        stream.headers["content-length"] = "1234";
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });
  auto target = source.redirect_target("/a.flac", 1);
  ASSERT_TRUE(target.ok());
  EXPECT_EQ(target->url, "https://x/a.flac");
  ASSERT_TRUE(target->size.has_value());
  EXPECT_EQ(*target->size, 1234);

  EXPECT_CALL(*mock,
              open_stream(testing::_, "/dav/a.flac",
                          testing::ElementsAre("Range: bytes=0-0"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&, const std::vector<std::string>&,
                   const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 206;
        stream.redirect_count = 2;
        stream.effective_url = "https://signed.example/a.flac?sig=1";
        stream.headers["content-range"] = "bytes 0-0/1234";
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });
  auto redirected = source.redirect_target("/a.flac", 1);
  ASSERT_TRUE(redirected.ok());
  EXPECT_EQ(redirected->url, "https://signed.example/a.flac?sig=1");
  ASSERT_TRUE(redirected->size.has_value());
  EXPECT_EQ(*redirected->size, 1234);

  EXPECT_TRUE(source.redirect_enabled());
}

TEST(UnitWebdavSource, FactoryValidateRejectsWrongTypeAndBadConfig) {
  WebDavSourceFactory factory(nullptr);

  auto spec = make_spec();
  spec.type = "s3";
  expect_error(factory.validate(spec), ErrorCode::NotSupported, "不支持的存储类型");

  spec = make_spec();
  spec.config_json = "{";
  expect_error(factory.validate(spec), ErrorCode::InvalidArgument, "不是合法 JSON");
}

TEST(UnitWebdavSource, OpenStreamReportsTotalSize) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  EXPECT_CALL(*mock,
              open_stream(testing::_, "/dav/a.flac",
                          testing::ElementsAre("Range: bytes=2-"), testing::_))
      .WillOnce([](const webdav::Url&, const std::string&, const std::vector<std::string>&,
                   const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 206;
        stream.headers["content-range"] = "bytes 2-3/1234";
        auto data = std::make_shared<std::string>("23");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  auto stream = source.open_stream("/a.flac", 2);
  ASSERT_TRUE(stream.ok());
  auto* sized = dynamic_cast<storage::ISizedStream*>((*stream).get());
  ASSERT_NE(sized, nullptr);
  ASSERT_TRUE(sized->total_size().has_value());
  EXPECT_EQ(*sized->total_size(), 1234);
}

TEST(UnitWebdavSource, RedirectRejectsUserInfo) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(true), mock);

  EXPECT_CALL(*mock, open_stream(testing::_, "/dav/a.flac", testing::_, testing::_))
      .WillOnce([](const webdav::Url&, const std::string&, const std::vector<std::string>&,
                   const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.effective_url = "https://user:pass@x/a.flac";
        stream.headers["content-length"] = "1";
        auto data = std::make_shared<std::string>("x");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  expect_error(source.redirect_target("/a.flac", 1), ErrorCode::Storage, "包含凭据");
}

TEST(UnitWebdavSource, RedirectFailsWhenProbeReadsNoBytes) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(true), mock);

  EXPECT_CALL(*mock, open_stream(testing::_, "/dav/a.flac", testing::_, testing::_))
      .WillOnce([](const webdav::Url&, const std::string&, const std::vector<std::string>&,
                   const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        stream.effective_url = "https://signed.example/a.flac";
        stream.headers["content-length"] = "1";
        stream.read = [](char*, std::size_t) -> long long { return 0; };
        return stream;
      });

  auto result = source.redirect_target("/a.flac", 1);
  expect_error(result, ErrorCode::Storage, "重定向探测失败");
  EXPECT_NE(result.error().detail.find("只读到 0 字节"), std::string::npos);
}

TEST(UnitWebdavSource, LocatableUsesBasePathAndUrl) {
  auto mock = std::make_shared<testing::NiceMock<::sb::test::MockWebDav>>();
  WebDavSource source(make_spec(), make_config(), mock);

  EXPECT_EQ(source.display_path("/"), "/dav/");
  EXPECT_EQ(source.display_path("/a/b"), "/dav/a/b");
  EXPECT_EQ(source.uri("/a/b"), "http://h:1/dav/a/b");
}

} // namespace
} // namespace sb::storage::webdav

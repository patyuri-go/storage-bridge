#include "job_worker.hpp"
#include "db/database.hpp"
#include "scan_job.hpp"
#include "storage/source.hpp"
#include "storage/webdav/source.hpp"
#include "support/assertions.hpp"
#include "support/mock_database.hpp"
#include "support/mock_webdav.hpp"
#include "db/db_pool.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace sb {
namespace {

namespace webdav = storage::webdav;

class FakeSource final : public storage::IStorageSource {
public:
  std::string id() const override { return "sid"; }
  std::string type() const override { return "webdav"; }
  std::string name() const override { return "test"; }
};

TEST(UnitScanJob, TwoLevelKey) {
  EXPECT_EQ(two_level_key(""), "");
  EXPECT_EQ(two_level_key("/"), "");
  EXPECT_EQ(two_level_key("/f.txt"), "f.txt");
  EXPECT_EQ(two_level_key("/s1/f.txt"), "s1/f.txt");
  EXPECT_EQ(two_level_key("/a/b/c.flac"), "b/c.flac");
  EXPECT_EQ(two_level_key("a//b///c"), "b/c");
}

TEST(UnitScanJob, JoinKey) {
  EXPECT_EQ(join_key("/a", "b"), "/a/b");
  EXPECT_EQ(join_key("/", "b"), "/b");
  EXPECT_EQ(join_key("", "b"), "/b");
  EXPECT_EQ(join_key("/a", ""), "/a");
}

TEST(UnitScanJob, RejectsInvalidContextOrUri) {
  auto missing_ctx = make_scan_file_job(nullptr, ObjectRef{}, "/a");
  expect_error(missing_ctx, ErrorCode::InvalidArgument, "source");

  auto ctx = std::make_shared<ScanContext>();
  ctx->source = std::make_shared<FakeSource>();
  expect_error(make_scan_file_job(ctx, ObjectRef{}, ""), ErrorCode::InvalidArgument,
               "file_key");
  expect_error(make_scan_folder_job(ctx, ""), ErrorCode::InvalidArgument, "folder_key");
}

TEST(UnitScanJob, BuildsJobs) {
  auto ctx = std::make_shared<ScanContext>();
  ctx->source = std::make_shared<FakeSource>();

  auto file = make_scan_file_job(ctx, ObjectRef{}, "/a.flac");
  ASSERT_TRUE(file.ok());
  EXPECT_NE(*file, nullptr);

  auto folder = make_scan_folder_job(ctx, "/dir");
  ASSERT_TRUE(folder.ok());
  EXPECT_NE(*folder, nullptr);
}

TEST(UnitScanJob, FullScanHashesAndRecordsFile) {
  auto mock = std::make_shared<::testing::NiceMock<::sb::test::MockWebDav>>();

  storage::StorageSpec spec;
  spec.storage_id = "sid";
  spec.name = "测试库";
  spec.type = "webdav";
  spec.endpoint = "h:1";
  spec.config_json = "{}";
  storage::webdav::Config config;
  config.username = "u";
  config.password = "p";
  config.base_path = "/dav/";
  auto source = std::make_shared<storage::webdav::WebDavSource>(spec, config, mock);

  const std::string file_xml = R"(<D:multistatus xmlns:D="DAV:">
<D:response><D:href>/dav/a.flac</D:href><D:propstat><D:prop>
<D:resourcetype/><D:getcontentlength>5</D:getcontentlength>
</D:prop></D:propstat></D:response></D:multistatus>)";
  EXPECT_CALL(*mock, propfind(::testing::_, "/dav/a.flac", 0, ::testing::_))
      .WillOnce(::testing::Return(webdav::Response{207, file_xml, {}}));
  EXPECT_CALL(*mock, open_stream(::testing::_, "/dav/a.flac", ::testing::IsEmpty(),
                                 ::testing::_))
      .WillOnce([](const webdav::Url&, const std::string&, const std::vector<std::string>&,
                   const webdav::ClientOptions&) {
        webdav::Stream stream;
        stream.status = 200;
        auto data = std::make_shared<std::string>("hello");
        stream.read = [data](char* buf, std::size_t n) -> long long {
          const std::size_t len = std::min(n, data->size());
          std::memcpy(buf, data->data(), len);
          data->erase(0, len);
          return static_cast<long long>(len);
        };
        return stream;
      });

  auto db_mock = std::make_unique<::testing::NiceMock<::sb::test::MockDatabase>>();
  auto* db = db_mock.get();
  std::vector<std::unique_ptr<IDatabase>> stores;
  stores.push_back(std::move(db_mock));
  auto pool = DbPool::create_with_stores(std::move(stores));
  ASSERT_TRUE(pool.ok());

  EXPECT_CALL(*db, record_file("sid", "/a.flac",
                               "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824",
                               5, "audio/flac"))
      .WillOnce(::testing::Return(Result<FileRecordOutcome>(FileRecordOutcome{})));

  auto ctx = std::make_shared<ScanContext>();
  ctx->source = source;
  ctx->db = pool->get();
  ctx->mode = ScanMode::Full;

  ObjectRef file_ref;
  file_ref.key = "/a.flac";
  file_ref.name = "a.flac";
  auto job = make_scan_file_job(ctx, file_ref, "/a.flac");
  ASSERT_TRUE(job.ok());

  JobWorker worker(1, 10);
  Status st = (*job)->run(worker);
  EXPECT_TRUE(st.ok()) << st.error().to_string();
}

TEST(UnitScanJob, VerifySkipsWhenSizeMatches) {
  auto mock = std::make_shared<::testing::NiceMock<::sb::test::MockWebDav>>();

  storage::StorageSpec spec;
  spec.storage_id = "sid";
  spec.name = "测试库";
  spec.type = "webdav";
  spec.endpoint = "h:1";
  spec.config_json = "{}";
  storage::webdav::Config config;
  config.username = "u";
  config.password = "p";
  config.base_path = "/dav/";
  auto source = std::make_shared<storage::webdav::WebDavSource>(spec, config, mock);

  EXPECT_CALL(*mock, propfind(::testing::_, ::testing::_, ::testing::_, ::testing::_)).Times(0);
  EXPECT_CALL(*mock, open_stream(::testing::_, ::testing::_, ::testing::_, ::testing::_))
      .Times(0);

  auto db_mock = std::make_unique<::testing::NiceMock<::sb::test::MockDatabase>>();
  auto* db = db_mock.get();
  std::vector<std::unique_ptr<IDatabase>> stores;
  stores.push_back(std::move(db_mock));
  auto pool = DbPool::create_with_stores(std::move(stores));
  ASSERT_TRUE(pool.ok());

  EXPECT_CALL(*db, location_matches_size("sid", "a.flac", 5))
      .WillOnce(::testing::Return(Result<bool>(true)));

  auto ctx = std::make_shared<ScanContext>();
  ctx->source = source;
  ctx->db = pool->get();
  ctx->mode = ScanMode::Verify;

  ObjectRef ref;
  ref.key = "/a.flac";
  ref.name = "a.flac";
  ref.size = 5;
  auto job = make_scan_file_job(ctx, ref, "/a.flac");
  ASSERT_TRUE(job.ok());

  JobWorker worker(1, 10);
  Status st = (*job)->run(worker);
  EXPECT_TRUE(st.ok()) << st.error().to_string();
}

} // namespace
} // namespace sb

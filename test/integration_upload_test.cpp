#include "storage_registry/storage_registry.hpp"
#include "support/fake_entity_repository.hpp"
#include "support/fake_upload.hpp"
#include "support/http_client.hpp"
#include "support/integration_test.hpp"
#include "support/json_helpers.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>

namespace sb::test {
namespace {

constexpr const char* kStorageId = "33333333-3333-3333-3333-333333333333";

// 最小合法 PNG（1x1），libmagic 识别为 image/png。
constexpr std::array<std::uint8_t, 68> kPng = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00,
    0x0b, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63, 0x60, 0x00, 0x02, 0x00,
    0x00, 0x05, 0x00, 0x01, 0xe9, 0xfa, 0xdc, 0xd8, 0x00, 0x00, 0x00, 0x00,
    0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

constexpr const char* kPngSha =
    "2aa4fa20701cdd6d8d56046069001186b5267e3ee7d0ef618ad2f4a683723e11";

class IntegrationUploadTest : public IntegrationTest {
protected:
  void SetUp() override {
    IntegrationTest::SetUp();
    ASSERT_TRUE(runtime().registry().put(upload_spec(kStorageId)).ok());
  }

  std::string create_task() {
    const HttpResponse response = http_request(
        runtime().port(), "POST", std::string("/api/storages/") + kStorageId + "/uploads");
    EXPECT_EQ(response.status, 201) << response.body;
    return parse_json(response.body)["task_id"].asString();
  }

  HttpResponse upload(const std::string& task_id, const std::string& body) {
    return http_request(runtime().port(), "PUT",
                        "/api/uploads/" + task_id + "/content", body,
                        {"Content-Type: application/octet-stream"});
  }

  HttpResponse commit(const std::string& task_id) {
    return http_request(runtime().port(), "POST",
                        "/api/uploads/" + task_id + "/commit");
  }

  static std::string png() {
    return std::string(reinterpret_cast<const char*>(kPng.data()), kPng.size());
  }
};

TEST_F(IntegrationUploadTest, CreateReturnsTaskAndUrls) {
  const HttpResponse response = http_request(
      runtime().port(), "POST", std::string("/api/storages/") + kStorageId + "/uploads");

  EXPECT_EQ(response.status, 201) << response.body;
  const auto body = parse_json(response.body);
  const std::string task_id = body["task_id"].asString();
  EXPECT_EQ(task_id.size(), 32u);
  EXPECT_EQ(body["upload_url"].asString(), "/api/uploads/" + task_id + "/content");
  EXPECT_EQ(body["commit_url"].asString(), "/api/uploads/" + task_id + "/commit");
  EXPECT_EQ(body["max_upload_bytes"].asUInt64(), 2u * 1024u * 1024u);
}

TEST_F(IntegrationUploadTest, CreateRejectsInvalidStorageId) {
  const HttpResponse response =
      http_request(runtime().port(), "POST", "/api/storages/not-a-uuid/uploads");
  EXPECT_EQ(response.status, 400) << response.body;
  EXPECT_EQ(parse_json(response.body)["error"]["code"].asString(), "invalid_argument");
}

TEST_F(IntegrationUploadTest, CreateRejectsUnknownStorage) {
  const HttpResponse response = http_request(
      runtime().port(), "POST",
      "/api/storages/99999999-9999-9999-9999-999999999999/uploads");
  EXPECT_EQ(response.status, 404) << response.body;
  EXPECT_EQ(parse_json(response.body)["error"]["code"].asString(), "not_found");
}

TEST_F(IntegrationUploadTest, UploadAndCommitStoresEntity) {
  const std::string task_id = create_task();
  ASSERT_EQ(upload(task_id, png()).status, 204);

  const HttpResponse committed = commit(task_id);
  ASSERT_EQ(committed.status, 200) << committed.body;
  const auto body = parse_json(committed.body);
  EXPECT_EQ(body["action"].asString(), "uploaded");
  EXPECT_EQ(body["sha256"].asString(), kPngSha);
  EXPECT_EQ(body["size"].asUInt64(), kPng.size());

  const std::string entity_id = body["entity_id"].asString();
  ASSERT_FALSE(entity_id.empty());
  const std::string final_key = "/" + entity_id + ".png";
  ASSERT_TRUE(runtime().upload_store().has(final_key));
  EXPECT_EQ(runtime().upload_store().get(final_key), png());
  EXPECT_TRUE(runtime().repository().has_location(kStorageId, final_key));
}

TEST_F(IntegrationUploadTest, SecondUploadOfSameContentIsReused) {
  const std::string first = create_task();
  ASSERT_EQ(upload(first, png()).status, 204);
  const HttpResponse first_commit = commit(first);
  ASSERT_EQ(first_commit.status, 200) << first_commit.body;

  const std::string second = create_task();
  ASSERT_EQ(upload(second, png()).status, 204);
  const HttpResponse second_commit = commit(second);
  ASSERT_EQ(second_commit.status, 200) << second_commit.body;

  const auto body = parse_json(second_commit.body);
  EXPECT_EQ(body["action"].asString(), "reused");
  EXPECT_EQ(body["entity_id"].asString(),
            parse_json(first_commit.body)["entity_id"].asString());
}

TEST_F(IntegrationUploadTest, SecondUploadRequestReturnsConflict) {
  const std::string task_id = create_task();
  ASSERT_EQ(upload(task_id, png()).status, 204);
  EXPECT_EQ(upload(task_id, png()).status, 409);
}

TEST_F(IntegrationUploadTest, EmptyBodyReturnsBadRequest) {
  const std::string task_id = create_task();
  EXPECT_EQ(upload(task_id, "").status, 400);
}

TEST_F(IntegrationUploadTest, OversizedBodyIsRejected) {
  const std::string task_id = create_task();
  EXPECT_EQ(upload(task_id, std::string(2 * 1024 * 1024 + 1, 'x')).status, 413);
}

TEST_F(IntegrationUploadTest, LargeBodyStreamsThroughBackpressure) {
  const std::string task_id = create_task();
  std::string body = png();
  body.resize(1024 * 1024, '\0');
  ASSERT_EQ(upload(task_id, body).status, 204);

  const HttpResponse committed = commit(task_id);
  ASSERT_EQ(committed.status, 200) << committed.body;
  EXPECT_EQ(parse_json(committed.body)["size"].asUInt64(), body.size());
}

TEST_F(IntegrationUploadTest, NonImageCommitReturnsUnsupportedMediaType) {
  const std::string task_id = create_task();
  ASSERT_EQ(upload(task_id, "hello world, not an image").status, 204);

  const HttpResponse committed = commit(task_id);
  EXPECT_EQ(committed.status, 415) << committed.body;
  EXPECT_EQ(parse_json(committed.body)["error"]["code"].asString(), "not_supported");
}

TEST_F(IntegrationUploadTest, CommitBeforeUploadReturnsConflict) {
  const std::string task_id = create_task();
  EXPECT_EQ(commit(task_id).status, 409);
}

TEST_F(IntegrationUploadTest, UnknownTaskReturnsNotFound) {
  EXPECT_EQ(upload("missing", png()).status, 404);
  EXPECT_EQ(commit("missing").status, 404);
}

} // namespace
} // namespace sb::test

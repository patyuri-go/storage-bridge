#include "entity_repository.hpp"
#include "io/byte_io.hpp"
#include "storage/source.hpp"
#include "storage/source_factory.hpp"
#include "storage/spec.hpp"
#include "storage_registry/storage_registry.hpp"
#include "support/assertions.hpp"
#include "upload/upload_transaction.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>

namespace sb::upload {
namespace {

namespace fs = std::filesystem;

constexpr const char* kStorageId = "11111111-1111-1111-1111-111111111111";
constexpr const char* kExistingId = "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa";
constexpr const char* kNewId = "bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb";
constexpr const char* kHelloSha =
    "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824";

class FakeUploadWriter final : public io::IByteWriter {
public:
  FakeUploadWriter(std::map<std::string, std::string>* objects, std::string key,
                   bool fail_finish)
      : objects_(objects), key_(std::move(key)), fail_finish_(fail_finish) {}

  Result<std::size_t> write(const void* buf, std::size_t len) override {
    if (buf == nullptr && len > 0) {
      return err(ErrorCode::InvalidArgument, "写入缓冲区为空");
    }
    (*objects_)[key_].append(static_cast<const char*>(buf), len);
    return len;
  }

  Status finish() override {
    if (fail_finish_) {
      return err(ErrorCode::Storage, "模拟上传 finish 失败");
    }
    return {};
  }

private:
  std::map<std::string, std::string>* objects_;
  std::string key_;
  bool fail_finish_ = false;
};

class FakeSource final : public storage::IStorageSource,
                         public storage::IUploadable {
public:
  std::string id() const override { return kStorageId; }
  std::string type() const override { return "fake"; }
  std::string name() const override { return "fake"; }

  Result<std::unique_ptr<io::IByteWriter>> open_write(
      const std::string& key, const storage::UploadOptions& options) override {
    ++open_calls;
    if (fail_open) {
      return err(ErrorCode::Network, "模拟上传打开失败");
    }
    if (!options.overwrite && objects.count(key) > 0) {
      return err(ErrorCode::Conflict, "目标已存在");
    }
    return std::unique_ptr<io::IByteWriter>(
        new FakeUploadWriter(&objects, key, fail_finish));
  }

  Status move(const std::string& from, const std::string& to,
              bool overwrite) override {
    ++move_calls;
    if (fail_move) {
      return err(ErrorCode::Storage, "模拟 MOVE 失败");
    }
    const auto it = objects.find(from);
    if (it == objects.end()) {
      return err(ErrorCode::NotFound, "源对象不存在", "", from);
    }
    if (!overwrite && objects.count(to) > 0) {
      return err(ErrorCode::Conflict, "目标对象已存在", "", to);
    }
    objects[to] = it->second;
    objects.erase(it);
    return {};
  }

  Status remove(const std::string& key) override {
    ++remove_calls;
    objects.erase(key);
    return {};
  }

  std::map<std::string, std::string> objects;
  bool fail_open = false;
  bool fail_move = false;
  bool fail_finish = false;
  int open_calls = 0;
  int move_calls = 0;
  int remove_calls = 0;
};

class FakeFactory final : public storage::ISourceFactory {
public:
  explicit FakeFactory(std::shared_ptr<FakeSource> source)
      : source_(std::move(source)) {}

  Status validate(const storage::StorageSpec&) override { return {}; }

  Result<std::shared_ptr<storage::IStorageSource>>
  create(const storage::StorageSpec&) override {
    return std::static_pointer_cast<storage::IStorageSource>(source_);
  }

private:
  std::shared_ptr<FakeSource> source_;
};

class FakeRepository final : public IEntityRepository {
public:
  Result<std::optional<std::string>>
  find_location_by_sha(const std::string& storage_id,
                       const std::string& sha256) override {
    const auto entity = entities.find(sha256);
    if (entity == entities.end()) {
      return std::optional<std::string>{};
    }
    for (const auto& [location, entity_id] : locations) {
      if (location.first == storage_id &&
          entity_id == entity->second.entity_id) {
        return std::optional<std::string>(entity_id);
      }
    }
    return std::optional<std::string>{};
  }

  Result<std::optional<EntityRef>>
  find_entity_by_sha(const std::string& sha256) override {
    const auto it = entities.find(sha256);
    if (it == entities.end()) {
      return std::optional<EntityRef>{};
    }
    return std::optional<EntityRef>(it->second);
  }

  Status with_transaction(
      const std::function<Status(IEntityRepository&)>& body) override {
    ++transaction_calls;
    if (fail_transaction) {
      return err(ErrorCode::Postgres, "模拟数据库事务失败");
    }
    return body(*this);
  }

  Result<EntityRef> find_or_create_entity(const std::string& sha256,
                                          std::uint64_t size,
                                          const std::string& mime_type) override {
    if (fail_create) {
      return err(ErrorCode::Postgres, "模拟实体写入失败");
    }
    const auto it = entities.find(sha256);
    if (it != entities.end()) {
      return it->second;
    }
    EntityRef ref{kNewId, size, mime_type};
    entities.emplace(sha256, ref);
    return ref;
  }

  Status upsert_location(const std::string& entity_id,
                         const std::string& storage_id,
                         const std::string& key) override {
    if (fail_upsert) {
      return err(ErrorCode::Postgres, "模拟 location 写入失败");
    }
    locations[{storage_id, key}] = entity_id;
    return {};
  }

  std::map<std::string, EntityRef> entities;
  std::map<std::pair<std::string, std::string>, std::string> locations;
  bool fail_transaction = false;
  bool fail_create = false;
  bool fail_upsert = false;
  int transaction_calls = 0;
};

class UnitUploadTransactionTest : public ::testing::Test {
protected:
  void SetUp() override {
    static std::atomic<unsigned> sequence{0};
    std::error_code ec;
    dir_ = fs::temp_directory_path(ec) /
           ("sb_upload_transaction_test_" + std::to_string(::getpid()) + "_" +
            std::to_string(sequence.fetch_add(1)));
    fs::remove_all(dir_, ec);
    fs::create_directories(dir_, ec);
    ASSERT_FALSE(ec) << ec.message();

    source_ = std::make_shared<FakeSource>();
    repository_ = std::make_unique<FakeRepository>();
    registry_ = std::make_unique<StorageRegistry>(
        std::make_shared<FakeFactory>(source_));

    storage::StorageSpec spec;
    spec.storage_id = kStorageId;
    spec.name = "fake";
    spec.type = "fake";
    spec.endpoint = "h:1";
    spec.config_json = "{}";
    ASSERT_TRUE(registry_->put(spec).ok());
  }

  void TearDown() override {
    manager_.reset();
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }

  void make_manager(std::size_t threads = 2) {
    auto created = make_file_upload_transaction(*registry_, *repository_, dir_,
                                                std::nullopt, threads);
    ASSERT_TRUE(created.ok()) << created.error().message;
    manager_ = std::move(*created);
  }

  std::shared_ptr<IUploadTask> make_task(const std::string& mime = "text/plain") {
    auto id = manager_->create({kStorageId, mime});
    if (!id.ok()) {
      ADD_FAILURE() << id.error().message;
      return nullptr;
    }
    auto task = manager_->get(*id);
    if (!task.ok()) {
      ADD_FAILURE() << task.error().message;
      return nullptr;
    }
    return *task;
  }

  Status write_task(const std::shared_ptr<IUploadTask>& task,
                    const std::string& data) {
    auto opened = task->open_writer();
    if (!opened.ok()) {
      return opened.error();
    }
    auto writer = opened->lock();
    if (writer == nullptr) {
      return err(ErrorCode::Internal, "writer 已过期");
    }
    auto written = writer->write(data.data(), data.size());
    if (!written.ok()) {
      return written.error();
    }
    return writer->finish();
  }

  Result<UploadResult> commit_task(const std::shared_ptr<IUploadTask>& task) {
    auto future = task->commit();
    if (!future.ok()) {
      return future.error();
    }
    return (*future).get();
  }

  fs::path dir_;
  std::shared_ptr<FakeSource> source_;
  std::unique_ptr<FakeRepository> repository_;
  std::unique_ptr<StorageRegistry> registry_;
  std::unique_ptr<IUploadTransaction> manager_;
};

TEST_F(UnitUploadTransactionTest, CreateValidatesAndStoresTask) {
  make_manager();

  expect_error(manager_->create({"not-a-uuid", "text/plain"}),
               ErrorCode::InvalidArgument, "storage_id");
  expect_error(manager_->create({kStorageId, "application/x-nope"}),
               ErrorCode::InvalidArgument, "未知 MIME");
  expect_error(manager_->get("missing"), ErrorCode::NotFound, "不存在");

  auto id = manager_->create({kStorageId, "text/plain; charset=utf-8"});
  ASSERT_TRUE(id.ok()) << id.error().message;
  EXPECT_EQ(id->size(), 32u);
  EXPECT_TRUE(std::all_of(id->begin(), id->end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  }));

  auto task = manager_->get(*id);
  ASSERT_TRUE(task.ok()) << task.error().message;
  EXPECT_EQ((*task)->state(), UploadTaskState::Created);

  EXPECT_TRUE(manager_->remove(*id).ok());
  expect_error(manager_->get(*id), ErrorCode::NotFound, "不存在");
}

TEST_F(UnitUploadTransactionTest, UploadsAndRecordsLocation) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  ASSERT_TRUE(write_task(task, "hello").ok());
  EXPECT_EQ(task->state(), UploadTaskState::Written);

  auto result = commit_task(task);
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result->action, UploadAction::Uploaded);
  EXPECT_EQ(result->entity_id, kNewId);
  EXPECT_EQ(result->sha256, kHelloSha);
  EXPECT_EQ(result->size, 5u);
  EXPECT_EQ(task->state(), UploadTaskState::Committed);

  const std::string final_key = cat("/", result->entity_id, ".txt");
  ASSERT_EQ(source_->objects.count(final_key), 1u);
  EXPECT_EQ(source_->objects.at(final_key), "hello");
  EXPECT_EQ(source_->objects.size(), 1u);
  ASSERT_EQ(repository_->locations.count({kStorageId, final_key}), 1u);
  EXPECT_EQ(repository_->locations.at({kStorageId, final_key}), kNewId);
  EXPECT_EQ(repository_->transaction_calls, 1);
}

TEST_F(UnitUploadTransactionTest, ReusesExistingLocationWithoutUpload) {
  repository_->entities[kHelloSha] = EntityRef{kExistingId, 5, "text/plain"};
  repository_->locations[{kStorageId, "/old.txt"}] = kExistingId;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, "hello").ok());

  auto result = commit_task(task);
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result->action, UploadAction::Reused);
  EXPECT_EQ(result->entity_id, kExistingId);
  EXPECT_EQ(result->sha256, kHelloSha);
  EXPECT_EQ(source_->open_calls, 0);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(repository_->transaction_calls, 0);
}

TEST_F(UnitUploadTransactionTest, RejectsSizeMismatchBeforeUpload) {
  repository_->entities[kHelloSha] = EntityRef{kExistingId, 4, "text/plain"};

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, "hello").ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Conflict);
  EXPECT_EQ(source_->open_calls, 0);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
}

TEST_F(UnitUploadTransactionTest, UploadFailureCleansTemporaryObject) {
  source_->fail_open = true;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, "hello").ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Network);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
}

TEST_F(UnitUploadTransactionTest, MoveFailureCleansTemporaryObject) {
  source_->fail_move = true;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, "hello").ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Storage);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
}

TEST_F(UnitUploadTransactionTest, DbFailureCleansFinalObject) {
  repository_->fail_upsert = true;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, "hello").ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Postgres);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
}

TEST_F(UnitUploadTransactionTest, AbortRejectsWriterAndCommit) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto opened = task->open_writer();
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);

  EXPECT_TRUE(task->abort().ok());
  EXPECT_EQ(task->state(), UploadTaskState::Aborted);
  expect_error(writer->write("x", 1), ErrorCode::Conflict);
  expect_error(writer->finish(), ErrorCode::Conflict);
  expect_error(task->commit(), ErrorCode::Conflict);
  EXPECT_TRUE(task->abort().ok());
}

TEST_F(UnitUploadTransactionTest, WriterOutlivesTaskAndFailsAfterAbort) {
  make_manager();
  auto id = manager_->create({kStorageId, "text/plain"});
  ASSERT_TRUE(id.ok()) << id.error().message;
  auto task = manager_->get(*id);
  ASSERT_TRUE(task.ok()) << task.error().message;

  auto opened = (*task)->open_writer();
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);
  ASSERT_TRUE(writer->write("a", 1).ok());
  ASSERT_TRUE(writer->finish().ok());

  EXPECT_TRUE(manager_->remove(*id).ok());
  task->reset();
  expect_error(writer->write("b", 1), ErrorCode::Conflict);
}

TEST_F(UnitUploadTransactionTest, RepeatedCommitReturnsSameResult) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, "hello").ok());

  auto first = task->commit();
  ASSERT_TRUE(first.ok()) << first.error().message;
  auto first_result = (*first).get();
  ASSERT_TRUE(first_result.ok()) << first_result.error().message;

  auto second = task->commit();
  ASSERT_TRUE(second.ok()) << second.error().message;
  auto second_result = (*second).get();
  ASSERT_TRUE(second_result.ok()) << second_result.error().message;

  EXPECT_EQ(first_result->entity_id, second_result->entity_id);
  EXPECT_EQ(first_result->sha256, second_result->sha256);
  EXPECT_EQ(first_result->size, second_result->size);
  EXPECT_EQ(first_result->action, second_result->action);
}

} // namespace
} // namespace sb::upload

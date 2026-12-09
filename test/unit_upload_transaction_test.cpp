#include "db/entity_repository.hpp"
#include "io/byte_io.hpp"
#include "mime/mime_detector.hpp"
#include "storage/source.hpp"
#include "storage/source_factory.hpp"
#include "storage/spec.hpp"
#include "storage_registry/storage_registry.hpp"
#include "support/assertions.hpp"
#include "upload/upload_transaction.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace sb::upload {
namespace {

namespace fs = std::filesystem;

constexpr const char* kStorageId = "11111111-1111-1111-1111-111111111111";
constexpr const char* kExistingId = "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa";
constexpr const char* kNewId = "bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb";

// 一个最小的合法 PNG（1x1），libmagic 能识别为 image/png。
constexpr std::array<std::uint8_t, 68> kPng = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
    0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
    0x00, 0x1f, 0x15, 0xc4, 0x89, 0x00, 0x00, 0x00, 0x0b, 0x49, 0x44, 0x41, 0x54, 0x78,
    0xda, 0x63, 0x60, 0x00, 0x02, 0x00, 0x00, 0x05, 0x00, 0x01, 0xe9, 0xfa, 0xdc, 0xd8,
    0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

constexpr const char* kPngSha = "2aa4fa20701cdd6d8d56046069001186b5267e3ee7d0ef618ad2f4a683723e11";

class FakeUploadWriter final : public io::IByteWriter {
public:
  FakeUploadWriter(std::map<std::string, std::string>* objects, std::string key, bool fail_finish)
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

class FakeSource final : public storage::IStorageSource, public storage::IUploadable {
public:
  std::string id() const override {
    return kStorageId;
  }
  std::string type() const override {
    return "fake";
  }
  std::string name() const override {
    return "fake";
  }

  Result<std::unique_ptr<io::IByteWriter>>
  open_write(const std::string& key, const storage::UploadOptions& options) override {
    ++open_calls;
    if (fail_open) {
      return err(ErrorCode::Network, "模拟上传打开失败");
    }
    if (!options.overwrite && objects.count(key) > 0) {
      return err(ErrorCode::Conflict, "目标已存在");
    }
    return std::unique_ptr<io::IByteWriter>(new FakeUploadWriter(&objects, key, fail_finish));
  }

  Status move(const std::string& from, const std::string& to,
              const storage::MoveOptions& options) override {
    ++move_calls;
    if (fail_move) {
      return err(ErrorCode::Storage, "模拟 MOVE 失败");
    }
    const auto it = objects.find(from);
    if (it == objects.end()) {
      return err(ErrorCode::NotFound, "源对象不存在", "", from);
    }
    if (!options.overwrite && objects.count(to) > 0) {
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
  explicit FakeFactory(std::shared_ptr<FakeSource> source) : source_(std::move(source)) {}

  Status validate(const storage::StorageSpec&) override {
    return {};
  }

  Result<std::shared_ptr<storage::IStorageSource>> create(const storage::StorageSpec&) override {
    return std::static_pointer_cast<storage::IStorageSource>(source_);
  }

private:
  std::shared_ptr<FakeSource> source_;
};

// commit 在管理器线程池里执行，所以仓库必须自己线程安全。
class FakeRepository final : public IEntityRepository {
public:
  Result<std::optional<std::string>> find_location_by_sha(const std::string& storage_id,
                                                          const std::string& sha256) override {
    std::lock_guard<std::mutex> lock(mu);
    const auto entity = entities.find(sha256);
    if (entity == entities.end()) {
      return std::optional<std::string>{};
    }
    for (const auto& [location, entity_id] : locations) {
      if (location.first == storage_id && entity_id == entity->second.entity_id) {
        return std::optional<std::string>(entity_id);
      }
    }
    return std::optional<std::string>{};
  }

  Result<std::optional<EntityRef>> find_entity_by_sha(const std::string& sha256) override {
    std::lock_guard<std::mutex> lock(mu);
    const auto it = entities.find(sha256);
    if (it == entities.end()) {
      return std::optional<EntityRef>{};
    }
    return std::optional<EntityRef>(it->second);
  }

  Status with_transaction(const std::function<Status(IEntityRepository&)>& body) override {
    {
      std::lock_guard<std::mutex> lock(mu);
      ++transaction_calls;
      if (fail_transaction) {
        return err(ErrorCode::Postgres, "模拟数据库事务失败");
      }
    }
    return body(*this);
  }

  Result<EntityRef> find_or_create_entity(const std::string& sha256, std::uint64_t size,
                                          const std::string& mime_type) override {
    std::lock_guard<std::mutex> lock(mu);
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

  Status upsert_location(const std::string& entity_id, const std::string& storage_id,
                         const std::string& key) override {
    std::lock_guard<std::mutex> lock(mu);
    if (fail_upsert) {
      return err(ErrorCode::Postgres, "模拟 location 写入失败");
    }
    locations[{storage_id, key}] = entity_id;
    return {};
  }

  bool has_location(const std::string& storage_id, const std::string& key) {
    std::lock_guard<std::mutex> lock(mu);
    return locations.count({storage_id, key}) > 0;
  }

  std::string location_entity(const std::string& storage_id, const std::string& key) {
    std::lock_guard<std::mutex> lock(mu);
    return locations.at({storage_id, key});
  }

  int transaction_count() {
    std::lock_guard<std::mutex> lock(mu);
    return transaction_calls;
  }

  std::mutex mu;
  std::map<std::string, EntityRef> entities;
  std::map<std::pair<std::string, std::string>, std::string> locations;
  bool fail_transaction = false;
  bool fail_create = false;
  bool fail_upsert = false;
  int transaction_calls = 0;
};

// 测试用读取流：可一次吐完数据，也可阻塞到 abort() 才返回错误。
class FakeReader final : public io::IByteReader {
public:
  explicit FakeReader(std::string data, bool blocking = false)
      : data_(std::move(data)), blocking_(blocking) {}

  Result<std::size_t> read(void* buf, std::size_t len) override {
    std::unique_lock<std::mutex> lock(mu_);
    if (blocking_) {
      cv_.wait(lock, [&] { return aborted_; });
    }
    if (aborted_) {
      return err(ErrorCode::Conflict, "读取已中止");
    }
    if (offset_ >= data_.size()) {
      return 0;
    }
    const std::size_t n = std::min(len, data_.size() - offset_);
    std::memcpy(buf, data_.data() + offset_, n);
    offset_ += n;
    return n;
  }

  void abort() override {
    std::lock_guard<std::mutex> lock(mu_);
    aborted_ = true;
    cv_.notify_all();
  }

  bool aborted() {
    std::lock_guard<std::mutex> lock(mu_);
    return aborted_;
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::string data_;
  std::size_t offset_ = 0;
  bool blocking_ = false;
  bool aborted_ = false;
};

class UnitUploadTransactionTest : public ::testing::Test {
protected:
  void SetUp() override {
    static std::atomic<unsigned> sequence{0};
    std::error_code ec;
    dir_ =
        fs::temp_directory_path(ec) / ("sb_upload_transaction_test_" + std::to_string(::getpid()) +
                                       "_" + std::to_string(sequence.fetch_add(1)));
    fs::remove_all(dir_, ec);
    fs::create_directories(dir_, ec);
    ASSERT_FALSE(ec) << ec.message();

    auto detector = mime::LibmagicMimeDetector::create();
    ASSERT_TRUE(detector.ok()) << detector.error().message;
    detector_ = std::move(*detector);

    source_ = std::make_shared<FakeSource>();
    repository_ = std::make_unique<FakeRepository>();
    registry_ = std::make_unique<StorageRegistry>(std::make_shared<FakeFactory>(source_));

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

  UploadTransactionOptions options() {
    UploadTransactionOptions opts;
    opts.cache_dir = dir_;
    opts.threads = 2;
    return opts;
  }

  void make_manager(UploadTransactionOptions opts) {
    auto created =
        make_file_upload_transaction(*registry_, *repository_, detector_, std::move(opts));
    ASSERT_TRUE(created.ok()) << created.error().message;
    manager_ = std::move(*created);
  }

  void make_manager() {
    make_manager(options());
  }

  std::shared_ptr<IUploadTask> make_task() {
    auto id = manager_->create({kStorageId});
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

  Status write_task(const std::shared_ptr<IUploadTask>& task, const std::string& data) {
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

  std::string png_bytes() {
    return std::string(reinterpret_cast<const char*>(kPng.data()), kPng.size());
  }

  Status stream_write(const std::shared_ptr<IUploadTask>& task,
                      std::shared_ptr<io::IByteReader> reader) {
    auto future = task->write_from(std::move(reader));
    if (!future.ok()) {
      return future.error();
    }
    return (*future).get();
  }

  fs::path dir_;
  std::shared_ptr<mime::IMimeDetector> detector_;
  std::shared_ptr<FakeSource> source_;
  std::unique_ptr<FakeRepository> repository_;
  std::unique_ptr<StorageRegistry> registry_;
  std::unique_ptr<IUploadTransaction> manager_;
};

TEST_F(UnitUploadTransactionTest, CreateValidatesAndStoresTask) {
  make_manager();

  expect_error(manager_->create({"not-a-uuid"}), ErrorCode::InvalidArgument, "storage_id");
  expect_error(manager_->create({"99999999-9999-9999-9999-999999999999"}), ErrorCode::NotFound);
  expect_error(manager_->get("missing"), ErrorCode::NotFound, "不存在");

  auto id = manager_->create({kStorageId});
  ASSERT_TRUE(id.ok()) << id.error().message;
  EXPECT_EQ(id->size(), 32u);
  EXPECT_TRUE(std::all_of(id->begin(), id->end(),
                          [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));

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

  ASSERT_TRUE(write_task(task, png_bytes()).ok());
  EXPECT_EQ(task->state(), UploadTaskState::Written);

  auto info = task->mime_info();
  ASSERT_TRUE(info.ok()) << info.error().message;
  ASSERT_TRUE(info->has_value());
  EXPECT_EQ((*info)->mimeType, "image/png");

  auto result = commit_task(task);
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result->action, UploadAction::Uploaded);
  EXPECT_EQ(result->entity_id, kNewId);
  EXPECT_EQ(result->sha256, kPngSha);
  EXPECT_EQ(result->size, kPng.size());
  EXPECT_EQ(task->state(), UploadTaskState::Committed);

  const std::string final_key = cat("/data/bb/bb/", result->entity_id, ".png");
  ASSERT_EQ(source_->objects.count(final_key), 1u);
  EXPECT_EQ(source_->objects.at(final_key), png_bytes());
  EXPECT_EQ(source_->objects.size(), 1u);
  EXPECT_TRUE(repository_->has_location(kStorageId, final_key));
  EXPECT_EQ(repository_->location_entity(kStorageId, final_key), kNewId);
  EXPECT_EQ(repository_->transaction_count(), 1);
  // 直写最终路径：只打开一次写流，不再写临时对象、不再 MOVE、不再删除。
  EXPECT_EQ(source_->open_calls, 1);
  EXPECT_EQ(source_->move_calls, 0);
  EXPECT_EQ(source_->remove_calls, 0);
}

TEST_F(UnitUploadTransactionTest, ReusesExistingLocationWithoutUpload) {
  repository_->entities[kPngSha] = EntityRef{kExistingId, kPng.size(), "image/png"};
  repository_->locations[{kStorageId, "/old.png"}] = kExistingId;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

  auto result = commit_task(task);
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result->action, UploadAction::Reused);
  EXPECT_EQ(result->entity_id, kExistingId);
  EXPECT_EQ(result->sha256, kPngSha);
  EXPECT_EQ(source_->open_calls, 0);
  EXPECT_EQ(source_->move_calls, 0);
  EXPECT_TRUE(source_->objects.empty());
  // 仍要走一次独立事务拿实体记录（命中已有实体）。
  EXPECT_EQ(repository_->transaction_count(), 1);
}

TEST_F(UnitUploadTransactionTest, RejectsSizeMismatchBeforeUpload) {
  repository_->entities[kPngSha] = EntityRef{kExistingId, kPng.size() - 1, "image/png"};

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Conflict);
  EXPECT_EQ(source_->open_calls, 0);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
  EXPECT_EQ(repository_->transaction_count(), 1);
}

TEST_F(UnitUploadTransactionTest, CreateEntityFailureFailsBeforeUpload) {
  repository_->fail_create = true;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Postgres);
  EXPECT_EQ(source_->open_calls, 0);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
  EXPECT_EQ(repository_->transaction_count(), 1);
}

TEST_F(UnitUploadTransactionTest, OpenWriteFailureFailsWithoutObject) {
  source_->fail_open = true;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Network);
  EXPECT_EQ(source_->open_calls, 1);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(repository_->transaction_count(), 1);
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
}

TEST_F(UnitUploadTransactionTest, FinishFailureDoesNotPublishLocation) {
  source_->fail_finish = true;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Storage);
  // 直写最终路径，半截对象可能留在正式目录；但绝不发布 location。
  const std::string final_key = cat("/data/bb/bb/", kNewId, ".png");
  EXPECT_EQ(source_->objects.count(final_key), 1u);
  EXPECT_FALSE(repository_->has_location(kStorageId, final_key));
  EXPECT_EQ(source_->remove_calls, 0);
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
}

TEST_F(UnitUploadTransactionTest, DbFailureLeavesObjectWithoutLocation) {
  repository_->fail_upsert = true;

  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

  auto result = commit_task(task);
  ASSERT_FALSE(result.ok());
  EXPECT_EQ(result.error().code, ErrorCode::Postgres);
  // 对象已落在正式路径但不登记 location，也不删除；重试会覆盖并重新登记。
  const std::string final_key = cat("/data/bb/bb/", kNewId, ".png");
  ASSERT_EQ(source_->objects.count(final_key), 1u);
  EXPECT_EQ(source_->objects.at(final_key), png_bytes());
  EXPECT_FALSE(repository_->has_location(kStorageId, final_key));
  EXPECT_EQ(source_->remove_calls, 0);
  EXPECT_EQ(task->state(), UploadTaskState::Failed);
}

TEST_F(UnitUploadTransactionTest, NonImageCommitIsRejectedBeforeUpload) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, "hello world").ok());

  auto info = task->mime_info();
  ASSERT_TRUE(info.ok()) << info.error().message;
  ASSERT_TRUE(info->has_value());
  EXPECT_EQ((*info)->mimeType, "text/plain");

  expect_error(task->commit(), ErrorCode::NotSupported, "只接受图片上传");
  EXPECT_EQ(source_->open_calls, 0);
  EXPECT_TRUE(source_->objects.empty());
  EXPECT_EQ(repository_->transaction_count(), 0);
  EXPECT_EQ(task->state(), UploadTaskState::Written);
}

TEST_F(UnitUploadTransactionTest, MimeInfoIsEmptyBeforeFinish) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto before = task->mime_info();
  ASSERT_TRUE(before.ok()) << before.error().message;
  EXPECT_FALSE(before->has_value());

  auto opened = task->open_writer();
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);
  ASSERT_TRUE(writer->write(kPng.data(), 16).ok());

  auto mid = task->mime_info();
  ASSERT_TRUE(mid.ok()) << mid.error().message;
  EXPECT_FALSE(mid->has_value());
}

TEST_F(UnitUploadTransactionTest, SecondOpenWriterReturnsConflict) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto first = task->open_writer();
  ASSERT_TRUE(first.ok()) << first.error().message;
  expect_error(task->open_writer(), ErrorCode::Conflict, "打开过写流");
}

TEST_F(UnitUploadTransactionTest, CommitBeforeFinishReturnsConflict) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  auto opened = task->open_writer();
  ASSERT_TRUE(opened.ok()) << opened.error().message;
  auto writer = opened->lock();
  ASSERT_NE(writer, nullptr);
  ASSERT_TRUE(writer->write(kPng.data(), kPng.size()).ok());

  expect_error(task->commit(), ErrorCode::Conflict, "尚未完成");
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

TEST_F(UnitUploadTransactionTest, WriterOutlivesTaskAndFailsAfterRemove) {
  make_manager();
  auto id = manager_->create({kStorageId});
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
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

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

TEST_F(UnitUploadTransactionTest, SweeperRemovesIdleTask) {
  auto opts = options();
  opts.sweep_interval = std::chrono::milliseconds(10);
  opts.idle_ttl = std::chrono::milliseconds(20);
  opts.terminal_ttl = std::chrono::milliseconds(20);
  make_manager(opts);

  auto id = manager_->create({kStorageId});
  ASSERT_TRUE(id.ok()) << id.error().message;

  for (int i = 0; i < 100; ++i) {
    if (!manager_->get(*id).ok()) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  expect_error(manager_->get(*id), ErrorCode::NotFound, "不存在");
}

TEST_F(UnitUploadTransactionTest, SweeperKeepsActiveTask) {
  auto opts = options();
  opts.sweep_interval = std::chrono::milliseconds(10);
  opts.idle_ttl = std::chrono::milliseconds(500);
  opts.terminal_ttl = std::chrono::milliseconds(500);
  make_manager(opts);

  auto id = manager_->create({kStorageId});
  ASSERT_TRUE(id.ok()) << id.error().message;
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  EXPECT_TRUE(manager_->get(*id).ok());
}

TEST_F(UnitUploadTransactionTest, StreamWriteStoresContentAndCommits) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto reader = std::make_shared<FakeReader>(png_bytes());
  ASSERT_TRUE(stream_write(task, reader).ok());
  EXPECT_EQ(task->state(), UploadTaskState::Written);

  auto info = task->mime_info();
  ASSERT_TRUE(info.ok()) << info.error().message;
  ASSERT_TRUE(info->has_value());
  EXPECT_EQ((*info)->mimeType, "image/png");

  auto result = commit_task(task);
  ASSERT_TRUE(result.ok()) << result.error().message;
  EXPECT_EQ(result->action, UploadAction::Uploaded);
  EXPECT_EQ(result->sha256, kPngSha);
  EXPECT_EQ(result->size, kPng.size());
  EXPECT_EQ(source_->objects.at(cat("/data/bb/bb/", result->entity_id, ".png")), png_bytes());
}

TEST_F(UnitUploadTransactionTest, StreamWriteEmptyBodyIsRejected) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto reader = std::make_shared<FakeReader>("");
  expect_error(stream_write(task, reader), ErrorCode::InvalidArgument, "上传内容为空");
  EXPECT_EQ(task->state(), UploadTaskState::Aborted);
}

TEST_F(UnitUploadTransactionTest, StreamWriteOverLimitReturnsTooLarge) {
  auto opts = options();
  opts.max_bytes = 10;
  make_manager(opts);
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto reader = std::make_shared<FakeReader>(png_bytes());
  expect_error(stream_write(task, reader), ErrorCode::TooLarge, "超过缓存文件大小上限");
  EXPECT_EQ(task->state(), UploadTaskState::Aborted);
}

TEST_F(UnitUploadTransactionTest, StreamWriteAfterOpenWriterConflicts) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(task->open_writer().ok());

  auto reader = std::make_shared<FakeReader>(png_bytes());
  expect_error(task->write_from(reader), ErrorCode::Conflict, "打开过写流");
}

TEST_F(UnitUploadTransactionTest, OpenWriterAfterStreamWriteConflicts) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(stream_write(task, std::make_shared<FakeReader>(png_bytes())).ok());

  expect_error(task->open_writer(), ErrorCode::Conflict, "流方式写入");
}

TEST_F(UnitUploadTransactionTest, SecondStreamWriteConflicts) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(stream_write(task, std::make_shared<FakeReader>(png_bytes())).ok());

  expect_error(task->write_from(std::make_shared<FakeReader>(png_bytes())), ErrorCode::Conflict,
               "流方式写入");
}

TEST_F(UnitUploadTransactionTest, AbortWakesBlockedStreamWrite) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto reader = std::make_shared<FakeReader>("", true);
  auto future = task->write_from(reader);
  ASSERT_TRUE(future.ok()) << future.error().message;
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  ASSERT_TRUE(task->abort().ok());
  expect_error((*future).get(), ErrorCode::Conflict, "中止");
  EXPECT_TRUE(reader->aborted());
}

TEST_F(UnitUploadTransactionTest, ShutdownAbortsBlockedStreamWrite) {
  make_manager();
  auto task = make_task();
  ASSERT_NE(task, nullptr);

  auto reader = std::make_shared<FakeReader>("", true);
  auto future = task->write_from(reader);
  ASSERT_TRUE(future.ok()) << future.error().message;
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  manager_->shutdown();
  expect_error((*future).get(), ErrorCode::Conflict);
  EXPECT_TRUE(reader->aborted());
}

TEST_F(UnitUploadTransactionTest, RejectsInvalidEntityHashDir) {
  const std::vector<std::string> invalid = {"",           "/",        "data",  "/data/",
                                            "/data/../x", "/data//x", "//data"};
  for (const auto& dir : invalid) {
    auto opts = options();
    opts.entity_hash_dir = dir;
    auto created =
        make_file_upload_transaction(*registry_, *repository_, detector_, std::move(opts));
    SCOPED_TRACE(dir);
    expect_error(created, ErrorCode::InvalidArgument, "entity_hash_dir");
  }
}

TEST_F(UnitUploadTransactionTest, CustomEntityHashDirIsUsed) {
  auto opts = options();
  opts.entity_hash_dir = "/files";
  make_manager(opts);

  auto task = make_task();
  ASSERT_NE(task, nullptr);
  ASSERT_TRUE(write_task(task, png_bytes()).ok());

  auto result = commit_task(task);
  ASSERT_TRUE(result.ok()) << result.error().message;
  const std::string final_key = cat("/files/bb/bb/", result->entity_id, ".png");
  ASSERT_EQ(source_->objects.count(final_key), 1u);
  EXPECT_TRUE(repository_->has_location(kStorageId, final_key));
}

} // namespace
} // namespace sb::upload

#include "storage/source_factory.hpp"
#include "storage/spec.hpp"
#include "storage_registry/storage_registry.hpp"
#include "support/assertions.hpp"
#include "support/mock_database.hpp"

#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace sb {
namespace {

class FakeSource final : public storage::IStorageSource {
public:
  explicit FakeSource(storage::StorageSpec spec) : spec_(std::move(spec)) {}

  std::string id() const override { return spec_.storage_id; }
  std::string type() const override { return spec_.type; }
  std::string name() const override { return spec_.name; }

private:
  storage::StorageSpec spec_;
};

// 只认识 type == "fake"；其它类型返回 NotSupported，用来验证 put 失败保留旧源。
class FakeFactory final : public storage::ISourceFactory {
public:
  Status validate(const storage::StorageSpec& spec) override {
    if (spec.type != "fake") {
      return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type, spec.storage_id);
    }
    return {};
  }

  Result<std::shared_ptr<storage::IStorageSource>> create(
      const storage::StorageSpec& spec) override {
    if (spec.type != "fake") {
      return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type, spec.storage_id);
    }
    return std::static_pointer_cast<storage::IStorageSource>(
        std::make_shared<FakeSource>(spec));
  }
};

storage::StorageSpec make_spec(const std::string& id, const std::string& name = "库",
                               const std::string& type = "fake",
                               const std::string& state = "active") {
  storage::StorageSpec spec;
  spec.storage_id = id;
  spec.name = name;
  spec.type = type;
  spec.endpoint = "h:1";
  spec.config_json = R"({"username":"u","password":"p","base_path":"/dav/"})";
  spec.state = state;
  return spec;
}

StorageNodeRecord make_record(const std::string& id, const std::string& name = "库",
                              const std::string& type = "fake",
                              const std::string& state = "active") {
  StorageNodeRecord rec;
  rec.storage_id = id;
  rec.name = name;
  rec.type = type;
  rec.endpoint = "h:1";
  rec.config_json = R"({"username":"u","password":"p","base_path":"/dav/"})";
  rec.state = state;
  return rec;
}

TEST(UnitStorageRegistry, PutGetRemoveClear) {
  StorageRegistry registry(std::make_shared<FakeFactory>());

  auto missing = registry.get("sid");
  expect_error(missing, ErrorCode::NotFound, "未注册");

  ASSERT_TRUE(registry.put(make_spec("sid", "第一版")).ok());
  auto first = registry.get("sid");
  ASSERT_TRUE(first.ok());
  EXPECT_EQ((*first)->name(), "第一版");

  // 重复 put 替换为新对象
  ASSERT_TRUE(registry.put(make_spec("sid", "第二版")).ok());
  auto second = registry.get("sid");
  ASSERT_TRUE(second.ok());
  EXPECT_EQ((*second)->name(), "第二版");

  // 失败保留旧源
  expect_error(registry.put(make_spec("sid", "坏源", "s3")), ErrorCode::NotSupported,
               "不支持的存储类型");
  auto kept = registry.get("sid");
  ASSERT_TRUE(kept.ok());
  EXPECT_EQ((*kept)->name(), "第二版");

  ASSERT_TRUE(registry.remove("sid").ok());
  expect_error(registry.get("sid"), ErrorCode::NotFound);
  // 幂等
  EXPECT_TRUE(registry.remove("sid").ok());

  ASSERT_TRUE(registry.put(make_spec("other")).ok());
  registry.clear();
  expect_error(registry.get("other"), ErrorCode::NotFound);
}

TEST(UnitStorageRegistry, ValidateDelegatesToFactory) {
  StorageRegistry registry(std::make_shared<FakeFactory>());

  EXPECT_TRUE(registry.validate(make_spec("sid")).ok());
  expect_error(registry.validate(make_spec("sid", "坏源", "s3")), ErrorCode::NotSupported,
               "不支持的存储类型");
}

TEST(UnitStorageRegistry, ReloadBuildsAllAndSkipsInvalid) {
  ::testing::NiceMock<::sb::test::MockDatabase> db;
  StorageRegistry registry(std::make_shared<FakeFactory>());

  EXPECT_CALL(db, list_storages())
      .WillOnce(testing::Return(std::vector<StorageNodeRecord>{
          make_record("a", "甲"), make_record("b", "乙", "s3"), make_record("c", "丙", "fake",
                                                                           "disabled")}));
  ASSERT_TRUE(registry.reload(db).ok());

  EXPECT_EQ((*registry.get("a"))->name(), "甲");
  expect_error(registry.get("b"), ErrorCode::NotFound);
  // disabled 仍然注册（保持旧行为）
  auto disabled = registry.get("c");
  ASSERT_TRUE(disabled.ok());
  EXPECT_EQ((*disabled)->name(), "丙");
}

TEST(UnitStorageRegistry, ReloadFailureKeepsOldEntries) {
  ::testing::NiceMock<::sb::test::MockDatabase> db;
  StorageRegistry registry(std::make_shared<FakeFactory>());

  ASSERT_TRUE(registry.put(make_spec("old", "旧")).ok());
  EXPECT_CALL(db, list_storages())
      .WillOnce(testing::Return(Result<std::vector<StorageNodeRecord>>(
          err(ErrorCode::Postgres, "查询失败", "42P01"))));
  expect_error(registry.reload(db), ErrorCode::Postgres, "查询失败");

  auto old = registry.get("old");
  ASSERT_TRUE(old.ok());
  EXPECT_EQ((*old)->name(), "旧");
}

} // namespace
} // namespace sb

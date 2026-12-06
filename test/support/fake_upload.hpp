#pragma once

#include "io/byte_io.hpp"
#include "result.hpp"
#include "storage/source.hpp"
#include "storage/source_factory.hpp"
#include "storage/spec.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace sb::test {

// 集成测试用的假对象存储：所有 upload-fake 源共享同一份对象表，方便断言。
struct FakeUploadStore {
  mutable std::mutex mu;
  std::map<std::string, std::string> objects;
  int open_calls = 0;
  int move_calls = 0;
  int remove_calls = 0;
  bool fail_open = false;
  bool fail_move = false;
  bool fail_finish = false;

  void clear() {
    std::lock_guard<std::mutex> lock(mu);
    objects.clear();
    open_calls = 0;
    move_calls = 0;
    remove_calls = 0;
    fail_open = false;
    fail_move = false;
    fail_finish = false;
  }

  bool has(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mu);
    return objects.count(key) > 0;
  }

  std::string get(const std::string& key) const {
    std::lock_guard<std::mutex> lock(mu);
    return objects.at(key);
  }
};

class FakeUploadWriter final : public io::IByteWriter {
public:
  FakeUploadWriter(std::shared_ptr<FakeUploadStore> store, std::string key)
      : store_(std::move(store)), key_(std::move(key)) {}

  Result<std::size_t> write(const void* buf, std::size_t len) override {
    if (buf == nullptr && len > 0) {
      return err(ErrorCode::InvalidArgument, "写入缓冲区为空");
    }
    std::lock_guard<std::mutex> lock(store_->mu);
    store_->objects[key_].append(static_cast<const char*>(buf), len);
    return len;
  }

  Status finish() override {
    std::lock_guard<std::mutex> lock(store_->mu);
    if (store_->fail_finish) {
      return err(ErrorCode::Storage, "模拟上传 finish 失败");
    }
    return {};
  }

private:
  std::shared_ptr<FakeUploadStore> store_;
  std::string key_;
};

class FakeUploadSource final : public storage::IStorageSource,
                               public storage::IUploadable {
public:
  FakeUploadSource(storage::StorageSpec spec, std::shared_ptr<FakeUploadStore> store)
      : spec_(std::move(spec)), store_(std::move(store)) {}

  std::string id() const override { return spec_.storage_id; }
  std::string type() const override { return spec_.type; }
  std::string name() const override { return spec_.name; }

  Result<std::unique_ptr<io::IByteWriter>> open_write(
      const std::string& key, const storage::UploadOptions& options) override {
    {
      std::lock_guard<std::mutex> lock(store_->mu);
      ++store_->open_calls;
      if (store_->fail_open) {
        return err(ErrorCode::Network, "模拟上传打开失败");
      }
      if (!options.overwrite && store_->objects.count(key) > 0) {
        return err(ErrorCode::Conflict, "目标已存在", "", key);
      }
    }
    return std::unique_ptr<io::IByteWriter>(
        new FakeUploadWriter(store_, key));
  }

  Status move(const std::string& from, const std::string& to,
              bool overwrite) override {
    std::lock_guard<std::mutex> lock(store_->mu);
    ++store_->move_calls;
    if (store_->fail_move) {
      return err(ErrorCode::Storage, "模拟 MOVE 失败");
    }
    const auto it = store_->objects.find(from);
    if (it == store_->objects.end()) {
      return err(ErrorCode::NotFound, "源对象不存在", "", from);
    }
    if (!overwrite && store_->objects.count(to) > 0) {
      return err(ErrorCode::Conflict, "目标对象已存在", "", to);
    }
    store_->objects[to] = it->second;
    store_->objects.erase(it);
    return {};
  }

  Status remove(const std::string& key) override {
    std::lock_guard<std::mutex> lock(store_->mu);
    ++store_->remove_calls;
    store_->objects.erase(key);
    return {};
  }

private:
  storage::StorageSpec spec_;
  std::shared_ptr<FakeUploadStore> store_;
};

class FakeUploadFactory final : public storage::ISourceFactory {
public:
  explicit FakeUploadFactory(std::shared_ptr<FakeUploadStore> store)
      : store_(std::move(store)) {}

  Status validate(const storage::StorageSpec& spec) override {
    if (spec.type != "upload-fake") {
      return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type,
                 spec.storage_id);
    }
    return {};
  }

  Result<std::shared_ptr<storage::IStorageSource>>
  create(const storage::StorageSpec& spec) override {
    if (spec.type != "upload-fake") {
      return err(ErrorCode::NotSupported, "不支持的存储类型", spec.type,
                 spec.storage_id);
    }
    return std::static_pointer_cast<storage::IStorageSource>(
        std::make_shared<FakeUploadSource>(spec, store_));
  }

private:
  std::shared_ptr<FakeUploadStore> store_;
};

inline storage::StorageSpec upload_spec(const std::string& storage_id,
                                        const std::string& name = "上传库") {
  storage::StorageSpec spec;
  spec.storage_id = storage_id;
  spec.name = name;
  spec.type = "upload-fake";
  spec.endpoint = "h:1";
  spec.config_json = "{}";
  spec.state = "active";
  return spec;
}

} // namespace sb::test

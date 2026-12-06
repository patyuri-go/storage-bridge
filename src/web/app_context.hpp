#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace sb {

class DbPool;
class IEntityRepository;
class JobWorker;
class StorageRegistry;

namespace mime {
class IMimeDetector;
}

namespace upload {
class IUploadTransaction;
}

namespace storage {
namespace webdav {
class IWebDavClient;
}
} // namespace storage

namespace web {

// 进程级共享状态：控制器从 AppContext 取依赖，避免全局散落的指针。
// 生命周期由 main 保证：先构造各个组件，再调用 web::serve()。
// DbPool 用 shared_ptr 持有：后台下载探测线程会捕获一份，保证服务关停后
// 晚到的写库请求不会踩到已销毁对象（向已停止的池提交会失败并丢弃）。
struct AppContext {
  std::shared_ptr<DbPool> db;
  JobWorker* jobs = nullptr;
  std::string web_root;
  // 生产默认为 CurlWebDavClient；测试注入 MockWebDav。
  std::shared_ptr<storage::webdav::IWebDavClient> webdav;
  // 按 storage_id 缓存已构建的源对象；serve() 未注入时启动阶段从数据库构建。
  std::shared_ptr<StorageRegistry> registry;
  // 上传接口依赖；entity_repository 为空时上传接口返回 501。
  std::shared_ptr<IEntityRepository> entity_repository;
  std::shared_ptr<mime::IMimeDetector> mime_detector;
  std::shared_ptr<upload::IUploadTransaction> uploads;
  std::uint64_t max_upload_bytes = 32ULL * 1024 * 1024;

  static AppContext& instance();
};

} // namespace web
} // namespace sb
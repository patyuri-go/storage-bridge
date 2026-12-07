#pragma once

#include "result.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace sb {

class DbPool;
class IEntityRepository;
class JobWorker;

namespace web {

struct ServerOptions {
  std::string bind = "127.0.0.1";
  int port = 8080;
  // 静态页面目录；挂到 /ui，GET / 会跳转过去
  std::string web_root = "web";
  // 测试进程内服务时关闭，避免 CTest 的超时信号只退出服务不退出进程。
  bool install_signal_handlers = true;
  // 上传缓存目录；空则用 uploads/tmp
  std::filesystem::path cache_dir;
  // 单次上传允许的最大字节数（同时作为 Drogon 全局 body 上限）
  std::uint64_t max_upload_bytes = 32ULL * 1024 * 1024;
};

// 启动 HTTP 服务（阻塞，直到 app().quit()）。
//
// 路由（由 HttpController 在链接期静态注册）：
//   GET  /api/storages               资源库列表（裸数组）
//   GET  /api/storages/{id}          单个资源库
//   POST /api/storages               create=true 新建 / create=false 更新
//   GET  /api/storages/{id}/files    列目录（?path=/a/b）
//   POST /api/storages/{id}/scans    入队扫描，202
//   POST /api/storages/{id}/uploads  创建上传任务，201
//   PUT  /api/uploads/{id}/content   流式上传原始字节，204
//   POST /api/uploads/{id}/commit    确认上传，200
//   GET  /api/entities/{id}/content  流式下载文件内容（支持单段 Range）
//   GET  /api/health                 200 ok / 503 degraded
//
// 另外 GET / 会 302 到 /ui/（文件树页面，静态资源来自 web_root）。
// repository 为空表示上传功能关闭（接口返回 501）；生产由 main 注入 PgEntityRepository。
Status serve(const ServerOptions& opts, std::shared_ptr<DbPool> db, JobWorker& jobs,
             std::shared_ptr<IEntityRepository> repository);

} // namespace web
} // namespace sb

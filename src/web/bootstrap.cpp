#include "web/bootstrap.hpp"

#include "db/entity_repository.hpp"
#include "job_worker.hpp"
#include "mime/mime_detector.hpp"
#include "db/database.hpp"
#include "storage/webdav/factory.hpp"
#include "storage_registry/storage_registry.hpp"
#include "upload/upload_transaction.hpp"
#include "util.hpp"
#include "web/app_context.hpp"
#include "db/db_pool.hpp"
#include "storage/webdav/transport.hpp"
#include "web/json_util.hpp"

#include <drogon/drogon.h>
#include <json/json.h>

#include <trantor/utils/Logger.h>

#include <csignal>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>

namespace sb::web {

namespace webdav = storage::webdav;

namespace {

// /ui/ 下的静态文件：规范化后必须仍在 web_root 里，防止 ../ 穿越
drogon::HttpResponsePtr serve_static(const std::string& root, const std::string& path,
                                     const drogon::HttpRequestPtr& req) {
  std::string rel = path.substr(3); // 去掉 "/ui"
  if (rel.empty() || rel == "/") {
    rel = "/index.html";
  }
  while (!rel.empty() && rel.front() == '/') {
    rel.erase(rel.begin());
  }

  std::error_code ec;
  const std::filesystem::path full =
      std::filesystem::weakly_canonical(std::filesystem::path(root) / rel, ec);
  if (ec) {
    return error_response(err(ErrorCode::InvalidArgument, "非法路径", ec.message()));
  }
  const std::string full_str = full.string();
  if (full_str != root && full_str.rfind(root + "/", 0) != 0) {
    return error_response(err(ErrorCode::NotFound, "文件不存在"));
  }
  if (!std::filesystem::is_regular_file(full, ec)) {
    return error_response(err(ErrorCode::NotFound, "文件不存在", "", path));
  }
  return drogon::HttpResponse::newFileResponse(full_str, "", drogon::CT_NONE, "", req);
}

void log_routes(const ServerOptions& opts, bool web_ready) {
  LOG_INFO << cat("http listening on http://", opts.bind, ":", std::to_string(opts.port));
  LOG_INFO << "  GET  /                            -> /ui/ 文件树页面";
  LOG_INFO << "  GET  /api/storages                资源库列表";
  LOG_INFO << "  GET  /api/storages/{id}           单个资源库";
  LOG_INFO << "  POST /api/storages                新建 / 更新（body.create）";
  LOG_INFO << "  GET  /api/storages/{id}/files     列目录（?path=/a/b）";
  LOG_INFO << "  POST /api/storages/{id}/scans     入队扫描";
  LOG_INFO << "  POST /api/storages/{id}/entities/lookup  路径 -> 实体 id（递归）";
  LOG_INFO << "  POST /api/storages/{id}/uploads   创建上传任务";
  LOG_INFO << "  PUT  /api/uploads/{id}/content    流式上传原始字节";
  LOG_INFO << "  POST /api/uploads/{id}/commit     确认上传";
  LOG_INFO << "  GET  /api/entities/{id}/content   流式下载（支持 Range）";
  LOG_INFO << "  GET  /api/health                  健康检查";
  if (!web_ready) {
    LOG_WARN << cat("web_root 目录不存在: ", opts.web_root);
  }
}

} // namespace

Status serve(const ServerOptions& opts, std::shared_ptr<DbPool> db, JobWorker& jobs,
             std::shared_ptr<IEntityRepository> repository) {
  AppContext& ctx = AppContext::instance();
  ctx.db = std::move(db);
  ctx.jobs = &jobs;
  ctx.web_root = opts.web_root;
  ctx.entity_repository = std::move(repository);
  if (!ctx.webdav) {
    ctx.webdav = std::make_shared<webdav::CurlWebDavClient>();
  }
  if (!ctx.registry) {
    ctx.registry = std::make_shared<StorageRegistry>(
        std::make_shared<webdav::WebDavSourceFactory>(ctx.webdav));
    Status loaded = ctx.db->submit(
        [&ctx](IDatabase& db) { return ctx.registry->reload(db); }).get();
    if (!loaded) {
      return loaded.error();
    }
  }

  std::error_code ec;
  const bool web_ready =
      !opts.web_root.empty() && std::filesystem::is_directory(opts.web_root, ec);

  // 上传缓存目录启动时就建好；失败视为启动失败，避免上传时才报错。
  const std::filesystem::path cache_dir =
      opts.cache_dir.empty() ? std::filesystem::path("uploads/tmp") : opts.cache_dir;
  std::error_code dir_ec;
  std::filesystem::create_directories(cache_dir, dir_ec);
  if (dir_ec) {
    return err(ErrorCode::Io, "创建上传缓存目录失败", dir_ec.message(),
               cache_dir.string());
  }

  ctx.max_upload_bytes = opts.max_upload_bytes;

  if (!ctx.mime_detector) {
    auto detector = mime::LibmagicMimeDetector::create();
    if (detector) {
      ctx.mime_detector = std::move(*detector);
    } else {
      LOG_ERROR << cat("初始化 MIME 探测器失败: ", detector.error().message);
    }
  }

  if (!ctx.uploads && ctx.entity_repository && ctx.mime_detector) {
    upload::UploadTransactionOptions upload_opts;
    upload_opts.cache_dir = cache_dir;
    upload_opts.max_bytes = opts.max_upload_bytes;
    auto created = upload::make_file_upload_transaction(
        *ctx.registry, *ctx.entity_repository, ctx.mime_detector,
        std::move(upload_opts));
    if (created) {
      ctx.uploads = std::move(*created);
    } else {
      LOG_ERROR << cat("初始化上传管理器失败: ", created.error().message);
    }
  } else if (!ctx.uploads) {
    LOG_WARN << "上传接口未启用：缺少实体目录或 MIME 探测器";
  }

  std::string root;
  if (web_ready) {
    root = std::filesystem::weakly_canonical(opts.web_root, ec).string();
    if (ec) {
      root = opts.web_root;
    }
  }

  auto& app = drogon::app();
  app.addListener(opts.bind, opts.port);

  // 上传接口用请求流式读取，避免把大 body 整体缓存在内存。
  // 全局 body 上限设为上传上限；非上传路由再用 pre-routing 限到 1 MiB。
  app.enableRequestStream();
  app.setClientMaxBodySize(static_cast<std::size_t>(opts.max_upload_bytes));
  app.registerPreRoutingAdvice(
      [](const drogon::HttpRequestPtr& req, drogon::AdviceCallback&& stop,
         drogon::AdviceChainCallback&& pass) {
        constexpr std::uint64_t kJsonLimit = 1024ULL * 1024;
        const std::string& path = req->path();
        if (path.rfind("/api/uploads/", 0) != 0 &&
            req->realContentLength() > kJsonLimit) {
          Json::Value body(Json::objectValue);
          Json::Value e(Json::objectValue);
          e["code"] = to_string(ErrorCode::InvalidArgument);
          e["message"] = "请求体超过 1 MiB 限制";
          body["error"] = e;
          stop(json_response(drogon::k413RequestEntityTooLarge, body));
          return;
        }
        pass();
      });

  // 静态页面：GET / 跳转，GET /ui(/...) 直接发文件
  app.registerHandler(
      "/",
      [web_ready](const drogon::HttpRequestPtr&,
                  std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
        if (web_ready) {
          callback(drogon::HttpResponse::newRedirectionResponse("/ui/"));
          return;
        }
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k503ServiceUnavailable);
        resp->setContentTypeCode(drogon::CT_TEXT_PLAIN);
        resp->setBody("web UI 未启用：请从项目根目录启动，或用 --web-root 指定 web 目录\n");
        callback(resp);
      },
      {drogon::Get});

  app.registerHandlerViaRegex(
      "^/ui(/.*)?$",
      [web_ready, root](const drogon::HttpRequestPtr& req,
                        std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
        if (!web_ready) {
          callback(error_response(err(ErrorCode::NotFound, "web UI 未启用")));
          return;
        }
        const std::string path = req->path();
        if (path == "/ui") {
          callback(drogon::HttpResponse::newRedirectionResponse("/ui/"));
          return;
        }
        callback(serve_static(root, path, req));
      },
      {drogon::Get});

  // 未知接口统一给 JSON 404
  Json::Value body(Json::objectValue);
  Json::Value e(Json::objectValue);
  e["code"] = to_string(ErrorCode::NotFound);
  e["message"] = "未知接口";
  body["error"] = e;
  app.setCustom404Page(json_response(drogon::k404NotFound, body));

  app.setExceptionHandler([](const std::exception& e, const drogon::HttpRequestPtr& req,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback) {
    LOG_ERROR << cat("request failed: ", req->path(), " -> ", e.what());
    callback(error_response(err(ErrorCode::Internal, "请求处理异常", e.what())));
  });

  // 关闭：先中止上传（唤醒阻塞在请求体读取上的写线程），再丢弃扫描队列并退出事件循环；
  // join 留给 main / 各组件析构。
  auto on_signal = []() {
    LOG_INFO << "signal received, shutting down uploads and cancelling scan queue";
    auto& ctx = AppContext::instance();
    if (ctx.uploads) {
      ctx.uploads->shutdown();
    }
    if (ctx.jobs != nullptr) {
      ctx.jobs->cancel();
    }
    drogon::app().quit();
  };
  app.setIntSignalHandler(on_signal);
  app.setTermSignalHandler(on_signal);
  if (!opts.install_signal_handlers) {
    // 测试里不装 SIGINT/SIGTERM handler：Drogon 的 handler 只 quit 事件循环，
    // 不会结束测试进程，CTest 超时时会挂住。
    app.setIntSignalHandler(nullptr);
    app.setTermSignalHandler(nullptr);
  }
  std::signal(SIGPIPE, SIG_IGN);

  log_routes(opts, web_ready);

  try {
    app.run();
  } catch (const std::exception& e) {
    return err(ErrorCode::Io, "HTTP 监听失败",
               cat(opts.bind, ":", std::to_string(opts.port), " ", e.what()));
  }

  LOG_INFO << "http server stopped";
  return {};
}

} // namespace sb::web
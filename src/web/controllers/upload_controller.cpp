#include "web/controllers/upload_controller.hpp"

#include "drogon-patch/queued_body_reader.hpp"
#include "io/byte_io.hpp"
#include "upload/upload_transaction.hpp"
#include "util.hpp"
#include "web/app_context.hpp"
#include "web/json_util.hpp"

#include <json/json.h>

#include <trantor/utils/Logger.h>

#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace sb::web {

namespace {

// NotSupported 对上传接口表示「不是允许的图片」，映射成 415。
drogon::HttpResponsePtr commit_error_response(const Error& e) {
  if (e.code == ErrorCode::NotSupported) {
    Json::Value body(Json::objectValue);
    body["error"] = error_json(e);
    return json_response(drogon::k415UnsupportedMediaType, body);
  }
  return error_response(e);
}

Json::Value upload_result_json(const upload::UploadResult& r) {
  Json::Value body(Json::objectValue);
  body["action"] =
      r.action == upload::UploadAction::Reused ? "reused" : "uploaded";
  body["entity_id"] = r.entity_id;
  body["sha256"] = r.sha256;
  body["size"] = static_cast<Json::UInt64>(r.size);
  return body;
}

} // namespace

void UploadController::create(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              std::string storage_id) {
  (void)req;
  auto& ctx = AppContext::instance();
  if (!ctx.uploads) {
    callback(error_response(
        err(ErrorCode::NotSupported, "上传接口未启用（缺少实体目录）")));
    return;
  }

  storage_id = trim(storage_id);
  upload::UploadRequest request;
  request.storage_id = storage_id;

  auto created = ctx.uploads->create(request);
  if (!created) {
    callback(error_response(created.error()));
    return;
  }

  Json::Value body(Json::objectValue);
  body["task_id"] = *created;
  body["upload_url"] = cat("/api/uploads/", *created, "/content");
  body["commit_url"] = cat("/api/uploads/", *created, "/commit");
  body["max_upload_bytes"] = static_cast<Json::UInt64>(ctx.max_upload_bytes);
  callback(json_response(drogon::k201Created, body));
}

void UploadController::write(const drogon::HttpRequestPtr& req,
                             drogon::RequestStreamPtr&& stream,
                             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                             std::string task_id) {
  auto& ctx = AppContext::instance();
  if (!ctx.uploads) {
    callback(error_response(
        err(ErrorCode::NotSupported, "上传接口未启用（缺少实体目录）")));
    return;
  }

  task_id = trim(task_id);
  auto task_result = ctx.uploads->get(task_id);
  if (!task_result) {
    callback(error_response(task_result.error()));
    return;
  }
  auto task = std::move(*task_result);

  // Content-Length 已声明时先做上限预判；chunked 的 realContentLength() 值
  // 因 Drogon 版本而异，真正的上限由后续写盘层校验。
  const auto declared_length = req->realContentLength();
  const bool chunked = declared_length == static_cast<std::size_t>(-1);
  if (!chunked && static_cast<std::uint64_t>(declared_length) > ctx.max_upload_bytes) {
    (void)task->abort();
    callback(error_response(err(ErrorCode::TooLarge, "上传内容超过大小上限",
                                cat("上限 ", std::to_string(ctx.max_upload_bytes),
                                    " 字节"))));
    return;
  }

  // Drogon 只负责把请求体推进队列；写磁盘在管理器自己的线程池里做。
  auto body = std::make_shared<QueuedBodyReader>(stream);
  auto write_result = task->write_from(body);
  if (!write_result) {
    callback(error_response(write_result.error()));
    return;
  }
  stream->setStreamReader(body->make_reader());

  // 写池线程拉取请求体；这里用独立线程等结果，避免阻塞 IO 线程。
  upload::UploadWriteFuture future = std::move(*write_result);
  HttpCallback respond = std::move(callback);
  std::thread([future = std::move(future), respond = std::move(respond)]() mutable {
    drogon::HttpResponsePtr resp;
    try {
      Status written = future.get();
      if (written) {
        resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k204NoContent);
      } else {
        resp = error_response(written.error());
      }
    } catch (const std::exception& e) {
      resp = error_response(err(ErrorCode::Internal, "上传写流异常", e.what()));
    } catch (...) {
      resp = error_response(err(ErrorCode::Internal, "上传写流异常"));
    }
    drogon::app().getLoop()->queueInLoop(
        [respond = std::move(respond), resp]() { respond(resp); });
  }).detach();
}

void UploadController::commit(const drogon::HttpRequestPtr& req,
                              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
                              std::string task_id) {
  (void)req;
  auto& ctx = AppContext::instance();
  if (!ctx.uploads) {
    callback(error_response(
        err(ErrorCode::NotSupported, "上传接口未启用（缺少实体目录）")));
    return;
  }

  task_id = trim(task_id);
  auto task_result = ctx.uploads->get(task_id);
  if (!task_result) {
    callback(error_response(task_result.error()));
    return;
  }
  auto task = std::move(*task_result);

  auto future_result = task->commit();
  if (!future_result) {
    callback(commit_error_response(future_result.error()));
    return;
  }

  // commit 进入管理器线程池；这里用独立线程等结果，避免阻塞 IO 线程。
  upload::UploadFuture future = std::move(*future_result);
  HttpCallback respond = std::move(callback);
  std::thread([future = std::move(future), respond = std::move(respond)]() mutable {
    drogon::HttpResponsePtr resp;
    try {
      auto result = future.get();
      if (result) {
        resp = json_response(drogon::k200OK, upload_result_json(*result));
      } else {
        resp = commit_error_response(result.error());
      }
    } catch (const std::exception& e) {
      resp = error_response(err(ErrorCode::Internal, "上传提交异常", e.what()));
    } catch (...) {
      resp = error_response(err(ErrorCode::Internal, "上传提交异常"));
    }
    drogon::app().getLoop()->queueInLoop(
        [respond = std::move(respond), resp]() { respond(resp); });
  }).detach();
}

} // namespace sb::web

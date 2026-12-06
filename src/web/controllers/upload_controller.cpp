#include "web/controllers/upload_controller.hpp"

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
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace sb::web {

namespace {

drogon::HttpResponsePtr make_error_response(const Error& e) {
  return error_response(e);
}

// NotSupported 对上传接口表示「不是允许的图片」，映射成 415。
drogon::HttpResponsePtr commit_error_response(const Error& e) {
  if (e.code == ErrorCode::NotSupported) {
    Json::Value body(Json::objectValue);
    body["error"] = error_json(e);
    return json_response(drogon::k415UnsupportedMediaType, body);
  }
  return error_response(e);
}

drogon::HttpResponsePtr too_large_response(std::uint64_t limit) {
  Json::Value body(Json::objectValue);
  Json::Value e(Json::objectValue);
  e["code"] = to_string(ErrorCode::InvalidArgument);
  e["message"] = "上传内容超过大小上限";
  e["detail"] = cat("上限 ", std::to_string(limit), " 字节");
  body["error"] = e;
  return json_response(drogon::k413RequestEntityTooLarge, body);
}

drogon::HttpResponsePtr empty_body_response() {
  return error_response(err(ErrorCode::InvalidArgument, "上传内容为空"));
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

// 一次 PUT 的共享状态；onStreamData / onStreamFinish 都在 Drogon IO 线程执行。
struct WriteState {
  std::shared_ptr<upload::IUploadTask> task;
  std::shared_ptr<io::IByteWriter> writer;
  HttpCallback callback;
  std::uint64_t received = 0;
  std::uint64_t limit = 0;
  bool too_large = false;
  std::optional<Error> first_error;
  bool done = false;
};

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

  auto state = std::make_shared<WriteState>();
  state->task = std::move(*task_result);
  state->callback = std::move(callback);
  state->limit = ctx.max_upload_bytes;

  // 声明长度已经超限：不必读取请求体。
  const std::uint64_t declared = static_cast<std::uint64_t>(req->realContentLength());
  if (declared > state->limit) {
    (void)state->task->abort();
    state->callback(too_large_response(state->limit));
    return;
  }

  auto opened = state->task->open_writer();
  if (!opened) {
    state->callback(make_error_response(opened.error()));
    return;
  }
  state->writer = opened->lock();
  if (!state->writer) {
    state->callback(
        error_response(err(ErrorCode::Io, "缓存写流已失效")));
    return;
  }

  auto on_data = [state](const char* data, std::size_t length) {
    if (state->done || state->too_large || state->first_error) {
      return;
    }
    if (length == 0) {
      return;
    }
    if (state->received + static_cast<std::uint64_t>(length) > state->limit) {
      state->too_large = true;
      return;
    }
    std::size_t offset = 0;
    while (offset < length) {
      auto written = state->writer->write(data + offset, length - offset);
      if (!written) {
        state->first_error = written.error();
        return;
      }
      if (*written == 0) {
        state->first_error = err(ErrorCode::Io, "缓存写入没有进展");
        return;
      }
      offset += *written;
      state->received += *written;
    }
  };

  auto on_finish = [state](std::exception_ptr ex) {
    if (state->done) {
      return;
    }
    state->done = true;

    if (ex) {
      (void)state->task->abort();
      state->callback(
          error_response(err(ErrorCode::InvalidArgument, "上传流出错")));
      return;
    }
    if (state->too_large) {
      (void)state->task->abort();
      state->callback(too_large_response(state->limit));
      return;
    }
    if (state->first_error) {
      (void)state->task->abort();
      state->callback(make_error_response(*state->first_error));
      return;
    }
    if (state->received == 0) {
      (void)state->task->abort();
      state->callback(empty_body_response());
      return;
    }

    Status finished = state->writer->finish();
    if (!finished) {
      (void)state->task->abort();
      state->callback(make_error_response(finished.error()));
      return;
    }

    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(drogon::k204NoContent);
    state->callback(resp);
  };

  stream->setStreamReader(
      drogon::RequestStreamReader::newReader(std::move(on_data), std::move(on_finish)));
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

#pragma once

#include <drogon/HttpController.h>
#include <drogon/RequestStream.h>

#include <functional>
#include <string>

namespace sb::web {

// 三步上传：
//   POST /api/storages/{id}/uploads  创建任务，201
//   PUT  /api/uploads/{id}/content   流式写入缓存，204
//   POST /api/uploads/{id}/commit    确认提交，200
class UploadController : public drogon::HttpController<UploadController> {
public:
  METHOD_LIST_BEGIN
  ADD_METHOD_TO(UploadController::create, "/api/storages/{1}/uploads", drogon::Post);
  ADD_METHOD_TO(UploadController::write, "/api/uploads/{1}/content", drogon::Put);
  ADD_METHOD_TO(UploadController::commit, "/api/uploads/{1}/commit", drogon::Post);
  METHOD_LIST_END

  void create(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
              std::string storage_id);

  // 流式 handler：第二个参数必须是 RequestStreamPtr&&，路径参数在 callback 之后。
  void write(const drogon::HttpRequestPtr& req, drogon::RequestStreamPtr&& stream,
             std::function<void(const drogon::HttpResponsePtr&)>&& callback,
             std::string task_id);

  void commit(const drogon::HttpRequestPtr& req,
              std::function<void(const drogon::HttpResponsePtr&)>&& callback,
              std::string task_id);
};

} // namespace sb::web

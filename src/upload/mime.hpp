#pragma once

#include "result.hpp"

#include <string>

namespace sb::upload {

// 规范化 MIME：trim、去掉 ';' 参数、转小写，并校验 type/subtype 基本格式。
Result<std::string> normalize_mime(const std::string& raw);

// 由 MIME 取最终 key 的扩展名；未知类型返回 InvalidArgument。
// 输出保证是小写 [a-z0-9]{1,16}，不带前导点。
Result<std::string> extension_for_mime(const std::string& mime);

// 上传接口只接受这几种图片；SVG 等可执行/脚本类型一律拒绝。
bool is_allowed_image_mime(const std::string& mime);

} // namespace sb::upload

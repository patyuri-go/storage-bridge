#pragma once

#include "result.hpp"

#include <string>

namespace sb {
namespace web {

bool is_uuid(const std::string& s);

// 规范化请求里的相对路径："" / "/" -> "/"，"/aaa/" -> "/aaa"；拒绝 ..
Result<std::string> normalize_rel_path(std::string rel);

// 唯一约束冲突（name/storage_id）映射成 409
Error map_conflict(Error e);

} // namespace web
} // namespace sb

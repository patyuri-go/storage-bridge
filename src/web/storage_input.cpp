#include "web/storage_input.hpp"

#include "util.hpp"

#include <cctype>

namespace sb::web {

bool is_uuid(const std::string& s) {
  if (s.size() != 36) {
    return false;
  }
  for (std::size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') {
        return false;
      }
    } else if (!std::isxdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  return true;
}

Result<std::string> normalize_rel_path(std::string rel) {
  std::string v = trim(std::move(rel));
  if (v.empty() || v == "/") {
    return std::string("/");
  }
  if (v.front() != '/') {
    v.insert(v.begin(), '/');
  }
  std::string out;
  std::size_t i = 1;
  while (i < v.size()) {
    const std::size_t j = v.find('/', i);
    const std::size_t end = (j == std::string::npos) ? v.size() : j;
    const std::string seg = v.substr(i, end - i);
    i = end + 1;
    if (seg.empty() || seg == ".") {
      continue;
    }
    if (seg == "..") {
      return err(ErrorCode::InvalidArgument, "path 不能包含 ..");
    }
    out += '/';
    out += seg;
  }
  return out.empty() ? std::string("/") : out;
}

Error map_conflict(Error e) {
  if (e.detail == "23505") {
    e.code = ErrorCode::Conflict;
    e.message = "name 已存在（唯一约束冲突）";
  }
  return e;
}

} // namespace sb::web

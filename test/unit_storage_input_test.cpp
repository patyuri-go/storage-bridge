#include "support/assertions.hpp"
#include "web/storage_input.hpp"

#include <gtest/gtest.h>

#include <string>

namespace sb::web {
namespace {

TEST(UnitStorageInput, IsUuid) {
  EXPECT_TRUE(is_uuid("2bd2095e-c610-4242-a5e7-b2ffc8bdbb10"));
  EXPECT_TRUE(is_uuid("ABCDEF01-2345-6789-ABCD-EF0123456789"));
  EXPECT_FALSE(is_uuid(""));
  EXPECT_FALSE(is_uuid("2bd2095e-c610-4242-a5e7-b2ffc8bdbb1"));
  EXPECT_FALSE(is_uuid("2bd2095e_c610-4242-a5e7-b2ffc8bdbb10"));
  EXPECT_FALSE(is_uuid("2bd2095e-c610-4242-a5e7-b2ffc8bdbb1z"));
}

TEST(UnitStorageInput, NormalizeRelPath) {
  EXPECT_EQ(*normalize_rel_path(""), "/");
  EXPECT_EQ(*normalize_rel_path("/"), "/");
  EXPECT_EQ(*normalize_rel_path("a//b/./c"), "/a/b/c");
  EXPECT_EQ(*normalize_rel_path(" /a/b/ "), "/a/b");
  EXPECT_EQ(*normalize_rel_path("a/./b"), "/a/b");
  expect_error(normalize_rel_path("/a/../b"), ErrorCode::InvalidArgument);
  expect_error(normalize_rel_path(".."), ErrorCode::InvalidArgument);
}

TEST(UnitStorageInput, MapConflict) {
  const Error e = map_conflict(err(ErrorCode::Postgres, "重复", "23505"));
  EXPECT_EQ(e.code, ErrorCode::Conflict);
  EXPECT_NE(e.message.find("唯一约束冲突"), std::string::npos);

  const Error other = map_conflict(err(ErrorCode::Postgres, "其他", "42P01"));
  EXPECT_EQ(other.code, ErrorCode::Postgres);
  EXPECT_EQ(other.message, "其他");
}

} // namespace
} // namespace sb::web

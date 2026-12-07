#pragma once

#include "result.hpp"

#include <cstddef>

namespace sb::io {

// 通用同步字节输入。只描述“按顺序读字节”，不绑定对象、文件或网络。
// 读取语义：返回本次实际读到的字节数；0 表示 EOF；len == 0 返回 0。
// 允许一次少读，调用方循环读；不提供 skip/seek/总大小。
class IByteReader {
public:
  virtual ~IByteReader() = default;
  virtual Result<std::size_t> read(void* buf, std::size_t len) = 0;

  // 放弃剩余数据并唤醒可能阻塞在 read() 里的线程（幂等、可从任意线程调用）。
  // 中止后 read() 应返回错误；不支持中止的实现保持默认空实现。
  virtual void abort() {}
};

// 通用同步字节输出。只描述“按顺序写字节”，不绑定具体存储实现。
// 允许部分写，调用方循环写；len == 0 返回 0。
// len > 0 时返回 0 视为错误（没有进展），避免调用方忙等。
// 写完必须调用 finish()；finish() 幂等，成功后再 write 返回 InvalidArgument。
// 未 finish() 就析构表示中止，具体实现应做 best-effort 清理（如删除半截对象）。
class IByteWriter {
public:
  virtual ~IByteWriter() = default;
  virtual Result<std::size_t> write(const void* buf, std::size_t len) = 0;
  virtual Status finish() = 0;
};

} // namespace sb::io

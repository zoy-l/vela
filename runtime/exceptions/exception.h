#pragma once

#include <memory>

#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/value/object.h"

namespace vela::runtime {

// 隐藏的异常包络不暴露给脚本。payload 是 catch 可见的强类型类实例。
// 此数据紧随 HeapObject，消息由 diagnostic 保存。
struct ExceptionData final {
  HeapObject* payload = nullptr;
  ExecutionStatus status = ExecutionStatus::Thrown;
  // 异常拥有已经解析的版本诊断，不依赖机器码或原生映像继续存活。
  std::unique_ptr<FutureDiagnostic> diagnostic;

  [[nodiscard]] static ExceptionData& From(HeapObject& object) noexcept;
};

}  // namespace vela::runtime

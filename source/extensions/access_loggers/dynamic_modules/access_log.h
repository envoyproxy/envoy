#pragma once

#include <sys/types.h>

#include <list>
#include <memory>
#include <optional>
#include <string>

#include "envoy/access_log/access_log.h"

#include "source/extensions/access_loggers/common/access_log_base.h"
#include "source/extensions/access_loggers/dynamic_modules/access_log_config.h"

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace DynamicModules {

/**
 * Values that Envoy copies for one log event, so the buffers the module reads stay valid until the
 * log callback returns. It is made on the first read of the event that keeps a value, so a log
 * event that keeps none allocates nothing.
 */
struct LogEventScratch {
  std::optional<std::string> trace_id_;
  std::optional<std::string> span_id_;
  // A list, so a buffer the module holds stays valid while later reads add values.
  std::list<std::string> filter_state_values_;
};

/**
 * Thread-local logger wrapper for per-thread module instances.
 */
struct ThreadLocalLogger : public ThreadLocal::ThreadLocalObject {
  ThreadLocalLogger(envoy_dynamic_module_type_access_logger_module_ptr logger,
                    DynamicModuleAccessLogConfigSharedPtr config, uint32_t worker_index);
  ~ThreadLocalLogger() override;

public:
  /**
   * Helper to get the `this` pointer as a void pointer.
   */
  void* thisAsVoidPtr() { return static_cast<void*>(this); }

public:
  envoy_dynamic_module_type_access_logger_module_ptr logger_;
  DynamicModuleAccessLogConfigSharedPtr config_;
  const Formatter::Context* log_context_ = nullptr;
  const StreamInfo::StreamInfo* stream_info_ = nullptr;
  // The current log event's copies, made on first use. emitLog moves an outer log's out while a
  // nested log runs, and destroys the event's own when its log callback returns.
  std::unique_ptr<LogEventScratch> log_event_scratch_;
  uint32_t worker_index_;
};

/**
 * Access log instance that delegates to a dynamic module.
 */
class DynamicModuleAccessLog : public Common::ImplBase {
public:
  DynamicModuleAccessLog(AccessLog::FilterPtr&& filter,
                         DynamicModuleAccessLogConfigSharedPtr config,
                         ThreadLocal::SlotAllocator& tls);

private:
  void emitLog(const Formatter::Context& context,
               const StreamInfo::StreamInfo& stream_info) override;

  DynamicModuleAccessLogConfigSharedPtr config_;
  ThreadLocal::SlotSharedPtr tls_slot_;
};

} // namespace DynamicModules
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy

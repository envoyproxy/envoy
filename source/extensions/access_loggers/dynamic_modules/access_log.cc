#include "source/extensions/access_loggers/dynamic_modules/access_log.h"

#include "envoy/common/exception.h"

#include "source/extensions/dynamic_modules/abi_context_accessors.h"

namespace Envoy {
namespace Extensions {
namespace AccessLoggers {
namespace DynamicModules {

ThreadLocalLogger::ThreadLocalLogger(envoy_dynamic_module_type_access_logger_module_ptr logger,
                                     DynamicModuleAccessLogConfigSharedPtr config,
                                     uint32_t worker_index)
    : logger_(logger), config_(config), worker_index_(worker_index) {}

ThreadLocalLogger::~ThreadLocalLogger() {
  if (logger_ != nullptr) {
    // Flush any buffered logs before destroying the logger.
    if (config_->on_logger_flush_ != nullptr) {
      config_->on_logger_flush_(logger_);
    }
    config_->on_logger_destroy_(logger_);
  }
}

DynamicModuleAccessLog::DynamicModuleAccessLog(AccessLog::FilterPtr&& filter,
                                               DynamicModuleAccessLogConfigSharedPtr config,
                                               ThreadLocal::SlotAllocator& tls)
    : Common::ImplBase(std::move(filter)), config_(config), tls_slot_(tls.allocateSlot()) {

  tls_slot_->set([config](Event::Dispatcher& dispatcher) {
    uint32_t worker_index;
    if (Envoy::Thread::MainThread::isMainOrTestThread()) {
      auto context = Server::Configuration::ServerFactoryContextInstance::getExisting();
      auto concurrency = context->options().concurrency();
      worker_index = concurrency; // Set main/test thread on free index.
    } else {
      worker_index = dispatcher.workerId().value_or(0);
    }
    // Create a thread-local logger wrapper first, then pass it to the module.
    auto tl_logger = std::make_shared<ThreadLocalLogger>(nullptr, config, worker_index);
    auto logger = config->on_logger_new_(config->in_module_config_, tl_logger->thisAsVoidPtr());
    tl_logger->logger_ = logger;
    return tl_logger;
  });
}

void DynamicModuleAccessLog::emitLog(const Formatter::Context& context,
                                     const StreamInfo::StreamInfo& stream_info) {
  auto& tl_logger = tls_slot_->getTyped<ThreadLocalLogger>();
  if (tl_logger.logger_ == nullptr) {
    return;
  }

  // The module can trigger a nested log from its log callback, so the context of the outer log is
  // restored afterwards. Each log gets its own scratch, so a buffer the outer log read stays valid.
  const Formatter::Context* const outer_log_context = tl_logger.log_context_;
  const StreamInfo::StreamInfo* const outer_stream_info = tl_logger.stream_info_;
  std::unique_ptr<LogEventScratch> outer_scratch = std::move(tl_logger.log_event_scratch_);
  tl_logger.log_context_ = &context;
  tl_logger.stream_info_ = &stream_info;

  const auto abi_log_type =
      Extensions::DynamicModules::ContextAccessor::accessLogTypeToAbi(context.accessLogType());

  // Invoke the module's log callback with the context pointer.
  config_->on_logger_log_(tl_logger.thisAsVoidPtr(), tl_logger.logger_, abi_log_type);

  tl_logger.log_context_ = outer_log_context;
  tl_logger.stream_info_ = outer_stream_info;
  tl_logger.log_event_scratch_ = std::move(outer_scratch);
}

} // namespace DynamicModules
} // namespace AccessLoggers
} // namespace Extensions
} // namespace Envoy

#include "source/extensions/filters/network/mongo_proxy/proxy.h"

#include <chrono>
#include <cstdint>
#include <string>

#include "envoy/common/exception.h"
#include "envoy/event/dispatcher.h"
#include "envoy/filesystem/filesystem.h"
#include "envoy/runtime/runtime.h"

#include "source/common/common/assert.h"
#include "source/common/common/fmt.h"
#include "source/common/common/utility.h"
#include "source/common/network/drain_close_util.h"
#include "source/common/runtime/runtime_features.h"
#include "source/common/stats/symbol_table.h"
#include "source/extensions/filters/network/mongo_proxy/codec_impl.h"
#include "source/extensions/filters/network/well_known_names.h"

#include "absl/strings/str_split.h"

namespace Envoy {
namespace Extensions {
namespace NetworkFilters {
namespace MongoProxy {

AccessLog::AccessLog(const std::string& file_name, Envoy::AccessLog::AccessLogManager& log_manager,
                     TimeSource& time_source)
    : time_source_(time_source) {
  auto file_or_error = log_manager.createAccessLog(
      Filesystem::FilePathAndType{Filesystem::DestinationType::File, file_name});
  THROW_IF_NOT_OK_REF(file_or_error.status());
  file_ = file_or_error.value();
}

void AccessLog::logMessage(const Message& message, bool full,
                           const Upstream::HostDescription* upstream_host) {
  static constexpr absl::string_view log_format =
      "{{\"time\": \"{}\", \"message\": {}, \"upstream_host\": \"{}\"}}\n";

  SystemTime now = time_source_.systemTime();
  std::string log_line =
      fmt::format(log_format, AccessLogDateTimeFormatter::fromTime(now), message.toString(full),
                  upstream_host ? upstream_host->address()->asString() : "-");

  file_->write(log_line);
}

ProxyFilter::ProxyFilter(Runtime::Loader& runtime, AccessLogSharedPtr access_log,
                         const Filters::Common::Fault::FaultDelayConfigSharedPtr& fault_config,
                         const Network::DrainDecision& drain_decision,
                         Server::Configuration::ServerFactoryContext& server_context,
                         TimeSource& time_source, bool emit_dynamic_metadata,
                         const MongoStatsSharedPtr& mongo_stats, uint32_t max_bson_depth)
    : mongo_stats_(mongo_stats), stats_(mongo_stats_->proxy_stats_), runtime_(runtime),
      drain_decision_(drain_decision), server_context_(server_context),
      use_connection_event_drain_(
          Runtime::runtimeFeatureEnabled("envoy.reloadable_features.use_connection_event_drain")),
      access_log_(access_log), fault_config_(fault_config), time_source_(time_source),
      emit_dynamic_metadata_(emit_dynamic_metadata), max_bson_depth_(max_bson_depth) {
  if (!runtime_.snapshot().featureEnabled(MongoRuntimeConfig::get().ConnectionLoggingEnabled,
                                          100)) {
    // If we are not logging at the connection level, just release the shared pointer so that we
    // don't ever log.
    access_log_.reset();
  }
}

ProxyFilter::~ProxyFilter() { ASSERT(!delay_timer_); }

void ProxyFilter::setDynamicMetadata(const Operations& operations) {
  Protobuf::Struct metadata(
      (*read_callbacks_->connection()
            .streamInfo()
            .dynamicMetadata()
            .mutable_filter_metadata())[NetworkFilterNames::get().MongoProxy]);
  auto& fields = *metadata.mutable_fields();
  // TODO(rshriram): reverse the resource string (table.db)
  for (const auto& [resource, operation] : operations) {
    fields[resource].mutable_list_value()->add_values()->set_string_value(operation);
  }

  read_callbacks_->connection().streamInfo().setDynamicMetadata(
      NetworkFilterNames::get().MongoProxy, metadata);
}

void ProxyFilter::decodeGetMore(GetMoreMessagePtr&& message) {
  tryInjectDelay();

  stats_.op_get_more_.inc();
  logMessage(*message, true);
  ENVOY_LOG(debug, "decoded GET_MORE: {}", message->toString(true));
}

void ProxyFilter::decodeInsert(InsertMessagePtr&& message) {
  tryInjectDelay();

  if (emit_dynamic_metadata_) {
    setDynamicMetadata(
        {{message->fullCollectionName(), DynamicMetadataKeysSingleton::get().OperationInsert}});
  }

  stats_.op_insert_.inc();
  logMessage(*message, true);
  ENVOY_LOG(debug, "decoded INSERT: {}", message->toString(true));
}

void ProxyFilter::decodeKillCursors(KillCursorsMessagePtr&& message) {
  tryInjectDelay();

  stats_.op_kill_cursors_.inc();
  logMessage(*message, true);
  ENVOY_LOG(debug, "decoded KILL_CURSORS: {}", message->toString(true));
}

void ProxyFilter::decodeQuery(QueryMessagePtr&& message) {
  tryInjectDelay();

  if (emit_dynamic_metadata_) {
    setDynamicMetadata(
        {{message->fullCollectionName(), DynamicMetadataKeysSingleton::get().OperationQuery}});
  }

  stats_.op_query_.inc();
  logMessage(*message, true);
  ENVOY_LOG(debug, "decoded QUERY: {}", message->toString(true));

  if (message->flags() & QueryMessage::Flags::TailableCursor) {
    stats_.op_query_tailable_cursor_.inc();
  }
  if (message->flags() & QueryMessage::Flags::NoCursorTimeout) {
    stats_.op_query_no_cursor_timeout_.inc();
  }
  if (message->flags() & QueryMessage::Flags::AwaitData) {
    stats_.op_query_await_data_.inc();
  }
  if (message->flags() & QueryMessage::Flags::Exhaust) {
    stats_.op_query_exhaust_.inc();
  }

  ActiveQueryPtr active_query(new ActiveQuery(*this, *message));
  if (!active_query->query_info_.command().empty()) {
    // First field key is the operation.
    const Stats::StatName command = mongo_stats_->getBuiltin(active_query->query_info_.command(),
                                                             mongo_stats_->unknown_command_);
    mongo_stats_->incCounter({mongo_stats_->cmd_, mongo_stats_->total_},
                             {{mongo_stats_->cmd_tag_, command}},
                             {mongo_stats_->cmd_, command, mongo_stats_->total_});
  } else {
    // Normal query, get stats on a per collection basis first.
    QueryMessageInfo::QueryType query_type = active_query->query_info_.type();
    const Stats::StatNameDynamicStorage collection(active_query->query_info_.collection(),
                                                   mongo_stats_->symbolTable());
    Stats::StatNameVec names;
    names.reserve(6); // 2 entries are added by chargeQueryStats().
    Stats::StatNameVec base_names;
    base_names.reserve(4); // 2 entries are added by chargeQueryStats().
    Stats::StatNameTagVec tags;
    tags.reserve(2);
    names.push_back(mongo_stats_->collection_);
    names.push_back(collection.statName());
    base_names.push_back(mongo_stats_->collection_);
    tags.push_back({mongo_stats_->collection_tag_, collection.statName()});
    chargeQueryStats(base_names, tags, names, query_type);

    // Callsite stats if we have it.
    if (!active_query->query_info_.callsite().empty()) {
      const Stats::StatNameDynamicStorage callsite(active_query->query_info_.callsite(),
                                                   mongo_stats_->symbolTable());
      names.push_back(mongo_stats_->callsite_);
      names.push_back(callsite.statName());
      base_names.push_back(mongo_stats_->callsite_);
      tags.push_back({mongo_stats_->callsite_tag_, callsite.statName()});
      chargeQueryStats(base_names, tags, names, query_type);
    }

    // Global stats.
    if (active_query->query_info_.maxTime() < 1) {
      stats_.op_query_no_max_time_.inc();
    }
    if (query_type == QueryMessageInfo::QueryType::ScatterGet) {
      stats_.op_query_scatter_get_.inc();
    } else if (query_type == QueryMessageInfo::QueryType::MultiGet) {
      stats_.op_query_multi_get_.inc();
    }
  }

  active_query_list_.emplace_back(std::move(active_query));
}

void ProxyFilter::chargeQueryStats(Stats::StatNameVec& base_names, Stats::StatNameTagSpan tags,
                                   Stats::StatNameVec& names,
                                   QueryMessageInfo::QueryType query_type) {
  // names come in containing {"collection", collection} (base_names without the tag values).
  // Report stats for 1 or 2 variations on these arrays, and then return with the arrays in the
  // same state they had on entry. Both of these variations by appending {"query", "total"}.
  const size_t orig_size = names.size();
  const size_t base_orig_size = base_names.size();
  ASSERT(names.capacity() - orig_size >= 2); // Ensures the caller has reserved() enough memory.
  names.push_back(mongo_stats_->query_);
  names.push_back(mongo_stats_->total_);
  base_names.push_back(mongo_stats_->query_);
  base_names.push_back(mongo_stats_->total_);
  mongo_stats_->incCounter(base_names, tags, names);

  // And now replace "total" with either "scatter_get" or "multi_get" if depending on query_type.
  if (query_type == QueryMessageInfo::QueryType::ScatterGet) {
    names.back() = mongo_stats_->scatter_get_;
    base_names.back() = mongo_stats_->scatter_get_;
    mongo_stats_->incCounter(base_names, tags, names);
  } else if (query_type == QueryMessageInfo::QueryType::MultiGet) {
    names.back() = mongo_stats_->multi_get_;
    base_names.back() = mongo_stats_->multi_get_;
    mongo_stats_->incCounter(base_names, tags, names);
  }
  names.resize(orig_size);
  base_names.resize(base_orig_size);
}

void ProxyFilter::decodeReply(ReplyMessagePtr&& message) {
  stats_.op_reply_.inc();
  logMessage(*message, false);
  ENVOY_LOG(debug, "decoded REPLY: {}", message->toString(true));

  if (message->cursorId() != 0) {
    stats_.op_reply_valid_cursor_.inc();
  }
  if (message->flags() & ReplyMessage::Flags::CursorNotFound) {
    stats_.op_reply_cursor_not_found_.inc();
  }
  if (message->flags() & ReplyMessage::Flags::QueryFailure) {
    stats_.op_reply_query_failure_.inc();
  }

  for (auto i = active_query_list_.begin(); i != active_query_list_.end(); i++) {
    ActiveQuery& active_query = **i;
    if (active_query.query_info_.requestId() != message->responseTo()) {
      continue;
    }

    if (!active_query.query_info_.command().empty()) {
      const Stats::StatName command = mongo_stats_->getBuiltin(active_query.query_info_.command(),
                                                               mongo_stats_->unknown_command_);
      Stats::StatNameVec names{mongo_stats_->cmd_, command};
      Stats::StatNameVec base_names{mongo_stats_->cmd_};
      const Stats::StatNameTagVec tags{{mongo_stats_->cmd_tag_, command}};
      chargeReplyStats(active_query, base_names, tags, names, *message);
    } else {
      // Collection stats first.
      const Stats::StatNameDynamicStorage collection(active_query.query_info_.collection(),
                                                     mongo_stats_->symbolTable());
      Stats::StatNameVec names{mongo_stats_->collection_, collection.statName(),
                               mongo_stats_->query_};
      Stats::StatNameVec base_names{mongo_stats_->collection_, mongo_stats_->query_};
      Stats::StatNameTagVec tags{{mongo_stats_->collection_tag_, collection.statName()}};
      chargeReplyStats(active_query, base_names, tags, names, *message);

      // Callsite stats if we have it.
      if (!active_query.query_info_.callsite().empty()) {
        // Currently, names == {"collection", collection, "query"} and we are going
        // to mutate the array to {"collection", collection, "callsite", callsite, "query"}.
        ASSERT(names.size() == 3);
        const Stats::StatNameDynamicStorage callsite(active_query.query_info_.callsite(),
                                                     mongo_stats_->symbolTable());
        names.back() = mongo_stats_->callsite_; // Replaces "query".
        names.push_back(callsite.statName());
        names.push_back(mongo_stats_->query_);
        base_names.back() = mongo_stats_->callsite_; // Replaces "query".
        base_names.push_back(mongo_stats_->query_);
        tags.push_back({mongo_stats_->callsite_tag_, callsite.statName()});
        chargeReplyStats(active_query, base_names, tags, names, *message);
      }
    }

    active_query_list_.erase(i);
    break;
  }

  if (active_query_list_.empty() && shouldDrainClose() &&
      runtime_.snapshot().featureEnabled(MongoRuntimeConfig::get().DrainCloseEnabled, 100)) {
    ENVOY_LOG(debug, "drain closing mongo connection");
    stats_.cx_drain_close_.inc();

    // We are currently in the write path, so we need to let the write flush out before we close.
    // We do this by creating a timer and firing it with a zero timeout. This will cause it to run
    // in the next event loop iteration. This is really a hack. A better solution would be to
    // introduce the concept of a write complete callback so we can get notified when the write goes
    // out (e.g., flow control, further filters, etc.). This is a much larger project so we can
    // start with this since it will get the job done.
    // TODO(mattklein123): Investigate a better solution for write complete callbacks.
    if (drain_close_timer_ == nullptr) {
      drain_close_timer_ =
          read_callbacks_->connection().dispatcher().createTimer([this] { onDrainClose(); });
      drain_close_timer_->enableTimer(std::chrono::milliseconds(0));
    }
  }
}

void ProxyFilter::decodeCommand(CommandMessagePtr&& message) {
  tryInjectDelay();

  stats_.op_command_.inc();
  logMessage(*message, true);
  ENVOY_LOG(debug, "decoded COMMAND: {}", message->toString(true));
}

void ProxyFilter::decodeCommandReply(CommandReplyMessagePtr&& message) {
  tryInjectDelay();

  stats_.op_command_reply_.inc();
  logMessage(*message, true);
  ENVOY_LOG(debug, "decoded COMMANDREPLY: {}", message->toString(true));
}

void ProxyFilter::decodeMsg(MsgMessagePtr&& message) {
  const MsgMessageInfo info(*message);
  if (info.isCommand()) {
    tryInjectDelay();

    if (emit_dynamic_metadata_) {
      setDynamicMetadata(info.operations());
    }
  }

  stats_.op_msg_.inc();
  // As with the other messages, only summarize the replies.
  logMessage(*message, info.isCommand());
  ENVOY_LOG(debug, "decoded MSG: {}", message->toString(true));
}

bool ProxyFilter::shouldDrainClose() {
  if (!use_connection_event_drain_) {
    return drain_decision_.drainClose(Network::DrainDirection::All);
  }

  return Network::shouldDrainClose(server_context_, drain_type_, connection_drain_event_);
}

void ProxyFilter::onDrainClose() {
  read_callbacks_->connection().close(Network::ConnectionCloseType::FlushWrite);
}

void ProxyFilter::chargeReplyStats(ActiveQuery& active_query, Stats::StatNameVec& base_names,
                                   Stats::StatNameTagSpan tags, Stats::StatNameVec& names,
                                   const ReplyMessage& message) {
  uint64_t reply_documents_byte_size = 0;
  for (const Bson::DocumentSharedPtr& document : message.documents()) {
    reply_documents_byte_size += document->byteSize();
  }

  // Write 3 different histograms; appending 3 different suffixes to the names
  // that were passed in. Here we overwrite the passed-in names, but we restore
  // them to their original state upon return.
  const size_t orig_size = names.size();
  const size_t base_orig_size = base_names.size();
  names.push_back(mongo_stats_->reply_num_docs_);
  base_names.push_back(mongo_stats_->reply_num_docs_);
  mongo_stats_->recordHistogram(base_names, tags, names, Stats::Histogram::Unit::Unspecified,
                                message.documents().size());
  names[orig_size] = mongo_stats_->reply_size_;
  base_names[base_orig_size] = mongo_stats_->reply_size_;
  mongo_stats_->recordHistogram(base_names, tags, names, Stats::Histogram::Unit::Bytes,
                                reply_documents_byte_size);
  names[orig_size] = mongo_stats_->reply_time_ms_;
  base_names[base_orig_size] = mongo_stats_->reply_time_ms_;
  mongo_stats_->recordHistogram(base_names, tags, names, Stats::Histogram::Unit::Milliseconds,
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    time_source_.monotonicTime() - active_query.start_time_)
                                    .count());
  names.resize(orig_size);
  base_names.resize(base_orig_size);
}

void ProxyFilter::doDecode(Buffer::Instance& buffer) {
  if (!sniffing_ ||
      !runtime_.snapshot().featureEnabled(MongoRuntimeConfig::get().ProxyEnabled, 100)) {
    // Safety measure just to make sure that if we have a decoding error we keep going and lose
    // stats. This can be removed once we are more confident of this code.
    buffer.drain(buffer.length());
    return;
  }

  // Clear dynamic metadata
  if (emit_dynamic_metadata_) {
    auto& metadata = (*read_callbacks_->connection()
                           .streamInfo()
                           .dynamicMetadata()
                           .mutable_filter_metadata())[NetworkFilterNames::get().MongoProxy];
    metadata.mutable_fields()->clear();
  }

  if (!decoder_) {
    decoder_ = createDecoder(*this);
  }

  TRY_NEEDS_AUDIT { decoder_->onData(buffer); }
  END_TRY catch (EnvoyException& e) {
    ENVOY_LOG(info, "mongo decoding error: {}", e.what());
    stats_.decoding_error_.inc();
    sniffing_ = false;
  }
}

void ProxyFilter::logMessage(Message& message, bool full) {
  if (access_log_ &&
      runtime_.snapshot().featureEnabled(MongoRuntimeConfig::get().LoggingEnabled, 100)) {
    access_log_->logMessage(message, full, read_callbacks_->upstreamHost().get());
  }
}

void ProxyFilter::onEvent(Network::ConnectionEvent event) {
  if (event == Network::ConnectionEvent::RemoteClose ||
      event == Network::ConnectionEvent::LocalClose) {
    if (delay_timer_) {
      delay_timer_->disableTimer();
      delay_timer_.reset();
    }

    if (drain_close_timer_) {
      drain_close_timer_->disableTimer();
      drain_close_timer_.reset();
    }
  }

  if (event == Network::ConnectionEvent::RemoteClose && !active_query_list_.empty()) {
    stats_.cx_destroy_remote_with_active_rq_.inc();
  }

  if (event == Network::ConnectionEvent::LocalClose && !active_query_list_.empty()) {
    stats_.cx_destroy_local_with_active_rq_.inc();
  }
}

Network::FilterStatus ProxyFilter::onData(Buffer::Instance& data, bool) {
  read_buffer_.add(data);
  doDecode(read_buffer_);

  return delay_timer_ ? Network::FilterStatus::StopIteration : Network::FilterStatus::Continue;
}

Network::FilterStatus ProxyFilter::onWrite(Buffer::Instance& data, bool) {
  write_buffer_.add(data);
  doDecode(write_buffer_);
  return Network::FilterStatus::Continue;
}

DecoderPtr ProdProxyFilter::createDecoder(DecoderCallbacks& callbacks) {
  return DecoderPtr{new DecoderImpl(callbacks, max_bson_depth_)};
}

std::optional<std::chrono::milliseconds> ProxyFilter::delayDuration() {
  std::optional<std::chrono::milliseconds> result;

  if (!fault_config_) {
    return result;
  }

  // Use a default percentage
  const auto percentage = fault_config_->percentage(nullptr);
  if (!runtime_.snapshot().featureEnabled(MongoRuntimeConfig::get().FixedDelayPercent,
                                          percentage)) {
    return result;
  }

  // See if the delay provider has a default delay, if not there is no delay.
  auto config_duration = fault_config_->duration(nullptr);
  if (!config_duration.has_value()) {
    return result;
  }

  const std::chrono::milliseconds duration =
      std::chrono::milliseconds(runtime_.snapshot().getInteger(
          MongoRuntimeConfig::get().FixedDelayDurationMs, config_duration.value().count()));

  // Delay only if the duration is > 0ms.
  if (duration.count() > 0) {
    result = duration;
  }

  return result;
}

void ProxyFilter::delayInjectionTimerCallback() {
  delay_timer_.reset();

  // Continue request processing.
  read_callbacks_->continueReading();
}

void ProxyFilter::tryInjectDelay() {
  // Do not try to inject delays if there is an active delay.
  // Make sure to capture stats for the request otherwise.
  if (delay_timer_) {
    return;
  }

  const std::optional<std::chrono::milliseconds> delay = delayDuration();

  if (delay) {
    delay_timer_ = read_callbacks_->connection().dispatcher().createTimer(
        [this]() -> void { delayInjectionTimerCallback(); });
    delay_timer_->enableTimer(delay.value());
    stats_.delays_injected_.inc();
  }
}

} // namespace MongoProxy
} // namespace NetworkFilters
} // namespace Extensions
} // namespace Envoy

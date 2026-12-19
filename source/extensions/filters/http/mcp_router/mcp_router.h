#pragma once

#include <memory>
#include <string>
#include <vector>

#include "envoy/http/filter.h"

#include "source/common/buffer/buffer_impl.h"
#include "source/common/common/logger.h"
#include "source/common/http/muxdemux.h"
#include "source/extensions/filters/http/mcp_router/backend_stream.h"
#include "source/extensions/filters/http/mcp_router/filter_config.h"
#include "source/extensions/filters/http/mcp_router/session_codec.h"

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/statusor.h"

namespace Envoy {
namespace Extensions {
namespace HttpFilters {
namespace McpRouter {

/** Enumeration of supported MCP protocol methods. */
enum class McpMethod {
  Unknown,
  Initialize,
  ToolsList,
  ToolsCall,
  ResourcesList,
  ResourcesRead,
  ResourcesSubscribe,
  ResourcesUnsubscribe,
  ResourcesTemplatesList,
  PromptsList,
  PromptsGet,
  CompletionComplete,
  LoggingSetLevel,
  Ping,
  // Notifications (client -> server, fire-and-forget).
  NotificationInitialized,
  NotificationCancelled,
  NotificationRootsListChanged,
  // Client response to a server-to-client request (elicitation, sampling, roots).
  ServerResponse,
};

McpMethod parseMethodString(absl::string_view method_str);

/**
 * HTTP filter that routes MCP requests to one or more backend servers.
 */
class McpRouterFilter : public Http::StreamDecoderFilter,
                        public SseStreamHandler,
                        public Logger::Loggable<Logger::Id::filter>,
                        public std::enable_shared_from_this<McpRouterFilter> {
public:
  explicit McpRouterFilter(McpRouterConfigSharedPtr config);
  ~McpRouterFilter() override;

  // SSE stream handler interface implementation.
  void pushSseHeaders(Http::ResponseHeaderMapPtr&& headers, bool end_stream) override;
  void pushSseData(Buffer::Instance& data, bool end_stream) override;
  void pushSseEvent(const std::string& backend_name, const std::string& event_data,
                    SseMessageType event_type) override;
  void onStreamingError(absl::string_view error) override;
  void onStreamingComplete() override;

  void onDestroy() override;
  Http::FilterHeadersStatus decodeHeaders(Http::RequestHeaderMap& headers,
                                          bool end_stream) override;
  Http::FilterDataStatus decodeData(Buffer::Instance& data, bool end_stream) override;
  Http::FilterTrailersStatus decodeTrailers(Http::RequestTrailerMap& trailers) override;

  void setDecoderFilterCallbacks(Http::StreamDecoderFilterCallbacks& callbacks) override {
    decoder_callbacks_ = &callbacks;
  }

private:
  // Metadata, session, and auth utilities.
  bool readMetadataFromMcpFilter();
  bool decodeAndParseSession();
  // Encodes a composite session ID, integrity-protecting it when a session signing key is
  // configured.
  std::string encodeCompositeSession(const std::string& composite);
  absl::StatusOr<std::string> getAuthenticatedSubject();
  bool validateSubjectIfRequired();
  // Under ENFORCE, requires an identity on a request that carries no session ID and binds it as the
  // session subject. Sends a 403 and returns false if the identity cannot be extracted.
  bool bindSubjectWithoutSession();

  // Name/URI parsing helpers.
  std::pair<std::string, std::string> parseToolName(const std::string& prefixed_name);
  std::pair<std::string, std::string> parseResourceUri(const std::string& uri);
  std::pair<std::string, std::string> parsePromptName(const std::string& prefixed_name);
  std::pair<std::string, std::string> parseServerResponseId(const std::string& prefixed_id);

  // Rewrites the tool name in the buffer. Returns the size delta (new_size - old_size).
  ssize_t rewriteToolCallBody(Buffer::Instance& buffer);
  // Rewrites the resource URI in the buffer. Returns the size delta.
  ssize_t rewriteResourceUriBody(Buffer::Instance& buffer);
  // Rewrites the prompt name in the buffer. Returns the size delta.
  ssize_t rewritePromptsGetBody(Buffer::Instance& buffer);
  // Rewrites the completion ref (prompt name or resource URI) in the buffer.
  ssize_t rewriteCompletionCompleteBody(Buffer::Instance& buffer);
  // Rewrites the server response ID (strips backend prefix) in the buffer.
  ssize_t rewriteServerResponseId(Buffer::Instance& buffer);
  // Helper to replace content at a position in the buffer, and return the delta.
  ssize_t rewriteAtPosition(Buffer::Instance& buffer, ssize_t pos, const std::string& search_str,
                            const std::string& replacement);

  // Lifecycle.
  void handleInitialize();
  void handlePing();
  // Generic handler for client→server notifications (fanout to all backends).
  void handleNotification(absl::string_view notification_name);
  // Tools.
  void handleToolsList();
  void handleToolsCall();
  // Resources.
  void handleResourcesList();
  void handleResourcesRead();
  void handleResourcesSubscribe();
  void handleResourcesUnsubscribe();
  void handleResourcesTemplatesList();
  // Helper for resource methods that route to a single backend based on URI.
  void handleSingleBackendResourceMethod(absl::string_view method_name);
  // Prompts.
  void handlePromptsList();
  void handlePromptsGet();
  // Completion & logging.
  void handleCompletionComplete();
  void handleLoggingSetLevel();
  void handleServerResponse();

  // Response aggregation.
  std::string aggregateInitialize(const std::vector<BackendResponse>& responses);
  std::string aggregateToolsList(const std::vector<BackendResponse>& responses);
  // Shared helper for resources/list and resources/templates/list aggregation.
  std::string aggregateResourceItems(const std::vector<BackendResponse>& responses,
                                     const std::string& result_key, const std::string& uri_field,
                                     const std::vector<std::string>& optional_fields);
  std::string aggregateResourcesList(const std::vector<BackendResponse>& responses);
  std::string aggregateResourcesTemplatesList(const std::vector<BackendResponse>& responses);
  std::string aggregatePromptsList(const std::vector<BackendResponse>& responses);
  // Extracts JSON-RPC payload from a response, handling SSE event wrapping.
  std::string extractJsonRpcFromResponse(const BackendResponse& response);

  // Initialize fanout connections to all backends (or a subset if target_backends is provided).
  void initializeFanout(AggregationCallback callback,
                        const std::vector<std::string>& target_backends = {});
  // Initialize single backend connection.
  void initializeSingleBackend(const McpBackendConfig& backend,
                               std::function<void(BackendResponse)> callback);
  // Initialize single backend connection with optional streaming mode for SSE.
  void initializeSingleBackend(const McpBackendConfig& backend,
                               std::function<void(BackendResponse)> callback,
                               bool streaming_enabled);

  // Lazy initialization helpers.
  void lazyInitSingleBackend(const McpBackendConfig& backend,
                             std::function<void(bool)> on_init_complete);
  void lazyInitFanout(std::function<void(bool)> on_init_complete);
  std::string buildSyntheticInitBody();
  void resetStreamState();
  void updateEncodedSessionId();

  // Stream data to established connection(s).
  void streamData(Buffer::Instance& data, bool end_stream);

  // Response helpers.
  void sendJsonResponse(const std::string& body, const std::string& session_id = "");
  void sendAccepted();
  void sendHttpError(uint64_t status_code, const std::string& message);
  Http::RequestHeaderMapPtr createUpstreamHeaders(const McpBackendConfig& backend,
                                                  const std::string& backend_session_id = "");
  absl::StatusOr<envoy::extensions::clusters::mcp_multicluster::v3::ClusterConfig>
  getClusterConfig();

  McpRouterConfigSharedPtr config_;
  Http::StreamDecoderFilterCallbacks* decoder_callbacks_{};

  Http::RequestHeaderMap* request_headers_{};
  Buffer::OwnedImpl request_body_;

  int64_t request_id_{0};
  McpMethod method_{McpMethod::Unknown};
  std::string tool_name_;            // Original prefixed tool name (e.g., "time__get_current_time")
  std::string unprefixed_tool_name_; // Unprefixed tool name for backend (e.g., "get_current_time")
  std::string resource_uri_;         // Original resource URI (e.g., "time://path/to/resource")
  std::string rewritten_uri_;        // Rewritten URI for backend (e.g., "file://path/to/resource")
  std::string prompt_name_;          // Original prefixed prompt name (e.g., "time__greeting")
  std::string unprefixed_prompt_name_; // Unprefixed prompt name for backend (e.g., "greeting")
  std::string completion_ref_type_;    // Completion reference type: "ref/prompt" or "ref/resource"
  std::string server_response_id_;     // Prefixed ID from client response (e.g., "time__42")
  std::string original_response_id_;   // Original ID after stripping prefix (e.g., "42")
  bool needs_body_rewrite_{false};     // Whether tool/prompt name or URI rewriting is needed

  std::string route_name_{"default"};
  std::string session_subject_;
  std::string encoded_session_id_;
  absl::flat_hash_map<std::string, std::string> backend_sessions_;

  // MuxDemux for all backend operations (fanout and single-backend)
  std::shared_ptr<Http::MuxDemux> muxdemux_;
  std::unique_ptr<Http::MultiStream> multistream_;
  std::vector<std::shared_ptr<BackendStreamCallbacks>> stream_callbacks_;

  // Store headers to keep them alive for the duration of the stream
  // AsyncStreamImpl stores only a pointer to headers, so we must keep them alive
  std::vector<Http::RequestHeaderMapPtr> upstream_headers_;

  // Aggregation state
  std::shared_ptr<std::vector<BackendResponse>> pending_responses_;
  std::shared_ptr<size_t> response_count_;
  AggregationCallback aggregation_callback_;
  std::function<void(BackendResponse)> single_backend_callback_;

  // Track if fanout/backend has been initialized
  bool initialized_{false};
  // Track if SSE headers were sent (for aggregation with SSE backends)
  bool sse_headers_sent_{false};

  // Lazy initialization state.
  bool lazy_init_pending_{false};
  absl::flat_hash_set<std::string> initialized_backends_;
  Buffer::OwnedImpl lazy_init_request_body_;
};

} // namespace McpRouter
} // namespace HttpFilters
} // namespace Extensions
} // namespace Envoy

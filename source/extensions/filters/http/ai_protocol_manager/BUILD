load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_extension",
    "envoy_cc_library",
    "envoy_extension_package",
)

licenses(["notice"])  # Apache 2

envoy_extension_package()

envoy_cc_library(
    name = "external_buffer_interface",
    hdrs = ["external_buffer.h"],
    deps = [
        "//envoy/buffer:buffer_interface",
        "//envoy/common:pure_lib",
        "//envoy/config:typed_config_interface",
        "//envoy/event:dispatcher_interface",
        "//envoy/server:factory_context_interface",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
)

envoy_cc_extension(
    name = "external_buffer_impl_lib",
    srcs = ["external_buffer_impl.cc"],
    hdrs = ["external_buffer_impl.h"],
    deps = [
        ":external_buffer_interface",
        "//envoy/registry",
        "//envoy/server:factory_context_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/protobuf",
        "@envoy_api//envoy/extensions/ai_protocol_manager/external_buffer/in_memory/v3:pkg_cc_proto",
    ],
)

envoy_cc_library(
    name = "json_with_ext_buf_lib",
    srcs = ["json_with_ext_buf.cc"],
    hdrs = ["json_with_ext_buf.h"],
    deps = [
        "//source/common/common:safe_memcpy_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "json_with_ext_buf_parser_lib",
    srcs = ["json_with_ext_buf_parser.cc"],
    hdrs = ["json_with_ext_buf_parser.h"],
    deps = [
        ":json_with_ext_buf_lib",
        "//source/common/json/wuffs_json:wuffs_json_cursor_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "filter_chain_bridge_lib",
    srcs = ["filter_chain_bridge.cc"],
    hdrs = ["filter_chain_bridge.h"],
    deps = [
        ":stats_lib",
        "//envoy/buffer:buffer_interface",
        "//envoy/common:pure_lib",
        "//envoy/event:dispatcher_interface",
        "//envoy/http:codes_interface",
        "//envoy/http:filter_interface",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/functional:any_invocable",
    ],
)

envoy_cc_library(
    name = "filter_chain_awaitables_lib",
    srcs = ["filter_chain_awaitables.cc"],
    hdrs = ["filter_chain_awaitables.h"],
    deps = [
        ":filter_chain_bridge_lib",
        "//envoy/buffer:buffer_interface",
        "//envoy/event:dispatcher_interface",
        "//envoy/event:schedulable_cb_interface",
        "//source/common/common:assert_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_library(
    name = "chain_writer_lib",
    srcs = ["chain_writer.cc"],
    hdrs = ["chain_writer.h"],
    deps = [
        ":filter_chain_awaitables_lib",
        ":filter_chain_bridge_lib",
        "//envoy/buffer:buffer_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_library(
    name = "payload_reader_lib",
    srcs = ["payload_reader.cc"],
    hdrs = ["payload_reader.h"],
    deps = [
        ":external_buffer_interface",
        "//envoy/buffer:buffer_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "//source/common/coroutine:semaphore_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

envoy_cc_library(
    name = "stream_payload_lib",
    srcs = ["stream_payload.cc"],
    hdrs = ["stream_payload.h"],
    deps = [
        ":chain_writer_lib",
        ":payload_reader_lib",
        "//envoy/buffer:buffer_interface",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_library(
    name = "buffer_manager_lib",
    srcs = ["buffer_manager.cc"],
    hdrs = ["buffer_manager.h"],
    deps = [
        ":external_buffer_interface",
        ":filter_chain_bridge_lib",
        "//envoy/buffer:buffer_interface",
        "//envoy/event:schedulable_cb_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_library(
    name = "json_readers_lib",
    srcs = ["json_readers.cc"],
    hdrs = ["json_readers.h"],
    deps = [
        "@abseil-cpp//absl/strings",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "uri_pattern_lib",
    srcs = ["uri_pattern.cc"],
    hdrs = ["uri_pattern.h"],
    deps = [
        "//source/common/http:header_utility_lib",
        "//source/common/http:path_utility_lib",
        "//source/extensions/path/uri_template_lib",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/functional:function_ref",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@re2",
    ],
)

envoy_cc_library(
    name = "llm_binding_lib",
    srcs = ["llm_binding.cc"],
    hdrs = ["llm_binding.h"],
    deps = [
        ":uri_pattern_lib",
        "//source/common/http:header_utility_lib",
        "//source/common/protobuf",
        "//source/common/protobuf:utility_lib",
        "@abseil-cpp//absl/algorithm:container",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/types:span",
        "@envoy_api//envoy/type/ai/v3:pkg_cc_proto",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "api_bindings_lib",
    srcs = ["api_bindings.cc"],
    hdrs = ["api_bindings.h"],
    deps = [
        ":llm_binding_lib",
        ":token_usage_lib",
        ":uri_pattern_lib",
        "//source/common/common:macros",
        "@abseil-cpp//absl/strings",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "token_usage_lib",
    srcs = ["token_usage.cc"],
    hdrs = [
        "llm_protocol_adapter.h",
        "token_usage.h",
    ],
    deps = [
        ":json_readers_lib",
        "//envoy/common:pure_lib",
        "//source/common/common:assert_lib",
        "@abseil-cpp//absl/strings",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "llm_protocol_conversion_lib",
    hdrs = ["llm_protocol_conversion.h"],
    deps = [
        ":token_usage_lib",
        "//source/common/common:assert_lib",
        "@envoy_api//envoy/type/ai/v3:pkg_cc_proto",
    ],
)

envoy_cc_library(
    name = "ai_filter_state_lib",
    srcs = ["ai_filter_state.cc"],
    hdrs = ["ai_filter_state.h"],
    deps = [
        ":llm_binding_lib",
        ":llm_protocol_conversion_lib",
        ":token_usage_lib",
        "//envoy/registry",
        "//envoy/router:string_accessor_interface",
        "//envoy/stream_info:filter_state_interface",
        "//source/common/router:string_accessor_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_library(
    name = "llm_protocol_adapters_lib",
    srcs = ["llm_protocol_adapters.cc"],
    deps = [
        ":json_readers_lib",
        ":schema_lib",
        ":token_usage_lib",
        "//source/common/common:macros",
        "//source/extensions/filters/http/ai_protocol_manager/schema:anthropic_messages_lib",
        "//source/extensions/filters/http/ai_protocol_manager/schema:gemini_generate_content_lib",
        "//source/extensions/filters/http/ai_protocol_manager/schema:gemini_interactions_lib",
        "//source/extensions/filters/http/ai_protocol_manager/schema:openai_chat_completions_lib",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_library(
    name = "stats_lib",
    hdrs = ["stats.h"],
    deps = [
        "//envoy/stats:stats_macros",
    ],
)

envoy_cc_library(
    name = "response_handler_lib",
    srcs = ["response_handler.cc"],
    hdrs = ["response_handler.h"],
    deps = [
        ":json_with_ext_buf_parser_lib",
        ":llm_protocol_adapters_lib",
        ":stats_lib",
        ":token_usage_lib",
        "//envoy/buffer:buffer_interface",
        "//envoy/common:pure_lib",
        "//envoy/stats:stats_macros",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "//source/common/http/sse:sse_parser_lib",
        "//source/extensions/filters/http/ai_protocol_manager/sse:sse_scanner_lib",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_library(
    name = "schema_lib",
    srcs = ["schema.cc"],
    hdrs = ["schema.h"],
    deps = [
        ":json_with_ext_buf_lib",
        "@abseil-cpp//absl/algorithm:container",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/types:span",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "transcoding_engine_lib",
    srcs = ["transcoding_engine.cc"],
    hdrs = ["transcoding_engine.h"],
    deps = [
        ":api_bindings_lib",
        ":json_with_ext_buf_lib",
        ":llm_binding_lib",
        ":llm_protocol_adapters_lib",
        ":schema_lib",
        ":token_usage_lib",
        ":uri_pattern_lib",
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager/sse:sse_event_lib",
        "@abseil-cpp//absl/container:flat_hash_map",
        "@abseil-cpp//absl/container:flat_hash_set",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "ai_request_lib",
    hdrs = ["ai_request.h"],
    deps = [
        ":json_with_ext_buf_lib",
        ":llm_binding_lib",
        ":token_usage_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "ai_response_lib",
    hdrs = ["ai_response.h"],
    deps = [
        ":flattening_json_codec_lib",
        "//source/common/coroutine:task_lib",
        "//source/extensions/filters/http/ai_protocol_manager/sse:sse_event_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

envoy_cc_library(
    name = "task_group_lib",
    hdrs = ["task_group.h"],
    deps = [
        "//envoy/event:dispatcher_interface",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/container:btree",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_library(
    name = "filter_pipeline_lib",
    hdrs = ["filter_pipeline.h"],
    deps = [
        "//source/common/coroutine:async_queue_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

envoy_cc_library(
    name = "response_filter_manager_lib",
    srcs = ["response_filter_manager.cc"],
    hdrs = ["response_filter_manager.h"],
    deps = [
        ":ai_filter_lib",
        ":ai_response_lib",
        ":buffer_manager_lib",
        ":external_buffer_interface",
        ":filter_pipeline_lib",
        ":flattening_json_codec_lib",
        ":task_group_lib",
        "//envoy/buffer:buffer_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "//source/common/coroutine:async_queue_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "//source/extensions/filters/http/ai_protocol_manager/sse:sse_event_codec_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/types:variant",
    ],
)

envoy_cc_library(
    name = "replay_awaitable_lib",
    hdrs = ["replay_awaitable.h"],
    deps = [
        ":buffer_manager_lib",
        "//envoy/buffer:buffer_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:leaf_awaitable_lib",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_library(
    name = "flattening_json_codec_lib",
    srcs = ["flattening_json_codec.cc"],
    hdrs = ["flattening_json_codec.h"],
    deps = [
        ":buffer_manager_lib",
        ":replay_awaitable_lib",
        "//envoy/buffer:buffer_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:assert_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "//source/common/json/wuffs_json:wuffs_json_cursor_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@abseil-cpp//absl/types:span",
        "@abseil-cpp//absl/types:variant",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "serializer_lib",
    srcs = ["serializer.cc"],
    hdrs = ["serializer.h"],
    deps = [
        ":buffer_manager_lib",
        ":json_with_ext_buf_lib",
        ":replay_awaitable_lib",
        "//envoy/buffer:buffer_interface",
        "//envoy/stream_info:filter_state_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/common:thread_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@nlohmann_json//:json",
    ],
)

envoy_cc_library(
    name = "ai_filter_lib",
    hdrs = ["ai_filter.h"],
    deps = [
        ":ai_request_lib",
        ":ai_response_lib",
        ":llm_binding_lib",
        ":token_usage_lib",
        "//envoy/common:pure_lib",
        "//envoy/config:typed_config_interface",
        "//envoy/http:codes_interface",
        "//envoy/http:header_map_interface",
        "//envoy/server:factory_context_interface",
        "//envoy/stats:stats_interface",
        "//envoy/stream_info:stream_info_interface",
        "//source/common/common:assert_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
    ],
)

envoy_cc_library(
    name = "request_filter_manager_lib",
    srcs = ["request_filter_manager.cc"],
    hdrs = ["request_filter_manager.h"],
    deps = [
        ":ai_filter_lib",
        ":ai_filter_state_lib",
        ":ai_request_lib",
        ":buffer_manager_lib",
        ":filter_pipeline_lib",
        ":json_with_ext_buf_lib",
        ":replay_awaitable_lib",
        ":serializer_lib",
        ":task_group_lib",
        "//envoy/event:dispatcher_interface",
        "//envoy/http:codes_interface",
        "//envoy/http:header_map_interface",
        "//envoy/stream_info:stream_info_interface",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/coroutine:task_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
    ],
)

envoy_cc_library(
    name = "filter_manager_lib",
    srcs = ["filter_manager.cc"],
    hdrs = ["filter_manager.h"],
    deps = [
        ":ai_filter_lib",
        ":buffer_manager_lib",
        ":external_buffer_interface",
        ":json_with_ext_buf_lib",
        ":request_filter_manager_lib",
        ":response_filter_manager_lib",
        "//envoy/event:dispatcher_interface",
        "//envoy/http:header_map_interface",
        "//envoy/stream_info:stream_info_interface",
        "//source/common/common:assert_lib",
        "//source/common/common:logger_lib",
        "@abseil-cpp//absl/functional:any_invocable",
        "@abseil-cpp//absl/status",
    ],
)

envoy_cc_library(
    name = "filter_lib",
    srcs = ["filter.cc"],
    hdrs = ["filter.h"],
    deps = [
        ":ai_filter_lib",
        ":ai_filter_state_lib",
        ":api_bindings_lib",
        ":buffer_manager_lib",
        ":external_buffer_interface",
        ":filter_chain_bridge_lib",
        ":filter_manager_lib",
        ":json_with_ext_buf_lib",
        ":json_with_ext_buf_parser_lib",
        ":llm_binding_lib",
        ":llm_protocol_conversion_lib",
        ":response_handler_lib",
        ":schema_lib",
        ":serializer_lib",
        ":stats_lib",
        "//envoy/common:exception_lib",
        "//envoy/http:codes_interface",
        "//envoy/router:router_interface",
        "//envoy/server:factory_context_interface",
        "//envoy/stats:stats_interface",
        "//source/common/common:logger_lib",
        "//source/common/common:utility_lib",
        "//source/common/config:utility_lib",
        "//source/common/grpc:common_lib",
        "//source/common/http:header_utility_lib",
        "//source/common/http:headers_lib",
        "//source/common/http:utility_lib",
        "//source/common/protobuf:utility_lib",
        "//source/extensions/filters/http/common:pass_through_filter_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@abseil-cpp//absl/strings",
        "@envoy_api//envoy/data/ai/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ai_protocol_manager/v3:pkg_cc_proto",
    ],
)

envoy_cc_extension(
    name = "config",
    srcs = ["config.cc"],
    hdrs = ["config.h"],
    deps = [
        ":external_buffer_impl_lib",
        ":external_buffer_interface",
        ":filter_lib",
        "//envoy/common:exception_lib",
        "//envoy/registry",
        "//source/common/config:utility_lib",
        "//source/extensions/filters/http/common:factory_base_lib",
        "@abseil-cpp//absl/status",
        "@abseil-cpp//absl/status:statusor",
        "@envoy_api//envoy/extensions/filters/http/ai_protocol_manager/v3:pkg_cc_proto",
    ],
)

load(
    "//bazel:envoy_build_system.bzl",
    "envoy_cc_test_library",
    "envoy_package",
    "envoy_proto_library",
)
load(
    "//test/extensions:extensions_build_system.bzl",
    "envoy_extension_benchmark_test",
    "envoy_extension_cc_benchmark_binary",
    "envoy_extension_cc_fuzz_test",
    "envoy_extension_cc_test",
)

licenses(["notice"])  # Apache 2

envoy_package()

envoy_cc_test_library(
    name = "fake_bridge_lib",
    hdrs = ["fake_bridge.h"],
    deps = [
        "//envoy/event:dispatcher_interface",
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_chain_bridge_lib",
    ],
)

envoy_extension_cc_test(
    name = "external_buffer_impl_test",
    srcs = ["external_buffer_impl_test.cc"],
    extension_names = [
        "envoy.filters.http.ai_protocol_manager",
        "envoy.ai_protocol_manager.external_buffer.in_memory",
    ],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "json_with_ext_buf_test",
    srcs = ["json_with_ext_buf_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:json_with_ext_buf_lib",
        "//test/test_common:status_utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "json_readers_test",
    srcs = ["json_readers_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:json_readers_lib",
        "//source/extensions/filters/http/ai_protocol_manager:json_with_ext_buf_lib",
        "//test/test_common:utility_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "schema_test",
    srcs = ["schema_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:json_with_ext_buf_parser_lib",
        "//source/extensions/filters/http/ai_protocol_manager:schema_lib",
        "//test/test_common:status_utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "transcoding_engine_test",
    srcs = ["transcoding_engine_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:llm_binding_lib",
        "//source/extensions/filters/http/ai_protocol_manager:llm_protocol_adapters_lib",
        "//source/extensions/filters/http/ai_protocol_manager:transcoding_engine_lib",
        "//source/extensions/filters/http/ai_protocol_manager/sse:sse_event_lib",
        "//test/test_common:status_utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "json_with_ext_buf_parser_test",
    srcs = ["json_with_ext_buf_parser_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:json_with_ext_buf_parser_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "buffer_manager_test",
    srcs = ["buffer_manager_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        ":fake_bridge_lib",
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:buffer_manager_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//test/mocks/event:event_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "llm_protocol_adapters_test",
    srcs = ["llm_protocol_adapters_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/json:json_loader_lib",
        "//source/extensions/filters/http/ai_protocol_manager:llm_protocol_adapters_lib",
        "//source/extensions/filters/http/ai_protocol_manager:schema_lib",
        "//source/extensions/filters/http/ai_protocol_manager:token_usage_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "response_handler_test",
    srcs = ["response_handler_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:response_handler_lib",
        "//test/common/stats:stat_test_utility_lib",
        "//test/test_common:logging_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "filter_test",
    srcs = ["filter_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//envoy/http:codes_interface",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/extensions/filters/http/ai_protocol_manager:ai_filter_state_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:serializer_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/test_common:logging_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/data/ai/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ai_protocol_manager/v3:pkg_cc_proto",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "payload_reader_test",
    srcs = ["payload_reader_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_interface",
        "//source/extensions/filters/http/ai_protocol_manager:payload_reader_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "chain_writer_test",
    srcs = ["chain_writer_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        ":fake_bridge_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/extensions/filters/http/ai_protocol_manager:chain_writer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_interface",
        "//source/extensions/filters/http/ai_protocol_manager:payload_reader_lib",
        "//source/extensions/filters/http/ai_protocol_manager:stream_payload_lib",
        "//test/mocks/event:event_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "replay_awaitable_test",
    srcs = ["replay_awaitable_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        ":fake_bridge_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/extensions/filters/http/ai_protocol_manager:buffer_manager_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:replay_awaitable_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "serializer_test",
    srcs = ["serializer_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        ":fake_bridge_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/extensions/filters/http/ai_protocol_manager:buffer_manager_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:json_with_ext_buf_lib",
        "//source/extensions/filters/http/ai_protocol_manager:serializer_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "api_bindings_test",
    srcs = ["api_bindings_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = "linux_x64_small",
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:api_bindings_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "llm_binding_test",
    srcs = ["llm_binding_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:llm_binding_lib",
        "//test/test_common:status_utility_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "uri_pattern_test",
    srcs = ["uri_pattern_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:uri_pattern_lib",
        "//test/test_common:status_utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "ai_filter_state_test",
    srcs = ["ai_filter_state_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//envoy/router:string_accessor_interface",
        "//envoy/stream_info:filter_state_interface",
        "//source/common/formatter:formatter_extension_lib",
        "//source/common/router:string_accessor_lib",
        "//source/common/stream_info:filter_state_lib",
        "//source/extensions/filters/common/set_filter_state:filter_config_lib",
        "//source/extensions/filters/http/ai_protocol_manager:ai_filter_state_lib",
        "//test/mocks/server:server_factory_context_mocks",
        "//test/mocks/stream_info:stream_info_mocks",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "ai_request_test",
    srcs = ["ai_request_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:ai_request_lib",
        "//test/test_common:status_utility_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "flattening_json_codec_test",
    srcs = ["flattening_json_codec_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        ":fake_bridge_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/extensions/filters/http/ai_protocol_manager:buffer_manager_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:flattening_json_codec_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "filter_manager_test",
    srcs = ["filter_manager_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        ":fake_bridge_lib",
        "//source/common/buffer:buffer_lib",
        "//source/common/coroutine:async_queue_lib",
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/common/stream_info:stream_info_lib",
        "//source/extensions/filters/http/ai_protocol_manager:buffer_manager_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_manager_lib",
        "//source/extensions/filters/http/ai_protocol_manager:serializer_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@nlohmann_json//:json",
    ],
)

envoy_extension_cc_test(
    name = "filter_chain_bridge_test",
    srcs = ["filter_chain_bridge_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "coverage": {"link": "linux_x64_small"},
    },
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_chain_bridge_lib",
        "//test/mocks/http:http_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_benchmark_binary(
    name = "response_handler_benchmark",
    srcs = ["response_handler_benchmark.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:response_handler_lib",
        "//test/common/stats:stat_test_utility_lib",
        "@benchmark",
    ],
)

envoy_extension_benchmark_test(
    name = "response_handler_benchmark_test",
    benchmark_binary = "response_handler_benchmark",
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
)

envoy_proto_library(
    name = "fuzz_proto",
    srcs = ["fuzz.proto"],
    deps = [
        "@envoy_api//envoy/type/ai/v3:pkg",
    ],
)

envoy_cc_test_library(
    name = "fuzz_lib",
    srcs = ["fuzz_lib.cc"],
    hdrs = ["fuzz_lib.h"],
    deps = [
        "//envoy/event:dispatcher_interface",
        "//envoy/http:codes_interface",
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:ai_filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_lib",
        "//test/common/stats:stat_test_utility_lib",
        "//test/fuzz:utility_lib",
        "//test/mocks/http:http_mocks",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/data/ai/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ai_protocol_manager/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_fuzz_test(
    name = "encode_sse_fuzz_test",
    srcs = ["encode_sse_fuzz_test.cc"],
    corpus = "encode_sse_corpus",
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "fuzz_coverage": {"link": "linux_x64_small"},
    },
    deps = [
        ":fuzz_lib",
        ":fuzz_proto_cc_proto",
        "//source/extensions/filters/http/ai_protocol_manager:ai_filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:transcoding_engine_lib",
        "//source/extensions/http/ai_filters/transcoder:filter_lib",
        "//test/fuzz:utility_lib",
        "@envoy_api//envoy/extensions/http/ai_filters/transcoder/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    extension_names = [
        "envoy.filters.http.ai_protocol_manager",
        "envoy.ai_protocol_manager.external_buffer.in_memory",
    ],
    rbe_pool = {
        "default": {"build": "linux_x64_small"},
        "coverage": {
            "build": "linux_x64_small",
            "link": "linux_x64_small",
        },
    },
    deps = [
        "//envoy/registry",
        "//source/extensions/filters/http/ai_protocol_manager:ai_filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:config",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//test/mocks/server:factory_context_mocks",
        "//test/mocks/stats:stats_mocks",
        "//test/test_common:registry_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
        "@envoy_api//envoy/extensions/ai_protocol_manager/external_buffer/in_memory/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ai_protocol_manager/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "ai_protocol_manager_integration_test",
    size = "large",
    srcs = ["ai_protocol_manager_integration_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "cto": {"link": "linux_x64_small"},
        "openssl": {"link": "linux_x64_small"},
        "coverage": {"link": "linux_x64_large"},
        "tsan": {"link": "linux_x64_small"},
        "asan": {"link": "linux_x64_small"},
    },
    shard_count = 4,
    deps = [
        "//source/extensions/filters/http/ai_protocol_manager:config",
        # A downstream buffer filter is used to trip a local reply during replay.
        "//source/extensions/filters/http/buffer:config",
        "//source/extensions/filters/http/ext_proc:config",
        "//test/extensions/filters/http/ext_proc:test_processor_lib",
        "//test/integration:http_protocol_integration_lib",
        "//test/test_common:simulated_time_system_lib",
        "@abseil-cpp//absl/synchronization",
        "@abseil-cpp//absl/time",
        "@envoy_api//envoy/data/ai/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/filters/http/ext_proc/v3:pkg_cc_proto",
        "@envoy_api//envoy/service/ext_proc/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_test(
    name = "response_filter_manager_test",
    srcs = ["response_filter_manager_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        ":fake_bridge_lib",
        "//source/common/buffer:buffer_lib",
        "//source/extensions/filters/http/ai_protocol_manager:buffer_manager_lib",
        "//source/extensions/filters/http/ai_protocol_manager:external_buffer_impl_lib",
        "//source/extensions/filters/http/ai_protocol_manager:response_filter_manager_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "filter_pipeline_test",
    srcs = ["filter_pipeline_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/coroutine:dispatcher_executor_lib",
        "//source/common/coroutine:launch_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_pipeline_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_test(
    name = "task_group_test",
    srcs = ["task_group_test.cc"],
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    deps = [
        "//source/common/coroutine:async_queue_lib",
        "//source/common/coroutine:status_macros_lib",
        "//source/extensions/filters/http/ai_protocol_manager:task_group_lib",
        "//test/test_common:status_utility_lib",
        "//test/test_common:utility_lib",
    ],
)

envoy_extension_cc_fuzz_test(
    name = "encode_unary_fuzz_test",
    srcs = ["encode_unary_fuzz_test.cc"],
    corpus = "encode_unary_corpus",
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = {
        "gcc": {"build": "linux_x64_small"},
        "fuzz_coverage": {"link": "linux_x64_small"},
    },
    deps = [
        ":fuzz_lib",
        ":fuzz_proto_cc_proto",
        "//source/extensions/filters/http/ai_protocol_manager:ai_filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:transcoding_engine_lib",
        "//source/extensions/http/ai_filters/transcoder:filter_lib",
        "//test/fuzz:utility_lib",
        "@envoy_api//envoy/extensions/http/ai_filters/transcoder/v3:pkg_cc_proto",
    ],
)

envoy_extension_cc_fuzz_test(
    name = "decode_fuzz_test",
    srcs = ["decode_fuzz_test.cc"],
    corpus = "decode_corpus",
    extension_names = ["envoy.filters.http.ai_protocol_manager"],
    rbe_pool = "linux_x64_small",
    deps = [
        ":fuzz_lib",
        ":fuzz_proto_cc_proto",
        "//source/extensions/filters/http/ai_protocol_manager:ai_filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:filter_lib",
        "//source/extensions/filters/http/ai_protocol_manager:transcoding_engine_lib",
        "//source/extensions/http/ai_filters/request_info:filter_lib",
        "//source/extensions/http/ai_filters/transcoder:filter_lib",
        "//test/fuzz:utility_lib",
        "@envoy_api//envoy/extensions/http/ai_filters/request_info/v3:pkg_cc_proto",
        "@envoy_api//envoy/extensions/http/ai_filters/transcoder/v3:pkg_cc_proto",
    ],
)

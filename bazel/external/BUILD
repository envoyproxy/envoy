load("@rules_cc//cc:cc_library.bzl", "cc_library")

licenses(["notice"])  # Apache 2

# Use a wrapper cc_library with an empty source source file to force
# compilation of other cc_library targets that only list *.a sources.
cc_library(
    name = "all_external",
    srcs = [":empty.cc"],
    tags = ["skip_on_windows"],
    deps = [
        "@dd-trace-cpp//:dd_trace_cpp",
        "@googletest//:gtest",
    ],
)

genrule(
    name = "empty_cc",
    outs = ["empty.cc"],
    cmd = "touch \"$(@D)/empty.cc\"",
    visibility = ["//visibility:public"],
)

cc_library(
    name = "gperftools",
    tags = ["skip_on_windows"],
    visibility = ["//visibility:public"],
    deps = select({
        "//bazel:debug_tcmalloc": [
            "@gperftools//:stacktrace",
            "@gperftools//:tcmalloc_debug",
        ],
        "//conditions:default": [
            "@gperftools//:cpu_profiler",
            "@gperftools//:stacktrace",
            "@gperftools//:tcmalloc",
        ],
    }),
)

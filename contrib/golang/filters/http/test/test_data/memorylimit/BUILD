load("@rules_go//go:def.bzl", "go_library")

licenses(["notice"])  # Apache 2

go_library(
    name = "memorylimit",
    srcs = [
        "filter.go",
    ],
    cgo = True,
    importpath = "example.com/test-data/memorylimit",
    visibility = ["//visibility:public"],
    deps = [
        "//contrib/golang/common/go/api",
        "//contrib/golang/filters/http/source/go/pkg/http",
    ],
)

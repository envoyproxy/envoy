#include <linux/bpf.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "source/common/common/utility.h"

#include "absl/cleanup/cleanup.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

int bpf(bpf_cmd command, bpf_attr& attr) {
  return static_cast<int>(::syscall(__NR_bpf, command, &attr, sizeof(attr)));
}

// Whether tests that need eBPF can run here. If this fails, they do too, and not because of what
// they test. It is skipped without the privileges, unless `ENVOY_BPF_REQUIRED` is set.
TEST(BpfEnvironmentTest, LoadAndPin) {
  const bool required = std::getenv("ENVOY_BPF_REQUIRED") != nullptr;

  // A program that only returns `SK_PASS`.
  bpf_insn program[2] = {};
  program[0].code = BPF_ALU64 | BPF_MOV | BPF_K;
  program[0].imm = SK_PASS;
  program[1].code = BPF_JMP | BPF_EXIT;

  bpf_attr load = {};
  load.prog_type = BPF_PROG_TYPE_SK_REUSEPORT;
  load.insns = reinterpret_cast<uintptr_t>(program);
  load.insn_cnt = 2;
  load.license = reinterpret_cast<uintptr_t>("Apache-2.0");
  const int fd = bpf(BPF_PROG_LOAD, load);
  if (fd < 0 && !required) {
    GTEST_SKIP() << "can't load a BPF program: " << errorDetails(errno);
  }
  ASSERT_GE(fd, 0) << errorDetails(errno);
  absl::Cleanup close_program = [fd] { ::close(fd); };

  const char* bpffs = std::getenv("ENVOY_TEST_BPFFS");
  const std::string path = std::string(bpffs != nullptr ? bpffs : "/sys/fs/bpf") + "/envoy_test_" +
                           std::to_string(::getpid());
  bpf_attr pin = {};
  pin.pathname = reinterpret_cast<uintptr_t>(path.c_str());
  pin.bpf_fd = fd;
  const int pinned = bpf(BPF_OBJ_PIN, pin);
  if (pinned < 0 && !required) {
    GTEST_SKIP() << "can't pin a BPF program to " << path << ": " << errorDetails(errno);
  }
  ASSERT_EQ(pinned, 0) << path << ": " << errorDetails(errno);
  EXPECT_EQ(::unlink(path.c_str()), 0);
}

} // namespace
} // namespace Envoy

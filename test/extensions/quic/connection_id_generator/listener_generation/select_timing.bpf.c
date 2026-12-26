// bpf_helpers.h depends on linux/bpf.h
// clang-format off
#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
// clang-format on

char _license[] SEC("license") = "Apache-2";

const volatile __u32 tgid;

struct timing {
  __u64 start;
  __u64 total_ns;
  __u64 count;
};

struct {
  __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
  __uint(key_size, sizeof(__u32));
  __uint(value_size, sizeof(struct timing));
  __uint(max_entries, 1);
} timings SEC(".maps");

SEC("fentry/reuseport_select_sock")
int select_entry(void* ctx) {
  if (bpf_get_current_pid_tgid() >> 32 != tgid) {
    return 0;
  }
  __u32 zero = 0;
  struct timing* timing = bpf_map_lookup_elem(&timings, &zero);
  if (timing != NULL) {
    timing->start = bpf_ktime_get_ns();
  }
  return 0;
}

SEC("fexit/reuseport_select_sock")
int select_exit(void* ctx) {
  const __u64 now = bpf_ktime_get_ns();
  __u32 zero = 0;
  struct timing* timing = bpf_map_lookup_elem(&timings, &zero);
  if (timing == NULL || timing->start == 0) {
    return 0;
  }
  timing->total_ns += now - timing->start;
  timing->count++;
  timing->start = 0;
  return 0;
}

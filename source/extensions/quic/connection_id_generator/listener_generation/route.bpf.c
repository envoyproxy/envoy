// bpf_helpers.h depends on linux/bpf.h
// clang-format off
#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
// clang-format on

#include "routing_config.h"

#define UDP_HEADER_LENGTH 8
#define QUIC_LONG_HEADER 0x80
#define QUIC_VERSION_1 0x00000001
#define QUIC_VERSION_2 0x6b3343cf

char _license[] SEC("license") = "Apache-2";

struct reuseport_map {
  __uint(type, BPF_MAP_TYPE_REUSEPORT_SOCKARRAY);
  __uint(key_size, sizeof(__u32));
  __uint(value_size, sizeof(__u64));
  __uint(max_entries, LISTENER_GENERATION_MAX_WORKERS);
};

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY_OF_MAPS);
  __uint(key_size, sizeof(__u32));
  __uint(max_entries, LISTENER_GENERATION_NUM_GENERATIONS);
  __array(values, struct reuseport_map);
} generations SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(key_size, sizeof(__u32));
  __uint(value_size, sizeof(struct routing_config));
  __uint(max_entries, 1);
} routing SEC(".maps");

struct {
  __uint(type, BPF_MAP_TYPE_ARRAY);
  __uint(key_size, sizeof(__u32));
  __uint(value_size, sizeof(struct cid_key));
  __uint(max_entries, 1);
} cid_key SEC(".maps");

static __always_inline long select_socket(struct sk_reuseport_md* ctx, __u32 generation,
                                          __u32 worker_index) {
  void* workers = bpf_map_lookup_elem(&generations, &generation);
  if (workers == NULL) {
    return -1;
  }
  return bpf_sk_select_reuseport(ctx, workers, &worker_index, 0);
}

// Selects the socket of the generation and worker of a connection id. Returns whether it exists.
static __always_inline int select_by_connection_id(struct sk_reuseport_md* ctx,
                                                   const struct routing_config* cfg,
                                                   const __u8* cid) {
  __u16 mask = 0;
  if (cfg->masked) {
    __u32 zero = 0;
    const struct cid_key* key = bpf_map_lookup_elem(&cid_key, &zero);
    if (key == NULL) {
      return 0;
    }
    mask = LISTENER_GENERATION_CID_MASK(listener_generation_cid_hash(key, cid));
  }
  return select_socket(ctx, cid[LISTENER_GENERATION_CID_GENERATION_OFFSET] ^ (mask >> 8),
                       cid[LISTENER_GENERATION_CID_WORKER_OFFSET] ^ (mask & 0xff)) == 0;
}

// Whether a long header packet is a Handshake packet, RFC 9000 17.2.4 and RFC 9369 3.2.
static __always_inline int is_handshake(const __u8* hdr) {
  const __u32 version = ((__u32)hdr[1] << 24) | ((__u32)hdr[2] << 16) | ((__u32)hdr[3] << 8) |
                        (__u32)hdr[4];
  const __u8 type = (hdr[0] >> 4) & 0x3;
  return (version == QUIC_VERSION_1 && type == 0x2) || (version == QUIC_VERSION_2 && type == 0x3);
}

// A long header up to the end of its connection id, which also covers a short header's.
#define HEADER_LENGTH (6 + LISTENER_GENERATION_CID_LENGTH)

// The header in place if it's before data_end, otherwise copied. NULL for shorter datagrams. See
// https://docs.ebpf.io/linux/program-type/BPF_PROG_TYPE_SK_REUSEPORT/#len.
static __always_inline const __u8* load_header(struct sk_reuseport_md* ctx,
                                               __u8 copy[HEADER_LENGTH]) {
  const __u8* hdr = (const __u8*)ctx->data + UDP_HEADER_LENGTH;
  if ((const void*)(hdr + HEADER_LENGTH) <= ctx->data_end) {
    return hdr;
  }
  if (bpf_skb_load_bytes(ctx, UDP_HEADER_LENGTH, copy, HEADER_LENGTH) < 0) {
    return NULL;
  }
  return copy;
}

// Routing rules, see docs/root/intro/arch_overview/http/http3_listener_generation.rst. SK_PASS
// without a selected socket leaves the packet to the kernel's hash, see reuseport_select_sock() in
// the kernel's net/core/sock_reuseport.c.
SEC("sk_reuseport")
int listener_generation_select_socket(struct sk_reuseport_md* ctx) {
  __u8 copy[HEADER_LENGTH];
  const __u8* hdr = load_header(ctx, copy);
  if (hdr == NULL) {
    return SK_PASS;
  }

  __u32 zero = 0;
  const struct routing_config* cfg = bpf_map_lookup_elem(&routing, &zero);
  if (cfg == NULL) {
    return SK_PASS;
  }

  // Bit 0x40 is fixed to 1 (RFC 9000), but RFC 9287 lets peers grease it, so it isn't checked.
  if (!(hdr[0] & QUIC_LONG_HEADER)) {
    select_by_connection_id(ctx, cfg, hdr + 1);
    return SK_PASS;
  }

  const __u32 dcid_len = hdr[5];
  if (dcid_len == LISTENER_GENERATION_CID_LENGTH && is_handshake(hdr) &&
      select_by_connection_id(ctx, cfg, hdr + 6)) {
    return SK_PASS;
  }

  if (dcid_len < LISTENER_GENERATION_MIN_CLIENT_CID_LENGTH || !cfg->published) {
    return SK_PASS;
  }

  // Maps the hash onto the workers with a multiply instead of a division, like reciprocal_scale().
  select_socket(ctx, cfg->generation,
                ((__u64)ctx->hash * ((__u32)cfg->last_worker_index + 1)) >> 32);

  return SK_PASS;
}

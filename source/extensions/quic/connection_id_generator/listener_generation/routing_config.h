#pragma once

// NOLINT(namespace-envoy)

#define LISTENER_GENERATION_MAX_WORKERS 256
#define LISTENER_GENERATION_NUM_GENERATIONS 256

// Connection id layout, see docs/root/intro/arch_overview/http/http3_listener_generation.rst.
#define LISTENER_GENERATION_CID_RANDOM_LENGTH 8
#define LISTENER_GENERATION_CID_GENERATION_OFFSET 8
#define LISTENER_GENERATION_CID_WORKER_OFFSET 9
#define LISTENER_GENERATION_CID_LENGTH 10
#define LISTENER_GENERATION_CID_MASK(h) ((h) & 0xffff)
// The shortest connection id a client chooses for its first Initial, RFC 9000 7.2.
#define LISTENER_GENERATION_MIN_CLIENT_CID_LENGTH 8

// Bumped on every change of route.bpf.c, the maps, the pins or the connection ids. A pinned program
// of the same version is adopted for as long as the pins exist, so a change without a bump never
// runs. One of another version is replaced unless a generation still has sockets.
#define LISTENER_GENERATION_VERSION 1

struct routing_config { // NOLINT(readability-identifier-naming)
  unsigned char generation;
  unsigned char version;
  // Whether a generation is published. Until then the kernel routes new connections.
  unsigned char published;
  // The concurrency of the published generation minus one.
  unsigned char last_worker_index;
  // The hot restart epoch of the instance that published the generation.
  unsigned int restart_epoch;
  // Whether connection ids mask the generation and worker index, fixed at load.
  unsigned char masked;
  unsigned char reserved[3];
};

struct cid_key { // NOLINT(readability-identifier-naming)
  unsigned long long k[2];
};

static inline __attribute__((always_inline)) void
listener_generation_sipround(unsigned long long v[4]) { // NOLINT(readability-identifier-naming)
#define LISTENER_GENERATION_ROTL(x, b) (((x) << (b)) | ((x) >> (64 - (b))))
  v[0] += v[1];
  v[1] = LISTENER_GENERATION_ROTL(v[1], 13) ^ v[0];
  v[0] = LISTENER_GENERATION_ROTL(v[0], 32);
  v[2] += v[3];
  v[3] = LISTENER_GENERATION_ROTL(v[3], 16) ^ v[2];
  v[0] += v[3];
  v[3] = LISTENER_GENERATION_ROTL(v[3], 21) ^ v[0];
  v[2] += v[1];
  v[1] = LISTENER_GENERATION_ROTL(v[1], 17) ^ v[2];
  v[2] = LISTENER_GENERATION_ROTL(v[2], 32);
#undef LISTENER_GENERATION_ROTL
}

// SipHash-1-3 of a connection id's random bytes.
static inline __attribute__((always_inline)) unsigned long long
listener_generation_cid_hash(const struct cid_key* key, // NOLINT(readability-identifier-naming)
                             const unsigned char* data) {
  unsigned long long m = 0;
  for (int i = LISTENER_GENERATION_CID_RANDOM_LENGTH - 1; i >= 0; i--) {
    m = (m << 8) | data[i];
  }
  const unsigned long long length = LISTENER_GENERATION_CID_RANDOM_LENGTH;
  const unsigned long long b = length << 56;
  unsigned long long v[4] = {key->k[0] ^ 0x736f6d6570736575ULL, key->k[1] ^ 0x646f72616e646f6dULL,
                             key->k[0] ^ 0x6c7967656e657261ULL, key->k[1] ^ 0x7465646279746573ULL};
  v[3] ^= m;
  listener_generation_sipround(v);
  v[0] ^= m;
  v[3] ^= b;
  listener_generation_sipround(v);
  v[0] ^= b;
  v[2] ^= 0xff;
  listener_generation_sipround(v);
  listener_generation_sipround(v);
  listener_generation_sipround(v);
  return v[0] ^ v[1] ^ v[2] ^ v[3];
}

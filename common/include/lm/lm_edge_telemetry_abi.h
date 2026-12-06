#ifndef LM_EDGE_TELEMETRY_ABI_H
#define LM_EDGE_TELEMETRY_ABI_H

#include <stddef.h>
#include <stdint.h>

#define LM_TELEMETRY_MAGIC UINT32_C(0x4C4D544C)
#define LM_TELEMETRY_ABI_VERSION 1u
#define LM_TELEMETRY_SIZE_BYTES 320u
#define LM_TELEMETRY_FILE_BYTES 4096u
#define LM_TELEMETRY_MAX_NICS 4u

#define LM_TELEMETRY_VALID_RUNQLAT (UINT32_C(1) << 0)
#define LM_TELEMETRY_VALID_CPU_MEM (UINT32_C(1) << 1)
/* index must be in [0, LM_TELEMETRY_MAX_NICS). */
#define LM_TELEMETRY_VALID_NIC(index) (UINT32_C(1) << (2u + (index)))

#define LM_TELEMETRY_NIC_VALID_RTT (UINT32_C(1) << 0) /* RTT and jitter */
#define LM_TELEMETRY_NIC_VALID_TIMEOUT (UINT32_C(1) << 1)
#define LM_TELEMETRY_NIC_VALID_RETRANS (UINT32_C(1) << 2)
#define LM_TELEMETRY_NIC_VALID_THROUGHPUT (UINT32_C(1) << 3) /* RX and TX */

#if defined(__cplusplus)
#define LM_TELEMETRY_ALIGNAS(n) alignas(n)
#define LM_TELEMETRY_ALIGNOF(type) alignof(type)
#define LM_TELEMETRY_ASSERT static_assert
#else
#define LM_TELEMETRY_ALIGNAS(n) _Alignas(n)
#define LM_TELEMETRY_ALIGNOF(type) _Alignof(type)
#define LM_TELEMETRY_ASSERT _Static_assert
#endif

/* Same-host native byte order. All timestamps are original CLOCK_MONOTONIC
 * samples in ns. Ratios are parts per million, delays are integer us.
 * Writers clear unknown validity bits and reserved bytes. Unknown metrics
 * are not interpreted as zero measurements. */
typedef struct lm_edge_telemetry_nic {
  /* NUL-terminated, zero-filled char[16] copied to/from local words via memcpy.
   * Shared words are individually accessed as uint64_t atomics. */
  uint64_t ifname_words[2];
  uint64_t sample_mono_ns;
  uint32_t window_count; /* number of observations in the window, saturates */
  uint32_t valid_mask;
  uint32_t rtt_us;
  uint32_t jitter_us;
  uint32_t timeout_ppm;
  uint32_t retrans_ppm;
  uint64_t rx_bps;
  uint64_t tx_bps;
} lm_edge_telemetry_nic;

typedef struct lm_edge_telemetry_shm {
  LM_TELEMETRY_ALIGNAS(64) uint32_t magic;
  uint16_t abi_version;
  uint16_t size_bytes;
  uint32_t seq; /* wraps modulo 2^32; compare within the same writer instance */
  uint32_t valid_mask;
  uint64_t writer_instance_id;
  uint64_t runq_sample_mono_ns;
  uint32_t runq_window_count; /* number of accepted samples, saturates */
  uint32_t runq_p50_us;
  uint32_t runq_p99_us;
  uint32_t runq_drop_ppm;
  uint64_t cpu_sample_mono_ns;
  uint32_t cpu_busy_ppm;
  uint32_t mem_avail_ppm;
  lm_edge_telemetry_nic nics[LM_TELEMETRY_MAX_NICS];
} lm_edge_telemetry_shm;

#define LM_TELEMETRY_OFFSET(type, field, offset) \
  LM_TELEMETRY_ASSERT(offsetof(type, field) == (offset), "unexpected " #type "." #field " offset")
LM_TELEMETRY_ASSERT(sizeof(lm_edge_telemetry_shm) == LM_TELEMETRY_SIZE_BYTES, "unexpected page size");
LM_TELEMETRY_ASSERT(LM_TELEMETRY_ALIGNOF(lm_edge_telemetry_shm) == 64, "unexpected page alignment");
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, magic, 0);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, abi_version, 4);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, size_bytes, 6);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, seq, 8);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, valid_mask, 12);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, writer_instance_id, 16);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, runq_sample_mono_ns, 24);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, runq_window_count, 32);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, runq_p50_us, 36);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, runq_p99_us, 40);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, runq_drop_ppm, 44);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, cpu_sample_mono_ns, 48);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, cpu_busy_ppm, 56);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, mem_avail_ppm, 60);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_shm, nics, 64);

LM_TELEMETRY_ASSERT(sizeof(lm_edge_telemetry_nic) == 64, "unexpected NIC stride");
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, ifname_words, 0);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, sample_mono_ns, 16);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, window_count, 24);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, valid_mask, 28);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, rtt_us, 32);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, jitter_us, 36);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, timeout_ppm, 40);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, retrans_ppm, 44);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, rx_bps, 48);
LM_TELEMETRY_OFFSET(lm_edge_telemetry_nic, tx_bps, 56);

#undef LM_TELEMETRY_OFFSET
#undef LM_TELEMETRY_ASSERT
#undef LM_TELEMETRY_ALIGNOF
#undef LM_TELEMETRY_ALIGNAS

#endif

/* SPDX-License-Identifier: GPL-2.0 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include "runqlat.h"

struct callback_stack { __u64 started[8]; __u32 depth; };
struct {
  __uint(type, BPF_MAP_TYPE_LRU_HASH);
  __uint(max_entries, 4096);
  __type(key, __u64);
  __type(value, struct callback_stack);
} pending SEC(".maps");
struct {
  __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
  __uint(max_entries, RUNQ_BUCKETS);
  __type(key, __u32);
  __type(value, __u64);
} durations SEC(".maps");

SEC("uprobe")
int cb_enter(void *ctx) {
  __u64 key = bpf_get_current_pid_tgid();
  struct callback_stack *p = bpf_map_lookup_elem(&pending, &key);
  if (!p) {
    struct callback_stack initial = {};
    initial.started[0] = bpf_ktime_get_ns();
    initial.depth = 1;
    bpf_map_update_elem(&pending, &key, &initial, BPF_ANY);
  } else {
    __u32 n = p->depth++;
    if (n < 8) p->started[n & 7] = bpf_ktime_get_ns();
  }
  return 0;
}

SEC("uretprobe")
int cb_leave(void *ctx) {
  __u64 key = bpf_get_current_pid_tgid();
  struct callback_stack *p = bpf_map_lookup_elem(&pending, &key);
  if (!p || !p->depth) return 0;
  __u32 depth = p->depth;
  __u32 n = depth - 1;
  p->depth = n;
  if (depth <= 8) {
    __u32 index = n & 7;
    asm volatile("" : "+r"(index));
    __u32 bucket = runq_bucket_of((bpf_ktime_get_ns() - p->started[index & 7]) / 1000);
    __u64 *count = bpf_map_lookup_elem(&durations, &bucket);
    if (count) (*count)++;
  }
  if (!n) bpf_map_delete_elem(&pending, &key);
  return 0;
}

SEC("tp_btf/sched_process_exit")
int cb_exit(void *ctx) {
  __u64 key = bpf_get_current_pid_tgid();
  bpf_map_delete_elem(&pending, &key);
  return 0;
}
char LICENSE[] SEC("license") = "GPL";

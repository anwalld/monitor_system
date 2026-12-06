#include "lm/edge_telemetry_shm.h"

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <new>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lm {
namespace {

// Interprocess atomics must not silently fall back to process-local locks.
static_assert(__atomic_always_lock_free(sizeof(uint16_t), nullptr));
static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));
static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr));

constexpr size_t kMapBytes = sizeof(lm_edge_telemetry_shm);
constexpr int kMaxReadAttempts = 100;

// Use one field list for both directions. No ordinary access to mapped payload.
template <typename Left, typename Right, typename Copy>
void copy_payload(Left& dst, Right& src, Copy copy) {
  copy(dst.valid_mask, src.valid_mask);
  copy(dst.runq_sample_mono_ns, src.runq_sample_mono_ns);
  copy(dst.runq_window_count, src.runq_window_count);
  copy(dst.runq_p50_us, src.runq_p50_us);
  copy(dst.runq_p99_us, src.runq_p99_us);
  copy(dst.runq_drop_ppm, src.runq_drop_ppm);
  copy(dst.cpu_sample_mono_ns, src.cpu_sample_mono_ns);
  copy(dst.cpu_busy_ppm, src.cpu_busy_ppm);
  copy(dst.mem_avail_ppm, src.mem_avail_ppm);
  for (size_t i = 0; i < LM_TELEMETRY_MAX_NICS; ++i) {
    auto& d = dst.nics[i];
    auto& s = src.nics[i];
    copy(d.ifname_words[0], s.ifname_words[0]);
    copy(d.ifname_words[1], s.ifname_words[1]);
    copy(d.sample_mono_ns, s.sample_mono_ns);
    copy(d.window_count, s.window_count);
    copy(d.valid_mask, s.valid_mask);
    copy(d.rtt_us, s.rtt_us);
    copy(d.jitter_us, s.jitter_us);
    copy(d.timeout_ppm, s.timeout_ppm);
    copy(d.retrans_ppm, s.retrans_ppm);
    copy(d.rx_bps, s.rx_bps);
    copy(d.tx_bps, s.tx_bps);
  }
}

bool valid_header(const lm_edge_telemetry_shm& page) {
  return __atomic_load_n(&page.magic, __ATOMIC_RELAXED) == LM_TELEMETRY_MAGIC &&
         __atomic_load_n(&page.abi_version, __ATOMIC_RELAXED) == LM_TELEMETRY_ABI_VERSION &&
         __atomic_load_n(&page.size_bytes, __ATOMIC_RELAXED) == kMapBytes &&
         __atomic_load_n(&page.writer_instance_id, __ATOMIC_RELAXED) != 0;
}

}  // namespace

EdgeTelemetryWriter::~EdgeTelemetryWriter() {
  if (page_) munmap(page_, kMapBytes);
}

bool EdgeTelemetryWriter::open(const std::string& path) {
  if (path.empty()) {
    if (page_) munmap(page_, kMapBytes);
    page_ = nullptr;
    return true;
  }
  uint64_t instance_id = 0;
  if (getentropy(&instance_id, sizeof(instance_id)) != 0) return false;
  if (instance_id == 0) instance_id = 1;

  // Open with CLOEXEC atomically, even while other Worker threads may spawn.
  const std::string tmp = path + ".tmp." + std::to_string(instance_id);
  int fd = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd == -1) return false;

  void* mapping = MAP_FAILED;
  if (ftruncate(fd, LM_TELEMETRY_FILE_BYTES) == 0) {
    mapping = mmap(nullptr, kMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  }
  if (mapping != MAP_FAILED) {
    auto* page = new (mapping) lm_edge_telemetry_shm{};
    page->magic = LM_TELEMETRY_MAGIC;
    page->abi_version = LM_TELEMETRY_ABI_VERSION;
    page->size_bytes = LM_TELEMETRY_SIZE_BYTES;
    page->writer_instance_id = instance_id;
    __atomic_store_n(&page->seq, 0u, __ATOMIC_RELEASE);
    if (fchmod(fd, 0644) == 0 && rename(tmp.c_str(), path.c_str()) == 0) {
      close(fd);
      if (page_) munmap(page_, kMapBytes);
      page_ = page;
      return true;
    }
  }

  const int error = errno;
  if (mapping != MAP_FAILED) munmap(mapping, kMapBytes);
  close(fd);
  unlink(tmp.c_str());
  errno = error;
  return false;
}

bool EdgeTelemetryWriter::publish(const lm_edge_telemetry_shm& snapshot) {
  if (!page_) return false;
  publish_edge_telemetry(*page_, snapshot);
  return true;
}

void publish_edge_telemetry(lm_edge_telemetry_shm& page, const lm_edge_telemetry_shm& snapshot) {
  const auto seq = __atomic_load_n(&page.seq, __ATOMIC_RELAXED);
  __atomic_store_n(&page.seq, seq + 1u, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  copy_payload(page, snapshot, [](auto& dst, const auto& src) {
    __atomic_store_n(&dst, src, __ATOMIC_RELAXED);
  });
  __atomic_store_n(&page.seq, seq + 2u, __ATOMIC_RELEASE);
}

EdgeTelemetryReader::~EdgeTelemetryReader() { reset(); }

void EdgeTelemetryReader::reset() {
  if (page_) munmap(const_cast<lm_edge_telemetry_shm*>(page_), kMapBytes);
  page_ = nullptr;
}

bool EdgeTelemetryReader::refresh(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd == -1) {
    reset();
    return false;
  }
  struct stat st {};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < static_cast<off_t>(kMapBytes)) {
    close(fd);
    reset();
    return false;
  }
  if (page_ && device_ == st.st_dev && inode_ == st.st_ino) {
    close(fd);
    return true;
  }
  // Keep the old inode mapped while opening/validating the replacement.
  void* mapping = mmap(nullptr, kMapBytes, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  reset();
  if (mapping == MAP_FAILED) return false;
  const auto* candidate = static_cast<const lm_edge_telemetry_shm*>(mapping);
  if (!valid_header(*candidate)) {
    munmap(mapping, kMapBytes);
    return false;
  }
  page_ = candidate;
  device_ = st.st_dev;
  inode_ = st.st_ino;
  return true;
}

bool EdgeTelemetryReader::read(lm_edge_telemetry_shm& out) const {
  return page_ && read_edge_telemetry(*page_, out);
}

bool read_edge_telemetry(const lm_edge_telemetry_shm& page, lm_edge_telemetry_shm& out) {
  lm_edge_telemetry_shm snapshot{};
  // Immutable once the file is published by rename.
  snapshot.magic = __atomic_load_n(&page.magic, __ATOMIC_RELAXED);
  snapshot.abi_version = __atomic_load_n(&page.abi_version, __ATOMIC_RELAXED);
  snapshot.size_bytes = __atomic_load_n(&page.size_bytes, __ATOMIC_RELAXED);
  snapshot.writer_instance_id = __atomic_load_n(&page.writer_instance_id, __ATOMIC_RELAXED);
  for (int attempt = 0; attempt < kMaxReadAttempts; ++attempt) {
    const auto before = __atomic_load_n(&page.seq, __ATOMIC_ACQUIRE);
    if (before & 1u) continue;
    copy_payload(snapshot, page, [](auto& dst, const auto& src) {
      dst = __atomic_load_n(&src, __ATOMIC_RELAXED);
    });
    // Seeing any field from a new generation synchronizes the two fences,
    // forcing the final seq load to see its odd marker or a later value.
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (before != __atomic_load_n(&page.seq, __ATOMIC_RELAXED)) continue;
    snapshot.seq = before;
    out = snapshot;
    return true;
  }
  return false;
}

}  // namespace lm

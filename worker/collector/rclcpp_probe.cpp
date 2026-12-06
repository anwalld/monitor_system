#include "rclcpp_probe.h"

#include <stdexcept>

#ifdef LM_HAVE_BPF
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <fcntl.h>
#include <gelf.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <vector>

#include "rclcpp_cb.skel.h"
#include "runqlat.h"
#endif

namespace lm::worker {
#ifdef LM_HAVE_BPF
namespace {
std::string build_id_of(int fd) {
  if (elf_version(EV_CURRENT) == EV_NONE) return {};
  std::unique_ptr<Elf, decltype(&elf_end)> elf(elf_begin(fd, ELF_C_READ, nullptr), elf_end);
  if (!elf) return {};
  size_t shstr = 0;
  if (elf_getshdrstrndx(elf.get(), &shstr) != 0) return {};
  for (Elf_Scn* scn = nullptr; (scn = elf_nextscn(elf.get(), scn));) {
    GElf_Shdr hdr;
    if (!gelf_getshdr(scn, &hdr) || hdr.sh_type != SHT_NOTE) continue;
    const char* name = elf_strptr(elf.get(), shstr, hdr.sh_name);
    if (!name || std::strcmp(name, ".note.gnu.build-id") != 0) continue;
    auto* d = elf_getdata(scn, nullptr);
    if (!d) return {};
    GElf_Nhdr note;
    size_t n, desc;
    for (size_t at = 0, next; (next = gelf_getnote(d, at, &note, &n, &desc)) > at; at = next) {
      if (note.n_type != NT_GNU_BUILD_ID || note.n_namesz != 4 || !note.n_descsz ||
          n > d->d_size || d->d_size - n < 4 || desc > d->d_size ||
          note.n_descsz > d->d_size - desc) continue;
      const auto* bytes = static_cast<const unsigned char*>(d->d_buf);
      if (std::memcmp(bytes + n, "GNU", 4) != 0) continue;
      std::string result;
      constexpr char hex[] = "0123456789abcdef";
      for (size_t i = 0; i < note.n_descsz; ++i) {
        result += hex[bytes[desc + i] >> 4];
        result += hex[bytes[desc + i] & 15];
      }
      return result;
    }
  }
  return {};
}
}  // namespace

struct RclcppProbe::Impl {
  int target = -1;
  rclcpp_cb_bpf* skel = nullptr;
  std::vector<uint64_t> cpus;
  std::array<uint64_t, RUNQ_BUCKETS> prior{};
  bool baseline = false;
  ~Impl() {
    if (skel) rclcpp_cb_bpf__destroy(skel);
    if (target >= 0) ::close(target);
  }
};

RclcppProbe::RclcppProbe(const std::string& path, const std::string& symbol, const std::string& expected)
    : impl_(std::make_unique<Impl>()) {
  if (path.empty() || path.front() != '/' || symbol.empty() || path.find('\0') != std::string::npos ||
      symbol.find('\0') != std::string::npos) throw std::runtime_error("invalid rclcpp uprobe target");
  impl_->target = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (impl_->target < 0) throw std::runtime_error("cannot open rclcpp uprobe target");
  if (!expected.empty()) {
    auto normalized = expected;
    for (auto& c : normalized) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (build_id_of(impl_->target) != normalized) throw std::runtime_error("ELF build-id mismatch");
  }
  const auto pinned = "/proc/self/fd/" + std::to_string(impl_->target);
  const int ncpu = libbpf_num_possible_cpus();
  if (ncpu <= 0) throw std::runtime_error("cannot enumerate BPF CPUs");
  impl_->cpus.resize(ncpu);
  impl_->skel = rclcpp_cb_bpf__open_and_load();
  if (!impl_->skel) throw std::runtime_error("cannot load callback probe");
  auto& s = *impl_->skel;
  s.links.cb_exit = bpf_program__attach(s.progs.cb_exit);
  if (!s.links.cb_exit) throw std::runtime_error("cannot attach callback thread cleanup");
  LIBBPF_OPTS(bpf_uprobe_opts, opts, .func_name = symbol.c_str());
  opts.retprobe = true;
  s.links.cb_leave = bpf_program__attach_uprobe_opts(s.progs.cb_leave, -1, pinned.c_str(), 0, &opts);
  if (!s.links.cb_leave) throw std::runtime_error("cannot attach callback return probe");
  opts.retprobe = false;
  s.links.cb_enter = bpf_program__attach_uprobe_opts(s.progs.cb_enter, -1, pinned.c_str(), 0, &opts);
  if (!s.links.cb_enter) throw std::runtime_error("cannot attach callback entry probe");
}

std::optional<float> RclcppProbe::read() {
  auto& p = *impl_;
  const int fd = bpf_map__fd(p.skel->maps.durations);
  std::array<uint64_t, RUNQ_BUCKETS> current{}, counts{};
  uint64_t total = 0;
  for (uint32_t b = 0; b < RUNQ_BUCKETS; ++b) {
    if (bpf_map_lookup_elem(fd, &b, p.cpus.data()) != 0) return {};
    for (const auto n : p.cpus) current[b] += n;
    counts[b] = current[b] - p.prior[b];
    total += counts[b];
  }
  p.prior = current;
  if (!p.baseline) { p.baseline = true; return {}; }
  if (!total) return {};
  const auto rank = total - total / 100;
  uint64_t seen = 0;
  for (unsigned b = 0; b < RUNQ_BUCKETS; ++b) {
    seen += counts[b];
    if (seen >= rank) return static_cast<float>(runq_bucket_low(b) + runq_bucket_width(b));
  }
  return {};
}
#else
struct RclcppProbe::Impl {};
RclcppProbe::RclcppProbe(const std::string&, const std::string&, const std::string&) {
  throw std::runtime_error("BPF is unavailable");
}
std::optional<float> RclcppProbe::read() { return {}; }
#endif
RclcppProbe::~RclcppProbe() = default;
}  // namespace lm::worker

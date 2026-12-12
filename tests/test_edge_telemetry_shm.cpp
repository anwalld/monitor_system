#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "lm/edge_telemetry_shm.h"

namespace {

// Both sides use the same address so TSan sees accesses to the same bytes;
// two virtual mappings of one inode alone would hide races from TSan.
TEST(EdgeTelemetryShm, ConcurrentWriterNeverTears) {
  lm_edge_telemetry_shm page{};
  std::atomic<bool> stop{false};
  std::atomic<bool> started{false};
  std::thread writer([&] {
    lm_edge_telemetry_shm payload{};
    for (uint64_t generation = 1; !stop.load(std::memory_order_relaxed); ++generation) {
      payload.runq_sample_mono_ns = generation;
      payload.nics[3].sample_mono_ns = generation * 7;
      lm::publish_edge_telemetry(page, payload);
      if (generation == 1) started.store(true, std::memory_order_release);
      std::this_thread::yield();
    }
  });
  while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
  int successful = 0;
  int torn = 0;
  // A busy seqlock can exhaust its bounded retries. Under TSan, 100k
  // attempts may yield too few snapshots. Keep the same minimum load and
  // sample target, allowing bounded extra attempts while the writer runs.
  constexpr int kMinReads = 1001;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  uint64_t first_generation = 0;
  uint64_t last_generation = 0;
  for (int i = 0; i < 100000 || ((successful < kMinReads || first_generation == last_generation) &&
                               std::chrono::steady_clock::now() < deadline); ++i) {
    lm_edge_telemetry_shm out{};
    if (!lm::read_edge_telemetry(page, out)) continue;
    if (++successful == 1) first_generation = out.runq_sample_mono_ns;
    last_generation = out.runq_sample_mono_ns;
    if (out.runq_sample_mono_ns == 0 || out.nics[3].sample_mono_ns != out.runq_sample_mono_ns * 7 ||
        (out.seq & 1u)) {
      ++torn;
    }
  }
  stop.store(true, std::memory_order_relaxed);
  writer.join();
  EXPECT_GE(successful, kMinReads);
  EXPECT_GT(last_generation, first_generation);
  EXPECT_EQ(torn, 0);
}

TEST(EdgeTelemetryShm, OddSequenceFailsWithoutChangingOutput) {
  lm_edge_telemetry_shm page{};
  page.seq = 7;
  lm_edge_telemetry_shm out{};
  out.seq = 42;
  out.cpu_sample_mono_ns = 123;
  EXPECT_FALSE(lm::read_edge_telemetry(page, out));
  EXPECT_EQ(out.seq, 42u);
  EXPECT_EQ(out.cpu_sample_mono_ns, 123u);
}

class EdgeTelemetryFile : public testing::Test {
 protected:
  void SetUp() override {
    char dir[] = "edge-telemetry-test.XXXXXX";
    ASSERT_NE(mkdtemp(dir), nullptr);
    dir_ = dir;
    path_ = dir_ + "/telemetry";
  }

  void TearDown() override {
    if (!path_.empty()) unlink(path_.c_str());
    if (!dir_.empty()) EXPECT_EQ(rmdir(dir_.c_str()), 0);
  }

  std::string dir_;
  std::string path_;
};

TEST_F(EdgeTelemetryFile, RenameSwitchesInstancesOnPathRefresh) {
  lm::EdgeTelemetryWriter first;
  lm::EdgeTelemetryReader reader;
  ASSERT_TRUE(first.open(""));
  EXPECT_FALSE(reader.refresh(path_));
  ASSERT_TRUE(first.open(path_));
  struct stat st {};
  ASSERT_EQ(stat(path_.c_str(), &st), 0);
  EXPECT_EQ(st.st_size, LM_TELEMETRY_FILE_BYTES);
  EXPECT_EQ(st.st_mode & 0777, 0644);

  lm_edge_telemetry_shm payload{};
  payload.cpu_sample_mono_ns = 123;
  payload.valid_mask = LM_TELEMETRY_VALID_CPU_MEM | LM_TELEMETRY_VALID_NIC(0);
  payload.nics[0].sample_mono_ns = 122;
  payload.nics[0].valid_mask = LM_TELEMETRY_NIC_VALID_TIMEOUT;
  const char ifname[16] = "long-nic-name";
  std::memcpy(payload.nics[0].ifname_words, ifname, sizeof(ifname));
  ASSERT_TRUE(first.publish(payload));
  ASSERT_TRUE(reader.refresh(path_));
  lm_edge_telemetry_shm out{};
  ASSERT_TRUE(reader.read(out));
  EXPECT_EQ(out.magic, LM_TELEMETRY_MAGIC);
  EXPECT_EQ(out.abi_version, LM_TELEMETRY_ABI_VERSION);
  EXPECT_EQ(out.size_bytes, LM_TELEMETRY_SIZE_BYTES);
  EXPECT_EQ(out.seq, 2u);
  EXPECT_EQ(out.cpu_sample_mono_ns, 123u);
  EXPECT_EQ(out.nics[0].sample_mono_ns, 122u);
  EXPECT_EQ(out.valid_mask, payload.valid_mask);
  EXPECT_EQ(out.nics[0].valid_mask, payload.nics[0].valid_mask);
  EXPECT_EQ(std::memcmp(out.nics[0].ifname_words, ifname, sizeof(ifname)), 0);
  const uint64_t old_id = out.writer_instance_id;
  ASSERT_NE(old_id, 0u);

  lm::EdgeTelemetryWriter second;
  ASSERT_TRUE(second.open(path_));
  payload.cpu_sample_mono_ns = 456;
  ASSERT_TRUE(second.publish(payload));
  ASSERT_TRUE(reader.read(out));
  EXPECT_EQ(out.writer_instance_id, old_id);
  EXPECT_EQ(out.cpu_sample_mono_ns, 123u);
  ASSERT_TRUE(reader.refresh(path_));
  ASSERT_TRUE(reader.read(out));
  EXPECT_NE(out.writer_instance_id, 0u);
  EXPECT_NE(out.writer_instance_id, old_id);
  EXPECT_EQ(out.cpu_sample_mono_ns, 456u);
  EXPECT_EQ(out.seq, 2u);
  ASSERT_TRUE(second.publish(payload));
  ASSERT_TRUE(reader.read(out));
  EXPECT_EQ(out.seq, 4u);
}

TEST_F(EdgeTelemetryFile, RejectsShortFileAndInvalidHeader) {
  lm::EdgeTelemetryReader reader;
  const int fd = open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  ASSERT_NE(fd, -1);
  const int sized = ftruncate(fd, LM_TELEMETRY_SIZE_BYTES - 1);
  close(fd);
  ASSERT_EQ(sized, 0);
  EXPECT_FALSE(reader.refresh(path_));

  lm::EdgeTelemetryWriter writer;
  ASSERT_TRUE(writer.open(path_));
  ASSERT_TRUE(reader.refresh(path_));
  ASSERT_EQ(unlink(path_.c_str()), 0);
  const int replacement = open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  ASSERT_NE(replacement, -1);
  const int padded = ftruncate(replacement, LM_TELEMETRY_FILE_BYTES);
  close(replacement);
  ASSERT_EQ(padded, 0);
  EXPECT_FALSE(reader.refresh(path_));
  lm_edge_telemetry_shm out{};
  EXPECT_FALSE(reader.read(out));
}

}  // namespace

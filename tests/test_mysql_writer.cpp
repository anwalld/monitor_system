// MysqlWriter 集成测试：需要真实 MySQL（表结构 deploy/mysql/init.sql）。
// 设置 LM_TEST_MYSQL_HOST（以及可选 LM_TEST_MYSQL_PORT / USER / PASSWORD / DB）后运行，否则跳过。
// 用随机前缀的 node_id / task_id，测试结束删除。

#include <gtest/gtest.h>

#include <cstdlib>
#include <random>

#include "storage/mysql_writer.h"

namespace lm::manager {

// Simulate a lost acknowledgement without interrupting unrelated DB sessions.
struct MysqlWriterTestPeer {
  static MysqlClient& db(MysqlWriter& writer) { return writer.db_; }
  static bool schema_checked(const MysqlWriter& writer) { return writer.schema_checked_; }
  static const auto& retry(const MysqlWriter& writer) { return writer.retry_buckets_; }
};

}  // namespace lm::manager

using namespace lm::manager;

namespace {

constexpr int64_t S = 1000;
constexpr int64_t kBase = 1'800'000'000'000;  // 2027-01-15 08:00:00 UTC

std::string env(const char* k, const char* def) {
  const char* v = std::getenv(k);
  return v != nullptr && v[0] != '\0' ? v : def;
}

class MysqlWriterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (std::getenv("LM_TEST_MYSQL_HOST") == nullptr) {
      GTEST_SKIP() << "未设置 LM_TEST_MYSQL_HOST，跳过 MySQL 集成测试";
    }
    if (!MysqlClient::compiled_in()) GTEST_SKIP() << "未编译 MySQL 支持";
    opt_.db.host = env("LM_TEST_MYSQL_HOST", "127.0.0.1");
    opt_.db.port = static_cast<unsigned>(std::stoi(env("LM_TEST_MYSQL_PORT", "3306")));
    opt_.db.user = env("LM_TEST_MYSQL_USER", "lm");
    opt_.db.password = env("LM_TEST_MYSQL_PASSWORD", "");
    opt_.db.database = env("LM_TEST_MYSQL_DB", "lm");
    p_ = "t" + std::to_string(std::random_device{}() % 100000) + "-";
    db_ = std::make_unique<MysqlClient>(opt_.db);
    ASSERT_TRUE(db_->ensure(0)) << db_->error();
  }
  void TearDown() override {
    if (!db_) return;
    for (const char* t : {"node", "node_metrics_5m", "node_event", "task"}) {
      const std::string col = std::string(t) == "task" ? "task_id" : "node_id";
      db_->exec(std::string("DELETE FROM ") + t + " WHERE " + col + " LIKE '" + p_ + "%'");
    }
  }
  std::vector<std::vector<std::string>> q(const std::string& sql) {
    auto r = db_->query(sql);
    EXPECT_TRUE(r) << db_->error() << " | " << sql;
    return r ? *r : std::vector<std::vector<std::string>>{};
  }
  MetricPoint pt(int64_t ts, double cpu) {
    MetricPoint p;
    p.node_id = p_ + "w1";
    p.ts_ms = ts;
    p.cpu = cpu;
    p.mem = 0.5;
    p.score = 0.8;
    p.rtt_ms = 2;
    p.timeout_rate = 0;
    p.retrans_rate = 0;
    return p;
  }
  TaskChange tc(const std::string& id, TaskKind k, int64_t ts, bool alloc = false) {
    TaskChange c;
    c.task_id = p_ + id;
    c.kind = k;
    c.ts_ms = ts;
    if (alloc) {
      c.node_id = p_ + "w1";
      c.input_bytes = 64;
    }
    return c;
  }

  MysqlWriter::Options opt_;
  std::string p_;
  std::unique_ptr<MysqlClient> db_;
};

TEST_F(MysqlWriterTest, FourTables) {
  MysqlQueue mq(1024);
  MysqlWriter w(mq, opt_);
  std::vector<MysqlItem> items;
  items.emplace_back(NodeRow{p_ + "w1", "10.0.0.1:50052", 4, kBase});
  for (int i = 0; i < 300; ++i) items.emplace_back(pt(kBase + i * S, i < 150 ? 0.2 : 0.4));
  items.emplace_back(pt(kBase + 300 * S, 0.9));  // 下一个桶
  NodeEvent e;
  e.node_id = p_ + "w1";
  e.kind = "evict";
  e.ts_ms = kBase + 1234;
  e.detail = R"({"from":"normal","reason":"lost"})";
  e.id = "1800000001234-0";
  items.emplace_back(e);
  items.emplace_back(tc("a", TaskKind::kAllocated, kBase, true));
  items.emplace_back(tc("a", TaskKind::kSent, kBase + 1));
  items.emplace_back(tc("v", TaskKind::kAllocated, kBase, true));
  items.emplace_back(tc("v", TaskKind::kVoid, kBase + 30 * S));
  items.emplace_back(tc("x", TaskKind::kAllocated, kBase, true));
  items.emplace_back(tc("x", TaskKind::kReceived, kBase + 2));
  w.consume(std::move(items));
  w.flush(kBase + 305 * S, 0, false);  // 第一个桶结束 + 5 秒宽限
  EXPECT_EQ(w.errors(), 0U);

  auto r = q("SELECT addr, ncpu, first_seen FROM node WHERE node_id='" + p_ + "w1'");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0][0], "10.0.0.1:50052");
  EXPECT_EQ(r[0][1], "4");
  EXPECT_EQ(r[0][2], "2027-01-15 08:00:00");

  r = q("SELECT bucket_start, ROUND(cpu_avg,3), ROUND(cpu_max,3), samples, runq_p99_max_us IS NULL "
        "FROM node_metrics_5m WHERE node_id='" + p_ + "w1' ORDER BY bucket_start");
  ASSERT_EQ(r.size(), 1U);  // 第二个桶未结束
  EXPECT_EQ(r[0][0], "2027-01-15 08:00:00");
  EXPECT_EQ(r[0][1], "0.3");
  EXPECT_EQ(r[0][2], "0.4");
  EXPECT_EQ(r[0][3], "300");
  EXPECT_EQ(r[0][4], "1");

  r = q("SELECT kind, ts, JSON_UNQUOTE(JSON_EXTRACT(detail,'$.event_id')), "
        "JSON_UNQUOTE(JSON_EXTRACT(detail,'$.reason')) FROM node_event WHERE node_id='" + p_ + "w1'");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0][0], "evict");
  EXPECT_EQ(r[0][1], "2027-01-15 08:00:01.234");
  EXPECT_EQ(r[0][2], "1800000001234-0");
  EXPECT_EQ(r[0][3], "lost");

  // 下一批：x 执行超时后迟到完成；a 收到并完成；v 作废后迟到的 done 不覆盖
  w.consume({tc("x", TaskKind::kTimeout, kBase + 300 * S)});
  w.flush(kBase + 306 * S, 0, false);
  w.consume({tc("x", TaskKind::kDone, kBase + 301 * S), tc("a", TaskKind::kReceived, kBase + 2),
             tc("a", TaskKind::kDone, kBase + 3), tc("v", TaskKind::kDone, kBase + 40 * S)});
  w.flush(kBase + 307 * S, 0, false);
  EXPECT_EQ(w.errors(), 0U);
  r = q("SELECT task_id, state, node_id, input_bytes, t_alloc, t_sent IS NULL, t_recv IS NULL, "
        "t_done FROM task WHERE task_id LIKE '" + p_ + "%' ORDER BY task_id");
  ASSERT_EQ(r.size(), 3U);
  EXPECT_EQ(r[0][1], "done");  // a
  EXPECT_EQ(r[0][2], p_ + "w1");
  EXPECT_EQ(r[0][3], "64");
  EXPECT_EQ(r[0][4], "2027-01-15 08:00:00.000");
  EXPECT_EQ(r[0][5], "0");
  EXPECT_EQ(r[0][6], "0");
  EXPECT_EQ(r[0][7], "2027-01-15 08:00:00.003");
  EXPECT_EQ(r[1][1], "void");  // v
  EXPECT_EQ(r[2][1], "done");  // x：timeout → done
  EXPECT_EQ(r[2][7], "2027-01-15 08:05:01.000");

  // 退出：未结束的桶也写出；同一桶后续重启再写入时按样本数加权合并，不覆盖先前样本
  w.flush(kBase + 308 * S, 0, true);
  r = q("SELECT samples FROM node_metrics_5m WHERE node_id='" + p_ + "w1' ORDER BY bucket_start");
  ASSERT_EQ(r.size(), 2U);
  EXPECT_EQ(r[1][0], "1");
  w.consume({pt(kBase + 301 * S, 0.5), pt(kBase + 302 * S, 0.5)});
  w.flush(kBase + 309 * S, 0, true);
  r = q("SELECT samples FROM node_metrics_5m WHERE node_id='" + p_ + "w1' ORDER BY bucket_start");
  ASSERT_EQ(r.size(), 2U);
  EXPECT_EQ(r[1][0], "3");
}

TEST_F(MysqlWriterTest, LostConnectionKeepsBatchForRetry) {
  MysqlQueue mq(64);
  MysqlWriter w(mq, opt_);
  w.consume({NodeRow{p_ + "w1", "10.0.0.1:50052", 4, kBase}});
  w.flush(kBase, 0, false);  // 建立连接
  ASSERT_EQ(w.errors(), 0U);
  // 掐掉写线程的连接（模拟 MySQL 重启 / 网络中断）
  auto id = MysqlWriterTestPeer::db(w).query("SELECT CONNECTION_ID()");
  ASSERT_TRUE(id && !id->empty());
  ASSERT_TRUE(db_->exec("KILL " + id->at(0).at(0))) << db_->error();
  w.consume({tc("k", TaskKind::kAllocated, kBase, true), tc("k", TaskKind::kSent, kBase + 1),
             pt(kBase + 1000, 0.5)});
  w.flush(kBase + 306 * S, 1, false);  // 连接已断：失败，这一批留在缓冲
  EXPECT_GE(w.errors(), 1U);
  EXPECT_TRUE(q("SELECT 1 FROM task WHERE task_id='" + p_ + "k'").empty());
  w.consume({tc("k", TaskKind::kReceived, kBase + 2)});
  w.flush(kBase + 307 * S, 10'000, false);  // 超过重连间隔：重连后写入
  auto r = q("SELECT state, t_sent IS NULL FROM task WHERE task_id='" + p_ + "k'");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0][0], "received");
  EXPECT_EQ(r[0][1], "0");
  EXPECT_EQ(q("SELECT samples FROM node_metrics_5m WHERE node_id='" + p_ + "w1'").size(), 1U);
}

TEST_F(MysqlWriterTest, LostSchemaQueryDoesNotMarkColumnsReady) {
  MysqlQueue mq(64);
  MysqlWriter w(mq, opt_);
  ASSERT_TRUE(MysqlWriterTestPeer::db(w).ensure(0));
  auto id = MysqlWriterTestPeer::db(w).query("SELECT CONNECTION_ID()");
  ASSERT_TRUE(id && !id->empty());
  ASSERT_TRUE(db_->exec("KILL " + id->at(0).at(0))) << db_->error();
  w.consume({pt(kBase + S, 0.2)});
  w.flush(kBase + 306 * S, 1, false);
  EXPECT_FALSE(MysqlWriterTestPeer::schema_checked(w));
  EXPECT_GT(w.errors(), 0U);
  w.flush(kBase + 307 * S, 10000, false);
  EXPECT_TRUE(MysqlWriterTestPeer::schema_checked(w));
  const auto rows = q("SELECT samples FROM node_metrics_5m WHERE node_id='" + p_ + "w1'");
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0][0], "1");
}

TEST_F(MysqlWriterTest, RetryDoesNotMixLateSamplesForSameBucket) {
  MysqlQueue mq(64);
  MysqlWriter w(mq, opt_);
  w.consume({pt(kBase + S, 0.2)});
  w.flush(kBase + S, 0, false);
  auto id = MysqlWriterTestPeer::db(w).query("SELECT CONNECTION_ID()");
  ASSERT_TRUE(id && !id->empty());
  ASSERT_TRUE(db_->exec("KILL " + id->at(0).at(0))) << db_->error();
  w.flush(kBase + 306 * S, 1, false);
  const auto& retry = MysqlWriterTestPeer::retry(w);
  ASSERT_EQ(retry.size(), 1U);
  // 模拟写入成功但响应丢失。此时同桶又到达一个迟到样本。
  ASSERT_TRUE(db_->exec(w.sql_metrics(retry))) << db_->error();
  w.consume({pt(kBase + 2 * S, 0.8)});
  // 第二次重试前连接又断开。尚未确认的批次必须原样保留。
  ASSERT_TRUE(MysqlWriterTestPeer::db(w).ensure(10000));
  id = MysqlWriterTestPeer::db(w).query("SELECT CONNECTION_ID()");
  ASSERT_TRUE(id && !id->empty());
  ASSERT_TRUE(db_->exec("KILL " + id->at(0).at(0))) << db_->error();
  w.flush(kBase + 307 * S, 10001, false);
  ASSERT_FALSE(retry.empty());
  const auto pending = retry.size();
  // 再次模拟已提交但未收到确认，然后正常重放。
  ASSERT_TRUE(db_->exec(w.sql_metrics(retry))) << db_->error();
  w.flush(kBase + 308 * S, 20000, false);
  EXPECT_EQ(pending, 1U);
  EXPECT_TRUE(retry.empty());
  const auto rows = q("SELECT samples, cpu_avg FROM node_metrics_5m WHERE node_id='" + p_ + "w1'");
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0][0], "2");
  EXPECT_NEAR(std::stod(rows[0][1]), 0.5, 1e-5);
}

TEST_F(MysqlWriterTest, ThreadWritesAndUnreachableDoesNotBlock) {
  MysqlQueue mq(1024);
  auto o = opt_;
  o.flush_interval = std::chrono::milliseconds(100);
  MysqlWriter w(mq, o);
  w.start();
  NodeEvent e;
  e.node_id = p_ + "w2";
  e.kind = "normal";
  e.ts_ms = kBase;
  e.detail = "{}";
  mq.push(e);
  for (int i = 0; i < 50 && w.rows_written() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_EQ(q("SELECT kind FROM node_event WHERE node_id='" + p_ + "w2'").size(), 1U);
  w.stop();

  // 连不上：缓冲留在内存，stop 不卡住
  auto bad = opt_;
  bad.db.port = 1;
  bad.flush_interval = std::chrono::milliseconds(50);
  MysqlQueue mq2(16);
  MysqlWriter w2(mq2, bad);
  w2.start();
  mq2.push(e);
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const auto t0 = std::chrono::steady_clock::now();
  w2.stop();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(3));
  EXPECT_EQ(w2.rows_written(), 0U);
}

TEST_F(MysqlWriterTest, MetricsBatchIdempotentAndNetWeightedMerge) {
  MysqlQueue mq(64);
  MysqlWriter w(mq, opt_);
  // 保留一个未结束的桶，触发旧表的列检查。
  w.consume({pt(kBase, 0.2)});
  w.flush(kBase, 0, false);

  // 批 1：100 样本，1 有效网络样本（RTT 10ms）
  MetricsRow b1;
  b1.node_id = p_ + "wm";
  b1.bucket_start_ms = kBase;
  b1.cpu_avg = 0.2;
  b1.cpu_max = 0.4;
  b1.mem_avail_min = 0.6;
  b1.net_rtt_avg_ms = 10.0;
  b1.net_timeout_rate = 0.0;
  b1.net_retrans_rate = 0.0;
  b1.score_avg = 0.8;
  b1.samples = 100;
  b1.net_samples = 1;
  b1.batch_id = p_ + "batch-1";

  ASSERT_TRUE(db_->exec(w.sql_metrics({b1}))) << db_->error();
  // 同一批次重复写入（模拟断线重试）必须完全幂等
  ASSERT_TRUE(db_->exec(w.sql_metrics({b1}))) << db_->error();
  auto r = q("SELECT samples, net_samples, ROUND(net_rtt_avg_ms, 3) FROM node_metrics_5m "
             "WHERE node_id='" + p_ + "wm' AND bucket_start='2027-01-15 08:00:00'");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0][0], "100");
  EXPECT_EQ(r[0][1], "1");
  EXPECT_EQ(r[0][2], "10");

  // 批 2：10 样本，10 有效网络样本（RTT 20ms）-> 按 net_samples 加权应为 (10*1+20*10)/11 ≈ 19.091
  MetricsRow b2 = b1;
  b2.cpu_avg = 0.8;
  b2.cpu_max = 0.9;
  b2.mem_avail_min = 0.5;
  b2.net_rtt_avg_ms = 20.0;
  b2.samples = 10;
  b2.net_samples = 10;
  b2.batch_id = p_ + "batch-2";
  ASSERT_TRUE(db_->exec(w.sql_metrics({b2}))) << db_->error();
  // 批 2 重试同样幂等
  ASSERT_TRUE(db_->exec(w.sql_metrics({b2}))) << db_->error();
  r = q("SELECT samples, net_samples, ROUND(net_rtt_avg_ms, 3), ROUND(cpu_max, 3), ROUND(mem_avail_min, 3) "
        "FROM node_metrics_5m WHERE node_id='" + p_ + "wm' AND bucket_start='2027-01-15 08:00:00'");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0][0], "110");
  EXPECT_EQ(r[0][1], "11");
  EXPECT_NEAR(std::stod(r[0][2]), 210.0 / 11.0, 0.01);
  EXPECT_EQ(r[0][3], "0.9");
  EXPECT_EQ(r[0][4], "0.5");

  // 全无有效网络样本的跨批合并仍为 NULL
  MetricsRow n1;
  n1.node_id = p_ + "wm";
  n1.bucket_start_ms = kBase + 300 * S;
  n1.cpu_avg = 0.3;
  n1.cpu_max = 0.3;
  n1.mem_avail_min = 0.7;
  n1.score_avg = 0.7;
  n1.samples = 5;
  n1.net_samples = 0;
  n1.batch_id = p_ + "nonet-1";
  MetricsRow n2 = n1;
  n2.batch_id = p_ + "nonet-2";
  ASSERT_TRUE(db_->exec(w.sql_metrics({n1}))) << db_->error();
  ASSERT_TRUE(db_->exec(w.sql_metrics({n2}))) << db_->error();
  r = q("SELECT samples, net_samples, net_rtt_avg_ms IS NULL FROM node_metrics_5m "
        "WHERE node_id='" + p_ + "wm' AND bucket_start='2027-01-15 08:05:00'");
  ASSERT_EQ(r.size(), 1U);
  EXPECT_EQ(r[0][0], "10");
  EXPECT_EQ(r[0][1], "0");
  EXPECT_EQ(r[0][2], "1");
}

}  // namespace

#include <gtest/gtest.h>

#include "inflight/inflight_ledger.h"

namespace {
using lm::AdmissionSnapshot;
using lm::manager::TicketOccupancy;

AdmissionSnapshot snapshot(uint64_t incarnation, uint64_t covered) {
  AdmissionSnapshot s;
  s.set_node_id("w1");
  s.set_worker_incarnation(incarnation);
  s.set_covered_event_seq(covered);
  s.set_max_concurrent(2);
  s.set_snapshot_fence(1 + covered);
  return s;
}

void member(AdmissionSnapshot& s, const char* job, AdmissionSnapshot::Member::State state) {
  auto* m = s.add_members();
  m->set_job_id(job);
  m->set_attempt_id(1);
  m->set_state(state);
}

TEST(InflightWatermark, GapRequiresFullSnapshotAndRetiredGenerationCannotReturn) {
  TicketOccupancy t;
  EXPECT_TRUE(t.full());
  auto first = snapshot(90, 2);
  ASSERT_TRUE(t.reconcile(first));
  EXPECT_TRUE(t.event(90, 3));
  EXPECT_TRUE(t.event(90, 3));
  EXPECT_FALSE(t.event(90, 5));
  EXPECT_TRUE(t.full());
  EXPECT_FALSE(t.reconcile(first));
  ASSERT_TRUE(t.reconcile(snapshot(90, 5)));
  EXPECT_FALSE(t.full());
  auto restart = snapshot(12, 0);
  member(restart, "frozen", AdmissionSnapshot::Member::FROZEN);
  ASSERT_TRUE(t.reconcile(restart));
  EXPECT_FALSE(t.event(90, 6));
  EXPECT_FALSE(t.reconcile(snapshot(90, 6)));
  EXPECT_EQ(t.used(), 1u);
}

TEST(InflightWatermark, UnknownResultStaysReservedAndKnownMembersCountOnlyOnce) {
  TicketOccupancy t;
  auto s = snapshot(90, 0);
  ASSERT_TRUE(t.reconcile(s));
  ASSERT_TRUE(t.reserve({"a", 1}));
  t.finish({"a", 1}, false, false);
  EXPECT_FALSE(t.reconcile(s));
  EXPECT_EQ(t.used(), 1u);
  s.set_snapshot_fence(2);
  member(s, "a", AdmissionSnapshot::Member::RUNNING);
  member(s, "b", AdmissionSnapshot::Member::FROZEN);
  ASSERT_TRUE(t.reconcile(s));
  EXPECT_EQ(t.used(), 2u);
  EXPECT_TRUE(t.full());
  EXPECT_FALSE(t.reserve({"c", 1}));
  s.clear_members();
  s.set_snapshot_fence(3);
  ASSERT_TRUE(t.reconcile(s));
  EXPECT_EQ(t.used(), 0u);
}

TEST(InflightWatermark, SnapshotCannotReleaseInFlightReservation) {
  TicketOccupancy t;
  auto s = snapshot(9, 0);
  ASSERT_TRUE(t.reconcile(s));
  ASSERT_TRUE(t.reserve({"a", 1}));
  s.set_snapshot_fence(2);
  ASSERT_TRUE(t.reconcile(s));
  EXPECT_EQ(t.used(), 1u);
  t.finish({"a", 1}, true, false);
  s.set_snapshot_fence(3);
  ASSERT_TRUE(t.reconcile(s));
  EXPECT_EQ(t.used(), 0u);
}

TEST(InflightWatermark, ExpiredIssuedLeaseStaysPendingUntilSettled) {
  TicketOccupancy t;
  auto s = snapshot(9, 0);
  ASSERT_TRUE(t.reconcile(s));
  ASSERT_TRUE(t.reserve({"job-1", 1}, "task-42"));
  t.finish({"job-1", 1}, true, false);
  // 租约尚未过期（仍在快照中）时不报告消失
  s.set_snapshot_fence(2);
  member(s, "job-1", AdmissionSnapshot::Member::RESERVED);
  std::vector<TicketOccupancy::TrackedTask> vanished;
  ASSERT_TRUE(t.reconcile(s, &vanished));
  EXPECT_TRUE(vanished.empty());
  // 租约从快照消失后报告待确认；未显式 settle 前保持待确认
  s.clear_members();
  s.set_snapshot_fence(3);
  ASSERT_TRUE(t.reconcile(s, &vanished));
  ASSERT_EQ(vanished.size(), 1U);
  EXPECT_EQ(vanished[0].task_id, "task-42");
  vanished.clear();
  s.set_snapshot_fence(4);
  ASSERT_TRUE(t.reconcile(s, &vanished));
  ASSERT_EQ(vanished.size(), 1U);
  // 等待查询结果期间，允许其它尝试复用容量，但不能重发同一个键。
  EXPECT_EQ(t.used(), 0U);
  EXPECT_TRUE(t.contains({"job-1", 1}));
  EXPECT_FALSE(t.reserve({"job-1", 1}, "replacement"));
  EXPECT_TRUE(t.reserve({"job-1", 2}, "next"));
  // 权威确认并 settle 后不再重复报告
  t.settle_task({{"job-1", 1}, "old-task"});
  EXPECT_TRUE(t.contains({"job-1", 1}));
  t.settle_task(vanished[0]);
  EXPECT_FALSE(t.contains({"job-1", 1}));
  vanished.clear();
  s.set_snapshot_fence(5);
  ASSERT_TRUE(t.reconcile(s, &vanished));
  EXPECT_TRUE(vanished.empty());
}
}  // namespace

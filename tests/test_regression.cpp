// Bandwidth Governor - regression tests: a lost worker's flows are retried under
// fresh authority, so the lost incarnation can no longer complete them.
// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
#include "bg_test.hpp"

#include "bg/governor.hpp"
#include "bg/persist.hpp"
#include "bg/policy.hpp"
#include "bg/wire.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace bg;

namespace {
struct RegFixture {
  Governor g;
  ResourceSpec res;
  PathId path;
  explicit RegFixture(PolicyConfig policy = {})
      : g(GovernorConfig{.policy = policy, .id_salt = 4321, .auto_clock = false}) {
    res.id = ResourceId(0, 1);
    res.class_ = ResourceClass::Pcie;
    res.source = "gpu0";
    res.destination = "host";
    res.nominal = Capacity::make(1.0e9);
    res.generation = fresh_generation<CapacityGeneration>(1);
    g.add_resource(res);
    Path p;
    p.id = PathId(0, 1);
    p.path_generation = fresh_generation<FlowGeneration>(1);
    p.hops.push_back({res.id, res.generation});
    path = g.add_path(p);
    g.advance_ms(0.0);
  }
  void add_worker(uint64_t boot) {
    WorkerRegistration wr;
    wr.worker = WorkerId(0, 1);
    wr.boot = WorkerBootId(0, boot);
    wr.inventory = {res};
    g.register_worker(wr);
  }
  void tick(double ms = 1.0) { g.advance_ms(ms); g.tick(); }
  FlowState state(const FlowSpec& s) { return g.flow(s.id)->state; }
  double granted(const FlowSpec& s) { return g.flow(s.id)->granted.value(); }
  bool complete(const FlowSpec& s, WorkerBootId boot = {}) {
    const auto f = g.flow(s.id);
    return g.report_completion(s.id, f->spec.attempt, f->spec.generation, boot, s.byte_count);
  }
  FlowSpec spec(uint64_t n, double min, double preferred) {
    FlowSpec s;
    s.id = FlowId(0, n);
    s.tenant = TenantId(0, 1);
    s.workload = WorkloadId(0, 1);
    s.attempt = AttemptId(0, n);
    s.generation = fresh_generation<FlowGeneration>(n);
    s.source = "a";
    s.destination = "b";
    s.path = path;
    s.byte_count = 1u << 20;
    s.requested_min = Capacity::make(min);
    s.requested_preferred = Capacity::make(preferred);
    s.requested_max = Capacity::make(preferred);
    return s;
  }
  // Submitted and dispatched by one tick.
  FlowSpec running_flow(uint64_t n) {
    FlowSpec s = spec(n, 0.0, 200.0e6);
    g.submit_flow(s);
    g.advance_ms(1.0);
    g.tick();
    return s;
  }
};
}  // namespace

BG_TEST("regression: a lost worker's stale completion is rejected and its flow is retried") {
  RegFixture f;
  f.add_worker(10);
  FlowSpec s = f.running_flow(50);
  auto fs = f.g.flow(s.id);
  REQUIRE(fs.has_value() && fs->state == FlowState::Running && fs->assigned_worker.has_value());
  f.g.deregister_worker(WorkerId(0, 1));
  // the lost incarnation still holds the old attempt: it must not complete the flow
  CHECK(!f.g.report_completion(s.id, s.attempt, s.generation, WorkerBootId(0, 10), s.byte_count));
  // the restarted worker runs the flow under a fresh attempt
  f.add_worker(11);
  f.g.advance_ms(1.0);
  f.g.tick();
  auto fs2 = f.g.flow(s.id);
  REQUIRE(fs2.has_value());
  CHECK(fs2->state == FlowState::Running);
  CHECK(fs2->spec.attempt != s.attempt);
  CHECK(fs2->assigned_worker.has_value() && *fs2->assigned_worker == WorkerId(0, 1));
  CHECK(fs2->assigned_boot == WorkerBootId(0, 11));
  CHECK(f.g.report_completion(s.id, fs2->spec.attempt, fs2->spec.generation, WorkerBootId(0, 11),
                              s.byte_count));
  CHECK(f.g.accounting_at_zero());
}

BG_TEST("regression: admissions share one capacity before and inside a tick") {
  RegFixture f;
  const FlowSpec a = f.spec(1, 0.0, 1.0e9), b = f.spec(2, 400.0e6, 1.0e9), c = f.spec(3, 400.0e6, 1.0e9);
  const FlowSpec d = f.spec(4, 400.0e6, 1.0e9), e = f.spec(5, 400.0e6, 1.0e9);
  CHECK(f.g.submit_flow(a).admitted);
  f.tick();
  CHECK(f.granted(a) == 1.0e9);
  CHECK(f.g.submit_flow(b).admitted);  // a rate above a guarantee does not keep a guarantee out
  CHECK(f.g.submit_flow(c).admitted);
  CHECK(!f.g.submit_flow(d).admitted);  // no tick in between: 1200 of 1000 MB/s would be promised
  CHECK(!f.g.submit_flow(e).admitted);
  Decision why;
  CHECK(f.g.explain_admission(f.spec(6, 400.0e6, 1.0e9), why) && why.kind == DecisionKind::Defer);
  f.tick();
  CHECK(f.granted(b) >= 400.0e6 && f.granted(c) >= 400.0e6);
  CHECK(f.granted(a) + f.granted(b) + f.granted(c) <= 1.0e9 * (1 + 1e-9));
  REQUIRE(f.complete(b));
  f.tick();  // room for one guarantee, and two are waiting: the older one gets it
  CHECK(f.state(d) == FlowState::Running && f.state(e) == FlowState::Queued);
  CHECK(f.granted(a) + f.granted(c) + f.granted(d) <= 1.0e9 * (1 + 1e-9));
}

BG_TEST("regression: only a measurement grows stale, and a measured zero is zero") {
  RegFixture f;
  const FlowSpec s = f.running_flow(1);
  f.tick(60000.0);
  CHECK(f.g.resource(f.res.id)->governed.value() == 1.0e9);  // never measured: the nominal rate
  CHECK(f.state(s) == FlowState::Running);
  f.g.update_capacity(f.res.id, 100.0e6, 1.0, "probe");
  CHECK(f.g.resource(f.res.id)->governed.value() == 100.0e6);
  f.tick(1000.0);
  CHECK(std::abs(f.g.resource(f.res.id)->governed.value() - 50.0e6) < 1.0);
  f.g.update_capacity(f.res.id, 0.0, 1.0, "probe");
  CHECK(f.g.resource(f.res.id)->governed.value() == 0.0);
  REQUIRE_THROWS_AS(f.g.update_capacity(f.res.id, 1.0, 1.0, "probe", std::nan("")), value_error);
  ResourceSpec off = f.res;
  off.id = ResourceId(0, 9);
  off.enabled = false;
  f.g.add_resource(off);
  CHECK(f.g.resource(off.id)->governed.value() == 0.0);
}

BG_TEST("regression: throttled flows and flows of an earlier capacity generation complete") {
  RegFixture f;
  FlowSpec s = f.spec(1, 500.0e6, 800.0e6);
  s.burst_bytes = 1000;
  f.g.submit_flow(s);
  f.tick();
  f.g.update_capacity(f.res.id, 200.0e6, 1.0, "probe", 1.0, 0, true);
  f.tick(0.0);
  CHECK(f.state(s) == FlowState::Throttled && f.granted(s) == 200.0e6);
  CHECK(f.g.list_paths()[0].hops[0].generation == f.g.resource(f.res.id)->capacity_generation);
  f.g.invalidate_resource_capacity(f.res.id);
  CHECK(f.g.report_progress(s.id, s.attempt, s.generation, WorkerBootId{}, 600));
  CHECK(f.g.flow(s.id)->burst_remaining == 400);
  CHECK(!f.g.report_completion(s.id, s.attempt, s.generation, WorkerBootId{}, s.byte_count - 1));
  CHECK(f.complete(s));
  CHECK(f.g.accounting_at_zero());
}

BG_TEST("regression: a preempted flow gives its capacity back and runs again") {
  RegFixture f;
  f.add_worker(10);
  const FlowSpec s = f.running_flow(1);
  FlowSpec once = f.spec(2, 0.0, 100.0e6);
  once.resumable = false;
  f.g.submit_flow(once);
  f.tick();
  CHECK(f.g.report_progress(s.id, s.attempt, s.generation, WorkerBootId(0, 10), 4096));
  f.g.set_resource_enabled(f.res.id, false);
  f.tick();
  CHECK(f.state(s) == FlowState::Preempted && f.state(once) == FlowState::Preempted);
  CHECK(f.g.accounting_at_zero());
  const std::size_t reservations = f.g.list_reservations().size();
  for (int i = 0; i < 5; ++i) f.tick();
  CHECK(f.g.list_reservations().size() == reservations);
  f.g.set_resource_enabled(f.res.id, true);
  f.tick();
  auto fs = f.g.flow(s.id);
  CHECK(fs->state == FlowState::Running && fs->spec.attempt == s.attempt && fs->bytes_transferred == 4096);
  fs = f.g.flow(once.id);
  CHECK(fs->state == FlowState::Running && fs->spec.attempt != once.attempt);
  // a flow does not run on without its reservation either
  CHECK(f.g.release_reservation(*f.g.flow(s.id)->reservation));
  CHECK(f.state(s) == FlowState::Preempted);
  f.tick();
  CHECK(f.complete(s, WorkerBootId(0, 10)) && f.complete(once, WorkerBootId(0, 10)));
  CHECK(f.g.accounting_at_zero());
}

BG_TEST("regression: a flow finds its next worker, and fails after the last retry") {
  RegFixture f;
  const FlowSpec s = f.running_flow(1);  // submitted before any worker is there
  for (uint64_t boot = 10; boot < 14; ++boot) {
    f.add_worker(boot);
    f.tick();
    const auto fs = f.g.flow(s.id);
    CHECK(fs->state == FlowState::Running && fs->assigned_boot == WorkerBootId(0, boot));
    CHECK(fs->retry_count == boot - 10);
    if (boot == 12) {  // a throttled flow is retried as well
      f.g.update_capacity(f.res.id, 0.0, 1.0, "probe");
      f.tick();
      CHECK(f.state(s) == FlowState::Preempted);
    }
    f.g.deregister_worker(WorkerId(0, 1));
    CHECK(!f.g.report_completion(s.id, fs->spec.attempt, fs->spec.generation, WorkerBootId(0, boot), s.byte_count));
    f.g.update_capacity(f.res.id, 1.0e9, 1.0, "probe");
    f.tick(0.0);
    f.tick(0.0);  // the coordinator goes on without a worker
  }
  CHECK(f.state(s) == FlowState::Failed);
  CHECK(f.g.accounting_at_zero());
  CHECK(f.g.snapshot().tenants.at(s.tenant).failed == 1);
}

BG_TEST("regression: admission policy options are enforced") {
  PolicyConfig reject;
  reject.reject_if_no_slack = true;
  RegFixture r(reject);
  const FlowSpec big = r.spec(1, 2.0e9, 2.0e9);
  CHECK(r.g.submit_flow(big).decision.kind == DecisionKind::Reject);
  CHECK(!r.g.flow(big.id).has_value());  // rejected flows are not admitted later on
  PolicyConfig few;
  few.max_admitted = 2;
  RegFixture f(few);
  const FlowSpec a = f.spec(1, 0.0, 1.0e6), b = f.spec(2, 0.0, 1.0e6), c = f.spec(3, 0.0, 1.0e6);
  CHECK(f.g.submit_flow(a).admitted && f.g.submit_flow(b).admitted && !f.g.submit_flow(c).admitted);
  f.tick();
  CHECK(f.state(c) == FlowState::Queued);
  CHECK(f.complete(a));
  f.tick();
  CHECK(f.state(c) == FlowState::Running);
  FlowSpec nan = f.spec(7, 0.0, 1.0e6);
  nan.deadline_seconds = std::numeric_limits<double>::quiet_NaN();
  CHECK(f.g.submit_flow(nan).decision.kind == DecisionKind::Reject);
  CHECK(f.g.submit_flow(f.spec(8, 0.0, 0.0)).decision.kind == DecisionKind::Reject);
}

BG_TEST("regression: the highest priorities keep the highest weight") {
  RegFixture f;
  FlowSpec low = f.spec(1, 0.0, 1.0e9), high = f.spec(2, 0.0, 1.0e9);
  high.priority = 5000;
  f.g.submit_flow(low);
  f.g.submit_flow(high);
  f.tick();
  CHECK(f.granted(high) > 0.99e9 && f.granted(low) < 0.01e9);
  Capacity sum = Capacity::make(kMaxRate);
  sum += Capacity::make(1.0e9);
  CHECK(sum.value() == kMaxRate);
}

BG_TEST("regression: recovery is a new authority and keeps what was measured") {
  RegFixture f;
  const FlowSpec local = f.running_flow(1);
  CHECK(f.g.report_progress(local.id, local.attempt, local.generation, WorkerBootId{}, 1));
  f.add_worker(10);
  const FlowSpec remote = f.running_flow(2);
  ResourceSpec off = f.res;
  off.id = ResourceId(0, 9);
  f.g.add_resource(off);
  f.g.set_resource_enabled(off.id, false);
  f.g.update_capacity(f.res.id, 300.0e6, 0.9, "probe", 1.0);
  f.g.advance_ms(500.0);
  const std::vector<uint8_t> bytes = f.g.save();
  Governor g2(GovernorConfig{.id_salt = 4321, .auto_clock = false});  // the same salt as before
  g2.advance_ms(9.0e6);
  const auto before = f.g.list_reservations();
  g2.load(bytes.data(), bytes.size());
  CHECK(g2.epoch() != f.g.epoch() && g2.coordinator() == f.g.coordinator());
  CHECK(std::abs(g2.resource(f.res.id)->governed.value() - 225.0e6) < 1.0);
  CHECK(g2.resource(off.id)->governed.value() == 0.0);
  auto r = g2.flow(remote.id);
  CHECK(r->spec.attempt != remote.attempt && r->state == FlowState::Reserved);
  for (const auto& old : before) CHECK(old.id != *r->reservation);
  CHECK(!g2.report_completion(remote.id, remote.attempt, remote.generation, WorkerBootId(0, 10), remote.byte_count));
  g2.tick();
  CHECK(g2.flow(remote.id)->starvation_ms < 1000.0);
  CHECK(g2.report_completion(local.id, local.attempt, local.generation, WorkerBootId{}, local.byte_count));
  r = g2.flow(remote.id);
  CHECK(g2.report_completion(remote.id, r->spec.attempt, r->spec.generation, r->assigned_boot, remote.byte_count));
  CHECK(g2.accounting_at_zero());
}

BG_TEST("regression: state files are replaced as a whole while they are read") {
  RegFixture f;
  f.running_flow(1);
  const auto dir = std::filesystem::temp_directory_path() /
                   ("bg_state_" + std::to_string(static_cast<unsigned long long>(now_ms() * 1000.0)));
  std::filesystem::create_directories(dir);
  const std::string path = (dir / "state.bin").string();
  f.g.save_file(path);
  std::vector<std::thread> threads;
  std::atomic<int> failed{0};
  for (int t = 0; t < 4; ++t)
    threads.emplace_back([&, t] {
      for (int i = 0; i < 25; ++i) {
        try {
          if (t % 2) {
            f.g.save_file(path);
          } else {
            Governor g;
            g.load_file(path);
            if (g.list_flows().size() != 1) ++failed;
          }
        } catch (const std::exception& e) {
          std::printf("    %s\n", e.what());
          ++failed;
        }
      }
    });
  for (auto& t : threads) t.join();
  CHECK(failed == 0);
  // a save that cannot replace the file leaves nothing behind
  std::filesystem::create_directories(dir / "taken" / "x");
  REQUIRE_THROWS_AS((f.g.save_file((dir / "taken").string()), 0), error);
  int files = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) { (void)e; ++files; }
  CHECK(files == 2);
  std::filesystem::remove_all(dir);
}

BG_TEST("regression: enum values from the network are checked") {
  FlowSpec s = RegFixture().spec(1, 0.0, 1.0e6);
  s.latency_class = static_cast<LatencyClass>(9);
  auto body = payload::encode_flow_spec(s);
  REQUIRE_THROWS_AS(payload::decode_flow_spec(body.data(), body.size()), value_error);
  payload::Register reg;
  reg.worker = WorkerId(0, 1);
  reg.inventory.resize(1);
  reg.inventory[0].class_ = static_cast<ResourceClass>(99);
  body = payload::encode_register(reg);
  REQUIRE_THROWS_AS(payload::decode_register(body.data(), body.size()), value_error);
  RegFixture f;
  REQUIRE_THROWS_AS(f.add_worker(0), value_error);  // a worker without a boot id has no authority
}

// Bandwidth Governor - regression tests: a lost worker's flows are retried under
// fresh authority, so the lost incarnation can no longer complete them.
// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
#include "bg_test.hpp"

#include "bg/governor.hpp"

using namespace bg;

namespace {
struct RegFixture {
  Governor g;
  ResourceSpec res;
  PathId path;
  RegFixture() : g(GovernorConfig{.id_salt = 4321, .auto_clock = false}) {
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
  // Submitted and dispatched by one tick.
  FlowSpec running_flow(uint64_t n) {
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
    s.requested_min = Capacity::make(0.0);
    s.requested_preferred = Capacity::make(200.0e6);
    s.requested_max = Capacity::make(200.0e6);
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

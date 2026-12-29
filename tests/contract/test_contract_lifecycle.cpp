// The lifecycle of an engine: created, recovered, qualified, closed, and what
// `status` and the revalidation report say in each of these states.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "power_capacity/engine.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::make_load;
using pc_test::TempDir;

namespace {

DomainId domain_id(const std::string& text) { return PC_REQUIRE_OK(DomainId::parse(text, 128)); }

std::unique_ptr<CapacityEngine> open_engine(const EngineOptions& options) {
  return PC_REQUIRE_OK(CapacityEngine::open(options));
}

RevalidationRequest binding(std::uint64_t epoch, std::uint64_t incarnation, Tick as_of) {
  RevalidationRequest request;
  request.as_of = as_of;
  request.epoch = Epoch(epoch);
  request.incarnation = Incarnation(incarnation);
  return request;
}

MutationContext context_for(const CapacityEngine& engine, Tick as_of) {
  const EngineStatus status = PC_REQUIRE_OK(engine.status());
  MutationContext context;
  context.as_of = as_of;
  context.epoch = status.epoch;
  context.incarnation = status.incarnation;
  context.expected_generation = PC_REQUIRE_OK(engine.state())->generation();
  return context;
}

void put(CapacityEngine& engine, const PowerDomain& domain, Tick as_of) {
  PC_CHECK(engine.put_domain(domain, PresenceExpectation::MustNotExist, context_for(engine, as_of))
               .ok());
}

/// Five domains: two current at tick 100, one closed, one from the future, one bare.
EngineOptions five_domains(const std::filesystem::path& path) {
  EngineOptions options;
  options.store_path = path;
  options.epoch = Epoch(4);
  options.incarnation = Incarnation(2);
  options.initial_tick = Tick(30);
  auto engine = open_engine(options);
  const auto base = [](const std::string& id) {
    return DomainBuilder(id).nominal_watts(1000).usable_watts(1000);
  };
  put(*engine, base("d.bare").no_evidence().build(), Tick(31));
  put(*engine, base("d.closed").evidence(Tick(0), Tick(100)).build(), Tick(32));
  put(*engine, base("d.first").evidence(Tick(100), Tick(101)).build(), Tick(33));
  put(*engine, base("d.future").evidence(Tick(101), Tick(500)).build(), Tick(34));
  put(*engine, base("d.wide").evidence(Tick(0), Tick(500)).build(), Tick(35));
  return options;
}

}  // namespace

PC_TEST(lifecycle, a_recovered_engine_reports_no_qualification_before_it_is_qualified) {
  TempDir directory;
  const EngineOptions options = five_domains(directory.file("pending.pcstore"));
  auto engine = open_engine(options);
  const EngineStatus pending = PC_REQUIRE_OK(engine->status());
  PC_CHECK_EQ(pending.lifecycle, EngineLifecycle::RecoveredPendingRevalidation);
  // Zero means that this engine has not been qualified yet; the instant the store
  // recorded stays readable beside it.
  PC_CHECK_EQ(pending.qualified_at, Tick(0));
  PC_CHECK_EQ(pending.store.last_revalidated_at, Tick(30));
  PC_CHECK_EQ(pending.epoch, Epoch(4));
  PC_CHECK_EQ(pending.incarnation, Incarnation(2));
  PC_CHECK_EQ(pending.domain_count, std::size_t{5});

  PC_CHECK(engine->revalidate_recovered_state(binding(4, 2, Tick(77))).ok());
  const EngineStatus current = PC_REQUIRE_OK(engine->status());
  PC_CHECK_EQ(current.lifecycle, EngineLifecycle::Current);
  PC_CHECK_EQ(current.qualified_at, Tick(77));
}

PC_TEST(lifecycle, a_failed_revalidation_leaves_the_engine_pending_and_the_store_as_it_was) {
  TempDir directory;
  const EngineOptions options = five_domains(directory.file("failed.pcstore"));
  auto engine = open_engine(options);
  CapacityQuery query;
  query.domain = domain_id("d.wide");
  query.as_of = Tick(100);

  RevalidationRequest stale_generation = binding(4, 2, Tick(100));
  stale_generation.expected_generation = Generation(5);
  RevalidationRequest moved_and_stale = binding(5, 0, Tick(100));
  moved_and_stale.expected_generation = Generation(7);
  const std::vector<std::pair<RevalidationRequest, StatusCode>> refused = {
      {binding(4, 2, Tick(-1)), StatusCode::InvalidArgument},
      {binding(3, 9, Tick(100)), StatusCode::StaleAuthority},
      {binding(4, 1, Tick(100)), StatusCode::StaleAuthority},
      {stale_generation, StatusCode::StaleGeneration},
      {moved_and_stale, StatusCode::StaleGeneration},
  };
  for (const auto& entry : refused) {
    PC_REQUIRE_STATUS(engine->revalidate_recovered_state(entry.first), entry.second);
    PC_CHECK_EQ(engine->lifecycle(), EngineLifecycle::RecoveredPendingRevalidation);
    PC_REQUIRE_STATUS(engine->assess(query), StatusCode::NotRevalidated);
    PC_REQUIRE_STATUS(engine->put_domain(DomainBuilder("d.new").build(), PresenceExpectation::Any,
                                         context_for(*engine, Tick(100))),
                      StatusCode::NotRevalidated);
    const EngineStatus status = PC_REQUIRE_OK(engine->status());
    PC_CHECK_EQ(status.epoch, Epoch(4));
    PC_CHECK_EQ(status.incarnation, Incarnation(2));
    PC_CHECK_EQ(status.store.generation, Generation(6));
  }
  RevalidationRequest request = binding(4, 2, Tick(100));
  request.expected_generation = Generation(6);
  PC_CHECK(engine->revalidate_recovered_state(request).ok());
  PC_CHECK(engine->assess(query).ok());
}

PC_TEST(lifecycle, the_report_counts_every_domain_exactly_once) {
  TempDir directory;
  const EngineOptions options = five_domains(directory.file("report.pcstore"));
  auto engine = open_engine(options);
  RevalidationRequest request = binding(4, 2, Tick(100));
  const RevalidationReport report = PC_REQUIRE_OK(engine->revalidate_recovered_state(request));
  PC_CHECK_EQ(report.domains_total, std::size_t{5});
  PC_CHECK_EQ(report.domains_current, std::size_t{2});
  PC_CHECK_EQ(report.domains_stale, std::size_t{2});
  PC_CHECK_EQ(report.domains_missing_evidence, std::size_t{1});
  PC_CHECK(!report.all_evidence_current);
  PC_CHECK(report.stale_domains ==
           std::vector<DomainId>({domain_id("d.closed"), domain_id("d.future")}));
  PC_CHECK(report.missing_evidence_domains == std::vector<DomainId>({domain_id("d.bare")}));
  PC_CHECK_EQ(report.generation, Generation(6));

  // Again while the engine is current, with a bound on the names but not on the counts.
  request.max_reported_domains = 1;
  request.as_of = Tick(5000);
  const RevalidationReport later = PC_REQUIRE_OK(engine->revalidate_recovered_state(request));
  PC_CHECK_EQ(later.domains_stale, std::size_t{4});
  PC_CHECK_EQ(later.stale_domains.size(), std::size_t{1});
  PC_CHECK_EQ(later.generation, Generation(6));

  // A moved binding is a commit, and the report names the generation it produced.
  const RevalidationReport moved =
      PC_REQUIRE_OK(engine->revalidate_recovered_state(binding(4, 3, Tick(200))));
  PC_CHECK_EQ(moved.generation, Generation(7));
  PC_CHECK_EQ(moved.incarnation, Incarnation(3));
  PC_CHECK(engine->close().ok());
  const auto stored = PC_REQUIRE_OK(CapacityStore::read_file(*options.store_path, {}));
  PC_CHECK_EQ(stored->incarnation(), Incarnation(3));
  PC_CHECK_EQ(stored->last_revalidated_at(), Tick(200));
}

PC_TEST(lifecycle, status_reports_what_every_commit_left_in_the_store) {
  TempDir directory;
  EngineOptions options;
  options.store_path = directory.file("status.pcstore");
  options.initial_tick = Tick(12);
  auto engine = open_engine(options);
  const EngineStatus fresh = PC_REQUIRE_OK(engine->status());
  PC_CHECK_EQ(fresh.lifecycle, EngineLifecycle::Current);
  PC_CHECK(fresh.durable);
  PC_CHECK(!fresh.read_only);
  PC_CHECK(fresh.store.created);
  PC_CHECK_EQ(fresh.qualified_at, Tick(12));
  PC_CHECK_EQ(fresh.store.generation, Generation(1));

  put(*engine, DomainBuilder("pdu.a").nominal_watts(10).usable_watts(10).build(), Tick(20));
  MutationContext context = context_for(*engine, Tick(15));
  context.idempotency_key = PC_REQUIRE_OK(IdempotencyKey::parse("op.1", 64));
  const SourceId source = PC_REQUIRE_OK(SourceId::parse("policy", 128));
  context.expected_source_generations[source] = Generation(0);
  context.advanced_source_generations[source] = Generation(3);
  const CommitResult committed = PC_REQUIRE_OK(engine->put_load(
      make_load("load.a", "pdu.a", 1), PresenceExpectation::MustNotExist, context));
  PC_CHECK(committed.metrics.bytes_written > 0);

  const EngineStatus status = PC_REQUIRE_OK(engine->status());
  PC_CHECK_EQ(status.store.generation, Generation(3));
  // An older instant does not move the recorded one backwards.
  PC_CHECK_EQ(status.store.updated_at, Tick(20));
  PC_CHECK_EQ(status.store.file_bytes, committed.metrics.bytes_written);
  PC_CHECK_EQ(status.store.publish_count, std::uint64_t{3});
  PC_CHECK_EQ(status.domain_count, std::size_t{1});
  PC_CHECK_EQ(status.load_count, std::size_t{1});
  PC_CHECK_EQ(status.source_count, std::size_t{1});
  PC_CHECK_EQ(status.applied_operation_count, std::size_t{1});
  PC_CHECK_EQ(status.store.load_count, std::size_t{1});
  PC_CHECK_EQ(status.store.applied_operation_count, std::size_t{1});
}

PC_TEST(lifecycle, a_binding_that_was_accepted_never_goes_back_over_a_reopen) {
  TempDir directory;
  const EngineOptions options = five_domains(directory.file("epoch.pcstore"));
  {
    auto engine = open_engine(options);
    PC_CHECK(engine->revalidate_recovered_state(binding(9, 0, Tick(100))).ok());
  }
  EngineOptions reader = options;
  reader.read_only = true;
  for (const EngineOptions& again : {options, reader}) {
    auto engine = open_engine(again);
    PC_CHECK_EQ(PC_REQUIRE_OK(engine->status()).epoch, Epoch(9));
    PC_REQUIRE_STATUS(engine->revalidate_recovered_state(binding(4, 2, Tick(100))),
                      StatusCode::StaleAuthority);
    PC_REQUIRE_STATUS(engine->revalidate_recovered_state(binding(8, 7, Tick(100))),
                      StatusCode::StaleAuthority);
    PC_CHECK(engine->revalidate_recovered_state(binding(9, 0, Tick(100))).ok());
    PC_CHECK_EQ(PC_REQUIRE_OK(engine->state())->generation(), Generation(7));
  }
}

PC_TEST(lifecycle, a_closed_engine_gives_the_store_back_and_answers_closed) {
  TempDir directory;
  const EngineOptions options = five_domains(directory.file("closed.pcstore"));
  auto engine = open_engine(options);
  PC_CHECK(engine->revalidate_recovered_state(binding(4, 2, Tick(100))).ok());
  const std::shared_ptr<const CapacityState> held = PC_REQUIRE_OK(engine->state());
  const MutationContext context = context_for(*engine, Tick(100));
  PC_CHECK(engine->close().ok());
  PC_CHECK(engine->close().ok());
  PC_CHECK_EQ(engine->lifecycle(), EngineLifecycle::Closed);

  CapacityQuery query;
  query.domain = domain_id("d.wide");
  query.as_of = Tick(100);
  PC_REQUIRE_STATUS(engine->assess(query), StatusCode::Closed);
  PC_REQUIRE_STATUS(engine->evaluate_batch({}, EvaluationContext{Tick(100), std::nullopt}),
                    StatusCode::Closed);
  PC_REQUIRE_STATUS(engine->revalidate(AssessmentToken{}, binding(4, 2, Tick(100))),
                    StatusCode::Closed);
  PC_REQUIRE_STATUS(engine->revalidate_recovered_state(binding(4, 2, Tick(100))),
                    StatusCode::Closed);
  PC_REQUIRE_STATUS(engine->erase_domain(domain_id("d.wide"), context), StatusCode::Closed);
  PC_REQUIRE_STATUS(engine->status(), StatusCode::Closed);
  PC_REQUIRE_STATUS(engine->state(), StatusCode::Closed);
  // A snapshot handed out before stays whole, and the store can be opened again
  // while the closed engine still exists.
  PC_CHECK_EQ(held->domain_count(), std::size_t{5});
  PC_CHECK(CapacityEngine::open(options).ok());

  CapacityEngine never_opened;
  PC_CHECK_EQ(never_opened.lifecycle(), EngineLifecycle::Closed);
  PC_REQUIRE_STATUS(never_opened.status(), StatusCode::Closed);
  PC_CHECK(never_opened.close().ok());
}

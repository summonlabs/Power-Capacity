// Candidate evaluation C1 to C10, cumulative batches, assessments over groups, and the
// verdicts about an earlier assessment, as README states them.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "power_capacity/engine.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::Facility;
using pc_test::make_group;
using pc_test::make_load;
using pc_test::TempDir;

namespace {

CandidateLoad candidate(const std::string& id, const std::string& domain, std::int64_t milliwatts,
                        LoadClass load_class = LoadClass::Committed) {
  CandidateLoad load;
  if (!id.empty()) {
    load.id = PC_REQUIRE_OK(LoadId::parse(id, 128));
  }
  if (!domain.empty()) {
    load.domain = PC_REQUIRE_OK(DomainId::parse(domain, 128));
  }
  load.load_class = load_class;
  load.load = Power(milliwatts);
  return load;
}

DomainBuilder watts(const std::string& name, std::int64_t value, const std::string& parent = {}) {
  DomainBuilder builder(name);
  builder.nominal_watts(value).usable_watts(value);
  if (!parent.empty()) {
    builder.parent(parent);
  }
  return builder;
}

EvaluationContext at(Tick tick, std::optional<Generation> generation = std::nullopt) {
  EvaluationContext context;
  context.as_of = tick;
  context.expected_generation = generation;
  return context;
}

RevalidationRequest request_at(const Facility& facility, Tick tick) {
  RevalidationRequest request;
  request.as_of = tick;
  request.epoch = facility.epoch();
  request.incarnation = facility.incarnation();
  return request;
}

}  // namespace

PC_TEST(candidate, a_batch_counts_accepted_load_below_every_member_of_a_group) {
  Facility facility;
  facility.add_domain(watts("ups.a", 100));
  facility.add_domain(watts("ups.b", 100));
  facility.add_group(make_group("group.ups", {"ups.a", "ups.b"}, 1));
  // One member may fail, so 100 W is what the group carries, however it is spread.
  const std::vector<CandidateEvaluation> results = facility.evaluate_batch(
      {candidate("c.1", "ups.a", 60000), candidate("c.2", "ups.b", 60000),
       candidate("c.3", "ups.b", 40000), candidate("c.4", "ups.a", 1)});
  PC_CHECK_EQ(results[0].verdict, CandidateVerdict::Admissible);
  PC_CHECK_EQ(results[0].remaining_at_bottleneck->milliwatts(), 40000);
  PC_CHECK_EQ(results[1].verdict, CandidateVerdict::Refused);
  PC_CHECK_EQ(results[1].reason, ReasonCode::InsufficientHeadroom);
  PC_CHECK_EQ(results[1].cause, StatusCode::CapacityExceeded);
  PC_CHECK(results[1].redundancy_limited);
  PC_CHECK_EQ(results[1].remaining_at_bottleneck->milliwatts(), 40000);
  // The refused candidate consumed nothing, and the group is full afterwards.
  PC_CHECK_EQ(results[2].verdict, CandidateVerdict::Admissible);
  PC_CHECK_EQ(results[2].remaining_at_bottleneck->milliwatts(), 0);
  PC_CHECK_EQ(results[3].verdict, CandidateVerdict::Refused);
}

PC_TEST(candidate, protected_load_takes_from_a_group_what_the_arithmetic_takes) {
  Facility facility;
  facility.add_domain(watts("ups.a", 200));
  facility.add_domain(watts("ups.b", 100));
  facility.add_group(make_group("group.ups", {"ups.a", "ups.b"}, 1));
  // The larger member is the one the obligation gives up, so protected load on it leaves
  // the group as strong as before until it is no longer the larger one.
  const std::vector<CandidateEvaluation> results =
      facility.evaluate_batch({candidate("c.1", "ups.a", 50000, LoadClass::Protected),
                               candidate("c.2", "ups.b", 100000)});
  PC_CHECK_EQ(results[0].verdict, CandidateVerdict::Admissible);
  PC_CHECK_EQ(results[1].verdict, CandidateVerdict::Admissible);
  const Power promised = *results[0].remaining_at_bottleneck;
  facility.add_load(make_load("c.1", "ups.a", 50, LoadClass::Protected));
  PC_CHECK_EQ(facility.assess("ups.a").bottleneck_headroom->milliwatts(), 100000);
  PC_CHECK_EQ(promised.milliwatts(), 100000);
}

PC_TEST(candidate, a_batch_uses_up_a_shared_ancestor_and_a_refusal_consumes_nothing) {
  Facility facility;
  facility.add_domain(watts("root", 100));
  facility.add_domain(watts("left", 90, "root"));
  facility.add_domain(watts("right", 90, "root"));
  const std::vector<CandidateEvaluation> results = facility.evaluate_batch(
      {candidate("c.1", "left", 60000), candidate("c.2", "right", 40001),
       candidate("c.3", "right", 40000, LoadClass::Protected), candidate("c.4", "left", 1)});
  PC_CHECK_EQ(results[0].verdict, CandidateVerdict::Admissible);
  PC_CHECK_EQ(results[0].bottleneck->value(), std::string("left"));
  PC_CHECK_EQ(results[1].verdict, CandidateVerdict::Refused);
  PC_CHECK_EQ(results[1].bottleneck->value(), std::string("root"));
  PC_CHECK_EQ(results[1].remaining_at_bottleneck->milliwatts(), 40000);
  PC_CHECK_EQ(results[2].verdict, CandidateVerdict::Admissible);
  PC_CHECK_EQ(results[2].reason, ReasonCode::BottleneckUpstream);
  PC_CHECK_EQ(results[2].remaining_at_bottleneck->milliwatts(), 0);
  PC_CHECK_EQ(results[3].verdict, CandidateVerdict::Refused);
}

PC_TEST(candidate, a_batch_never_admits_load_past_the_aggregate_bound) {
  EngineOptions options;
  options.limits.max_aggregate_milliwatts = 5000;
  auto engine = PC_REQUIRE_OK(CapacityEngine::open(options));
  MutationContext context;
  context.expected_generation = Generation(1);
  PC_CHECK(engine->put_domain(watts("pdu.a", 10).build(), PresenceExpectation::MustNotExist, context)
               .ok());
  std::vector<CandidateLoad> candidates;
  for (int index = 0; index < 12; ++index) {
    candidates.push_back(candidate("c." + std::to_string(index), "pdu.a", 2000));
  }
  const auto results = PC_REQUIRE_OK(engine->evaluate_batch(candidates, at(Tick(0))));
  std::int64_t admitted = 0;
  for (const CandidateEvaluation& result : results) {
    if (result.verdict == CandidateVerdict::Admissible) {
      admitted += result.requested.milliwatts();
    }
  }
  PC_CHECK_EQ(admitted, 4000);
}

PC_TEST(candidate, the_whole_call_is_judged_in_the_documented_order) {
  TempDir directory;
  {
    Facility facility(directory.file("order.pcstore"));
    facility.add_domain(watts("pdu.a", 100));
  }
  const std::int64_t above = ResourceLimits::defaults().max_component_milliwatts + 1;
  const CandidateLoad good = candidate("c.1", "pdu.a", 1);
  const CandidateLoad zero = candidate("c.2", "pdu.a", 0);
  const std::vector<CandidateLoad> duplicate = {good, good};
  const std::vector<CandidateLoad> duplicate_and_malformed = {zero, good, good};
  Facility facility(directory.file("order.pcstore"));
  CapacityEngine& engine = facility.engine();
  const auto check = [&engine](const EvaluationContext& context, StatusCode sound) {
    const std::vector<CandidateLoad> batch = {candidate("c.1", "pdu.a", 1)};
    PC_REQUIRE_STATUS(engine.evaluate_batch(batch, context), sound);
  };
  // The engine is not revalidated, and afterwards the expected generation is stale: both
  // are asked only when the batch itself is sound.
  for (int pass = 0; pass < 2; ++pass) {
    const EvaluationContext context = at(Tick(0), Generation(99));
    PC_REQUIRE_STATUS(engine.evaluate_batch(duplicate, context), StatusCode::DuplicateIdentity);
    PC_REQUIRE_STATUS(engine.evaluate_batch(duplicate_and_malformed, context),
                      StatusCode::DuplicateIdentity);
    for (const CandidateLoad& malformed :
         {zero, candidate("c.2", "pdu.a", -1), candidate("", "pdu.a", 1), candidate("c.2", "", 1)}) {
      PC_REQUIRE_STATUS(engine.evaluate_batch({good, malformed}, context),
                        StatusCode::InvalidArgument);
      PC_REQUIRE_STATUS(engine.evaluate(malformed, context), StatusCode::InvalidArgument);
    }
    PC_REQUIRE_STATUS(engine.evaluate(candidate("c.2", "pdu.a", above), context),
                      StatusCode::LimitExceeded);
    // An unknown domain is a matter of one candidate and comes after the whole call.
    PC_REQUIRE_STATUS(engine.evaluate(candidate("c.2", "nowhere", 1), context),
                      pass == 0 ? StatusCode::NotRevalidated : StatusCode::StaleGeneration);
    check(context, pass == 0 ? StatusCode::NotRevalidated : StatusCode::StaleGeneration);
    PC_CHECK(engine.revalidate_recovered_state(request_at(facility, Tick(0))).ok());
  }
  check(at(Tick(0), facility.generation()), StatusCode::Ok);
  // A closed engine is the same third condition.
  PC_CHECK(engine.close().ok());
  PC_REQUIRE_STATUS(engine.evaluate_batch(duplicate, at(Tick(0))), StatusCode::DuplicateIdentity);
  PC_REQUIRE_STATUS(engine.evaluate(zero, at(Tick(0))), StatusCode::InvalidArgument);
  check(at(Tick(0)), StatusCode::Closed);
}

PC_TEST(candidate, every_set_of_conditions_is_answered_by_the_first_of_them) {
  // Bits: unknown domain, committed identity, evidence, unavailable, redundancy, headroom.
  for (unsigned mask = 0; mask < 64; ++mask) {
    for (int place = 0; place < 3; ++place) {
      const auto has = [mask](unsigned bit) { return (mask >> bit & 1U) != 0; };
      if (place > 0 && !has(2) && !has(3)) {
        continue;
      }
      // leaf -> mid -> root; mid and two siblings form a group that tolerates one loss.
      const std::vector<std::string> names = {"leaf", "mid", "root"};
      const std::string wrong_place = names[static_cast<std::size_t>(place)];
      Facility facility;
      const auto add = [&](const std::string& name, const std::string& parent) {
        DomainBuilder builder = watts(name, 100, parent);
        if (has(2) && name == wrong_place) {
          builder.evidence(Tick(0), Tick(5));
        }
        if (has(3) && name == wrong_place) {
          builder.unavailable(StateCause::Maintenance);
        }
        facility.add_domain(builder.build());
      };
      add("root", "");
      add("mid", "root");
      add("leaf", "mid");
      facility.add_domain(has(4) ? watts("side.a", 100).unavailable(StateCause::Fault).build()
                                 : watts("side.a", 100).build());
      facility.add_domain(watts("side.b", 100));
      facility.add_group(make_group("group.g", {"mid", "side.a", "side.b"}, 1));
      if (has(1)) {
        facility.add_load(make_load("cand", "side.b", 1));
      }
      const CandidateLoad load =
          candidate("cand", has(0) ? "nowhere" : "leaf", has(5) ? 100001 : 10);
      const CandidateEvaluation answer =
          PC_REQUIRE_OK(facility.engine().evaluate(load, at(Tick(10))));
      const std::string input = "mask " + std::to_string(mask) + " place " + wrong_place;
      CandidateVerdict verdict = CandidateVerdict::Refused;
      StatusCode cause = StatusCode::Ok;
      ReasonCode reason = ReasonCode::Admissible;
      if (has(0)) {
        cause = StatusCode::NotFound;
        reason = ReasonCode::DomainNotFound;
      } else if (has(1)) {
        cause = StatusCode::AlreadyExists;
        reason = ReasonCode::LoadAlreadyCommitted;
      } else if (has(2)) {
        verdict = CandidateVerdict::Indeterminate;
        cause = StatusCode::EvidenceStale;
        reason = ReasonCode::EvidenceStale;
      } else if (has(3)) {
        cause = StatusCode::Unavailable;
        reason = ReasonCode::DomainUnavailableMaintenance;
      } else if (has(4)) {
        cause = StatusCode::RedundancyViolated;
        reason = ReasonCode::RedundancyToleranceAtLimit;
      } else if (has(5)) {
        cause = StatusCode::CapacityExceeded;
        reason = ReasonCode::InsufficientHeadroom;
      } else {
        verdict = CandidateVerdict::Admissible;
      }
      PC_CHECK_MSG(answer.verdict == verdict, input);
      if (verdict != CandidateVerdict::Admissible) {
        PC_CHECK_MSG(answer.cause == cause, input + " cause " + to_string(answer.cause));
        PC_CHECK_MSG(answer.reason == reason, input + " reason " + to_string(answer.reason));
      }
    }
  }
}

PC_TEST(candidate, a_member_without_current_evidence_leaves_the_group_headroom_unknown) {
  struct Gap {
    ReasonCode reason;
    StatusCode cause;
    std::function<void(DomainBuilder&)> apply;
  };
  const std::vector<Gap> gaps = {
      {ReasonCode::EvidenceMissing, StatusCode::EvidenceMissing,
       [](DomainBuilder& builder) { builder.no_evidence(); }},
      {ReasonCode::EvidenceStale, StatusCode::EvidenceStale,
       [](DomainBuilder& builder) { builder.evidence(Tick(0), Tick(50)); }},
      {ReasonCode::EvidenceFromFuture, StatusCode::Indeterminate,
       [](DomainBuilder& builder) { builder.evidence(Tick(51), Tick(100)); }},
  };
  for (const Gap& gap : gaps) {
    Facility facility;
    facility.add_domain(watts("ups.a", 100));
    DomainBuilder sibling = watts("ups.b", 100);
    gap.apply(sibling);
    facility.add_domain(sibling.build());
    facility.add_domain(watts("pdu.a", 100, "ups.a"));
    facility.add_domain(watts("alone", 100));
    facility.add_group(make_group("group.ups", {"ups.a", "ups.b"}, 1));
    // What ups.b can carry decides the headroom of the group, and nothing justifies it.
    for (const char* name : {"ups.a", "pdu.a"}) {
      const DomainAssessment assessment = facility.assess(name, Tick(50));
      PC_CHECK(!assessment.known);
      PC_CHECK_EQ(assessment.reason, gap.reason);
      PC_CHECK(!assessment.effective_allocatable_headroom.has_value());
      PC_CHECK(!assessment.derivation.has_value());
      const CandidateEvaluation answer =
          PC_REQUIRE_OK(facility.engine().evaluate(candidate("c.1", name, 1), at(Tick(50))));
      PC_CHECK_EQ(answer.verdict, CandidateVerdict::Indeterminate);
      PC_CHECK_EQ(answer.reason, gap.reason);
      PC_CHECK_EQ(answer.cause, gap.cause);
    }
    // A domain without that group is answered as before.
    PC_CHECK(facility.assess("alone", Tick(50)).known);
  }
}

PC_TEST(candidate, the_reported_evidence_defect_is_the_one_closest_to_the_question) {
  Facility facility;
  facility.add_domain(watts("root", 100).no_evidence());
  facility.add_domain(watts("mid", 100, "root").evidence(Tick(60), Tick(100)));
  facility.add_domain(watts("leaf", 100, "mid").evidence(Tick(0), Tick(50)));
  PC_CHECK_EQ(facility.assess("leaf", Tick(50)).reason, ReasonCode::EvidenceStale);
  PC_CHECK_EQ(facility.assess("leaf", Tick(49)).reason, ReasonCode::EvidenceFromFuture);
  PC_CHECK_EQ(facility.assess("mid", Tick(60)).reason, ReasonCode::EvidenceMissing);
  PC_CHECK(!facility.assess("root", Tick(60)).known);
}

PC_TEST(candidate, the_bottleneck_ties_toward_the_root_across_groups) {
  Facility facility;
  facility.add_domain(watts("z.root", 100));
  facility.add_domain(watts("a.side", 100));
  facility.add_domain(watts("m.mid", 100, "z.root"));
  facility.add_domain(watts("m.side", 100, "z.root"));
  facility.add_domain(watts("a.leaf", 100, "m.mid"));
  facility.add_group(make_group("group.mid", {"m.mid", "m.side"}, 1));
  const DomainAssessment one_group = facility.assess("a.leaf");
  PC_CHECK_EQ(one_group.bottleneck->value(), std::string("z.root"));
  facility.add_group(make_group("group.root", {"a.side", "z.root"}, 1));
  const DomainAssessment two_groups = facility.assess("a.leaf");
  PC_CHECK_EQ(two_groups.bottleneck->value(), std::string("z.root"));
  // Load beside the path lowers the group of the root member, which then binds.
  facility.add_load(make_load("load.side", "a.side", 30));
  const DomainAssessment assessment = facility.assess("a.leaf");
  PC_CHECK_EQ(assessment.bottleneck->value(), std::string("z.root"));
  PC_CHECK_EQ(assessment.bottleneck_headroom->milliwatts(), 70000);
  PC_CHECK_EQ(assessment.path.back().group_effective_headroom->milliwatts(), 70000);
  PC_CHECK_EQ(assessment.path.back().derivation.allocatable_headroom.milliwatts(), 100000);
  PC_CHECK(facility.evaluate("c.1", "a.leaf", 70).redundancy_limited);
}

PC_TEST(candidate, a_token_outlives_the_instant_it_was_issued_at) {
  Facility facility;
  facility.add_domain(watts("pdu.a", 100).evidence(Tick(0), Tick(100)));
  const DomainAssessment issued = facility.assess("pdu.a", Tick(50));
  for (const std::int64_t tick : {50, 51, 99, 10}) {
    const RevalidationOutcome outcome = PC_REQUIRE_OK(
        facility.engine().revalidate(issued.token(), request_at(facility, Tick(tick))));
    PC_CHECK_EQ(outcome.verdict, RevalidationVerdict::StillValid);
    PC_CHECK_EQ(outcome.reason, ReasonCode::Ok);
    PC_CHECK_EQ(outcome.cause, StatusCode::Ok);
    PC_CHECK(outcome.current.has_value());
    if (outcome.current.has_value()) {
      // The answer attached is the one of the instant asked for, with a token of its own.
      PC_CHECK_EQ(outcome.current->as_of.value(), tick);
      PC_CHECK_EQ(outcome.current->digest, facility.assess("pdu.a", Tick(tick)).digest);
    }
  }
  const RevalidationOutcome late = PC_REQUIRE_OK(
      facility.engine().revalidate(issued.token(), request_at(facility, Tick(100))));
  PC_CHECK_EQ(late.verdict, RevalidationVerdict::Indeterminate);
  PC_CHECK_EQ(late.reason, ReasonCode::EvidenceStale);
}

PC_TEST(candidate, every_field_of_a_token_is_checked_in_the_documented_order) {
  Facility facility;
  facility.add_domain(watts("pdu.a", 100));
  facility.add_domain(watts("pdu.b", 90));
  const AssessmentToken sound = facility.assess("pdu.a").token();
  struct Change {
    ReasonCode reason;
    StatusCode cause;
    std::function<void(AssessmentToken&)> apply;
  };
  const std::vector<Change> changes = {
      {ReasonCode::StoreIdentityMismatch, StatusCode::StaleAuthority,
       [](AssessmentToken& token) { token.store = StoreIdentity::generate(); }},
      {ReasonCode::StoreReopened, StatusCode::StaleAuthority,
       [](AssessmentToken& token) { token.session = SessionId::generate(); }},
      {ReasonCode::AuthorityEpochChanged, StatusCode::StaleAuthority,
       [](AssessmentToken& token) { token.epoch = Epoch(token.epoch.value() + 1); }},
      {ReasonCode::AuthorityEpochChanged, StatusCode::StaleAuthority,
       [](AssessmentToken& token) { token.incarnation = Incarnation(9); }},
      {ReasonCode::GenerationAdvanced, StatusCode::StaleGeneration,
       [](AssessmentToken& token) { token.generation = Generation(token.generation.value() - 1); }},
      {ReasonCode::DomainNotFound, StatusCode::NotFound,
       [](AssessmentToken& token) {
         token.domain = PC_REQUIRE_OK(DomainId::parse("pdu.gone", 128));
       }},
      {ReasonCode::EvidenceRevisionChanged, StatusCode::Conflict,
       [](AssessmentToken& token) { token.digest ^= 1U; }},
      {ReasonCode::EvidenceRevisionChanged, StatusCode::Conflict,
       [](AssessmentToken& token) { token.as_of = Tick(token.as_of.value() + 1); }},
  };
  for (std::size_t first = 0; first < changes.size(); ++first) {
    for (std::size_t second = first; second < changes.size(); ++second) {
      AssessmentToken token = sound;
      changes[second].apply(token);
      if (second != first) {
        changes[first].apply(token);
      }
      const RevalidationOutcome outcome = facility.revalidate(token);
      const std::string input = std::to_string(first) + " and " + std::to_string(second);
      PC_CHECK_MSG(outcome.verdict == RevalidationVerdict::Superseded, input);
      PC_CHECK_MSG(outcome.reason == changes[first].reason,
                   input + " reason " + to_string(outcome.reason));
      PC_CHECK_MSG(outcome.cause == changes[first].cause, input);
      // The hard fences attach no fresh answer.
      PC_CHECK_MSG(outcome.current.has_value() == (first >= 6), input);
    }
  }
  // The token of another domain is not an answer about this one.
  AssessmentToken moved = sound;
  moved.domain = PC_REQUIRE_OK(DomainId::parse("pdu.b", 128));
  PC_CHECK_EQ(facility.revalidate(moved).reason, ReasonCode::EvidenceRevisionChanged);
  PC_CHECK_EQ(facility.revalidate(sound).verdict, RevalidationVerdict::StillValid);
}

PC_TEST(candidate, a_generation_cited_with_a_token_is_held_against_the_engine) {
  Facility facility;
  facility.add_domain(watts("pdu.a", 100));
  const AssessmentToken token = facility.assess("pdu.a").token();
  RevalidationRequest request = request_at(facility, Tick(0));
  request.expected_generation = facility.generation();
  PC_CHECK(facility.engine().revalidate(token, request).ok());
  request.expected_generation = Generation(facility.generation().value() + 1);
  PC_REQUIRE_STATUS(facility.engine().revalidate(token, request), StatusCode::StaleGeneration);
}

PC_TEST(candidate, only_a_qualified_and_open_engine_answers_and_a_reader_answers_alike) {
  TempDir directory;
  const std::filesystem::path store = directory.file("facility.pcstore");
  std::uint64_t written = 0;
  {
    Facility facility(store);
    facility.add_domain(watts("pdu.a", 100));
    written = facility.assess("pdu.a").digest;
    CapacityQuery query;
    query.domain = PC_REQUIRE_OK(DomainId::parse("pdu.a", 128));
    const AssessmentToken token = facility.assess("pdu.a").token();
    const RevalidationRequest request = request_at(facility, Tick(0));
    PC_CHECK(facility.engine().close().ok());
    PC_REQUIRE_STATUS(facility.engine().assess(query), StatusCode::Closed);
    PC_REQUIRE_STATUS(facility.engine().evaluate(candidate("c.1", "pdu.a", 1), at(Tick(0))),
                      StatusCode::Closed);
    PC_REQUIRE_STATUS(facility.engine().revalidate(token, request), StatusCode::Closed);
  }
  for (const bool read_only : {true, false}) {
    Facility facility(store, read_only);
    CapacityQuery query;
    query.domain = PC_REQUIRE_OK(DomainId::parse("pdu.a", 128));
    AssessmentToken token;
    token.domain = query.domain;
    const RevalidationRequest request = request_at(facility, Tick(0));
    PC_REQUIRE_STATUS(facility.engine().assess(query), StatusCode::NotRevalidated);
    PC_REQUIRE_STATUS(facility.engine().evaluate(candidate("c.1", "pdu.a", 1), at(Tick(0))),
                      StatusCode::NotRevalidated);
    PC_REQUIRE_STATUS(facility.engine().revalidate(token, request), StatusCode::NotRevalidated);
    PC_CHECK(facility.engine().revalidate_recovered_state(request).ok());
    PC_CHECK_EQ(facility.assess("pdu.a").digest, written);
    PC_CHECK_EQ(facility.evaluate("c.1", "pdu.a", 100).verdict, CandidateVerdict::Admissible);
    PC_CHECK_EQ(facility.evaluate("c.1", "pdu.a", 101).verdict, CandidateVerdict::Refused);
  }
}

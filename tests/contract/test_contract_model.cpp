// Random facilities with extreme values against a reference that is written from README
// alone: every rollup is a sum over all loads, every group an enumeration of failure sets,
// and a batch is a sequence in which each accepted candidate is added to the loads.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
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

namespace {

constexpr std::int64_t kComponent = 100'000'000'000'000;
constexpr std::int64_t kInstant = 50;

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr std::uint64_t kRounds = 300;
#else
constexpr std::uint64_t kRounds = 6000;
#endif

struct RefDomain {
  std::string id;
  std::optional<std::size_t> parent;
  std::int64_t usable = 0;
  std::int32_t derate = 10000;
  std::int32_t degradation = 10000;
  int reserve_mode = 0;
  std::int64_t reserve_absolute = 0;
  std::int32_t reserve_ratio = 0;
  bool unavailable = false;
  bool degraded = false;
  /// 0 current, 1 missing, 2 not yet valid, 3 stale.
  int evidence = 0;
};

struct RefLoad {
  std::string id;
  std::size_t domain = 0;
  bool is_protected = false;
  std::int64_t milliwatts = 0;
};

struct RefGroup {
  std::string id;
  std::vector<std::size_t> members;
  std::uint32_t tolerance = 0;
};

struct RefStages {
  std::int64_t safe = 0;
  std::int64_t protected_load = 0;
  std::int64_t carryable = 0;
  std::int64_t committed = 0;
  std::int64_t allocatable = 0;
};

struct RefGroupAnswer {
  std::size_t unavailable = 0;
  std::int64_t raw = 0;
  std::int64_t effective = 0;
  std::optional<std::int64_t> shared;
};

struct RefPath {
  bool known = false;
  ReasonCode reason = ReasonCode::Ok;
  std::int64_t headroom = 0;
  std::size_t bottleneck = 0;
  bool group_limited = false;
};

struct RefVerdict {
  CandidateVerdict verdict = CandidateVerdict::Refused;
  ReasonCode reason = ReasonCode::Ok;
  std::optional<std::int64_t> remaining;
  std::optional<std::size_t> bottleneck;
  bool group_limited = false;
};

struct Reference {
  std::vector<RefDomain> domains;
  std::vector<RefLoad> loads;
  std::vector<RefGroup> groups;

  std::vector<std::size_t> path(std::size_t at) const {
    std::vector<std::size_t> nodes = {at};
    while (domains[nodes.back()].parent.has_value()) {
      nodes.push_back(*domains[nodes.back()].parent);
    }
    return nodes;
  }

  bool lies_under(std::size_t node, std::size_t above) const {
    const std::vector<std::size_t> nodes = path(node);
    return std::find(nodes.begin(), nodes.end(), above) != nodes.end();
  }

  RefStages stages(std::size_t at) const {
    const RefDomain& domain = domains[at];
    RefStages result;
    std::int64_t operational = domain.usable * domain.derate / 10000;
    operational = domain.unavailable ? 0 : operational * domain.degradation / 10000;
    std::int64_t reserve = 0;
    if (domain.reserve_mode == 1 || domain.reserve_mode == 3) {
      reserve = domain.reserve_absolute;
    }
    if (domain.reserve_mode == 2 || domain.reserve_mode == 3) {
      reserve = std::max(reserve, operational * domain.reserve_ratio / 10000);
    }
    for (const RefLoad& load : loads) {
      if (lies_under(load.domain, at)) {
        (load.is_protected ? result.protected_load : result.committed) += load.milliwatts;
      }
    }
    result.safe = std::max<std::int64_t>(0, operational - reserve);
    result.carryable = std::max<std::int64_t>(0, result.safe - result.protected_load);
    result.allocatable = std::max<std::int64_t>(0, result.carryable - result.committed);
    return result;
  }

  const RefGroup* group_of(std::size_t at) const {
    for (const RefGroup& group : groups) {
      if (std::find(group.members.begin(), group.members.end(), at) != group.members.end()) {
        return &group;
      }
    }
    return nullptr;
  }

  RefGroupAnswer answer(const RefGroup& group) const {
    RefGroupAnswer result;
    std::vector<std::int64_t> carryable;
    std::int64_t load = 0;
    for (const std::size_t member : group.members) {
      const RefStages own = stages(member);
      carryable.push_back(own.carryable);
      load += own.committed;
      result.unavailable += domains[member].unavailable ? 1U : 0U;
    }
    const bool full = result.unavailable > group.tolerance ||
                      (group.tolerance > 0 && result.unavailable == group.tolerance);
    if (!full) {
      std::int64_t worst = std::numeric_limits<std::int64_t>::max();
      for (std::uint32_t mask = 0; mask < (std::uint32_t{1} << carryable.size()); ++mask) {
        std::size_t failed = 0;
        bool contains_lost = true;
        std::int64_t surviving = 0;
        for (std::size_t index = 0; index < carryable.size(); ++index) {
          if ((mask >> index & 1U) != 0) {
            ++failed;
          } else {
            surviving += carryable[index];
            contains_lost = contains_lost && !domains[group.members[index]].unavailable;
          }
        }
        if (contains_lost && failed <= group.tolerance) {
          worst = std::min(worst, surviving);
        }
      }
      result.raw = std::max<std::int64_t>(0, worst - load);
    }
    result.effective = result.raw;
    for (std::size_t above = 0; above < domains.size(); ++above) {
      bool common = true;
      for (const std::size_t member : group.members) {
        common = common && member != above && lies_under(member, above);
      }
      if (common) {
        const std::int64_t headroom = stages(above).allocatable;
        result.shared = std::min(result.shared.value_or(headroom), headroom);
      }
    }
    if (result.shared.has_value()) {
      result.effective = std::min(result.raw, *result.shared);
    }
    return result;
  }

  static ReasonCode evidence_reason(int evidence) {
    return evidence == 1   ? ReasonCode::EvidenceMissing
           : evidence == 2 ? ReasonCode::EvidenceFromFuture
                           : ReasonCode::EvidenceStale;
  }

  RefPath assess(std::size_t at) const {
    RefPath result;
    const std::vector<std::size_t> nodes = path(at);
    for (const std::size_t node : nodes) {
      if (domains[node].evidence != 0) {
        result.reason = evidence_reason(domains[node].evidence);
        return result;
      }
    }
    for (const std::size_t node : nodes) {
      const RefGroup* group = group_of(node);
      if (group == nullptr) {
        continue;
      }
      for (const std::size_t member : group->members) {
        if (domains[member].evidence != 0) {
          result.reason = evidence_reason(domains[member].evidence);
          return result;
        }
      }
    }
    result.known = true;
    result.headroom = std::numeric_limits<std::int64_t>::max();
    for (const std::size_t node : nodes) {
      std::int64_t effective = stages(node).allocatable;
      bool limited = false;
      const RefGroup* group = group_of(node);
      if (group != nullptr) {
        const std::int64_t shared = answer(*group).effective;
        limited = shared < effective;
        effective = std::min(effective, shared);
      }
      if (effective <= result.headroom) {
        result.headroom = effective;
        result.bottleneck = node;
        result.group_limited = limited;
      }
    }
    return result;
  }

  RefVerdict evaluate(const RefLoad& load) const {
    RefVerdict result;
    const RefPath limit = assess(load.domain);
    if (!limit.known) {
      result.verdict = CandidateVerdict::Indeterminate;
      result.reason = limit.reason;
      return result;
    }
    const std::vector<std::size_t> nodes = path(load.domain);
    for (const std::size_t node : nodes) {
      if (domains[node].unavailable) {
        result.reason = ReasonCode::DomainUnavailableFault;
        result.bottleneck = node;
        return result;
      }
    }
    bool degraded = false;
    for (const std::size_t node : nodes) {
      degraded = degraded || domains[node].degraded;
      const RefGroup* group = group_of(node);
      if (group == nullptr) {
        continue;
      }
      const std::size_t lost = answer(*group).unavailable;
      if (lost > group->tolerance || (group->tolerance > 0 && lost == group->tolerance)) {
        result.reason = lost > group->tolerance ? ReasonCode::RedundancyToleranceExceeded
                                                : ReasonCode::RedundancyToleranceAtLimit;
        result.bottleneck = node;
        result.group_limited = true;
        return result;
      }
    }
    result.bottleneck = limit.bottleneck;
    result.group_limited = limit.group_limited;
    if (load.milliwatts > limit.headroom) {
      result.reason = ReasonCode::InsufficientHeadroom;
      result.remaining = limit.headroom;
      return result;
    }
    result.verdict = CandidateVerdict::Admissible;
    result.reason = degraded                           ? ReasonCode::PathContainsDegradedDomain
                    : limit.bottleneck != load.domain ? ReasonCode::BottleneckUpstream
                                                       : ReasonCode::Admissible;
    Reference with = *this;
    with.loads.push_back(load);
    result.remaining = with.assess(load.domain).headroom;
    return result;
  }
};

std::int64_t pick(std::mt19937_64& random, std::int64_t low, std::int64_t high) {
  return low + static_cast<std::int64_t>(random() %
                                         (static_cast<std::uint64_t>(high - low) + 1U));
}

/// Loads and capacities at the ends of the range, small enough to round, or ordinary.
std::int64_t quantity(std::mt19937_64& random, std::int64_t low) {
  switch (pick(random, 0, 5)) {
    case 0:
      return pick(random, low, 3);
    case 1:
      return pick(random, kComponent - 2, kComponent);
    case 2:
      return pick(random, 9990, 10010);
    default:
      return pick(random, 100, 100000);
  }
}

Reference random_reference(std::mt19937_64& random, bool gaps) {
  Reference model;
  const std::int64_t count = pick(random, 3, 11);
  // Capacities of one facility mostly share a scale, so that every level can bind.
  const bool mixed = pick(random, 0, 2) == 0;
  for (std::int64_t index = 0; index < count; ++index) {
    RefDomain domain;
    domain.id = "d." + std::to_string(index);
    if (index > 0 && pick(random, 0, 9) < 8) {
      domain.parent = static_cast<std::size_t>(pick(random, std::max<std::int64_t>(0, index - 4),
                                                    index - 1));
    }
    domain.usable = mixed ? quantity(random, 0) : pick(random, 5000, 50000);
    if (pick(random, 0, 2) == 0) {
      domain.derate = static_cast<std::int32_t>(pick(random, 0, 3) == 0 ? pick(random, 0, 1)
                                                                       : pick(random, 3000, 9999));
    }
    domain.reserve_mode = pick(random, 0, 1) == 0 ? 0 : static_cast<int>(pick(random, 1, 3));
    if (domain.reserve_mode == 1 || domain.reserve_mode == 3) {
      domain.reserve_absolute = mixed ? quantity(random, 0) : pick(random, 0, 9000);
    }
    if (domain.reserve_mode == 2 || domain.reserve_mode == 3) {
      domain.reserve_ratio = static_cast<std::int32_t>(pick(random, 1, 4000));
    }
    const std::int64_t state = pick(random, 0, 14);
    if (state == 0) {
      domain.unavailable = true;
    } else if (state == 1) {
      domain.degraded = true;
      domain.degradation = static_cast<std::int32_t>(pick(random, 0, 9999));
    }
    if (gaps && pick(random, 0, 9) == 0) {
      domain.evidence = static_cast<int>(pick(random, 1, 3));
    }
    model.domains.push_back(domain);
  }
  const std::int64_t loads = pick(random, 0, 7);
  for (std::int64_t index = 0; index < loads; ++index) {
    RefLoad load;
    load.id = "l." + std::to_string(index);
    load.domain = static_cast<std::size_t>(pick(random, 0, count - 1));
    load.is_protected = pick(random, 0, 2) == 0;
    load.milliwatts = mixed ? quantity(random, 1) : pick(random, 1, 4000);
    model.loads.push_back(load);
  }
  // Members anywhere in the forest, on several levels, as long as they are independent.
  for (int attempt = 0; attempt < 4; ++attempt) {
    RefGroup group;
    group.id = "g." + std::to_string(model.groups.size());
    const std::size_t wanted = static_cast<std::size_t>(pick(random, 2, 5));
    for (int draw = 0; draw < 12 && group.members.size() < wanted; ++draw) {
      const std::size_t member = static_cast<std::size_t>(pick(random, 0, count - 1));
      bool free = model.group_of(member) == nullptr;
      for (const std::size_t other : group.members) {
        free = free && !model.lies_under(member, other) && !model.lies_under(other, member);
      }
      if (free) {
        group.members.push_back(member);
      }
    }
    if (group.members.size() < 2) {
      continue;
    }
    std::sort(group.members.begin(), group.members.end(),
              [&model](std::size_t left, std::size_t right) {
                return model.domains[left].id < model.domains[right].id;
              });
    group.tolerance = static_cast<std::uint32_t>(
        pick(random, 0, static_cast<std::int64_t>(group.members.size()) - 1));
    model.groups.push_back(group);
  }
  return model;
}

LoadRecord record_of(const Reference& model, const RefLoad& load) {
  LoadRecord record = make_load(load.id, model.domains[load.domain].id, 1,
                                load.is_protected ? LoadClass::Protected : LoadClass::Committed);
  record.load = Power(load.milliwatts);
  return record;
}

void build(const Reference& model, Facility& facility) {
  for (const RefDomain& reference : model.domains) {
    DomainBuilder builder(reference.id);
    builder.derate_bp(reference.derate);
    if (reference.parent.has_value()) {
      builder.parent(model.domains[*reference.parent].id);
    }
    if (reference.unavailable) {
      builder.unavailable(StateCause::Fault);
    } else if (reference.degraded) {
      builder.degraded(StateCause::Fault, reference.degradation);
    }
    if (reference.evidence == 1) {
      builder.no_evidence();
    } else if (reference.evidence == 2) {
      builder.evidence(Tick(kInstant + 1), Tick(kInstant + 9));
    } else if (reference.evidence == 3) {
      builder.evidence(Tick(0), Tick(kInstant));
    } else {
      builder.evidence(Tick(kInstant), Tick(kInstant + 1));
    }
    PowerDomain domain = builder.build();
    domain.nominal_capacity = Power(reference.usable);
    domain.usable_capacity = Power(reference.usable);
    domain.reserve.mode = static_cast<ReservePolicy::Mode>(reference.reserve_mode);
    domain.reserve.absolute = Power(reference.reserve_absolute);
    domain.reserve.ratio = PC_REQUIRE_OK(Ratio::from_basis_points(reference.reserve_ratio));
    facility.add_domain(domain);
  }
  for (const RefLoad& load : model.loads) {
    facility.add_load(record_of(model, load));
  }
  for (const RefGroup& reference : model.groups) {
    std::vector<std::string> members;
    for (const std::size_t member : reference.members) {
      members.push_back(model.domains[member].id);
    }
    facility.add_group(make_group(reference.id, members, reference.tolerance));
  }
}

DomainId domain_id(const std::string& name) { return PC_REQUIRE_OK(DomainId::parse(name, 128)); }

}  // namespace

PC_TEST(model, states_and_assessments_equal_the_reference) {
  for (std::uint64_t round = 0; round < kRounds; ++round) {
    std::mt19937_64 random(round * 977 + 11);
    const Reference model = random_reference(random, round % 2 == 0);
    Facility facility;
    build(model, facility);
    const auto state = facility.state();
    std::int64_t roots = 0;
    for (std::size_t index = 0; index < model.domains.size(); ++index) {
      const std::string where = "round " + std::to_string(round) + " " + model.domains[index].id;
      const DomainId id = domain_id(model.domains[index].id);
      const RefStages expected = model.stages(index);
      const CapacityDerivation* derivation = state->derivation_of(id);
      PC_CHECK_MSG(derivation != nullptr, where);
      if (derivation == nullptr) {
        continue;
      }
      PC_CHECK_MSG(derivation->safe_capacity.milliwatts() == expected.safe &&
                       derivation->protected_load.milliwatts() == expected.protected_load &&
                       derivation->carryable_capacity.milliwatts() == expected.carryable &&
                       derivation->committed_load.milliwatts() == expected.committed &&
                       derivation->allocatable_headroom.milliwatts() == expected.allocatable,
                   where);
      if (!model.domains[index].parent.has_value()) {
        roots += expected.protected_load + expected.committed;
      }

      const RefPath limit = model.assess(index);
      const DomainAssessment assessment = facility.assess(model.domains[index].id, Tick(kInstant));
      PC_CHECK_MSG(assessment.known == limit.known, where);
      if (assessment.known != limit.known) {
        continue;
      }
      if (!limit.known) {
        PC_CHECK_MSG(assessment.reason == limit.reason, where);
        PC_CHECK_MSG(!assessment.derivation.has_value() &&
                         !assessment.effective_allocatable_headroom.has_value(),
                     where);
        continue;
      }
      PC_CHECK_MSG(assessment.reason == derivation->reason, where);
      PC_CHECK_MSG(assessment.effective_allocatable_headroom->milliwatts() == limit.headroom, where);
      PC_CHECK_MSG(assessment.bottleneck_headroom->milliwatts() == limit.headroom, where);
      PC_CHECK_MSG(assessment.bottleneck->value() == model.domains[limit.bottleneck].id, where);
      const std::vector<std::size_t> path = model.path(index);
      PC_CHECK_MSG(assessment.path.size() == path.size(), where);
      for (std::size_t step = 0; step < assessment.path.size() && step < path.size(); ++step) {
        const RefGroup* group = model.group_of(path[step]);
        const PathNode& node = assessment.path[step];
        PC_CHECK_MSG(node.domain.value() == model.domains[path[step]].id && node.depth == step,
                     where);
        PC_CHECK_MSG(node.group_effective_headroom.has_value() == (group != nullptr), where);
        if (group != nullptr && node.group_effective_headroom.has_value()) {
          PC_CHECK_MSG(node.group_effective_headroom->milliwatts() == model.answer(*group).effective,
                       where);
        }
      }
    }
    std::int64_t total = 0;
    for (const RefLoad& load : model.loads) {
      total += load.milliwatts;
    }
    PC_CHECK_EQ(total, roots);
    for (const RefGroup& reference : model.groups) {
      const std::string where = "round " + std::to_string(round) + " " + reference.id;
      const RefGroupAnswer expected = model.answer(reference);
      const GroupDerivation* group =
          state->group_derivation_of(PC_REQUIRE_OK(GroupId::parse(reference.id, 128)));
      PC_CHECK_MSG(group != nullptr, where);
      if (group == nullptr) {
        continue;
      }
      PC_CHECK_MSG(group->raw_headroom.milliwatts() == expected.raw, where);
      PC_CHECK_MSG(group->effective_headroom.milliwatts() == expected.effective, where);
      PC_CHECK_MSG(group->shared_upstream_headroom.has_value() == expected.shared.has_value(), where);
      if (expected.shared.has_value() && group->shared_upstream_limiter.has_value()) {
        PC_CHECK_MSG(group->shared_upstream_headroom->milliwatts() == *expected.shared, where);
        PC_CHECK_MSG(state->derivation_of(*group->shared_upstream_limiter)
                             ->allocatable_headroom.milliwatts() == *expected.shared,
                     where);
      }
      const bool limits = expected.shared.has_value() && *expected.shared < expected.raw;
      PC_CHECK_MSG((group->reason == ReasonCode::SharedUpstreamLimits) == limits, where);
    }
  }
}

PC_TEST(model, a_batch_equals_its_accepted_candidates_committed_one_after_another) {
  std::size_t admitted = 0;
  std::size_t refused_for_headroom = 0;
  for (std::uint64_t round = 0; round < kRounds; ++round) {
    std::mt19937_64 random(round * 7919 + 3);
    const Reference model = random_reference(random, round % 5 == 0);
    Facility facility;
    build(model, facility);

    // The candidates aim at the exact headroom that the reference sees at their turn.
    Reference projected = model;
    std::vector<CandidateLoad> batch;
    std::vector<RefVerdict> expected;
    for (int index = 0; index < 6; ++index) {
      RefLoad load;
      load.id = "c." + std::to_string(index);
      load.domain = static_cast<std::size_t>(
          pick(random, 0, static_cast<std::int64_t>(model.domains.size()) - 1));
      load.is_protected = pick(random, 0, 2) == 0;
      const RefPath limit = projected.assess(load.domain);
      const std::int64_t headroom = limit.known ? limit.headroom : 0;
      const std::int64_t aim = pick(random, 0, 5);
      load.milliwatts = aim == 0   ? headroom
                        : aim == 1 ? headroom + 1
                        : aim == 2 ? quantity(random, 1)
                                   : headroom / pick(random, 2, 4);
      load.milliwatts = std::clamp<std::int64_t>(load.milliwatts, 1, kComponent);
      expected.push_back(projected.evaluate(load));
      if (expected.back().verdict == CandidateVerdict::Admissible) {
        projected.loads.push_back(load);
        ++admitted;
      } else if (expected.back().reason == ReasonCode::InsufficientHeadroom) {
        ++refused_for_headroom;
      }
      CandidateLoad proposal;
      const LoadRecord record = record_of(model, load);
      proposal.id = record.id;
      proposal.domain = record.domain;
      proposal.load_class = record.load_class;
      proposal.load = record.load;
      batch.push_back(proposal);
    }

    EvaluationContext context;
    context.as_of = Tick(kInstant);
    context.expected_generation = facility.generation();
    const auto results = PC_REQUIRE_OK(facility.engine().evaluate_batch(batch, context));
    PC_CHECK_EQ(results.size(), batch.size());
    for (std::size_t index = 0; index < results.size() && index < expected.size(); ++index) {
      const CandidateEvaluation& actual = results[index];
      const RefVerdict& wanted = expected[index];
      const std::string where = "round " + std::to_string(round) + " candidate " +
                                std::to_string(index) + ": " + actual.explanation;
      PC_CHECK_MSG(actual.verdict == wanted.verdict, where);
      PC_CHECK_MSG(actual.reason == wanted.reason, where);
      PC_CHECK_MSG(actual.requested == batch[index].load, where);
      if (wanted.bottleneck.has_value()) {
        PC_CHECK_MSG(actual.bottleneck.has_value() &&
                         actual.bottleneck->value() == model.domains[*wanted.bottleneck].id,
                     where);
        PC_CHECK_MSG(actual.redundancy_limited == wanted.group_limited, where);
      }
      if (wanted.remaining.has_value()) {
        PC_CHECK_MSG(actual.remaining_at_bottleneck.has_value() &&
                         actual.remaining_at_bottleneck->milliwatts() == *wanted.remaining,
                     where + " remaining " + std::to_string(*wanted.remaining));
      }
      // What the library itself reports once the accepted candidate is committed.
      if (round % 10 == 0 && actual.verdict == CandidateVerdict::Admissible) {
        LoadRecord record = make_load("x", "x", 1, actual.load_class);
        record.id = actual.id;
        record.domain = actual.domain;
        record.load = actual.requested;
        facility.add_load(record);
        const DomainAssessment after = facility.assess(actual.domain.value(), Tick(kInstant));
        PC_CHECK_MSG(after.known && after.bottleneck_headroom == actual.remaining_at_bottleneck,
                     where + " after its commit");
      }
    }
  }
  // The rounds reached both sides of the comparison.
  PC_CHECK(admitted > kRounds);
  PC_CHECK(refused_for_headroom > kRounds / 2);
}

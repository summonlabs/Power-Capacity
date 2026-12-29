// The derivation table, the reason precedence and the redundancy arithmetic of README,
// held against arithmetic written out here from its text.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "power_capacity/capacity.hpp"
#include "power_capacity/state.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::make_group;

namespace {

constexpr std::int64_t kComponent = 100'000'000'000'000;
constexpr std::int64_t kAggregate = 1'000'000'000'000'000;

struct StateChoice {
  OperationalState state;
  StateCause cause;
  std::int32_t degradation;
  ReasonCode reason;
};

struct ReserveChoice {
  ReservePolicy::Mode mode;
  std::int64_t absolute;
  std::int32_t ratio;
};

/// floor(value * ratio); the product of two bounded values stays below 2^63.
std::int64_t scaled(std::int64_t value, std::int32_t basis_points) {
  return value * basis_points / 10000;
}

ReasonCode expected_reason(const StateChoice& state, bool committed, bool is_protected, bool reserve,
                           bool derate, bool nameplate) {
  if (state.state == OperationalState::Unavailable) {
    return state.reason;
  }
  if (committed) {
    return ReasonCode::CommittedLoadExceedsCapacity;
  }
  if (is_protected) {
    return ReasonCode::ProtectedLoadExceedsCapacity;
  }
  if (reserve) {
    return ReasonCode::ReserveExceedsCapacity;
  }
  if (state.state == OperationalState::Degraded) {
    return state.reason;
  }
  if (derate) {
    return ReasonCode::DerateRemovesCapacity;
  }
  return nameplate ? ReasonCode::ZeroNameplateCapacity : ReasonCode::Ok;
}

}  // namespace

PC_TEST(derivation, every_stage_and_every_reason_follow_the_table) {
  const std::vector<StateChoice> states = {
      {OperationalState::Available, StateCause::None, 10000, ReasonCode::Ok},
      {OperationalState::Degraded, StateCause::Maintenance, 9999,
       ReasonCode::DomainDegradedMaintenance},
      {OperationalState::Degraded, StateCause::Fault, 3333, ReasonCode::DomainDegradedFault},
      {OperationalState::Degraded, StateCause::EvidenceUnknown, 0,
       ReasonCode::DomainDegradedEvidenceUnknown},
      {OperationalState::Unavailable, StateCause::Maintenance, 10000,
       ReasonCode::DomainUnavailableMaintenance},
      {OperationalState::Unavailable, StateCause::Fault, 10000, ReasonCode::DomainUnavailableFault},
      {OperationalState::Unavailable, StateCause::Decommissioned, 10000,
       ReasonCode::DomainUnavailableDecommissioned},
      {OperationalState::Unavailable, StateCause::EvidenceUnknown, 10000,
       ReasonCode::DomainUnavailableUnknown},
  };
  const std::vector<ReserveChoice> reserves = {
      {ReservePolicy::Mode::None, 0, 0},
      {ReservePolicy::Mode::Absolute, 0, 0},
      {ReservePolicy::Mode::Absolute, 7, 0},
      {ReservePolicy::Mode::Absolute, kComponent, 0},
      {ReservePolicy::Mode::Ratio, 0, 1},
      {ReservePolicy::Mode::Ratio, 0, 3333},
      {ReservePolicy::Mode::Ratio, 0, 10000},
      {ReservePolicy::Mode::GreaterOfAbsoluteAndRatio, 0, 1},
      {ReservePolicy::Mode::GreaterOfAbsoluteAndRatio, 3333, 3333},
      {ReservePolicy::Mode::GreaterOfAbsoluteAndRatio, 40'000'000'000'000, 5000},
  };
  const std::vector<std::int64_t> usables = {0, 1, 2, 9999, 10000, 10001, kComponent - 1, kComponent};
  const std::vector<std::int32_t> derates = {0, 1, 3333, 9999, 10000};
  const ResourceLimits limits = ResourceLimits::defaults();

  std::set<ReasonCode> seen;
  for (const StateChoice& state : states) {
    for (const ReserveChoice& reserve : reserves) {
      for (const std::int64_t usable : usables) {
        for (const std::int32_t derate : derates) {
          PowerDomain domain = DomainBuilder("pdu.a").build();
          domain.nominal_capacity = Power(usable);
          domain.usable_capacity = Power(usable);
          domain.derate_ratio = PC_REQUIRE_OK(Ratio::from_basis_points(derate));
          domain.state = state.state;
          domain.state_cause = state.cause;
          domain.degradation_ratio = PC_REQUIRE_OK(Ratio::from_basis_points(state.degradation));
          domain.reserve.mode = reserve.mode;
          domain.reserve.absolute = Power(reserve.absolute);
          domain.reserve.ratio = PC_REQUIRE_OK(Ratio::from_basis_points(reserve.ratio));
          PC_CHECK(validate_domain(domain, limits).ok());

          const std::int64_t derated = scaled(usable, derate);
          const std::int64_t operational = state.state == OperationalState::Unavailable
                                               ? 0
                                               : scaled(derated, state.degradation);
          std::int64_t held = reserve.absolute;
          if (reserve.mode == ReservePolicy::Mode::Ratio ||
              reserve.mode == ReservePolicy::Mode::GreaterOfAbsoluteAndRatio) {
            held = std::max(held, scaled(operational, reserve.ratio));
          }
          const std::int64_t safe = std::max<std::int64_t>(0, operational - held);
          const std::vector<std::int64_t> protected_loads = {0, 1, safe, safe + 1};
          for (const std::int64_t protected_load : protected_loads) {
            const std::int64_t carryable = std::max<std::int64_t>(0, safe - protected_load);
            const std::vector<std::int64_t> committed_loads = {0, 1, carryable, carryable + 1};
            for (const std::int64_t committed : committed_loads) {
              const Result<CapacityDerivation> result = derive_domain_capacity(
                  domain, Power(protected_load), Power(committed), limits);
              PC_CHECK(result.ok());
              if (!result.ok()) {
                continue;
              }
              const CapacityDerivation& derivation = result.value();
              const bool loaded = protected_load != 0 || committed != 0;
              const bool as_stated =
                  derivation.nominal.milliwatts() == usable &&
                  derivation.usable.milliwatts() == usable &&
                  derivation.derated.milliwatts() == derated &&
                  derivation.operational.milliwatts() == operational &&
                  derivation.reserve.milliwatts() == held &&
                  derivation.safe_capacity.milliwatts() == safe &&
                  derivation.protected_load.milliwatts() == protected_load &&
                  derivation.carryable_capacity.milliwatts() == carryable &&
                  derivation.committed_load.milliwatts() == committed &&
                  derivation.allocatable_headroom.milliwatts() ==
                      std::max<std::int64_t>(0, carryable - committed) &&
                  derivation.reserve_clamped == (held > operational) &&
                  derivation.protected_clamped == (protected_load > safe) &&
                  derivation.committed_clamped == (committed > carryable) &&
                  derivation.degraded == (state.state == OperationalState::Degraded) &&
                  derivation.load_on_unavailable ==
                      (state.state == OperationalState::Unavailable && loaded);
              const std::string input =
                  "usable " + std::to_string(usable) + " derate " + std::to_string(derate) +
                  " degradation " + std::to_string(state.degradation) + " reserve " +
                  std::to_string(reserve.absolute) + "/" + std::to_string(reserve.ratio) +
                  " protected " + std::to_string(protected_load) + " committed " +
                  std::to_string(committed);
              PC_CHECK_MSG(as_stated, input);
              PC_CHECK_MSG(derivation.reason ==
                               expected_reason(state, committed > carryable, protected_load > safe,
                                               held > operational, derated == 0 && usable != 0,
                                               usable == 0),
                           input + " reason " + to_string(derivation.reason));
              seen.insert(derivation.reason);
            }
          }
        }
      }
    }
  }
  // Every reason of the documented order occurred.
  PC_CHECK_EQ(seen.size(), std::size_t{13});
}

PC_TEST(derivation, a_rollup_at_the_aggregate_bound_is_the_last_one_accepted) {
  const PowerDomain domain = DomainBuilder("pdu.a").nominal_watts(1000).usable_watts(1000).build();
  const ResourceLimits limits = ResourceLimits::defaults();
  PC_CHECK(derive_domain_capacity(domain, Power(kAggregate), Power(kAggregate), limits).ok());
  PC_REQUIRE_STATUS(derive_domain_capacity(domain, Power(kAggregate + 1), Power(0), limits),
                    StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(derive_domain_capacity(domain, Power(0), Power(kAggregate + 1), limits),
                    StatusCode::LimitExceeded);
}

PC_TEST(derivation, group_arithmetic_equals_the_worst_tolerated_failure_set) {
  std::mt19937_64 random(2260401);
  for (int round = 0; round < 60; ++round) {
    for (std::size_t count = 2; count <= 8; ++count) {
      for (std::uint32_t tolerance = 0; tolerance < count; ++tolerance) {
        std::vector<GroupMemberView> members;
        std::vector<std::string> names;
        std::int64_t load = 0;
        std::size_t unavailable = 0;
        for (std::size_t index = 0; index < count; ++index) {
          names.push_back("m." + std::to_string(index));
          GroupMemberView view;
          view.domain = PC_REQUIRE_OK(DomainId::parse(names.back(), 128));
          view.unavailable = random() % 6 == 0;
          const std::uint64_t kind = random() % 4;
          const std::int64_t value = kind == 0 ? 0
                                     : kind == 1 ? kComponent
                                                 : static_cast<std::int64_t>(random() % 1000);
          view.carryable = Power(view.unavailable ? 0 : value);
          view.committed = Power(static_cast<std::int64_t>(random() % 700));
          load += view.committed.milliwatts();
          unavailable += view.unavailable ? 1U : 0U;
          members.push_back(view);
        }
        // What survives the worst set of failures that contains the members already lost and
        // is not larger than the tolerance.
        std::int64_t total = 0;
        for (const GroupMemberView& view : members) {
          total += view.carryable.milliwatts();
        }
        std::int64_t worst = total;
        for (std::uint32_t mask = 0; mask < (std::uint32_t{1} << count); ++mask) {
          std::size_t failed = 0;
          std::int64_t surviving = 0;
          bool contains_lost = true;
          for (std::size_t index = 0; index < count; ++index) {
            if ((mask >> index & 1U) != 0) {
              ++failed;
            } else {
              surviving += members[index].carryable.milliwatts();
              contains_lost = contains_lost && !members[index].unavailable;
            }
          }
          if (contains_lost && failed <= tolerance) {
            worst = std::min(worst, surviving);
          }
        }
        const Result<GroupDerivation> result = derive_group_capacity(
            make_group("group.g", names, tolerance), members, ResourceLimits::defaults());
        PC_CHECK(result.ok());
        if (!result.ok()) {
          continue;
        }
        const GroupDerivation& group = result.value();
        const bool exceeded = unavailable > tolerance;
        const bool at_limit = tolerance > 0 && unavailable == tolerance;
        const std::int64_t raw =
            exceeded || at_limit ? 0 : std::max<std::int64_t>(0, worst - load);
        const std::string input = "members " + std::to_string(count) + " tolerance " +
                                  std::to_string(tolerance) + " unavailable " +
                                  std::to_string(unavailable);
        if (!exceeded) {
          PC_CHECK_MSG(group.survivable_capacity.milliwatts() == worst, input);
        }
        PC_CHECK_MSG(group.raw_headroom.milliwatts() == raw, input);
        PC_CHECK_MSG(group.effective_headroom.milliwatts() == raw, input);
        PC_CHECK_MSG(group.group_load.milliwatts() == load, input);
        PC_CHECK_MSG(group.member_carryable_total.milliwatts() == total, input);
        PC_CHECK_MSG(group.physical_headroom.milliwatts() ==
                         std::max<std::int64_t>(0, total - load),
                     input);
        PC_CHECK_MSG(group.unavailable_members == unavailable, input);
        PC_CHECK_MSG(group.tolerance_exceeded == exceeded, input);
        PC_CHECK_MSG(group.reason == (exceeded   ? ReasonCode::RedundancyToleranceExceeded
                                      : at_limit ? ReasonCode::RedundancyToleranceAtLimit
                                                 : ReasonCode::Ok),
                     input);
      }
    }
  }
}

PC_TEST(derivation, a_group_class_outside_its_vocabulary_is_refused) {
  RedundancyGroup group = make_group("group.g", {"ups.a", "ups.b"}, 1);
  for (int value = 0; value <= 7; ++value) {
    group.declared_class = static_cast<RedundancyClass>(value);
    PC_CHECK(validate_group(group, ResourceLimits::defaults()).ok());
  }
  group.declared_class = static_cast<RedundancyClass>(8);
  PC_REQUIRE_STATUS(validate_group(group, ResourceLimits::defaults()), StatusCode::InvalidArgument);
  group.declared_class = static_cast<RedundancyClass>(200);
  PC_REQUIRE_STATUS(validate_group(group, ResourceLimits::defaults()), StatusCode::InvalidArgument);
}

PC_TEST(derivation, a_new_group_label_is_utf8_and_a_stored_one_stays_readable) {
  RedundancyGroup group = make_group("group.g", {"ups.a", "ups.b"}, 1);
  group.label = "Gr\xC3\xBC" "ppe";
  PC_CHECK(validate_group(group, ResourceLimits::defaults()).ok());
  group.label = "\xFF";
  PC_REQUIRE_STATUS(validate_group(group, ResourceLimits::defaults()), StatusCode::InvalidArgument);

  // Release 1.0.0 wrote such labels: a state that holds them still builds.
  CapacityContent content;
  content.store_identity = PC_REQUIRE_OK(StoreIdentity::from_components(1, 2));
  content.generation = Generation(1);
  for (const char* name : {"ups.a", "ups.b"}) {
    PowerDomain domain = DomainBuilder(name).nominal_watts(1000).usable_watts(1000).build();
    domain.label = "\xFF";
    content.domains.emplace(domain.id, domain);
  }
  LoadRecord load = pc_test::make_load("load.a", "ups.a", 1);
  load.label = "\xFF";
  content.loads.emplace(load.id, load);
  content.groups.emplace(group.id, group);
  const auto built = CapacityState::build(content, ResourceLimits::defaults());
  PC_CHECK_MSG(built.ok(), pc_test::describe(built.status()));
}

// What a domain, a load, a group and their evidence may declare: every rule of the README
// with every combination that breaks it, in the validators and at the entrance of the engine.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detail/serialization.hpp"
#include "power_capacity/engine.hpp"
#include "power_capacity/limits.hpp"
#include "power_capacity/load.hpp"
#include "power_capacity/power_domain.hpp"
#include "power_capacity/redundancy.hpp"
#include "power_capacity/units.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

// This program brings its own copy of the unit arithmetic, compiled the way a toolchain
// without a 128-bit product compiles it. Every header is included above this line.
#undef _M_X64
#undef _M_ARM64
#undef __SIZEOF_INT128__
#include "units.cpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::Facility;
using pc_test::make_group;
using pc_test::make_load;
using pc_test::TempDir;

namespace {

const ResourceLimits kLimits = ResourceLimits::defaults();
constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();

PowerDomain plain_domain(const std::string& id = "pdu.a") {
  return DomainBuilder(id).nominal_watts(1000).usable_watts(900).build();
}

Ratio points(std::int32_t basis_points) {
  return PC_REQUIRE_OK(Ratio::from_basis_points(basis_points));
}

EvidenceRef window(std::int64_t observed_at, std::int64_t valid_until) {
  EvidenceRef evidence;
  evidence.id = PC_REQUIRE_OK(EvidenceId::parse("ev.1"));
  evidence.source = PC_REQUIRE_OK(SourceId::parse("source.1"));
  evidence.observed_at = Tick(observed_at);
  evidence.valid_until = Tick(valid_until);
  return evidence;
}

RedundancyGroup plain_group() { return make_group("group.a", {"pdu.a", "pdu.b"}, 1); }

/// The names of an enumeration: all different, read back to the same value, and nothing else
/// is read at all.
template <typename Enum, typename Parse>
void check_names(const std::vector<std::string>& names, Parse parse) {
  std::set<std::string> seen;
  std::uint8_t number = 0;
  for (const std::string& name : names) {
    const Enum value = static_cast<Enum>(number);
    PC_CHECK_EQ(std::string(to_string(value)), name);
    PC_CHECK(seen.insert(name).second);
    const auto parsed = parse(std::string_view(name));
    PC_CHECK_MSG(parsed.ok(), name);
    if (parsed.ok()) {
      PC_CHECK(parsed.value() == value);
    }
    for (const std::string& similar :
         {name + " ", " " + name, name.substr(1), std::string(1, 'X') + name.substr(1),
          name + std::string(1, '\0')}) {
      PC_REQUIRE_STATUS(parse(std::string_view(similar)), StatusCode::InvalidArgument);
    }
    ++number;
  }
  PC_REQUIRE_STATUS(parse(std::string_view()), StatusCode::InvalidArgument);
  PC_REQUIRE_STATUS(parse(std::string_view("unknown")), StatusCode::InvalidArgument);
}

/// A store with the given domain, written with the library's own encoder.
void write_store(const std::filesystem::path& path, const PowerDomain& domain) {
  CapacityContent content;
  content.store_identity = PC_REQUIRE_OK(StoreIdentity::parse("0123456789abcdef0123456789abcdef"));
  content.generation = Generation(2);
  content.epoch = Epoch(1);
  content.incarnation = Incarnation(1);
  content.domains[domain.id] = domain;
  const detail::EncodedArtifact encoded =
      PC_REQUIRE_OK(detail::encode_artifact(content, ResourceLimits::defaults()));
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(reinterpret_cast<const char*>(encoded.bytes.data()),
               static_cast<std::streamsize>(encoded.bytes.size()));
  stream.close();
  PC_CHECK(!stream.fail());
}

}  // namespace

// ---------------------------------------------------------------------------
// Unit arithmetic without a 128-bit product
// ---------------------------------------------------------------------------

PC_TEST(declarations, the_portable_product_refuses_nothing_that_fits) {
  const std::uint64_t half = 0x8000000000000000ULL;
  const std::uint64_t all = std::numeric_limits<std::uint64_t>::max();
  PC_CHECK_EQ(PC_REQUIRE_OK(mul_div_floor(half, 4, 8)), half / 2);
  PC_CHECK_EQ(PC_REQUIRE_OK(mul_div_floor(all, all, all)), all);
  PC_CHECK_EQ(PC_REQUIRE_OK(mul_div_floor(all, all - 1, all)), all - 1);
  PC_CHECK_EQ(PC_REQUIRE_OK(mul_div_floor(all, 10000, 10001)), std::uint64_t{18444899583751176497ULL});
  PC_CHECK_EQ(PC_REQUIRE_OK(mul_div_floor(all, 9999, 10000)), std::uint64_t{18444899399302180659ULL});
  PC_CHECK_EQ(PC_REQUIRE_OK(mul_div_floor(0x100000001ULL, 0x100000001ULL, 0x200000000ULL)),
              std::uint64_t{0x80000001ULL});
  PC_REQUIRE_STATUS(mul_div_floor(all, 2, 1), StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(mul_div_floor(half, 2, 1), StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(mul_div_floor(1, 1, 0), StatusCode::InvalidArgument);
  // The largest power this type holds, at every ratio: whole ten thousandths and their rest.
  std::size_t wrong = 0;
  for (std::int32_t ratio = 0; ratio <= Ratio::scale; ++ratio) {
    const std::int64_t expected = kMax / 10000 * ratio + kMax % 10000 * ratio / 10000;
    const Result<Power> derated = apply_ratio(Power(kMax), points(ratio));
    wrong += derated.ok() && derated.value().milliwatts() == expected ? 0U : 1U;
  }
  PC_CHECK_EQ(wrong, std::size_t{0});
}

// ---------------------------------------------------------------------------
// Domains
// ---------------------------------------------------------------------------

PC_TEST(declarations, state_cause_and_degradation_agree_in_every_combination) {
  for (std::uint8_t state = 0; state < 3; ++state) {
    for (std::uint8_t cause = 0; cause < 5; ++cause) {
      for (const std::int32_t ratio : {0, 1, 9999, 10000}) {
        PowerDomain domain = plain_domain();
        domain.state = static_cast<OperationalState>(state);
        domain.state_cause = static_cast<StateCause>(cause);
        domain.degradation_ratio = points(ratio);
        const bool full = ratio == 10000;
        const bool allowed =
            domain.state == OperationalState::Available
                ? domain.state_cause == StateCause::None && full
            : domain.state == OperationalState::Degraded
                ? domain.state_cause != StateCause::None &&
                      domain.state_cause != StateCause::Decommissioned && !full
                : domain.state_cause != StateCause::None && full;
        const Status status = validate_domain(domain, kLimits);
        PC_CHECK_MSG(status.ok() == allowed,
                     std::string(to_string(domain.state)) + " " + to_string(domain.state_cause) +
                         " " + std::to_string(ratio) + ": " + status.to_string());
        if (!allowed) {
          PC_CHECK_EQ(status.code(), StatusCode::InvalidArgument);
        }
      }
    }
  }
}

PC_TEST(declarations, a_value_outside_an_enumeration_is_refused) {
  for (const std::uint8_t outside : {std::uint8_t{11}, std::uint8_t{128}, std::uint8_t{255}}) {
    PowerDomain domain = plain_domain();
    domain.kind = static_cast<DomainKind>(outside);
    PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
    domain = plain_domain();
    domain.state = static_cast<OperationalState>(outside);
    PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
    domain.state_cause = StateCause::Fault;
    PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
    domain = plain_domain();
    domain.state = OperationalState::Unavailable;
    domain.state_cause = static_cast<StateCause>(outside);
    PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
    domain = plain_domain();
    domain.reserve.mode = static_cast<ReservePolicy::Mode>(outside);
    PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
    LoadRecord load = make_load("load.a", "pdu.a", 10);
    load.load_class = static_cast<LoadClass>(outside);
    PC_REQUIRE_STATUS(validate_load(load, kLimits), StatusCode::InvalidArgument);
  }
}

PC_TEST(declarations, a_group_class_outside_the_enumeration_is_refused) {
  RedundancyGroup group = plain_group();
  PC_CHECK(validate_group(group, kLimits).ok());
  group.declared_class = static_cast<RedundancyClass>(8);
  PC_REQUIRE_STATUS(validate_group(group, kLimits), StatusCode::InvalidArgument);
  group.declared_class = static_cast<RedundancyClass>(255);
  PC_REQUIRE_STATUS(validate_group(group, kLimits), StatusCode::InvalidArgument);
}

PC_TEST(declarations, the_engine_refuses_an_unknown_value_and_keeps_its_state) {
  TempDir directory;
  Facility memory;
  Facility durable(directory.file("unknown.pcstore"));
  for (Facility* const facility : {&memory, &durable}) {
    facility->add_domain(plain_domain());
    const Generation before = facility->generation();
    LoadRecord load = make_load("load.a", "pdu.a", 10);
    load.load_class = static_cast<LoadClass>(7);
    PC_REQUIRE_STATUS(facility->engine().put_load(load, PresenceExpectation::MustNotExist,
                                                  facility->context()),
                      StatusCode::InvalidArgument);
    PowerDomain domain = plain_domain("pdu.b");
    domain.kind = static_cast<DomainKind>(200);
    PC_REQUIRE_STATUS(facility->engine().put_domain(domain, PresenceExpectation::MustNotExist,
                                                    facility->context()),
                      StatusCode::InvalidArgument);
    PC_CHECK_EQ(facility->generation(), before);
    PC_CHECK_EQ(facility->state()->load_count(), std::size_t{0});
    PC_CHECK_EQ(facility->state()->domain_count(), std::size_t{1});
  }
}

PC_TEST(declarations, a_reserve_states_exactly_one_intent) {
  const std::int64_t bound = kLimits.max_component_milliwatts;
  for (std::uint8_t mode = 0; mode < 4; ++mode) {
    for (const std::int64_t absolute :
         {kMin, std::int64_t{-1}, std::int64_t{0}, std::int64_t{1}, bound, bound + 1, kMax}) {
      for (const std::int32_t ratio : {0, 1, 10000}) {
        PowerDomain domain = plain_domain();
        domain.reserve.mode = static_cast<ReservePolicy::Mode>(mode);
        domain.reserve.absolute = Power(absolute);
        domain.reserve.ratio = points(ratio);
        std::optional<StatusCode> expected;
        switch (domain.reserve.mode) {
          case ReservePolicy::Mode::None:
            if (absolute != 0 || ratio != 0) {
              expected = StatusCode::InvalidArgument;
            }
            break;
          case ReservePolicy::Mode::Absolute:
            if (absolute < 0 || ratio != 0) {
              expected = StatusCode::InvalidArgument;
            } else if (absolute > bound) {
              expected = StatusCode::LimitExceeded;
            }
            break;
          case ReservePolicy::Mode::Ratio:
            if (absolute != 0 || ratio == 0) {
              expected = StatusCode::InvalidArgument;
            }
            break;
          case ReservePolicy::Mode::GreaterOfAbsoluteAndRatio:
            if (absolute < 0 || ratio == 0) {
              expected = StatusCode::InvalidArgument;
            } else if (absolute > bound) {
              expected = StatusCode::LimitExceeded;
            }
            break;
        }
        const Status status = validate_domain(domain, kLimits);
        PC_CHECK_MSG(status.code() == expected.value_or(StatusCode::Ok),
                     std::string(to_string(domain.reserve.mode)) + " " + std::to_string(absolute) +
                         " " + std::to_string(ratio) + ": " + status.to_string());
      }
    }
  }
}

PC_TEST(declarations, capacities_stay_between_zero_nominal_and_the_bound) {
  const std::int64_t bound = kLimits.max_component_milliwatts;
  const std::int64_t values[] = {kMin, -1, 0, 1, bound - 1, bound, bound + 1, kMax};
  for (const std::int64_t nominal : values) {
    for (const std::int64_t usable : values) {
      PowerDomain domain = plain_domain();
      domain.nominal_capacity = Power(nominal);
      domain.usable_capacity = Power(usable);
      const StatusCode expected = nominal < 0 || usable < 0 || usable > nominal
                                      ? StatusCode::InvalidArgument
                                  : nominal > bound ? StatusCode::LimitExceeded
                                                    : StatusCode::Ok;
      PC_CHECK_MSG(validate_domain(domain, kLimits).code() == expected,
                   std::to_string(nominal) + " and " + std::to_string(usable));
    }
  }
  PowerDomain nameless = plain_domain();
  nameless.id = DomainId();
  PC_REQUIRE_STATUS(validate_domain(nameless, kLimits), StatusCode::InvalidArgument);
  PowerDomain orphan = plain_domain();
  orphan.parent = DomainId();
  PC_REQUIRE_STATUS(validate_domain(orphan, kLimits), StatusCode::InvalidArgument);
}

PC_TEST(declarations, the_provenance_of_a_domain_is_bounded_and_well_formed) {
  PowerDomain domain = plain_domain();
  ResourceLimits limits = kLimits;
  limits.max_sources = 3;
  for (int source = 0; source < 3; ++source) {
    domain.source_generations[PC_REQUIRE_OK(SourceId::parse("source." + std::to_string(source)))] =
        Generation(std::numeric_limits<std::uint64_t>::max());
  }
  PC_CHECK(validate_domain(domain, limits).ok());
  domain.source_generations[PC_REQUIRE_OK(SourceId::parse("source.3"))] = Generation(1);
  PC_REQUIRE_STATUS(validate_domain(domain, limits), StatusCode::LimitExceeded);
  PC_CHECK(validate_domain(domain, kLimits).ok());
  domain.source_generations[SourceId()] = Generation(1);
  PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
}

// ---------------------------------------------------------------------------
// Labels
// ---------------------------------------------------------------------------

PC_TEST(declarations, a_new_record_carries_a_label_of_valid_utf8) {
  for (const char* const broken : {"\xff\xfe", "\xc0\xaf", "\xed\xa0\x80", "cut \xe2\x82"}) {
    PowerDomain domain = plain_domain();
    domain.label = broken;
    PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
    LoadRecord load = make_load("load.a", "pdu.a", 10);
    load.label = broken;
    PC_REQUIRE_STATUS(validate_load(load, kLimits), StatusCode::InvalidArgument);
    RedundancyGroup group = plain_group();
    group.label = broken;
    PC_REQUIRE_STATUS(validate_group(group, kLimits), StatusCode::InvalidArgument);
  }
  PowerDomain domain = plain_domain();
  domain.label = "Schaltraum \xc3\x96st \xe2\x80\x93 3";
  PC_CHECK(validate_domain(domain, kLimits).ok());
  domain.label = std::string(256, 'l');
  PC_CHECK(validate_domain(domain, kLimits).ok());
  domain.label += "l";
  PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::LimitExceeded);
}

PC_TEST(declarations, the_engine_takes_no_new_label_that_is_not_utf8) {
  Facility facility;
  facility.add_domain(plain_domain());
  facility.add_domain(plain_domain("pdu.b"));
  const Generation before = facility.generation();
  PowerDomain domain = plain_domain("pdu.c");
  domain.label = "\xff";
  PC_REQUIRE_STATUS(facility.engine().put_domain(domain, PresenceExpectation::MustNotExist,
                                                 facility.context()),
                    StatusCode::InvalidArgument);
  LoadRecord load = make_load("load.a", "pdu.a", 10);
  load.label = "\xc0\xaf";
  PC_REQUIRE_STATUS(facility.engine().put_load(load, PresenceExpectation::MustNotExist,
                                               facility.context()),
                    StatusCode::InvalidArgument);
  RedundancyGroup group = plain_group();
  group.label = "\xed\xa0\x80";
  PC_REQUIRE_STATUS(facility.engine().put_group(group, PresenceExpectation::MustNotExist,
                                                facility.context()),
                    StatusCode::InvalidArgument);
  PC_CHECK_EQ(facility.generation(), before);
}

PC_TEST(declarations, a_stored_label_of_release_1_0_0_stays_readable_and_changeable) {
  TempDir directory;
  const std::filesystem::path path = directory.file("old.pcstore");
  PowerDomain old = plain_domain("pdu.old");
  old.label = "R\xf6hre 3";  // Latin-1: release 1.0.0 took any byte above 0x7F
  write_store(path, old);
  for (int opening = 0; opening < 2; ++opening) {
    EngineOptions options;
    options.store_path = path;
    const Result<std::unique_ptr<CapacityEngine>> opened = CapacityEngine::open(options);
    PC_CHECK_MSG(opened.ok(), opened.status().to_string());
    if (!opened.ok()) {
      return;
    }
    CapacityEngine& engine = *opened.value();
    const EngineStatus status = PC_REQUIRE_OK(engine.status());
    RevalidationRequest request;
    request.as_of = Tick(5);
    request.epoch = status.epoch;
    request.incarnation = status.incarnation;
    PC_CHECK(engine.revalidate_recovered_state(request).ok());
    PC_CHECK_EQ(PC_REQUIRE_OK(engine.status()).domain_count, static_cast<std::size_t>(opening + 1));
    if (opening == 0) {
      MutationContext context;
      context.as_of = Tick(5);
      context.epoch = status.epoch;
      context.incarnation = status.incarnation;
      context.expected_generation = Generation(2);
      const Result<CommitResult> committed =
          engine.put_domain(plain_domain("pdu.new"), PresenceExpectation::MustNotExist, context);
      PC_CHECK_MSG(committed.ok(), committed.status().to_string());
    }
  }
}

// ---------------------------------------------------------------------------
// Loads, groups, evidence
// ---------------------------------------------------------------------------

PC_TEST(declarations, a_load_is_positive_bounded_and_granted_by_somebody) {
  const std::int64_t bound = kLimits.max_component_milliwatts;
  LoadRecord load = make_load("load.a", "pdu.a", 10);
  PC_CHECK(validate_load(load, kLimits).ok());
  for (const std::int64_t refused : {kMin, std::int64_t{-1}, std::int64_t{0}}) {
    load.load = Power(refused);
    PC_REQUIRE_STATUS(validate_load(load, kLimits), StatusCode::InvalidArgument);
  }
  for (const std::int64_t accepted : {std::int64_t{1}, bound}) {
    load.load = Power(accepted);
    PC_CHECK(validate_load(load, kLimits).ok());
  }
  for (const std::int64_t refused : {bound + 1, kMax}) {
    load.load = Power(refused);
    PC_REQUIRE_STATUS(validate_load(load, kLimits), StatusCode::LimitExceeded);
  }
  load = make_load("load.a", "pdu.a", 10);
  load.authority = AuthorityRef();
  PC_REQUIRE_STATUS(validate_load(load, kLimits), StatusCode::InvalidArgument);
  load = make_load("load.a", "pdu.a", 10);
  load.domain = DomainId();
  PC_REQUIRE_STATUS(validate_load(load, kLimits), StatusCode::InvalidArgument);
  load = make_load("load.a", "pdu.a", 10);
  load.id = LoadId();
  PC_REQUIRE_STATUS(validate_load(load, kLimits), StatusCode::InvalidArgument);
}

PC_TEST(declarations, evidence_has_an_origin_and_a_window_that_is_not_empty) {
  struct Case {
    std::int64_t observed_at;
    std::int64_t valid_until;
    bool allowed;
  };
  const Case cases[] = {{0, 1, true},        {0, 0, false},           {5, 5, false},
                        {5, 4, false},       {5, 6, true},            {-1, 5, false},
                        {kMin, kMax, false}, {0, kMax, true},         {kMax - 1, kMax, true},
                        {kMax, kMax, false}, {kMax, kMin, false},     {0, kMin, false},
                        {kMin, kMin, false}, {kMin, kMin + 1, false}, {0, -1, false}};
  for (const Case& item : cases) {
    const StatusCode expected = item.allowed ? StatusCode::Ok : StatusCode::InvalidArgument;
    const std::string shown =
        std::to_string(item.observed_at) + ".." + std::to_string(item.valid_until);
    PowerDomain domain = plain_domain();
    domain.evidence = window(item.observed_at, item.valid_until);
    PC_CHECK_MSG(validate_domain(domain, kLimits).code() == expected, shown);
    LoadRecord load = make_load("load.a", "pdu.a", 10);
    load.evidence = domain.evidence;
    PC_CHECK_MSG(validate_load(load, kLimits).code() == expected, shown);
    RedundancyGroup group = plain_group();
    group.evidence = domain.evidence;
    PC_CHECK_MSG(validate_group(group, kLimits).code() == expected, shown);
  }
  PowerDomain domain = plain_domain();
  domain.evidence = window(0, 10);
  domain.evidence->source = SourceId();
  PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
  domain.evidence = window(0, 10);
  domain.evidence->id = EvidenceId();
  PC_REQUIRE_STATUS(validate_domain(domain, kLimits), StatusCode::InvalidArgument);
  domain.evidence.reset();
  PC_CHECK(validate_domain(domain, kLimits).ok());
}

PC_TEST(declarations, a_group_has_sorted_members_and_tolerates_fewer_failures_than_it_has) {
  std::vector<std::string> names;
  for (int member = 0; member < 257; ++member) {
    names.push_back("pdu." + std::to_string(1000 + member));
  }
  const auto group_of = [&names](std::size_t members, std::uint32_t tolerance) {
    return make_group("group.a",
                      std::vector<std::string>(names.begin(),
                                               names.begin() + static_cast<std::ptrdiff_t>(members)),
                      tolerance);
  };
  PC_REQUIRE_STATUS(validate_group(group_of(0, 0), kLimits), StatusCode::InvalidArgument);
  PC_REQUIRE_STATUS(validate_group(group_of(1, 0), kLimits), StatusCode::InvalidArgument);
  PC_CHECK(validate_group(group_of(2, 0), kLimits).ok());
  PC_CHECK(validate_group(group_of(2, 1), kLimits).ok());
  PC_REQUIRE_STATUS(validate_group(group_of(2, 2), kLimits), StatusCode::InvalidArgument);
  PC_CHECK(validate_group(group_of(65, 64), kLimits).ok());
  PC_REQUIRE_STATUS(validate_group(group_of(66, 65), kLimits), StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(validate_group(group_of(66, std::numeric_limits<std::uint32_t>::max()), kLimits),
                    StatusCode::LimitExceeded);
  PC_CHECK(validate_group(group_of(256, 1), kLimits).ok());
  PC_REQUIRE_STATUS(validate_group(group_of(257, 1), kLimits), StatusCode::LimitExceeded);

  RedundancyGroup group = group_of(3, 1);
  std::swap(group.members[0], group.members[2]);
  PC_REQUIRE_STATUS(validate_group(group, kLimits), StatusCode::InvalidArgument);
  PC_CHECK(canonicalize_group_members(group.members).ok());
  PC_CHECK(validate_group(group, kLimits).ok());
  group.members[1] = group.members[0];
  PC_REQUIRE_STATUS(validate_group(group, kLimits), StatusCode::InvalidArgument);
  PC_REQUIRE_STATUS(canonicalize_group_members(group.members), StatusCode::DuplicateIdentity);
  group = group_of(3, 1);
  group.policy_authority = AuthorityRef();
  PC_REQUIRE_STATUS(validate_group(group, kLimits), StatusCode::InvalidArgument);
}

PC_TEST(declarations, the_names_of_every_enumeration_are_unique_and_read_back) {
  check_names<DomainKind>({"utility_feed", "transformer", "switchgear", "transfer_switch",
                           "generator", "ups_system", "ups_module", "busway", "pdu", "rack_pdu",
                           "other"},
                          [](std::string_view text) { return parse_domain_kind(text); });
  check_names<OperationalState>({"available", "degraded", "unavailable"},
                                [](std::string_view text) { return parse_operational_state(text); });
  check_names<StateCause>({"none", "maintenance", "fault", "evidence_unknown", "decommissioned"},
                          [](std::string_view text) { return parse_state_cause(text); });
  check_names<ReservePolicy::Mode>({"none", "absolute", "ratio", "greater_of_absolute_and_ratio"},
                                   [](std::string_view text) { return parse_reserve_mode(text); });
  check_names<LoadClass>({"committed", "protected"},
                         [](std::string_view text) { return parse_load_class(text); });
  check_names<RedundancyClass>({"unspecified", "n", "n_plus_one", "n_plus_two", "two_n",
                                "two_n_plus_one", "two_n_plus_two", "other"},
                               [](std::string_view text) { return parse_redundancy_class(text); });
}

// Containment, rollups and the invariants of a published state.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "power_capacity/state.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::Facility;
using pc_test::make_group;
using pc_test::make_load;

namespace {

DomainId domain_id(const std::string& name) { return PC_REQUIRE_OK(DomainId::parse(name, 128)); }

CapacityContent empty_content() {
  CapacityContent content;
  content.store_identity = PC_REQUIRE_OK(StoreIdentity::from_components(1, 2));
  content.generation = Generation(1);
  return content;
}

void add_domain(CapacityContent& content, const std::string& name, const std::string& parent = {}) {
  DomainBuilder builder(name);
  builder.nominal_watts(1000).usable_watts(1000);
  if (!parent.empty()) {
    builder.parent(parent);
  }
  const PowerDomain domain = builder.build();
  content.domains.emplace(domain.id, domain);
}

void add_load(CapacityContent& content, const std::string& name, const std::string& domain,
              std::int64_t milliwatts, LoadClass load_class) {
  LoadRecord load = make_load(name, domain, 1, load_class);
  load.load = Power(milliwatts);
  content.loads.emplace(load.id, load);
}

void add_group(CapacityContent& content, const RedundancyGroup& group) {
  content.groups.emplace(group.id, group);
}

StatusCode build_code(const CapacityContent& content,
                      const ResourceLimits& limits = ResourceLimits::defaults()) {
  return CapacityState::build(content, limits).status().code();
}

}  // namespace

PC_TEST(rollup, every_known_domain_names_its_children) {
  CapacityContent content = empty_content();
  add_domain(content, "root");
  add_domain(content, "b.leaf", "root");
  add_domain(content, "a.mid", "root");
  add_domain(content, "c.leaf", "a.mid");
  const auto state = PC_REQUIRE_OK(CapacityState::build(content, ResourceLimits::defaults()));
  const std::vector<DomainId>* children = state->children_of(domain_id("root"));
  PC_CHECK(children != nullptr);
  if (children != nullptr) {
    PC_CHECK((*children == std::vector<DomainId>{domain_id("a.mid"), domain_id("b.leaf")}));
  }
  // A null answer means that the domain is unknown; a leaf is known and has no children.
  for (const char* leaf : {"b.leaf", "c.leaf"}) {
    const std::vector<DomainId>* none = state->children_of(domain_id(leaf));
    PC_CHECK_MSG(none != nullptr, std::string(leaf) + " is reported as unknown");
    PC_CHECK(none == nullptr || none->empty());
  }
  PC_CHECK(state->children_of(domain_id("nowhere")) == nullptr);
}

PC_TEST(rollup, depth_is_accepted_up_to_its_bound_and_not_beyond) {
  ResourceLimits limits = ResourceLimits::defaults();
  for (const std::uint32_t bound : {std::uint32_t{0}, std::uint32_t{1}, std::uint32_t{5}}) {
    limits.max_tree_depth = bound;
    CapacityContent content = empty_content();
    // Names run against the depth, so that the walk does not meet the root first.
    std::string parent;
    for (std::uint32_t depth = 0; depth <= bound; ++depth) {
      const std::string name = "d." + std::to_string(9 - depth);
      add_domain(content, name, parent);
      parent = name;
    }
    const auto state = CapacityState::build(content, limits);
    PC_CHECK(state.ok());
    if (state.ok()) {
      PC_CHECK_EQ(state.value()->depth_of(domain_id(parent)), bound);
      PC_CHECK_EQ(state.value()->ancestry_of(domain_id(parent)).size(), std::size_t{bound} + 1);
    }
    add_domain(content, "below", parent);
    PC_CHECK_EQ(build_code(content, limits), StatusCode::LimitExceeded);
  }
}

PC_TEST(rollup, broken_containment_is_refused_with_its_own_status) {
  for (int length = 2; length <= 6; ++length) {
    CapacityContent content = empty_content();
    add_domain(content, "root");
    for (int index = 0; index < length; ++index) {
      add_domain(content, "ring." + std::to_string(index),
                 "ring." + std::to_string((index + 1) % length));
    }
    add_domain(content, "a.tail", "ring.0");
    PC_CHECK_EQ(build_code(content), StatusCode::InvariantViolation);
  }
  CapacityContent orphan = empty_content();
  add_domain(orphan, "pdu.a", "nowhere");
  PC_CHECK_EQ(build_code(orphan), StatusCode::NotFound);

  CapacityContent base = empty_content();
  add_domain(base, "pdu.a");
  add_domain(base, "pdu.b");
  add_load(base, "load.a", "pdu.a", 5, LoadClass::Committed);
  add_group(base, make_group("group.g", {"pdu.a", "pdu.b"}, 1));
  PC_CHECK_EQ(build_code(base), StatusCode::Ok);
  CapacityContent wrong = base;
  wrong.domains.at(domain_id("pdu.a")).id = domain_id("pdu.c");
  PC_CHECK_EQ(build_code(wrong), StatusCode::InvariantViolation);
  wrong = base;
  wrong.loads.begin()->second.id = PC_REQUIRE_OK(LoadId::parse("load.b", 128));
  PC_CHECK_EQ(build_code(wrong), StatusCode::InvariantViolation);
  wrong = base;
  wrong.groups.begin()->second.id = PC_REQUIRE_OK(GroupId::parse("group.h", 128));
  PC_CHECK_EQ(build_code(wrong), StatusCode::InvariantViolation);
}

PC_TEST(rollup, members_are_independent_across_every_generation_and_belong_to_one_group) {
  CapacityContent content = empty_content();
  add_domain(content, "root");
  add_domain(content, "mid", "root");
  add_domain(content, "low", "mid");
  add_domain(content, "leaf", "low");
  add_domain(content, "other", "root");
  for (const char* above : {"root", "mid", "low"}) {
    CapacityContent related = content;
    std::vector<std::string> members = {"leaf", above};
    if (members[1] < members[0]) {
      std::swap(members[0], members[1]);
    }
    add_group(related, make_group("group.g", members, 1));
    PC_CHECK_EQ(build_code(related), StatusCode::InvariantViolation);
  }
  CapacityContent separate = content;
  add_group(separate, make_group("group.g", {"leaf", "other"}, 1));
  PC_CHECK_EQ(build_code(separate), StatusCode::Ok);
  // A member of another group may lie above a member.
  add_domain(separate, "root.b");
  add_group(separate, make_group("group.h", {"root", "root.b"}, 1));
  PC_CHECK_EQ(build_code(separate), StatusCode::Ok);
  // Two groups with one member in common.
  add_group(separate, make_group("group.i", {"leaf", "root.b"}, 1));
  PC_CHECK_EQ(build_code(separate), StatusCode::Conflict);
}

PC_TEST(rollup, each_class_reaches_the_aggregate_bound_exactly_and_never_passes_it) {
  const ResourceLimits limits = ResourceLimits::defaults();
  for (const LoadClass load_class : {LoadClass::Committed, LoadClass::Protected}) {
    CapacityContent content = empty_content();
    add_domain(content, "root");
    add_domain(content, "a", "root");
    add_domain(content, "b", "root");
    for (int index = 0; index < 10; ++index) {
      add_load(content, "load." + std::to_string(index), index % 2 == 0 ? "a" : "b",
               limits.max_component_milliwatts, load_class);
    }
    const auto state = CapacityState::build(content, limits);
    PC_CHECK(state.ok());
    if (state.ok()) {
      const DomainId root = domain_id("root");
      const Power rolled_up = load_class == LoadClass::Committed
                                  ? state.value()->rolled_up_committed_of(root)
                                  : state.value()->rolled_up_protected_of(root);
      PC_CHECK_EQ(rolled_up.milliwatts(), limits.max_aggregate_milliwatts);
    }
    // One more milliwatt at the root itself, or below it, passes the bound.
    for (const char* place : {"root", "a"}) {
      CapacityContent above = content;
      add_load(above, "one.more", place, 1, load_class);
      PC_CHECK_EQ(build_code(above), StatusCode::LimitExceeded);
    }
  }
}

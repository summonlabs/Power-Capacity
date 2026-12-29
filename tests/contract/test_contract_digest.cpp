// The digest of an answer: every authoritative field of the answer and of the evidence
// on its path is in it, and nothing else.
//
// Within one session the state behind a generation never changes, so two answers that
// differ in one field come from two stores that differ in one field: copies of the same
// store, of the same generation, that went separate ways.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "detail/digest.hpp"
#include "detail/serialization.hpp"
#include "power_capacity/engine.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::make_group;
using pc_test::make_load;
using pc_test::TempDir;

namespace {

DomainId domain_id(const char* text) { return PC_REQUIRE_OK(DomainId::parse(text)); }

/// feed <- pdu.left <- rack, and pdu.right beside pdu.left in a group that tolerates no
/// loss, so that the group never binds before its member does.
CapacityContent model() {
  CapacityContent content;
  content.store_identity = PC_REQUIRE_OK(StoreIdentity::parse("0123456789abcdef00000000000000aa"));
  content.generation = Generation(9);
  content.epoch = Epoch(2);
  content.incarnation = Incarnation(5);
  for (const PowerDomain& domain :
       {DomainBuilder("feed").nominal_watts(9000).usable_watts(9000).build(),
        DomainBuilder("pdu.left").nominal_watts(900).usable_watts(900).parent("feed").build(),
        DomainBuilder("pdu.right").nominal_watts(900).usable_watts(900).parent("feed").build(),
        DomainBuilder("rack").nominal_watts(500).usable_watts(500).parent("pdu.left").build()}) {
    content.domains.emplace(domain.id, domain);
  }
  const LoadRecord load = make_load("load.a", "rack", 5);
  content.loads.emplace(load.id, load);
  const RedundancyGroup group = make_group("group", {"pdu.left", "pdu.right"}, 0);
  content.groups.emplace(group.id, group);
  return content;
}

class Copies {
 public:
  /// The answer a copy of the store with this content gives.
  DomainAssessment ask(const CapacityContent& content, const char* domain = "rack",
                       Tick as_of = Tick(50)) {
    const auto encoded = detail::encode_artifact(content, ResourceLimits::defaults());
    EngineOptions options;
    options.store_path = directory_.file("copy" + std::to_string(++number_) + ".pcstore");
    options.create_if_missing = false;
    options.read_only = true;
    std::ofstream out(*options.store_path, std::ios::binary);
    const std::vector<std::byte> bytes = PC_REQUIRE_OK(encoded).bytes;
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    out.close();
    auto opened = CapacityEngine::open(options);
    PC_CHECK_MSG(opened.ok(), opened.status().to_string());
    if (!opened.ok()) {
      return {};
    }
    RevalidationRequest request;
    request.as_of = as_of;
    request.epoch = content.epoch;
    request.incarnation = content.incarnation;
    PC_CHECK(opened.value()->revalidate_recovered_state(request).ok());
    CapacityQuery query;
    query.domain = domain_id(domain);
    query.as_of = as_of;
    return PC_REQUIRE_OK(opened.value()->assess(query));
  }

 private:
  TempDir directory_;
  int number_ = 0;
};

std::uint64_t digest_of(const std::function<void(detail::Digest64&)>& fill) {
  detail::Digest64 digest;
  fill(digest);
  return digest.value();
}

}  // namespace

PC_TEST(digest, the_function_is_the_published_fnv1a) {
  const auto raw = [](std::string_view text) {
    return digest_of([text](detail::Digest64& digest) {
      digest.update(std::as_bytes(std::span<const char>(text.data(), text.size())));
    });
  };
  PC_CHECK_EQ(raw(""), 0xCBF29CE484222325ull);
  PC_CHECK_EQ(raw("a"), 0xAF63DC4C8601EC8Cull);
  PC_CHECK_EQ(raw("foobar"), 0x85944171F73967E8ull);
  // Two texts never run together, and an empty one counts.
  const auto pair = [](std::string_view first, std::string_view second) {
    return digest_of([first, second](detail::Digest64& digest) {
      digest.update_text(first);
      digest.update_text(second);
    });
  };
  PC_CHECK_NE(pair("ab", "c"), pair("a", "bc"));
  PC_CHECK_NE(pair("", "a"), pair("a", ""));
  PC_CHECK_NE(digest_of([](detail::Digest64& d) { d.update_text(""); }),
              digest_of([](detail::Digest64&) {}));
}

PC_TEST(digest, the_same_answer_has_the_same_digest_in_every_session) {
  Copies copies;
  const DomainAssessment first = copies.ask(model());
  const DomainAssessment second = copies.ask(model());
  PC_CHECK(first.known);
  PC_CHECK(first.session != second.session);
  PC_CHECK_EQ(first.digest, second.digest);
}

PC_TEST(digest, every_change_of_the_answer_changes_the_digest) {
  struct Change {
    std::string field;
    std::function<void(CapacityContent&)> apply;
  };
  std::vector<Change> changes{
      {"identity",
       [](CapacityContent& c) {
         c.store_identity =
             PC_REQUIRE_OK(StoreIdentity::parse("0123456789abcdef00000000000000ab"));
       }},
      {"generation", [](CapacityContent& c) { c.generation = Generation(10); }},
      {"epoch", [](CapacityContent& c) { c.epoch = Epoch(3); }},
      {"incarnation", [](CapacityContent& c) { c.incarnation = Incarnation(6); }},
      {"committed load",
       [](CapacityContent& c) { c.loads.begin()->second.load = Power(5001); }},
      {"class of the load",
       [](CapacityContent& c) { c.loads.begin()->second.load_class = LoadClass::Protected; }},
      {"group of the path", [](CapacityContent& c) { c.groups.clear(); }},
      {"path", [](CapacityContent& c) { c.domains.at(domain_id("rack")).parent = domain_id("feed"); }}};
  for (const char* name : {"rack", "pdu.left", "feed"}) {
    const auto add = [&changes, name](const std::string& field,
                                      const std::function<void(PowerDomain&)>& apply) {
      changes.push_back(Change{std::string(name) + " " + field, [name, apply](CapacityContent& c) {
                                 apply(c.domains.at(domain_id(name)));
                               }});
    };
    add("nominal", [](PowerDomain& d) { d.nominal_capacity = Power(9'000'001); });
    add("usable", [](PowerDomain& d) { d.usable_capacity = Power(400'000); });
    add("derate", [](PowerDomain& d) { d.derate_ratio = PC_REQUIRE_OK(Ratio::from_basis_points(9999)); });
    add("reserve", [](PowerDomain& d) {
      d.reserve.mode = ReservePolicy::Mode::Absolute;
      d.reserve.absolute = Power(1);
    });
    add("degraded", [](PowerDomain& d) {
      d.state = OperationalState::Degraded;
      d.state_cause = StateCause::Fault;
      d.degradation_ratio = PC_REQUIRE_OK(Ratio::from_basis_points(9999));
    });
    add("unavailable", [](PowerDomain& d) {
      d.state = OperationalState::Unavailable;
      d.state_cause = StateCause::Fault;
    });
    add("unavailable for another cause", [](PowerDomain& d) {
      d.state = OperationalState::Unavailable;
      d.state_cause = StateCause::Maintenance;
    });
    add("evidence id", [](PowerDomain& d) { d.evidence->id = PC_REQUIRE_OK(EvidenceId::parse("e")); });
    add("evidence source",
        [](PowerDomain& d) { d.evidence->source = PC_REQUIRE_OK(SourceId::parse("s")); });
    add("observed_at", [](PowerDomain& d) { d.evidence->observed_at = Tick(1); });
    add("valid_until", [](PowerDomain& d) { d.evidence->valid_until = Tick(60); });
    add("revision", [](PowerDomain& d) { d.evidence->revision = Revision(2); });
    add("stale", [](PowerDomain& d) { d.evidence->valid_until = Tick(50); });
    add("not yet valid", [](PowerDomain& d) { d.evidence->observed_at = Tick(51); });
    add("without evidence", [](PowerDomain& d) { d.evidence.reset(); });
  }

  Copies copies;
  std::map<std::uint64_t, std::string> seen;
  seen.emplace(copies.ask(model()).digest, "nothing");
  seen.emplace(copies.ask(model(), "rack", Tick(51)).digest, "instant");
  seen.emplace(copies.ask(model(), "pdu.left").digest, "domain");
  PC_CHECK_EQ(seen.size(), std::size_t{3});
  for (const Change& change : changes) {
    CapacityContent content = model();
    change.apply(content);
    const DomainAssessment answer = copies.ask(content);
    const auto added = seen.emplace(answer.digest, change.field);
    PC_CHECK_MSG(added.second, change.field + " has the digest of " + added.first->second);
  }
}

PC_TEST(digest, the_source_generation_of_the_evidence_is_covered) {
  Copies copies;
  const DomainAssessment before = copies.ask(model());
  for (const char* name : {"rack", "pdu.left", "feed"}) {
    CapacityContent content = model();
    content.domains.at(domain_id(name)).evidence->source_generation = Generation(2);
    const DomainAssessment after = copies.ask(content);
    PC_CHECK(after.known);
    PC_CHECK_MSG(after.digest != before.digest, name);
  }
}

PC_TEST(digest, the_group_headroom_of_every_node_is_covered) {
  Copies copies;
  const DomainAssessment before = copies.ask(model());
  CapacityContent content = model();
  // The other member shrinks: the group of the node above can carry less, while the
  // member on the path still binds before its group.
  content.domains.at(domain_id("pdu.right")).usable_capacity = Power(800'000);
  const DomainAssessment after = copies.ask(content);
  PC_CHECK(before.known && after.known);
  PC_CHECK_EQ(before.path.size(), std::size_t{3});
  PC_CHECK_EQ(after.path.size(), std::size_t{3});
  if (before.path.size() == 3 && after.path.size() == 3) {
    PC_CHECK(before.path[1].group_effective_headroom != after.path[1].group_effective_headroom);
    PC_CHECK(before.path[1].effective_headroom == after.path[1].effective_headroom);
  }
  PC_CHECK_NE(before.digest, after.digest);
}

PC_TEST(digest, the_depth_of_an_unknown_answer_is_covered) {
  Copies copies;
  CapacityContent below = model();
  below.domains.at(domain_id("rack")).evidence.reset();
  CapacityContent root = below;
  root.domains.at(domain_id("rack")).parent.reset();
  const DomainAssessment first = copies.ask(below);
  const DomainAssessment second = copies.ask(root);
  PC_CHECK(!first.known && !second.known);
  PC_CHECK_EQ(first.depth, 2u);
  PC_CHECK_EQ(second.depth, 0u);
  PC_CHECK_NE(first.digest, second.digest);
}

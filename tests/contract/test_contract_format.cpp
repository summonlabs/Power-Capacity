// docs/artifact-format.md against the code. The bytes are written here a second time,
// from the document alone, and compared with what the encoder writes and what the
// decoder accepts.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "detail/serialization.hpp"
#include "power_capacity/state.hpp"
#include "power_capacity/store.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;

namespace {

using Bytes = std::vector<std::byte>;

constexpr std::size_t kHeader = 72;
constexpr std::size_t kFooter = 16;
constexpr std::size_t kSectionHead = 12;

/// CRC-32C bit by bit, so that the envelope written here does not lean on the library.
std::uint32_t plain_crc(std::span<const std::byte> data) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (const std::byte item : data) {
    crc ^= std::to_integer<std::uint32_t>(item);
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ ((crc & 1u) != 0u ? 0x82F63B78u : 0u);
    }
  }
  return ~crc;
}

void put(Bytes& bytes, std::uint64_t value, unsigned width) {
  for (unsigned index = 0; index < width; ++index) {
    bytes.push_back(static_cast<std::byte>((value >> (8u * index)) & 0xFFu));
  }
}

void put_at(Bytes& bytes, std::size_t offset, std::uint64_t value, unsigned width) {
  for (unsigned index = 0; index < width; ++index) {
    bytes[offset + index] = static_cast<std::byte>((value >> (8u * index)) & 0xFFu);
  }
}

void put_text(Bytes& bytes, std::string_view text) {
  for (const char character : text) {
    bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
  }
}

enum class Kind { Text, Identifier, Count, Flag, Choice, Ratio };

/// One primitive of the payload: where it stands and the greatest value the document
/// allows for it.
struct Field {
  std::string name;
  Kind kind;
  std::size_t offset;
  std::uint32_t top;
};

struct Section {
  Bytes bytes;
  std::vector<Field> fields;

  void note(const std::string& name, Kind kind, std::uint32_t top) {
    fields.push_back(Field{name, kind, bytes.size(), top});
  }
  void text(const std::string& name, const std::string& value, std::uint32_t bound) {
    note(name, Kind::Text, bound);
    put(bytes, value.size(), 4);
    put_text(bytes, value);
  }
  void identifier(const std::string& name, const std::string& value, std::uint32_t bound = 128) {
    note(name, Kind::Identifier, bound);
    put(bytes, value.size(), 4);
    put_text(bytes, value);
  }
  void count(const std::string& name, std::size_t value, std::uint32_t bound) {
    note(name, Kind::Count, bound);
    put(bytes, value, 4);
  }
  void flag(const std::string& name, bool value) {
    note(name, Kind::Flag, 1);
    put(bytes, value ? 1u : 0u, 1);
  }
  void choice(const std::string& name, std::uint8_t value, std::uint32_t top) {
    note(name, Kind::Choice, top);
    put(bytes, value, 1);
  }
  void ratio(const std::string& name, Ratio value) {
    note(name, Kind::Ratio, 10000);
    put(bytes, static_cast<std::uint64_t>(value.basis_points()), 4);
  }
  void number(std::int64_t value) { put(bytes, static_cast<std::uint64_t>(value), 8); }
  void ordinal(std::uint64_t value) { put(bytes, value, 8); }

  void evidence(const std::string& owner, const std::optional<EvidenceRef>& record) {
    flag(owner + " has_evidence", record.has_value());
    if (record.has_value()) {
      identifier(owner + " evidence id", record->id.value());
      identifier(owner + " evidence source", record->source.value());
      number(record->observed_at.value());
      number(record->valid_until.value());
      ordinal(record->revision.value());
      ordinal(record->source_generation.value());
    }
  }
  void sources(const std::string& owner, const std::map<SourceId, Generation>& generations) {
    count(owner + " source count", generations.size(), 4096);
    for (const auto& entry : generations) {
      identifier(owner + " source id", entry.first.value());
      ordinal(entry.second.value());
    }
  }
};

using Sections = std::array<Section, 6>;

Sections sections_of(const CapacityContent& content) {
  Sections all;
  Section& meta = all[0];
  meta.text("store identity", content.store_identity.to_hex(), 32);
  meta.text("created path", content.created_path, 4096);
  meta.ordinal(content.generation.value());
  meta.ordinal(content.epoch.value());
  meta.ordinal(content.incarnation.value());
  meta.number(content.created_at.value());
  meta.number(content.updated_at.value());
  meta.number(content.last_revalidated_at.value());

  Section& domains = all[1];
  domains.count("domain count", content.domains.size(), 200000);
  for (const auto& entry : content.domains) {
    const PowerDomain& domain = entry.second;
    domains.identifier("domain id", domain.id.value());
    domains.choice("domain kind", static_cast<std::uint8_t>(domain.kind), 10);
    domains.text("domain label", domain.label, 256);
    domains.flag("has_parent", domain.parent.has_value());
    if (domain.parent.has_value()) {
      domains.identifier("parent id", domain.parent->value());
    }
    domains.number(domain.nominal_capacity.milliwatts());
    domains.number(domain.usable_capacity.milliwatts());
    domains.ratio("derate ratio", domain.derate_ratio);
    domains.ratio("degradation ratio", domain.degradation_ratio);
    domains.choice("reserve mode", static_cast<std::uint8_t>(domain.reserve.mode), 3);
    domains.number(domain.reserve.absolute.milliwatts());
    domains.ratio("reserve ratio", domain.reserve.ratio);
    domains.choice("state", static_cast<std::uint8_t>(domain.state), 2);
    domains.choice("state cause", static_cast<std::uint8_t>(domain.state_cause), 4);
    domains.evidence("domain", domain.evidence);
    domains.sources("domain", domain.source_generations);
  }

  Section& loads = all[2];
  loads.count("load count", content.loads.size(), 500000);
  for (const auto& entry : content.loads) {
    const LoadRecord& load = entry.second;
    loads.identifier("load id", load.id.value());
    loads.identifier("load domain", load.domain.value());
    loads.choice("load class", static_cast<std::uint8_t>(load.load_class), 1);
    loads.number(load.load.milliwatts());
    loads.identifier("load authority", load.authority.value());
    loads.evidence("load", load.evidence);
    loads.text("load label", load.label, 256);
  }

  Section& groups = all[3];
  groups.count("group count", content.groups.size(), 100000);
  for (const auto& entry : content.groups) {
    const RedundancyGroup& group = entry.second;
    groups.identifier("group id", group.id.value());
    groups.choice("declared class", static_cast<std::uint8_t>(group.declared_class), 7);
    groups.count("member count", group.members.size(), 256);
    for (const DomainId& member : group.members) {
      groups.identifier("member", member.value());
    }
    put(groups.bytes, group.required_simultaneous_failures, 4);
    groups.evidence("group", group.evidence);
    groups.identifier("policy authority", group.policy_authority.value());
    groups.sources("group", group.source_generations);
    groups.text("group label", group.label, 256);
  }

  all[4].sources("store", content.source_generations);

  Section& applied = all[5];
  applied.count("applied count", content.applied_operations.size(), 256);
  for (const AppliedOperation& operation : content.applied_operations) {
    applied.identifier("idempotency key", operation.key.value(), 64);
    applied.ordinal(operation.generation.value());
  }
  return all;
}

void append_section(Bytes& payload, std::uint32_t tag, const Bytes& body) {
  put(payload, tag, 4);
  put(payload, body.size(), 8);
  payload.insert(payload.end(), body.begin(), body.end());
}

Bytes payload_of(const Sections& sections) {
  Bytes payload;
  std::uint32_t tag = 1;
  for (const Section& section : sections) {
    append_section(payload, tag, section.bytes);
    ++tag;
  }
  return payload;
}

/// Every checksum of the envelope, computed again.
void seal(Bytes& artifact) {
  const std::span<const std::byte> all(artifact);
  const std::uint32_t payload_crc =
      plain_crc(all.subspan(kHeader, artifact.size() - kHeader - kFooter));
  put_at(artifact, 32, payload_crc, 4);
  put_at(artifact, 36, plain_crc(all.first(36)), 4);
  const std::size_t footer = artifact.size() - kFooter;
  put_at(artifact, footer + 8, payload_crc, 4);
  put_at(artifact, footer + 12, plain_crc(all.subspan(footer, 12)), 4);
}

Bytes envelope(const Bytes& payload, const CapacityContent& content) {
  Bytes artifact;
  put_text(artifact, std::string_view("PWCAPST\0", 8));
  put(artifact, 1, 4);
  put(artifact, 72, 4);
  put(artifact, 0x01020304u, 4);
  put(artifact, 0, 4);
  put(artifact, payload.size(), 8);
  put(artifact, 0, 8);  // the two checksums, sealed below
  put(artifact, content.generation.value(), 8);
  put(artifact, content.epoch.value(), 8);
  put(artifact, content.incarnation.value(), 8);
  put(artifact, 0, 8);
  artifact.insert(artifact.end(), payload.begin(), payload.end());
  put_text(artifact, "PWCAPEND");
  put(artifact, 0, 8);
  seal(artifact);
  return artifact;
}

Bytes documented(const CapacityContent& content) {
  return envelope(payload_of(sections_of(content)), content);
}

/// Where a field of a section stands in the whole artifact.
std::size_t place(const Sections& sections, std::size_t section, const Field& field) {
  std::size_t offset = kHeader;
  for (std::size_t index = 0; index < section; ++index) {
    offset += kSectionHead + sections[index].bytes.size();
  }
  return offset + kSectionHead + field.offset;
}

std::string as_text(const Bytes& bytes) {
  std::string text(bytes.size(), '\0');
  if (!bytes.empty()) {
    std::memcpy(text.data(), bytes.data(), bytes.size());
  }
  return text;
}

Status decode_status(const Bytes& bytes, const ResourceLimits& limits = ResourceLimits::defaults()) {
  return detail::decode_artifact(std::span<const std::byte>(bytes), limits).status();
}

/// The strict reading of the store: decoded, then built.
Status read_status(const Bytes& bytes, const ResourceLimits& limits = ResourceLimits::defaults()) {
  const auto decoded = detail::decode_artifact(std::span<const std::byte>(bytes), limits);
  if (!decoded.ok()) {
    return decoded.status();
  }
  return CapacityState::build(decoded.value().content, limits).status();
}

template <typename Id>
Id id(const std::string& text) {
  return PC_REQUIRE_OK(Id::parse(text, 128));
}

Ratio basis(std::int32_t points) { return PC_REQUIRE_OK(Ratio::from_basis_points(points)); }

EvidenceRef evidence_of(const std::string& name, std::uint64_t seed) {
  EvidenceRef evidence;
  evidence.id = id<EvidenceId>("ev." + name);
  evidence.source = id<SourceId>("src." + name);
  evidence.observed_at = Tick(static_cast<std::int64_t>(seed));
  evidence.valid_until = Tick(static_cast<std::int64_t>(seed) + 5000);
  evidence.revision = Revision(seed + 1);
  evidence.source_generation = Generation(seed + 2);
  return evidence;
}

/// A valid model in which every kind of record and every optional part occurs.
CapacityContent facility() {
  CapacityContent content;
  content.store_identity = PC_REQUIRE_OK(StoreIdentity::parse("0123456789abcdef00000000000000aa"));
  content.created_path = "e:/facility/one.pcstore";
  content.generation = Generation(41);
  content.epoch = Epoch(7);
  content.incarnation = Incarnation(3);
  content.created_at = Tick(10);
  content.updated_at = Tick(90);
  content.last_revalidated_at = Tick(80);

  const auto domain = [&content](const char* name, const char* parent,
                                 std::int64_t capacity) -> PowerDomain& {
    PowerDomain record;
    record.id = id<DomainId>(name);
    if (parent != nullptr) {
      record.parent = id<DomainId>(parent);
    }
    record.nominal_capacity = Power(capacity);
    record.usable_capacity = Power(capacity - 7);
    record.evidence = evidence_of(name, 20);
    return content.domains.emplace(record.id, record).first->second;
  };
  PowerDomain& feed = domain("feed.main", nullptr, 9'000'000);
  feed.kind = DomainKind::UtilityFeed;
  feed.label = "Einspeisung \xC3\x84";
  feed.derate_ratio = basis(9000);
  feed.source_generations[id<SourceId>("src.topology")] = Generation(4);
  feed.source_generations[id<SourceId>("src.electrical")] = Generation(9);
  PowerDomain& ups = domain("ups.one", "feed.main", 5'000'000);
  ups.kind = DomainKind::UpsSystem;
  ups.state = OperationalState::Degraded;
  ups.state_cause = StateCause::Fault;
  ups.degradation_ratio = basis(8000);
  ups.reserve.mode = ReservePolicy::Mode::GreaterOfAbsoluteAndRatio;
  ups.reserve.absolute = Power(1000);
  ups.reserve.ratio = basis(500);
  PowerDomain& left = domain("pdu.left", "ups.one", 2'000'000);
  left.kind = DomainKind::Pdu;
  left.reserve.mode = ReservePolicy::Mode::Absolute;
  left.reserve.absolute = Power(777);
  PowerDomain& right = domain("pdu.right", "ups.one", 2'000'000);
  right.state = OperationalState::Unavailable;
  right.state_cause = StateCause::Maintenance;
  right.evidence.reset();

  const auto load = [&content](const char* name, const char* where,
                               LoadClass load_class) -> LoadRecord& {
    LoadRecord record;
    record.id = id<LoadId>(name);
    record.domain = id<DomainId>(where);
    record.load_class = load_class;
    record.load = Power(12'345);
    record.authority = id<AuthorityRef>(std::string("grant.") + name);
    record.label = std::string("label of ") + name;
    return content.loads.emplace(record.id, record).first->second;
  };
  load("load.a", "pdu.left", LoadClass::Committed).evidence = evidence_of("load", 30);
  load("load.b", "ups.one", LoadClass::Protected);

  RedundancyGroup group;
  group.id = id<GroupId>("group.pdu");
  group.declared_class = RedundancyClass::NPlusOne;
  group.members = {id<DomainId>("pdu.left"), id<DomainId>("pdu.right")};
  group.required_simultaneous_failures = 1;
  group.evidence = evidence_of("group", 40);
  group.policy_authority = id<AuthorityRef>("policy.owner");
  group.source_generations[id<SourceId>("src.policy")] = Generation(2);
  group.label = "pair";
  content.groups.emplace(group.id, group);

  content.source_generations[id<SourceId>("src.electrical")] = Generation(9);
  content.source_generations[id<SourceId>("src.topology")] = Generation(4);
  content.applied_operations.push_back({id<IdempotencyKey>("key.first"), Generation(12)});
  content.applied_operations.push_back({id<IdempotencyKey>("key.second"), Generation(40)});
  return content;
}

struct Change {
  std::string field;
  std::function<void(CapacityContent&)> apply;
};

/// Every field of every record, each changed alone.
std::vector<Change> single_changes() {
  std::vector<Change> changes;
  const auto add = [&changes](const std::string& field, std::function<void(CapacityContent&)> apply) {
    changes.push_back(Change{field, std::move(apply)});
  };
  add("store_identity", [](CapacityContent& c) {
    c.store_identity = PC_REQUIRE_OK(StoreIdentity::parse("0123456789abcdef00000000000000ab"));
  });
  add("created_path", [](CapacityContent& c) { c.created_path += "x"; });
  add("generation", [](CapacityContent& c) { c.generation = Generation(~std::uint64_t{0}); });
  add("epoch", [](CapacityContent& c) { c.epoch = Epoch(8); });
  add("incarnation", [](CapacityContent& c) { c.incarnation = Incarnation(4); });
  add("created_at", [](CapacityContent& c) { c.created_at = Tick(11); });
  add("updated_at", [](CapacityContent& c) { c.updated_at = Tick(INT64_MAX); });
  add("last_revalidated_at", [](CapacityContent& c) { c.last_revalidated_at = Tick(81); });

  const auto domain = [](CapacityContent& c) -> PowerDomain& {
    return c.domains.at(id<DomainId>("ups.one"));
  };
  const auto on_domain = [&add, domain](const std::string& field,
                                        std::function<void(PowerDomain&)> apply) {
    add("domain " + field, [domain, apply](CapacityContent& c) { apply(domain(c)); });
  };
  on_domain("id", [](PowerDomain& d) { d.id = id<DomainId>("ups.two"); });
  on_domain("kind", [](PowerDomain& d) { d.kind = DomainKind::Generator; });
  on_domain("label", [](PowerDomain& d) { d.label = "L"; });
  on_domain("no parent", [](PowerDomain& d) { d.parent.reset(); });
  on_domain("parent", [](PowerDomain& d) { d.parent = id<DomainId>("feed.maim"); });
  on_domain("nominal", [](PowerDomain& d) { d.nominal_capacity = Power(INT64_MAX); });
  on_domain("usable", [](PowerDomain& d) { d.usable_capacity = Power(INT64_MIN); });
  on_domain("derate", [](PowerDomain& d) { d.derate_ratio = basis(0); });
  on_domain("degradation", [](PowerDomain& d) { d.degradation_ratio = basis(8001); });
  on_domain("reserve mode", [](PowerDomain& d) { d.reserve.mode = ReservePolicy::Mode::Ratio; });
  on_domain("reserve absolute", [](PowerDomain& d) { d.reserve.absolute = Power(1001); });
  on_domain("reserve ratio", [](PowerDomain& d) { d.reserve.ratio = basis(501); });
  on_domain("state", [](PowerDomain& d) { d.state = OperationalState::Unavailable; });
  on_domain("state cause", [](PowerDomain& d) { d.state_cause = StateCause::EvidenceUnknown; });
  on_domain("source added", [](PowerDomain& d) {
    d.source_generations[id<SourceId>("src.x")] = Generation(0);
  });
  add("domain source generation", [](CapacityContent& c) {
    c.domains.at(id<DomainId>("feed.main")).source_generations[id<SourceId>("src.topology")] =
        Generation(5);
  });

  const auto on_load = [&add](const std::string& field, std::function<void(LoadRecord&)> apply) {
    add("load " + field,
        [apply](CapacityContent& c) { apply(c.loads.at(id<LoadId>("load.a"))); });
  };
  on_load("id", [](LoadRecord& l) { l.id = id<LoadId>("load.aa"); });
  on_load("domain", [](LoadRecord& l) { l.domain = id<DomainId>("ups.one"); });
  on_load("class", [](LoadRecord& l) { l.load_class = LoadClass::Protected; });
  on_load("load", [](LoadRecord& l) { l.load = Power(12'346); });
  on_load("authority", [](LoadRecord& l) { l.authority = id<AuthorityRef>("grant.other"); });
  on_load("label", [](LoadRecord& l) { l.label.clear(); });

  const auto on_group = [&add](const std::string& field,
                               std::function<void(RedundancyGroup&)> apply) {
    add("group " + field,
        [apply](CapacityContent& c) { apply(c.groups.at(id<GroupId>("group.pdu"))); });
  };
  on_group("id", [](RedundancyGroup& g) { g.id = id<GroupId>("group.pdv"); });
  on_group("class", [](RedundancyGroup& g) { g.declared_class = RedundancyClass::TwoN; });
  on_group("member", [](RedundancyGroup& g) { g.members.back() = id<DomainId>("pdu.right2"); });
  on_group("members", [](RedundancyGroup& g) { g.members.push_back(id<DomainId>("pdu.z")); });
  on_group("tolerance", [](RedundancyGroup& g) { g.required_simultaneous_failures = 0; });
  on_group("authority", [](RedundancyGroup& g) { g.policy_authority = id<AuthorityRef>("p"); });
  on_group("source generation", [](RedundancyGroup& g) {
    g.source_generations[id<SourceId>("src.policy")] = Generation(3);
  });
  on_group("label", [](RedundancyGroup& g) { g.label = "pain"; });

  using Record = std::function<std::optional<EvidenceRef>&(CapacityContent&)>;
  const std::array<std::pair<std::string, Record>, 3> owners{
      std::pair<std::string, Record>{"domain",
                                     [](CapacityContent& c) -> std::optional<EvidenceRef>& {
                                       return c.domains.at(id<DomainId>("ups.one")).evidence;
                                     }},
      std::pair<std::string, Record>{"load",
                                     [](CapacityContent& c) -> std::optional<EvidenceRef>& {
                                       return c.loads.at(id<LoadId>("load.a")).evidence;
                                     }},
      std::pair<std::string, Record>{"group",
                                     [](CapacityContent& c) -> std::optional<EvidenceRef>& {
                                       return c.groups.at(id<GroupId>("group.pdu")).evidence;
                                     }}};
  for (const auto& owner : owners) {
    const Record record = owner.second;
    const std::string name = owner.first + " evidence ";
    add(name + "absent", [record](CapacityContent& c) { record(c).reset(); });
    add(name + "id", [record](CapacityContent& c) { record(c)->id = id<EvidenceId>("ev.other"); });
    add(name + "source", [record](CapacityContent& c) { record(c)->source = id<SourceId>("s"); });
    add(name + "observed_at", [record](CapacityContent& c) { record(c)->observed_at = Tick(1); });
    add(name + "valid_until", [record](CapacityContent& c) { record(c)->valid_until = Tick(2); });
    add(name + "revision", [record](CapacityContent& c) { record(c)->revision = Revision(3); });
    add(name + "source_generation",
        [record](CapacityContent& c) { record(c)->source_generation = Generation(4); });
  }

  add("source generation", [](CapacityContent& c) {
    c.source_generations[id<SourceId>("src.topology")] = Generation(5);
  });
  add("source added", [](CapacityContent& c) {
    c.source_generations[id<SourceId>("src.a")] = Generation(1);
  });
  add("applied key", [](CapacityContent& c) {
    c.applied_operations.back().key = id<IdempotencyKey>("key.thirds");
  });
  add("applied generation",
      [](CapacityContent& c) { c.applied_operations.back().generation = Generation(39); });
  add("applied order", [](CapacityContent& c) {
    std::swap(c.applied_operations.front(), c.applied_operations.back());
  });
  add("applied removed", [](CapacityContent& c) { c.applied_operations.pop_back(); });
  return changes;
}

}  // namespace

PC_TEST(format, every_field_of_every_record_stands_where_the_document_says) {
  const ResourceLimits limits = ResourceLimits::defaults();
  const CapacityContent base = facility();
  PC_CHECK(CapacityState::build(base, limits).ok());

  std::set<std::string> encodings;
  std::vector<Change> changes = single_changes();
  changes.push_back(Change{"nothing", [](CapacityContent&) {}});
  for (const Change& change : changes) {
    CapacityContent content = base;
    change.apply(content);
    const auto encoded = detail::encode_artifact(content, limits);
    PC_CHECK_MSG(encoded.ok(), change.field);
    if (!encoded.ok()) {
      continue;
    }
    PC_CHECK_MSG(encoded.value().bytes == documented(content), change.field);
    PC_CHECK_MSG(encodings.insert(as_text(encoded.value().bytes)).second,
                 change.field + ": the change is not in the bytes");
    const auto decoded = detail::decode_artifact(encoded.value().bytes, limits);
    PC_CHECK_MSG(decoded.ok(), change.field + ": " + decoded.status().to_string());
    if (decoded.ok()) {
      PC_CHECK_MSG(documented(decoded.value().content) == encoded.value().bytes, change.field);
      PC_CHECK_EQ(decoded.value().payload_crc32c, encoded.value().payload_crc32c);
      PC_CHECK_EQ(decoded.value().file_bytes, std::uint64_t{encoded.value().bytes.size()});
    }
  }
}

PC_TEST(format, of_two_defects_the_one_read_first_gives_the_status) {
  const CapacityContent content = facility();
  const Bytes good = documented(content);
  const std::size_t footer = good.size() - kFooter;
  struct Defect {
    std::string name;
    StatusCode status;
    std::function<void(Bytes&)> apply;
    /// The defect is in a checksum, so it is applied after the envelope is sealed again.
    bool checksum;
  };
  const std::vector<Defect> defects{
      {"magic", StatusCode::Corruption, [](Bytes& b) { put_at(b, 7, 1, 1); }, false},
      {"endian", StatusCode::EndianMismatch, [](Bytes& b) { put_at(b, 16, 0x04030201u, 4); }, false},
      {"version", StatusCode::IncompatibleVersion, [](Bytes& b) { put_at(b, 8, 2, 4); }, false},
      {"header size", StatusCode::Corruption, [](Bytes& b) { put_at(b, 12, 73, 4); }, false},
      {"flags", StatusCode::IncompatibleVersion, [](Bytes& b) { put_at(b, 20, 16, 4); }, false},
      {"header crc", StatusCode::Corruption, [](Bytes& b) { b[36] ^= std::byte{1}; }, true},
      {"reserved", StatusCode::Corruption, [](Bytes& b) { put_at(b, 71, 1, 1); }, false},
      {"payload size", StatusCode::Corruption,
       [&good](Bytes& b) { put_at(b, 24, good.size() - kHeader - kFooter + 1, 8); }, false},
      {"payload crc", StatusCode::Corruption, [](Bytes& b) { b[b.size() - 17] ^= std::byte{1}; },
       true},
      {"footer magic", StatusCode::Corruption, [footer](Bytes& b) { put_at(b, footer, 0, 1); },
       false},
      {"footer payload crc", StatusCode::Corruption,
       [footer](Bytes& b) { b[footer + 8] ^= std::byte{1}; }, true},
      {"footer crc", StatusCode::Corruption, [footer](Bytes& b) { b[footer + 12] ^= std::byte{1}; },
       true},
      {"section", StatusCode::LimitExceeded, [](Bytes& b) { put_at(b, kHeader + 4, ~0ull, 8); },
       false},
      {"header copy", StatusCode::Corruption, [](Bytes& b) { b[40] ^= std::byte{1}; }, false}};
  const auto with = [&good](const Defect* first, const Defect* second) {
    Bytes bytes = good;
    for (const bool checksum : {false, true}) {
      for (const Defect* defect : {first, second}) {
        if (defect != nullptr && defect->checksum == checksum) {
          defect->apply(bytes);
        }
      }
      if (!checksum) {
        seal(bytes);
      }
    }
    return bytes;
  };
  PC_CHECK(read_status(good).ok());
  PC_CHECK(read_status(with(nullptr, nullptr)).ok());
  for (std::size_t first = 0; first < defects.size(); ++first) {
    const Status alone = decode_status(with(&defects[first], nullptr));
    PC_CHECK_MSG(alone.code() == defects[first].status,
                 defects[first].name + ": " + alone.to_string());
    for (std::size_t second = first + 1; second < defects.size(); ++second) {
      const Status both = decode_status(with(&defects[first], &defects[second]));
      PC_CHECK_MSG(both.to_string() == alone.to_string(),
                   defects[first].name + " with " + defects[second].name + ": " + both.to_string());
    }
  }
  // The size of the file comes before everything else, the payload bound after its envelope.
  ResourceLimits limits = ResourceLimits::defaults();
  limits.max_store_bytes = good.size() - 1;
  PC_REQUIRE_STATUS(decode_status(with(&defects[0], nullptr), limits), StatusCode::LimitExceeded);
  limits = ResourceLimits::defaults();
  limits.max_payload_bytes = good.size() - kHeader - kFooter - 1;
  PC_REQUIRE_STATUS(decode_status(with(&defects[8], nullptr), limits), StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(decode_status(with(&defects[7], nullptr), limits), StatusCode::Corruption);
  PC_REQUIRE_STATUS(decode_status(Bytes(87, std::byte{0})), StatusCode::Corruption);
}

PC_TEST(format, every_byte_of_the_envelope_counts) {
  const Bytes good = documented(facility());
  for (std::size_t offset = 0; offset < good.size(); ++offset) {
    if (offset == kHeader) {
      offset = good.size() - kFooter;
    }
    for (const unsigned mask : {0x01u, 0x80u, 0xFFu}) {
      Bytes bytes = good;
      bytes[offset] ^= static_cast<std::byte>(mask);
      PC_CHECK_MSG(!decode_status(bytes).ok(), "offset " + std::to_string(offset));
    }
  }
}

PC_TEST(format, a_payload_cut_anywhere_is_corruption) {
  const CapacityContent content = facility();
  const Bytes payload = payload_of(sections_of(content));
  for (std::size_t size = 0; size < payload.size(); ++size) {
    const Status status = decode_status(
        envelope(Bytes(payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(size)), content));
    PC_CHECK_MSG(status.code() == StatusCode::Corruption,
                 std::to_string(size) + " bytes: " + status.to_string());
  }
}

PC_TEST(format, sections_appear_once_in_order_and_are_consumed_exactly) {
  const CapacityContent content = facility();
  const Sections sections = sections_of(content);
  const auto refused = [&content](const Bytes& payload, const std::string& what) {
    const Status status = decode_status(envelope(payload, content));
    PC_CHECK_MSG(status.code() == StatusCode::Corruption, what + ": " + status.to_string());
  };
  for (std::size_t index = 0; index < sections.size(); ++index) {
    const std::string name = "section " + std::to_string(index + 1);
    Sections longer = sections;
    longer[index].bytes.push_back(std::byte{0});
    refused(payload_of(longer), name + " with a byte left over");
    Sections shorter = sections;
    shorter[index].bytes.pop_back();
    refused(payload_of(shorter), name + " without its last byte");

    Bytes missing;
    Bytes twice;
    Bytes unknown;
    Bytes overrun;
    for (std::size_t other = 0; other < sections.size(); ++other) {
      const auto tag = static_cast<std::uint32_t>(other + 1);
      if (other != index) {
        append_section(missing, tag, sections[other].bytes);
      }
      append_section(twice, tag, sections[other].bytes);
      if (other == index) {
        append_section(twice, tag, sections[other].bytes);
      }
      append_section(unknown, other == index ? 7u : tag, sections[other].bytes);
      const std::size_t head = overrun.size();
      append_section(overrun, tag, sections[other].bytes);
      if (other == index) {
        put_at(overrun, head + 4, 1u << 20, 8);
      }
    }
    refused(missing, name + " missing");
    refused(twice, name + " twice");
    refused(unknown, name + " under another tag");
    refused(overrun, name + " longer than the payload");
    for (std::size_t other = index + 1; other < sections.size(); ++other) {
      std::array<std::size_t, 6> order{0, 1, 2, 3, 4, 5};
      std::swap(order[index], order[other]);
      Bytes swapped;
      for (const std::size_t next : order) {
        append_section(swapped, static_cast<std::uint32_t>(next + 1), sections[next].bytes);
      }
      refused(swapped, name + " swapped with " + std::to_string(other + 1));
    }
  }
}

PC_TEST(format, every_primitive_outside_its_range_has_the_documented_status) {
  const CapacityContent content = facility();
  const Sections sections = sections_of(content);
  const Bytes good = documented(content);
  std::size_t tried = 0;
  const auto expect = [&](std::size_t offset, std::uint32_t value, unsigned width,
                          StatusCode expected, const std::string& what) {
    Bytes bytes = good;
    put_at(bytes, offset, value, width);
    seal(bytes);
    const Status status = decode_status(bytes);
    PC_CHECK_MSG(status.code() == expected,
                 what + " = " + std::to_string(value) + ": " + status.to_string());
    ++tried;
  };
  for (std::size_t index = 0; index < sections.size(); ++index) {
    for (const Field& field : sections[index].fields) {
      const std::size_t offset = place(sections, index, field);
      switch (field.kind) {
        case Kind::Text:
        case Kind::Identifier: {
          expect(offset, field.top + 1, 4, StatusCode::LimitExceeded, field.name);
          expect(offset, 0xFFFFFFFFu, 4, StatusCode::LimitExceeded, field.name);
          const std::size_t follow = sections[index].bytes.size() - field.offset - 4;
          if (follow < field.top) {
            expect(offset, static_cast<std::uint32_t>(follow) + 1, 4, StatusCode::Corruption,
                   field.name);
          }
          break;
        }
        case Kind::Count:
          expect(offset, field.top + 1, 4, StatusCode::LimitExceeded, field.name);
          expect(offset, 0xFFFFFFFFu, 4, StatusCode::LimitExceeded, field.name);
          break;
        case Kind::Flag:
        case Kind::Choice:
          expect(offset, field.top + 1, 1, StatusCode::Corruption, field.name);
          expect(offset, 255, 1, StatusCode::Corruption, field.name);
          break;
        case Kind::Ratio:
          expect(offset, field.top + 1, 4, StatusCode::Corruption, field.name);
          expect(offset, 0xFFFFFFFFu, 4, StatusCode::Corruption, field.name);
          break;
      }
    }
  }
  PC_CHECK(tried > 150);
}

PC_TEST(format, a_malformed_identifier_is_corruption_wherever_it_stands) {
  const CapacityContent content = facility();
  const Sections sections = sections_of(content);
  const Bytes good = documented(content);
  for (std::size_t index = 0; index < sections.size(); ++index) {
    for (const Field& field : sections[index].fields) {
      if (field.kind != Kind::Identifier) {
        continue;
      }
      for (const unsigned value : {0x00u, 0x20u, 0x2Fu, 0x7Fu, 0xC3u}) {
        Bytes bytes = good;
        put_at(bytes, place(sections, index, field) + 4, value, 1);
        seal(bytes);
        const Status status = decode_status(bytes);
        PC_CHECK_MSG(status.code() == StatusCode::Corruption,
                     field.name + ": " + status.to_string());
      }
    }
  }
}

PC_TEST(format, an_all_zero_store_identity_is_an_invariant_violation) {
  const CapacityContent content = facility();
  Sections sections = sections_of(content);
  const auto with_identity = [&](const std::string& identity) {
    Bytes& meta = sections[0].bytes;
    const std::size_t old = 4 + std::to_integer<std::size_t>(meta[0]);
    Bytes changed;
    put(changed, identity.size(), 4);
    put_text(changed, identity);
    changed.insert(changed.end(), meta.begin() + static_cast<std::ptrdiff_t>(old), meta.end());
    meta = changed;
    return envelope(payload_of(sections), content);
  };
  PC_CHECK(read_status(with_identity(std::string(31, '0') + "1")).ok());
  PC_REQUIRE_STATUS(read_status(with_identity("0123456789ABCDEF00000000000000AA")),
                    StatusCode::Corruption);
  PC_REQUIRE_STATUS(read_status(with_identity(std::string(31, 'a'))), StatusCode::Corruption);
  PC_REQUIRE_STATUS(read_status(with_identity("")), StatusCode::Corruption);
  PC_REQUIRE_STATUS(read_status(with_identity(std::string(33, 'a'))), StatusCode::LimitExceeded);

  const Bytes zero = with_identity(std::string(32, '0'));
  PC_REQUIRE_STATUS(read_status(zero), StatusCode::InvariantViolation);
  const pc_test::TempDir directory;
  const std::filesystem::path path = directory.file("zero.pcstore");
  std::ofstream(path, std::ios::binary) << as_text(zero);
  PC_REQUIRE_STATUS(CapacityStore::verify_file(path), StatusCode::InvariantViolation);
}

PC_TEST(format, every_condition_of_the_semantic_table_has_its_status) {
  const auto domain = [](CapacityContent& c, const char* name) -> PowerDomain& {
    return c.domains.at(id<DomainId>(name));
  };
  const auto expect = [](const char* what, StatusCode expected,
                         const std::function<void(CapacityContent&)>& change,
                         const std::function<void(ResourceLimits&)>& bound =
                             [](ResourceLimits&) {}) {
    CapacityContent content = facility();
    change(content);
    ResourceLimits limits = ResourceLimits::defaults();
    bound(limits);
    const Status status = read_status(documented(content), limits);
    PC_CHECK_MSG(status.code() == expected, std::string(what) + ": " + status.to_string());
  };
  const auto nothing = [](CapacityContent&) {};
  expect("nothing", StatusCode::Ok, nothing);
  expect("unknown parent", StatusCode::NotFound,
         [&](CapacityContent& c) { domain(c, "ups.one").parent = id<DomainId>("nowhere"); });
  expect("load on an unknown domain", StatusCode::NotFound, [](CapacityContent& c) {
    c.loads.at(id<LoadId>("load.a")).domain = id<DomainId>("nowhere");
  });
  expect("unknown member", StatusCode::NotFound, [](CapacityContent& c) {
    c.groups.at(id<GroupId>("group.pdu")).members.back() = id<DomainId>("pdu.s");
  });
  expect("cycle", StatusCode::InvariantViolation,
         [&](CapacityContent& c) { domain(c, "feed.main").parent = id<DomainId>("pdu.left"); });
  expect("depth", StatusCode::LimitExceeded, nothing,
         [](ResourceLimits& l) { l.max_tree_depth = 1; });
  expect("depth at its bound", StatusCode::Ok, nothing,
         [](ResourceLimits& l) { l.max_tree_depth = 2; });
  expect("dependent members", StatusCode::InvariantViolation, [](CapacityContent& c) {
    c.groups.at(id<GroupId>("group.pdu")).members.back() = id<DomainId>("ups.one");
  });
  expect("two groups", StatusCode::Conflict, [](CapacityContent& c) {
    RedundancyGroup second = c.groups.at(id<GroupId>("group.pdu"));
    second.id = id<GroupId>("group.second");
    c.groups.emplace(second.id, second);
  });
  expect("members out of order", StatusCode::InvalidArgument, [](CapacityContent& c) {
    auto& members = c.groups.at(id<GroupId>("group.pdu")).members;
    std::swap(members.front(), members.back());
  });
  expect("member twice", StatusCode::InvalidArgument, [](CapacityContent& c) {
    auto& members = c.groups.at(id<GroupId>("group.pdu")).members;
    members.back() = members.front();
  });
  expect("usable above nominal", StatusCode::InvalidArgument, [&](CapacityContent& c) {
    domain(c, "pdu.left").usable_capacity = Power(2'000'001);
  });
  expect("negative capacity", StatusCode::InvalidArgument,
         [&](CapacityContent& c) { domain(c, "pdu.left").usable_capacity = Power(INT64_MIN); });
  expect("available with a cause", StatusCode::InvalidArgument,
         [&](CapacityContent& c) { domain(c, "pdu.left").state_cause = StateCause::Fault; });
  expect("no window", StatusCode::InvalidArgument, [&](CapacityContent& c) {
    domain(c, "pdu.left").evidence->valid_until = domain(c, "pdu.left").evidence->observed_at;
  });
  expect("control byte in a label", StatusCode::InvalidArgument,
         [&](CapacityContent& c) { domain(c, "pdu.left").label = "a\nb"; });
  // Release 1.0.0 took such a label, so a store that holds one stays readable.
  expect("label that is not UTF-8", StatusCode::Ok,
         [&](CapacityContent& c) { domain(c, "pdu.left").label = "\xFF\xFE"; });
  expect("component bound", StatusCode::LimitExceeded, nothing,
         [](ResourceLimits& l) { l.max_component_milliwatts = 8'999'999; });
  expect("aggregate bound", StatusCode::LimitExceeded, nothing,
         [](ResourceLimits& l) { l.max_aggregate_milliwatts = 12'344; });
  expect("path bound", StatusCode::LimitExceeded, nothing,
         [](ResourceLimits& l) { l.max_path_bytes = 22; });
  expect("updated before created", StatusCode::InvariantViolation,
         [](CapacityContent& c) { c.updated_at = Tick(9); });
  expect("negative revalidation", StatusCode::InvariantViolation,
         [](CapacityContent& c) { c.last_revalidated_at = Tick(-1); });
  expect("domain twice", StatusCode::DuplicateIdentity,
         [&](CapacityContent& c) { domain(c, "pdu.right").id = id<DomainId>("pdu.left"); });
  expect("load twice", StatusCode::DuplicateIdentity, [](CapacityContent& c) {
    c.loads.at(id<LoadId>("load.b")).id = id<LoadId>("load.a");
  });
  expect("group twice", StatusCode::DuplicateIdentity, [](CapacityContent& c) {
    const RedundancyGroup same = c.groups.at(id<GroupId>("group.pdu"));
    c.groups.emplace(id<GroupId>("group.z"), same);
  });

  // A source twice can only be written by hand.
  const CapacityContent content = facility();
  for (const bool of_store : {false, true}) {
    CapacityContent twice = content;
    auto& sources = of_store ? twice.source_generations
                             : domain(twice, "feed.main").source_generations;
    sources.clear();
    sources[id<SourceId>("twin.k")] = Generation(1);
    sources[id<SourceId>("twin.l")] = Generation(1);
    std::string text = as_text(documented(twice));
    text.replace(text.find("twin.l"), 6, "twin.k");
    Bytes bytes;
    put_text(bytes, text);
    seal(bytes);
    PC_REQUIRE_STATUS(read_status(bytes), StatusCode::DuplicateIdentity);
  }
}

PC_TEST(format, what_a_state_accepts_can_be_read_and_what_it_refuses_cannot) {
#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
  constexpr int kRounds = 1500;
#else
  constexpr int kRounds = 12000;
#endif
  const ResourceLimits limits = ResourceLimits::defaults();
  std::mt19937_64 random(226);
  const auto below = [&random](std::uint64_t bound) { return random() % bound; };
  int accepted = 0;
  int refused = 0;
  for (int round = 0; round < kRounds; ++round) {
    // One round in two carries defects.
    const std::uint64_t rarity = round % 2 == 0 ? 0 : 40;
    const auto defect = [&] { return rarity != 0 && below(rarity) == 0; };
    const auto power = [&]() -> Power {
      if (defect()) {
        const std::array<std::int64_t, 4> odd{-1, INT64_MIN, INT64_MAX,
                                              limits.max_component_milliwatts + 1};
        return Power(odd[below(odd.size())]);
      }
      return Power(static_cast<std::int64_t>(
          below(2) == 0 ? below(1'000'000)
                        : static_cast<std::uint64_t>(limits.max_component_milliwatts) - below(3)));
    };
    const auto evidence = [&]() -> std::optional<EvidenceRef> {
      if (below(4) == 0) {
        return std::nullopt;
      }
      EvidenceRef record = evidence_of("r", below(100));
      if (defect()) {
        record.observed_at = Tick(-1);
      }
      if (below(8) == 0) {
        record.valid_until = Tick(INT64_MAX);
        record.revision = Revision(~std::uint64_t{0});
        record.source_generation = Generation(~std::uint64_t{0});
      }
      if (defect()) {
        record.valid_until = record.observed_at;
      }
      return record;
    };
    CapacityContent content;
    if (!defect()) {
      content.store_identity =
          PC_REQUIRE_OK(StoreIdentity::from_components(random(), random() | 1u));
    }
    bool long_text = defect();
    content.created_path = std::string(long_text ? 4097 : below(60), 'p');
    content.generation = Generation(below(9) == 0 ? ~std::uint64_t{0} : below(100));
    content.epoch = Epoch(random());
    content.incarnation = Incarnation(random());
    content.created_at = Tick(static_cast<std::int64_t>(below(50)));
    content.updated_at = Tick(content.created_at.value() + (defect() ? -1 : 5));
    content.last_revalidated_at = Tick(defect() ? -1 : 3);
    const std::uint64_t count = below(8);
    for (std::uint64_t index = 0; index < count; ++index) {
      PowerDomain domain;
      domain.id = id<DomainId>("d" + std::to_string(index));
      domain.kind = static_cast<DomainKind>(below(11));
      domain.label = defect() ? std::string("a\x7F") : std::string(below(257), 'l');
      if (index > 0 && below(3) != 0) {
        domain.parent = id<DomainId>("d" + std::to_string(defect() ? below(9) : below(index)));
      }
      domain.nominal_capacity = power();
      domain.usable_capacity = defect() ? power() : domain.nominal_capacity;
      domain.derate_ratio = basis(static_cast<std::int32_t>(below(10001)));
      if (below(4) == 0) {
        domain.state = OperationalState::Degraded;
        domain.state_cause = defect() ? StateCause::None : StateCause::Fault;
        domain.degradation_ratio = basis(static_cast<std::int32_t>(below(10000)));
      }
      if (below(3) == 0) {
        domain.reserve.mode = ReservePolicy::Mode::Ratio;
        domain.reserve.ratio = basis(static_cast<std::int32_t>(defect() ? 0 : 1 + below(10000)));
      }
      domain.evidence = evidence();
      for (std::uint64_t source = below(3); source > 0; --source) {
        domain.source_generations[id<SourceId>("s" + std::to_string(source))] = Generation(random());
      }
      content.domains.emplace(domain.id, domain);
    }
    if (count > 0) {
      for (std::uint64_t index = below(4); index > 0; --index) {
        LoadRecord load;
        load.id = id<LoadId>("l" + std::to_string(index));
        load.domain = id<DomainId>("d" + std::to_string(below(defect() ? count + 1 : count)));
        load.load_class = below(2) == 0 ? LoadClass::Committed : LoadClass::Protected;
        load.load = defect() ? power() : Power(1 + static_cast<std::int64_t>(below(1000)));
        load.authority = id<AuthorityRef>("grant");
        load.evidence = evidence();
        content.loads.emplace(load.id, load);
      }
    }
    if (count > 1 && below(2) == 0) {
      RedundancyGroup group;
      group.id = id<GroupId>("g");
      group.declared_class = static_cast<RedundancyClass>(below(8));
      group.members = {id<DomainId>("d0"), id<DomainId>("d1")};
      group.required_simultaneous_failures = static_cast<std::uint32_t>(below(defect() ? 80 : 2));
      group.policy_authority = id<AuthorityRef>("policy");
      group.evidence = evidence();
      content.groups.emplace(group.id, group);
    }
    for (std::uint64_t index = below(4); index > 0; --index) {
      const bool long_key = defect();
      long_text = long_text || long_key;
      const std::string key(long_key ? 65 : 1 + below(63), 'k');
      content.applied_operations.push_back({id<IdempotencyKey>(key), Generation(index)});
    }

    const auto built = CapacityState::build(content, limits);
    const Status read = read_status(documented(content));
    PC_CHECK_EQ(read.ok(), built.ok());
    // A text above its bound ends the reading before the model is looked at.
    const bool bound_first = long_text && !content.store_identity.is_zero();
    PC_CHECK_MSG(read.code() == (bound_first ? StatusCode::LimitExceeded : built.status().code()),
                 "round " + std::to_string(round) + ": built " + built.status().to_string() +
                     ", read " + read.to_string());
    if (built.ok()) {
      ++accepted;
      const auto encoded = detail::encode_artifact(built.value()->content(), limits);
      PC_CHECK(encoded.ok() && encoded.value().bytes == documented(content));
    } else {
      ++refused;
    }
  }
  PC_CHECK(accepted > kRounds / 4);
  PC_CHECK(refused > kRounds / 10);
}

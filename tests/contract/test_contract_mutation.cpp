// Mutations through the engine: preconditions and their order, presence, source
// generations, idempotency, the authority binding, refused and failed commits, and
// an independent plain model compared after every one of thousands of operations.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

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

DomainId domain_id(const std::string& text) { return PC_REQUIRE_OK(DomainId::parse(text, 128)); }
LoadId load_id(const std::string& text) { return PC_REQUIRE_OK(LoadId::parse(text, 128)); }
GroupId group_id(const std::string& text) { return PC_REQUIRE_OK(GroupId::parse(text, 128)); }
SourceId source_id(const std::string& text) { return PC_REQUIRE_OK(SourceId::parse(text, 128)); }
IdempotencyKey key_of(const std::string& text) {
  return PC_REQUIRE_OK(IdempotencyKey::parse(text, 64));
}

PowerDomain plain_domain(const std::string& id) {
  return DomainBuilder(id).nominal_watts(1000).usable_watts(1000).build();
}

std::unique_ptr<CapacityEngine> open_engine(const EngineOptions& options) {
  return PC_REQUIRE_OK(CapacityEngine::open(options));
}

EngineOptions on_disk(const std::filesystem::path& path) {
  EngineOptions options;
  options.store_path = path;
  return options;
}

/// A context that holds for what the engine currently publishes.
MutationContext context_for(const CapacityEngine& engine, Tick as_of) {
  const std::shared_ptr<const CapacityState> state = PC_REQUIRE_OK(engine.state());
  const EngineStatus status = PC_REQUIRE_OK(engine.status());
  MutationContext context;
  context.as_of = as_of;
  context.epoch = status.epoch;
  context.incarnation = status.incarnation;
  context.expected_generation = state->generation();
  return context;
}

RevalidationRequest binding(std::uint64_t epoch, std::uint64_t incarnation, Tick as_of) {
  RevalidationRequest request;
  request.as_of = as_of;
  request.epoch = Epoch(epoch);
  request.incarnation = Incarnation(incarnation);
  return request;
}

/// Everything a refused or failed command must leave as it was.
std::string picture(const CapacityEngine& engine) {
  const std::shared_ptr<const CapacityState> state = PC_REQUIRE_OK(engine.state());
  const EngineStatus status = PC_REQUIRE_OK(engine.status());
  std::string text = "g" + std::to_string(state->generation().value()) + " e" +
                     std::to_string(state->epoch().value()) + "." +
                     std::to_string(state->incarnation().value()) + " b" +
                     std::to_string(status.epoch.value()) + "." +
                     std::to_string(status.incarnation.value()) + " u" +
                     std::to_string(state->updated_at().value()) + " q" +
                     std::to_string(status.qualified_at.value()) + " l" +
                     std::string(to_string(status.lifecycle)) + " s" +
                     std::to_string(status.store.generation.value()) + "/" +
                     std::to_string(status.store.publish_count);
  for (const auto& entry : state->domains()) {
    text += " D" + entry.first.value();
  }
  for (const auto& entry : state->loads()) {
    text += " L" + entry.first.value();
  }
  for (const auto& entry : state->groups()) {
    text += " G" + entry.first.value();
  }
  for (const auto& entry : state->source_generations()) {
    text += " S" + entry.first.value() + "=" + std::to_string(entry.second.value());
  }
  for (const AppliedOperation& operation : state->applied_operations()) {
    text += " K" + operation.key.value() + "=" + std::to_string(operation.generation.value());
  }
  return text;
}

std::string bytes_of(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream text;
  text << stream.rdbuf();
  return text.str();
}

/// Writes an intact store that is committed at `generation`.
void write_store_at(const std::filesystem::path& path, Generation generation) {
  auto engine = open_engine(EngineOptions{});
  PC_CHECK(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                              context_for(*engine, Tick(1)))
               .ok());
  CapacityContent content = PC_REQUIRE_OK(engine->state())->content();
  content.generation = generation;
  const detail::EncodedArtifact artifact =
      PC_REQUIRE_OK(detail::encode_artifact(content, ResourceLimits::defaults()));
  std::ofstream stream(path, std::ios::binary);
  for (const std::byte value : artifact.bytes) {
    stream.put(static_cast<char>(std::to_integer<unsigned char>(value)));
  }
}

// ---------------------------------------------------------------------------
// The plain model: maps, a list of keys, and the documented rules, nothing shared
// with the library but the record types.
// ---------------------------------------------------------------------------

struct Expected {
  /// More than one entry when a request is wrong in ways whose order is not stated.
  std::vector<StatusCode> codes;
  std::uint64_t generation = 0;
  bool replayed = false;

  static Expected refused(std::vector<StatusCode> codes) {
    Expected expected;
    expected.codes = std::move(codes);
    return expected;
  }
};

struct PlainModel {
  std::map<std::string, PowerDomain> domains;
  std::map<std::string, LoadRecord> loads;
  std::map<std::string, RedundancyGroup> groups;
  std::map<std::string, std::uint64_t> sources;
  std::deque<std::pair<std::string, std::uint64_t>> keys;
  std::uint64_t generation = 1;
  std::uint64_t epoch = 0;
  std::uint64_t incarnation = 0;
  std::int64_t created_at = 0;
  std::int64_t updated_at = 0;
  std::int64_t revalidated_at = 0;
  std::int64_t qualified_at = 0;
  std::size_t key_bound = 0;

  std::string parent_of(const std::string& id) const {
    const auto found = domains.find(id);
    if (found == domains.end() || !found->second.parent.has_value()) {
      return {};
    }
    return found->second.parent->value();
  }

  bool below(const std::string& id, const std::string& ancestor) const {
    std::size_t steps = 0;
    for (std::string at = parent_of(id); !at.empty() && steps <= domains.size();
         at = parent_of(at), ++steps) {
      if (at == ancestor) {
        return true;
      }
    }
    return false;
  }

  bool has_cycle() const {
    for (const auto& entry : domains) {
      if (below(entry.first, entry.first)) {
        return true;
      }
    }
    return false;
  }

  static std::vector<std::string> members_of(const RedundancyGroup& group) {
    std::vector<std::string> names;
    for (const DomainId& member : group.members) {
      names.push_back(member.value());
    }
    std::sort(names.begin(), names.end());
    return names;
  }

  bool dependent(const RedundancyGroup& group) const {
    const std::vector<std::string> names = members_of(group);
    for (const std::string& left : names) {
      for (const std::string& right : names) {
        if (below(left, right)) {
          return true;
        }
      }
    }
    return false;
  }

  std::int64_t total_below(const std::string& id, LoadClass load_class) const {
    std::int64_t total = 0;
    for (const auto& entry : loads) {
      const std::string at = entry.second.domain.value();
      if (entry.second.load_class == load_class && (at == id || below(at, id))) {
        total += entry.second.load.milliwatts();
      }
    }
    return total;
  }

  /// What the documented preconditions decide before the request itself is read.
  std::optional<Expected> before(const MutationContext& context) const {
    if (context.as_of.value() < 0 || !context.expected_generation.has_value()) {
      return Expected::refused({StatusCode::InvalidArgument});
    }
    if (context.epoch.value() != epoch || context.incarnation.value() != incarnation) {
      return Expected::refused({StatusCode::StaleAuthority});
    }
    if (context.idempotency_key.has_value()) {
      for (const auto& entry : keys) {
        if (entry.first == context.idempotency_key->value()) {
          Expected replay;
          replay.codes = {StatusCode::Ok};
          replay.generation = entry.second;
          replay.replayed = true;
          return replay;
        }
      }
    }
    if (context.expected_generation->value() != generation) {
      return Expected::refused({StatusCode::StaleGeneration});
    }
    if (context.as_of.value() < created_at) {
      return Expected::refused({StatusCode::InvalidArgument});
    }
    for (const auto& entry : context.expected_source_generations) {
      if (source(entry.first.value()) != entry.second.value()) {
        return Expected::refused({StatusCode::StaleSourceGeneration});
      }
    }
    for (const auto& entry : context.advanced_source_generations) {
      const auto read = context.expected_source_generations.find(entry.first);
      if (read == context.expected_source_generations.end() ||
          entry.second.value() <= read->second.value()) {
        return Expected::refused({StatusCode::InvalidArgument});
      }
    }
    return std::nullopt;
  }

  std::uint64_t source(const std::string& id) const {
    const auto found = sources.find(id);
    return found == sources.end() ? 0 : found->second;
  }

  Expected committed(const MutationContext& context) {
    ++generation;
    updated_at = std::max(updated_at, context.as_of.value());
    for (const auto& entry : context.advanced_source_generations) {
      sources[entry.first.value()] = entry.second.value();
    }
    if (context.idempotency_key.has_value()) {
      keys.emplace_back(context.idempotency_key->value(), generation);
      while (keys.size() > key_bound) {
        keys.pop_front();
      }
    }
    Expected expected;
    expected.codes = {StatusCode::Ok};
    expected.generation = generation;
    return expected;
  }

  static std::optional<Expected> presence_of(bool exists, PresenceExpectation presence) {
    if (presence == PresenceExpectation::MustNotExist && exists) {
      return Expected::refused({StatusCode::AlreadyExists});
    }
    if (presence == PresenceExpectation::MustExist && !exists) {
      return Expected::refused({StatusCode::NotFound});
    }
    return std::nullopt;
  }

  Expected put(const PowerDomain& domain, PresenceExpectation presence,
               const MutationContext& context) {
    if (const auto early = before(context)) {
      return *early;
    }
    const std::string id = domain.id.value();
    if (const auto refused = presence_of(domains.count(id) != 0, presence)) {
      return *refused;
    }
    if (domain.parent.has_value() && *domain.parent == domain.id) {
      return Expected::refused({StatusCode::InvalidArgument});
    }
    const bool malformed = domain.usable_capacity > domain.nominal_capacity;
    if (domain.parent.has_value() && domains.count(domain.parent->value()) == 0) {
      return malformed ? Expected::refused({StatusCode::NotFound, StatusCode::InvalidArgument})
                       : Expected::refused({StatusCode::NotFound});
    }
    if (malformed) {
      return Expected::refused({StatusCode::InvalidArgument});
    }
    PlainModel after = *this;
    after.domains[id] = domain;
    if (after.has_cycle()) {
      return Expected::refused({StatusCode::InvariantViolation});
    }
    for (const auto& entry : after.groups) {
      if (after.dependent(entry.second)) {
        return Expected::refused({StatusCode::InvariantViolation});
      }
    }
    *this = std::move(after);
    return committed(context);
  }

  Expected erase_domain(const std::string& id, const MutationContext& context) {
    if (const auto early = before(context)) {
      return *early;
    }
    if (domains.count(id) == 0) {
      return Expected::refused({StatusCode::NotFound});
    }
    for (const auto& entry : domains) {
      if (parent_of(entry.first) == id) {
        return Expected::refused({StatusCode::Conflict});
      }
    }
    for (const auto& entry : loads) {
      if (entry.second.domain.value() == id) {
        return Expected::refused({StatusCode::Conflict});
      }
    }
    for (const auto& entry : groups) {
      const std::vector<std::string> names = members_of(entry.second);
      if (std::find(names.begin(), names.end(), id) != names.end()) {
        return Expected::refused({StatusCode::Conflict});
      }
    }
    domains.erase(id);
    return committed(context);
  }

  Expected put(const LoadRecord& load, PresenceExpectation presence,
               const MutationContext& context) {
    if (const auto early = before(context)) {
      return *early;
    }
    const std::string id = load.id.value();
    if (const auto refused = presence_of(loads.count(id) != 0, presence)) {
      return *refused;
    }
    std::vector<StatusCode> wrong;
    if (domains.count(load.domain.value()) == 0) {
      wrong.push_back(StatusCode::NotFound);
    }
    if (load.load.milliwatts() <= 0 || load.authority.empty()) {
      wrong.push_back(StatusCode::InvalidArgument);
    }
    if (!wrong.empty()) {
      return Expected::refused(std::move(wrong));
    }
    loads[id] = load;
    return committed(context);
  }

  Expected erase_load(const std::string& id, const MutationContext& context) {
    if (const auto early = before(context)) {
      return *early;
    }
    if (loads.erase(id) == 0) {
      return Expected::refused({StatusCode::NotFound});
    }
    return committed(context);
  }

  Expected put(const RedundancyGroup& group, PresenceExpectation presence,
               const MutationContext& context) {
    if (const auto early = before(context)) {
      return *early;
    }
    const std::string id = group.id.value();
    const std::vector<std::string> names = members_of(group);
    std::vector<StatusCode> wrong;
    if (std::adjacent_find(names.begin(), names.end()) != names.end()) {
      wrong.push_back(StatusCode::DuplicateIdentity);
    }
    if (const auto refused = presence_of(groups.count(id) != 0, presence)) {
      wrong.push_back(refused->codes.front());
      return Expected::refused(std::move(wrong));
    }
    for (const std::string& name : names) {
      if (domains.count(name) == 0) {
        wrong.push_back(StatusCode::NotFound);
        break;
      }
    }
    if (names.size() < 2 || group.required_simultaneous_failures >= names.size()) {
      wrong.push_back(StatusCode::InvalidArgument);
    }
    if (!wrong.empty()) {
      return Expected::refused(std::move(wrong));
    }
    for (const auto& entry : groups) {
      if (entry.first == id) {
        continue;
      }
      const std::vector<std::string> others = members_of(entry.second);
      for (const std::string& name : names) {
        if (std::find(others.begin(), others.end(), name) != others.end()) {
          wrong.push_back(StatusCode::Conflict);
        }
      }
    }
    if (dependent(group)) {
      wrong.push_back(StatusCode::InvariantViolation);
    }
    if (!wrong.empty()) {
      return Expected::refused(std::move(wrong));
    }
    groups[id] = group;
    return committed(context);
  }

  Expected erase_group(const std::string& id, const MutationContext& context) {
    if (const auto early = before(context)) {
      return *early;
    }
    if (groups.erase(id) == 0) {
      return Expected::refused({StatusCode::NotFound});
    }
    return committed(context);
  }

  Expected advance(const std::string& id, std::uint64_t next, const MutationContext& context) {
    if (const auto early = before(context)) {
      return *early;
    }
    const SourceId parsed = source_id(id);
    const auto advanced = context.advanced_source_generations.find(parsed);
    if (context.expected_source_generations.count(parsed) == 0 || next <= source(id) ||
        (advanced != context.advanced_source_generations.end() &&
         advanced->second.value() != next)) {
      return Expected::refused({StatusCode::InvalidArgument});
    }
    sources[id] = next;
    return committed(context);
  }

  Expected revalidate(const RevalidationRequest& request) {
    if (request.as_of.value() < 0) {
      return Expected::refused({StatusCode::InvalidArgument});
    }
    if (request.epoch.value() < epoch ||
        (request.epoch.value() == epoch && request.incarnation.value() < incarnation)) {
      return Expected::refused({StatusCode::StaleAuthority});
    }
    if (request.expected_generation.has_value() &&
        request.expected_generation->value() != generation) {
      return Expected::refused({StatusCode::StaleGeneration});
    }
    if (request.epoch.value() != epoch || request.incarnation.value() != incarnation) {
      epoch = request.epoch.value();
      incarnation = request.incarnation.value();
      ++generation;
      updated_at = std::max(updated_at, request.as_of.value());
      revalidated_at = request.as_of.value();
    }
    qualified_at = request.as_of.value();
    Expected expected;
    expected.codes = {StatusCode::Ok};
    expected.generation = generation;
    return expected;
  }
};

/// Names the first difference between the model and a state, or nothing.
std::string difference(const PlainModel& model, const CapacityState& state) {
  if (state.generation().value() != model.generation) {
    return "generation " + std::to_string(state.generation().value()) + " expected " +
           std::to_string(model.generation);
  }
  if (state.epoch().value() != model.epoch || state.incarnation().value() != model.incarnation) {
    return "binding";
  }
  if (state.created_at().value() != model.created_at ||
      state.updated_at().value() != model.updated_at ||
      state.last_revalidated_at().value() != model.revalidated_at) {
    return "instants";
  }
  if (state.domains().size() != model.domains.size() ||
      state.loads().size() != model.loads.size() ||
      state.groups().size() != model.groups.size()) {
    return "counts";
  }
  for (const auto& entry : model.domains) {
    const DomainId id = domain_id(entry.first);
    const PowerDomain* found = state.find_domain(id);
    if (found == nullptr || found->parent != entry.second.parent ||
        found->nominal_capacity != entry.second.nominal_capacity ||
        found->label != entry.second.label ||
        found->evidence.has_value() != entry.second.evidence.has_value()) {
      return "domain " + entry.first;
    }
    if (state.rolled_up_committed_of(id).milliwatts() !=
            model.total_below(entry.first, LoadClass::Committed) ||
        state.rolled_up_protected_of(id).milliwatts() !=
            model.total_below(entry.first, LoadClass::Protected)) {
      return "rollup of " + entry.first;
    }
    std::string group;
    for (const auto& other : model.groups) {
      const std::vector<std::string> names = PlainModel::members_of(other.second);
      if (std::find(names.begin(), names.end(), entry.first) != names.end()) {
        group = other.first;
      }
    }
    const std::optional<GroupId> named = state.group_of(id);
    if ((named.has_value() ? named->value() : std::string()) != group) {
      return "group of " + entry.first;
    }
  }
  for (const auto& entry : model.loads) {
    const LoadRecord* found = state.find_load(load_id(entry.first));
    if (found == nullptr || found->domain != entry.second.domain ||
        found->load != entry.second.load || found->load_class != entry.second.load_class) {
      return "load " + entry.first;
    }
  }
  for (const auto& entry : model.groups) {
    const RedundancyGroup* found = state.find_group(group_id(entry.first));
    if (found == nullptr ||
        PlainModel::members_of(*found) != PlainModel::members_of(entry.second) ||
        found->required_simultaneous_failures != entry.second.required_simultaneous_failures) {
      return "group " + entry.first;
    }
  }
  std::map<std::string, std::uint64_t> sources;
  for (const auto& entry : state.source_generations()) {
    sources[entry.first.value()] = entry.second.value();
  }
  if (sources != model.sources) {
    return "sources";
  }
  std::deque<std::pair<std::string, std::uint64_t>> keys;
  for (const AppliedOperation& operation : state.applied_operations()) {
    keys.emplace_back(operation.key.value(), operation.generation.value());
  }
  if (keys != model.keys) {
    return "applied keys";
  }
  return {};
}

std::string difference(const PlainModel& model, const EngineStatus& status) {
  if (status.epoch.value() != model.epoch || status.incarnation.value() != model.incarnation) {
    return "status binding";
  }
  if (status.qualified_at.value() != model.qualified_at) {
    return "status qualified_at";
  }
  if (status.domain_count != model.domains.size() || status.load_count != model.loads.size() ||
      status.group_count != model.groups.size() || status.source_count != model.sources.size() ||
      status.applied_operation_count != model.keys.size()) {
    return "status counts";
  }
  if (status.durable &&
      (status.store.generation.value() != model.generation ||
       status.store.epoch.value() != model.epoch ||
       status.store.incarnation.value() != model.incarnation ||
       status.store.updated_at.value() != model.updated_at ||
       status.store.last_revalidated_at.value() != model.revalidated_at ||
       status.store.domain_count != model.domains.size() ||
       status.store.load_count != model.loads.size() ||
       status.store.group_count != model.groups.size() ||
       status.store.source_count != model.sources.size() ||
       status.store.applied_operation_count != model.keys.size())) {
    return "store counters";
  }
  return {};
}

/// Drives one engine and the plain model through the same random requests.
class RandomRun {
 public:
  RandomRun(std::uint64_t seed, std::optional<std::filesystem::path> path) : random_(seed) {
    options_.store_path = std::move(path);
    options_.limits.max_applied_operations = 8;
    options_.epoch = Epoch(2);
    options_.incarnation = Incarnation(5);
    options_.initial_tick = Tick(40);
    model_.key_bound = 8;
    model_.epoch = 2;
    model_.incarnation = 5;
    model_.created_at = model_.updated_at = 40;
    model_.revalidated_at = model_.qualified_at = 40;
    engine_ = open_engine(options_);
  }

  /// False at the first disagreement, which is reported.
  bool run(int operations, int reopen_every) {
    for (int index = 0; index < operations; ++index) {
      if (reopen_every > 0 && index % reopen_every == reopen_every - 1 && !reopen(index)) {
        return false;
      }
      const std::string what = step();
      const EngineStatus status = PC_REQUIRE_OK(engine_->status());
      std::string wrong = failure_;
      if (wrong.empty()) {
        wrong = difference(model_, *PC_REQUIRE_OK(engine_->state()));
      }
      if (wrong.empty()) {
        wrong = difference(model_, status);
      }
      if (!wrong.empty()) {
        PC_CHECK_MSG(false, "operation " + std::to_string(index) + " " + what + ": " + wrong);
        return false;
      }
    }
    return true;
  }

  std::uint64_t commits() const { return model_.generation - 1; }
  const std::set<StatusCode>& seen() const { return seen_; }
  std::uint64_t replays() const { return replays_; }

 private:
  std::uint64_t pick(std::uint64_t bound) { return random_() % bound; }
  bool chance(std::uint64_t percent) { return pick(100) < percent; }
  std::string name(const char* prefix, std::uint64_t bound) {
    return std::string(prefix) + std::to_string(pick(bound));
  }

  PresenceExpectation presence() {
    const std::uint64_t value = pick(4);
    return value == 0   ? PresenceExpectation::MustExist
           : value == 1 ? PresenceExpectation::MustNotExist
                        : PresenceExpectation::Any;
  }

  MutationContext context() {
    MutationContext context;
    context.as_of = Tick(static_cast<std::int64_t>(40 + pick(400)));
    context.epoch = Epoch(model_.epoch);
    context.incarnation = Incarnation(model_.incarnation);
    context.expected_generation = Generation(model_.generation);
    if (chance(25)) {
      const std::string source = name("source.", 4);
      context.expected_source_generations[source_id(source)] =
          Generation(chance(80) ? model_.source(source) : model_.source(source) + 1);
      if (chance(50)) {
        context.advanced_source_generations[source_id(chance(90) ? source : name("source.", 4))] =
            Generation(model_.source(source) + pick(3));
      }
    }
    if (chance(35)) {
      context.idempotency_key = key_of(name("key.", 30));
    }
    if (chance(4)) {
      context.as_of = Tick(chance(50) ? -1 : 39);
    }
    if (chance(3)) {
      context.expected_generation.reset();
    } else if (chance(5)) {
      context.expected_generation = Generation(model_.generation + (chance(50) ? 1 : ~0ULL));
    }
    if (chance(3)) {
      context.epoch = Epoch(model_.epoch + 1);
    } else if (chance(3)) {
      context.incarnation = Incarnation(model_.incarnation + 1);
    }
    return context;
  }

  void judge(const Expected& expected, const Result<CommitResult>& actual) {
    judge_code(expected, actual.status());
    if (failure_.empty() && actual.ok()) {
      if (actual.value().generation.value() != expected.generation ||
          actual.value().already_applied != expected.replayed) {
        failure_ = "answered generation " + std::to_string(actual.value().generation.value()) +
                   " expected " + std::to_string(expected.generation);
      }
      replays_ += expected.replayed ? 1U : 0U;
    }
  }

  void judge_code(const Expected& expected, const Status& actual) {
    seen_.insert(actual.code());
    if (std::find(expected.codes.begin(), expected.codes.end(), actual.code()) ==
        expected.codes.end()) {
      failure_ = "answered " + actual.to_string() + " expected " +
                 to_string(expected.codes.front());
    }
  }

  std::string step() {
    failure_.clear();
    const std::uint64_t kind = pick(100);
    if (kind < 34) {
      const std::string id = name("d.", 14);
      DomainBuilder builder(id);
      const auto watts = static_cast<std::int64_t>(1000 + pick(9000));
      builder.nominal_watts(watts).usable_watts(chance(4) ? watts + 1 : watts);
      builder.label("label " + std::to_string(pick(1000)));
      if (chance(70)) {
        builder.parent(name("d.", 14));
      }
      const std::uint64_t window = pick(4);
      if (window == 0) {
        builder.no_evidence();
      } else if (window == 1) {
        builder.evidence(Tick(0), Tick(static_cast<std::int64_t>(50 + pick(200))));
      } else if (window == 2) {
        builder.evidence(Tick(static_cast<std::int64_t>(100 + pick(200))), Tick(100000));
      }
      const PowerDomain domain = builder.build();
      const PresenceExpectation expectation = presence();
      const MutationContext given = context();
      judge(model_.put(domain, expectation, given),
            engine_->put_domain(domain, expectation, given));
      return "put_domain " + id;
    }
    if (kind < 42) {
      const std::string id = name("d.", 14);
      const MutationContext given = context();
      judge(model_.erase_domain(id, given), engine_->erase_domain(domain_id(id), given));
      return "erase_domain " + id;
    }
    if (kind < 60) {
      const std::string id = name("l.", 20);
      LoadRecord load = make_load(id, name("d.", 14), static_cast<std::int64_t>(1 + pick(500)),
                                  chance(30) ? LoadClass::Protected : LoadClass::Committed);
      if (chance(4)) {
        load.load = Power(0);
      } else if (chance(4)) {
        load.authority = AuthorityRef();
      }
      const PresenceExpectation expectation = presence();
      const MutationContext given = context();
      judge(model_.put(load, expectation, given), engine_->put_load(load, expectation, given));
      return "put_load " + id;
    }
    if (kind < 68) {
      const std::string id = name("l.", 20);
      const MutationContext given = context();
      judge(model_.erase_load(id, given), engine_->erase_load(load_id(id), given));
      return "erase_load " + id;
    }
    if (kind < 80) {
      const std::string id = name("g.", 4);
      std::vector<std::string> members;
      const std::uint64_t count = 1 + pick(4);
      for (std::uint64_t index = 0; index < count; ++index) {
        members.push_back(name("d.", 14));
      }
      const RedundancyGroup group =
          make_group(id, members, static_cast<std::uint32_t>(pick(3)));
      const PresenceExpectation expectation = presence();
      const MutationContext given = context();
      judge(model_.put(group, expectation, given), engine_->put_group(group, expectation, given));
      return "put_group " + id;
    }
    if (kind < 85) {
      const std::string id = name("g.", 4);
      const MutationContext given = context();
      judge(model_.erase_group(id, given), engine_->erase_group(group_id(id), given));
      return "erase_group " + id;
    }
    if (kind < 93) {
      const std::string id = name("source.", 4);
      MutationContext given = context();
      if (chance(80)) {
        given.expected_source_generations[source_id(id)] = Generation(model_.source(id));
      }
      const std::uint64_t next = model_.source(id) + pick(4);
      judge(model_.advance(id, next, given),
            engine_->advance_source_generation(source_id(id), Generation(next), given));
      return "advance_source_generation " + id;
    }
    RevalidationRequest request = binding(model_.epoch, model_.incarnation,
                                          Tick(static_cast<std::int64_t>(pick(500))));
    const std::uint64_t move = pick(10);
    if (move == 0) {
      request.epoch = Epoch(model_.epoch + 1);
      request.incarnation = Incarnation(pick(4));
    } else if (move == 1) {
      request.incarnation = Incarnation(model_.incarnation + 1);
    } else if (move == 2) {
      request.epoch = Epoch(model_.epoch - 1);
      request.incarnation = Incarnation(model_.incarnation + 9);
    } else if (move == 3) {
      request.as_of = Tick(-5);
    } else if (move == 4) {
      request.expected_generation = Generation(model_.generation + 1);
    } else if (move == 5) {
      request.expected_generation = Generation(model_.generation);
    }
    revalidate(request);
    return "revalidate_recovered_state";
  }

  void revalidate(const RevalidationRequest& request) {
    const Expected expected = model_.revalidate(request);
    const Result<RevalidationReport> actual = engine_->revalidate_recovered_state(request);
    judge_code(expected, actual.status());
    if (!failure_.empty() || !actual.ok()) {
      return;
    }
    std::size_t current = 0;
    std::size_t missing = 0;
    std::size_t outside = 0;
    for (const auto& entry : model_.domains) {
      const std::optional<EvidenceRef>& evidence = entry.second.evidence;
      if (!evidence.has_value()) {
        ++missing;
      } else if (evidence->observed_at <= request.as_of && request.as_of < evidence->valid_until) {
        ++current;
      } else {
        ++outside;
      }
    }
    const RevalidationReport& report = actual.value();
    if (report.generation.value() != expected.generation || report.epoch != request.epoch ||
        report.incarnation != request.incarnation || report.as_of != request.as_of ||
        report.domains_total != model_.domains.size() || report.domains_current != current ||
        report.domains_missing_evidence != missing || report.domains_stale != outside ||
        report.missing_evidence_domains.size() != missing ||
        report.stale_domains.size() != outside ||
        report.all_evidence_current != (missing + outside == 0)) {
      failure_ = "the revalidation report";
    }
  }

  bool reopen(int index) {
    PC_CHECK(engine_->close().ok());
    const auto stored = PC_REQUIRE_OK(CapacityStore::read_file(*options_.store_path, {}));
    std::string wrong = difference(model_, *stored);
    engine_ = open_engine(options_);
    if (wrong.empty()) {
      wrong = difference(model_, *PC_REQUIRE_OK(engine_->state()));
    }
    // Pending until it is qualified, for a mutation as for a query.
    PC_REQUIRE_STATUS(engine_->erase_load(load_id("l.0"), context()), StatusCode::NotRevalidated);
    failure_.clear();
    revalidate(binding(model_.epoch, model_.incarnation,
                       Tick(static_cast<std::int64_t>(pick(500)))));
    if (wrong.empty()) {
      wrong = failure_;
    }
    PC_CHECK_MSG(wrong.empty(), "reopened before operation " + std::to_string(index) + ": " + wrong);
    return wrong.empty();
  }

  std::mt19937_64 random_;
  EngineOptions options_;
  PlainModel model_;
  std::unique_ptr<CapacityEngine> engine_;
  std::string failure_;
  std::set<StatusCode> seen_;
  std::uint64_t replays_ = 0;
};

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr bool kFullRounds = false;
#else
constexpr bool kFullRounds = true;
#endif

}  // namespace

// ---------------------------------------------------------------------------
// Preconditions
// ---------------------------------------------------------------------------

PC_TEST(mutation, a_request_wrong_in_two_ways_names_the_first_documented_reason) {
  EngineOptions options;
  options.initial_tick = Tick(10);
  auto engine = open_engine(options);
  PC_CHECK(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                              context_for(*engine, Tick(10)))
               .ok());

  struct Wrong {
    std::string name;
    StatusCode code;
    std::function<void(MutationContext&)> apply;
  };
  const SourceId topology = source_id("topology");
  const std::vector<Wrong> wrongs = {
      {"negative instant", StatusCode::InvalidArgument,
       [](MutationContext& context) { context.as_of = Tick(-1); }},
      {"no expected generation", StatusCode::InvalidArgument,
       [](MutationContext& context) { context.expected_generation.reset(); }},
      {"other epoch", StatusCode::StaleAuthority,
       [](MutationContext& context) { context.epoch = Epoch(7); }},
      {"stale generation", StatusCode::StaleGeneration,
       [](MutationContext& context) {
         if (context.expected_generation.has_value()) {
           context.expected_generation = Generation(1);
         }
       }},
      {"stale source", StatusCode::StaleSourceGeneration,
       [&](MutationContext& context) {
         context.expected_source_generations[topology] = Generation(3);
       }},
      {"source not read", StatusCode::InvalidArgument,
       [&](MutationContext& context) {
         context.advanced_source_generations[source_id("policy")] = Generation(3);
       }},
  };
  const std::string before = picture(*engine);
  for (std::size_t first = 0; first < wrongs.size(); ++first) {
    for (std::size_t second = first; second < wrongs.size(); ++second) {
      MutationContext context = context_for(*engine, Tick(10));
      wrongs[first].apply(context);
      wrongs[second].apply(context);
      // The request itself is wrong as well: the identity exists already.
      const auto answer = engine->put_domain(plain_domain("pdu.a"),
                                             PresenceExpectation::MustNotExist, context);
      PC_CHECK_MSG(answer.status().code() == wrongs[first].code,
                   wrongs[first].name + " with " + wrongs[second].name + ": " +
                       answer.status().to_string());
    }
  }
  PC_CHECK_EQ(picture(*engine), before);
}

PC_TEST(mutation, advancing_a_source_requires_that_it_was_declared_as_read) {
  auto engine = open_engine(EngineOptions{});
  const SourceId topology = source_id("topology");
  const std::string before = picture(*engine);
  PC_REQUIRE_STATUS(engine->advance_source_generation(topology, Generation(1),
                                                      context_for(*engine, Tick(0))),
                    StatusCode::InvalidArgument);
  PC_CHECK_EQ(picture(*engine), before);

  // Another source that was read does not stand for this one.
  MutationContext other = context_for(*engine, Tick(0));
  other.expected_source_generations[source_id("policy")] = Generation(0);
  PC_REQUIRE_STATUS(engine->advance_source_generation(topology, Generation(1), other),
                    StatusCode::InvalidArgument);
  PC_CHECK_EQ(picture(*engine), before);

  MutationContext read = context_for(*engine, Tick(0));
  read.expected_source_generations[topology] = Generation(0);
  PC_CHECK(engine->advance_source_generation(topology, Generation(4), read).ok());
  PC_CHECK_EQ(PC_REQUIRE_OK(engine->state())->find_source_generation(topology).value_or(
                  Generation(0)),
              Generation(4));
}

PC_TEST(mutation, a_source_is_never_advanced_to_two_generations_at_once) {
  auto engine = open_engine(EngineOptions{});
  const SourceId topology = source_id("topology");
  MutationContext context = context_for(*engine, Tick(0));
  context.expected_source_generations[topology] = Generation(0);
  context.advanced_source_generations[topology] = Generation(2);
  const std::string before = picture(*engine);
  PC_REQUIRE_STATUS(engine->advance_source_generation(topology, Generation(9), context),
                    StatusCode::InvalidArgument);
  PC_CHECK_EQ(picture(*engine), before);

  // Said twice with the same value it is one statement.
  context.advanced_source_generations[topology] = Generation(9);
  PC_CHECK(engine->advance_source_generation(topology, Generation(9), context).ok());
  PC_CHECK_EQ(PC_REQUIRE_OK(engine->state())->find_source_generation(topology).value_or(
                  Generation(0)),
              Generation(9));
}

// ---------------------------------------------------------------------------
// Idempotency
// ---------------------------------------------------------------------------

PC_TEST(mutation, a_recorded_key_is_answered_after_a_reopen_and_touches_nothing) {
  TempDir directory;
  EngineOptions options = on_disk(directory.file("keys.pcstore"));
  options.limits.max_applied_operations = 3;
  MutationContext lost;
  Generation recorded;
  {
    auto engine = open_engine(options);
    // A key used by a refused mutation stays free.
    MutationContext refused = context_for(*engine, Tick(0));
    refused.idempotency_key = key_of("op.first");
    PC_REQUIRE_STATUS(engine->erase_domain(domain_id("pdu.none"), refused), StatusCode::NotFound);
    lost = refused;
    recorded = PC_REQUIRE_OK(engine->put_domain(plain_domain("pdu.a"),
                                                PresenceExpectation::MustNotExist, lost))
                   .generation;
    PC_CHECK_EQ(recorded, Generation(2));
  }
  auto engine = open_engine(options);
  PC_REQUIRE_STATUS(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                                       lost),
                    StatusCode::NotRevalidated);
  PC_CHECK(engine->revalidate_recovered_state(binding(0, 0, Tick(0))).ok());
  const std::string bytes = bytes_of(*options.store_path);
  const std::string before = picture(*engine);
  const CommitResult replay = PC_REQUIRE_OK(engine->put_domain(
      plain_domain("pdu.a"), PresenceExpectation::MustNotExist, lost));
  PC_CHECK(replay.already_applied);
  PC_CHECK_EQ(replay.generation, recorded);
  PC_CHECK_EQ(picture(*engine), before);
  PC_CHECK(bytes_of(*options.store_path) == bytes);

  // The binding and an explicit precondition are still required.
  MutationContext stale = lost;
  stale.incarnation = Incarnation(1);
  PC_REQUIRE_STATUS(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::Any, stale),
                    StatusCode::StaleAuthority);
  MutationContext open = lost;
  open.expected_generation.reset();
  PC_REQUIRE_STATUS(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::Any, open),
                    StatusCode::InvalidArgument);

  // Three younger keys push the oldest one out; then it is a new request.
  for (int index = 0; index < 3; ++index) {
    MutationContext context = context_for(*engine, Tick(0));
    context.idempotency_key = key_of("op.later." + std::to_string(index));
    PC_CHECK(engine->put_domain(plain_domain("pdu." + std::to_string(index)),
                                PresenceExpectation::MustNotExist, context)
                 .ok());
  }
  PC_REQUIRE_STATUS(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                                       lost),
                    StatusCode::StaleGeneration);
}

// ---------------------------------------------------------------------------
// The authority binding
// ---------------------------------------------------------------------------

PC_TEST(mutation, moving_the_binding_commits_in_memory_as_it_does_on_disk) {
  TempDir directory;
  auto durable = open_engine(on_disk(directory.file("binding.pcstore")));
  auto memory = open_engine(EngineOptions{});
  std::vector<std::string> answers;
  for (CapacityEngine* engine : {durable.get(), memory.get()}) {
    PC_CHECK(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                                context_for(*engine, Tick(5)))
                 .ok());
    std::string text;
    const auto note = [&](const RevalidationRequest& request) {
      const auto report = engine->revalidate_recovered_state(request);
      const auto state = PC_REQUIRE_OK(engine->state());
      const EngineStatus status = PC_REQUIRE_OK(engine->status());
      text += std::string(to_string(report.status().code())) + " report " +
              (report.ok() ? std::to_string(report.value().generation.value()) : "-") + " at " +
              std::to_string(state->generation().value()) + " epoch " +
              std::to_string(state->epoch().value()) + "." +
              std::to_string(state->incarnation().value()) + " bound " +
              std::to_string(status.epoch.value()) + "." +
              std::to_string(status.incarnation.value()) + " updated " +
              std::to_string(state->updated_at().value()) + "\n";
    };
    note(binding(0, 0, Tick(6)));  // the same binding commits nothing
    note(binding(1, 4, Tick(7)));
    note(binding(1, 4, Tick(8)));
    note(binding(1, 3, Tick(9)));
    note(binding(0, 9, Tick(9)));
    note(binding(2, 0, Tick(3)));  // a newer epoch starts its own incarnations
    answers.push_back(text);
  }
  PC_CHECK_EQ(answers[1], answers[0]);
  const auto state = PC_REQUIRE_OK(memory->state());
  PC_CHECK_EQ(state->epoch(), Epoch(2));
  PC_CHECK_EQ(state->incarnation(), Incarnation(0));
  PC_CHECK_EQ(state->generation(), Generation(4));
}

PC_TEST(mutation, a_read_only_engine_never_accepts_a_binding_it_cannot_record) {
  TempDir directory;
  EngineOptions options = on_disk(directory.file("reader.pcstore"));
  options.epoch = Epoch(3);
  options.incarnation = Incarnation(1);
  {
    auto writer = open_engine(options);
    PC_CHECK(writer->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                                context_for(*writer, Tick(0)))
                 .ok());
  }
  options.read_only = true;
  auto reader = open_engine(options);
  PC_REQUIRE_STATUS(reader->revalidate_recovered_state(binding(4, 0, Tick(1))),
                    StatusCode::ReadOnly);
  PC_CHECK_EQ(reader->lifecycle(), EngineLifecycle::RecoveredPendingRevalidation);
  PC_CHECK_EQ(PC_REQUIRE_OK(reader->status()).epoch, Epoch(3));

  PC_CHECK(reader->revalidate_recovered_state(binding(3, 1, Tick(1))).ok());
  PC_REQUIRE_STATUS(reader->revalidate_recovered_state(binding(3, 2, Tick(1))),
                    StatusCode::ReadOnly);
  CapacityQuery query;
  query.domain = domain_id("pdu.a");
  query.as_of = Tick(1);
  query.expected_epoch = Epoch(3);
  query.expected_incarnation = Incarnation(1);
  PC_CHECK(reader->assess(query).ok());
  PC_REQUIRE_STATUS(reader->put_domain(plain_domain("pdu.b"), PresenceExpectation::Any,
                                       context_for(*reader, Tick(1))),
                    StatusCode::ReadOnly);
}

// ---------------------------------------------------------------------------
// Failed commits and the end of the range
// ---------------------------------------------------------------------------

PC_TEST(mutation, the_last_generation_is_never_followed_by_generation_zero) {
  TempDir directory;
  const std::filesystem::path path = directory.file("last.pcstore");
  const std::uint64_t last = std::numeric_limits<std::uint64_t>::max();
  write_store_at(path, Generation(last - 1));

  auto engine = open_engine(on_disk(path));
  PC_CHECK(engine->revalidate_recovered_state(binding(0, 0, Tick(1))).ok());
  MutationContext context = context_for(*engine, Tick(1));
  context.idempotency_key = key_of("op.last");
  PC_CHECK_EQ(PC_REQUIRE_OK(engine->put_domain(plain_domain("pdu.b"),
                                               PresenceExpectation::MustNotExist, context))
                  .generation.value(),
              last);

  const std::string before = picture(*engine);
  const std::string bytes = bytes_of(path);
  PC_REQUIRE_STATUS(engine->put_domain(plain_domain("pdu.c"), PresenceExpectation::MustNotExist,
                                       context_for(*engine, Tick(1))),
                    StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(engine->erase_domain(domain_id("pdu.b"), context_for(*engine, Tick(1))),
                    StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(engine->revalidate_recovered_state(binding(1, 0, Tick(1))),
                    StatusCode::LimitExceeded);
  PC_CHECK_EQ(picture(*engine), before);
  PC_CHECK(bytes_of(path) == bytes);
  // Nothing new can be committed, but a lost answer can still be asked again and the
  // same binding can still be qualified.
  PC_CHECK(PC_REQUIRE_OK(engine->put_domain(plain_domain("pdu.b"),
                                            PresenceExpectation::MustNotExist, context))
               .already_applied);
  PC_CHECK(engine->revalidate_recovered_state(binding(0, 0, Tick(2))).ok());
  PC_CHECK(engine->close().ok());
  PC_CHECK(CapacityStore::verify_file(path).ok());
}

PC_TEST(mutation, a_failed_commit_leaves_everything_and_the_next_one_works) {
  TempDir directory;
  const std::filesystem::path path = directory.file("blocked.pcstore");
  const std::filesystem::path aside = directory.file("aside.bin");
  auto engine = open_engine(on_disk(path));
  const SourceId topology = source_id("topology");
  MutationContext context = context_for(*engine, Tick(0));
  context.expected_source_generations[topology] = Generation(0);
  context.advanced_source_generations[topology] = Generation(1);
  context.idempotency_key = key_of("op.0");
  PC_CHECK(engine->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist, context)
               .ok());

  // A directory with content stands where the store has to be published.
  std::error_code error;
  std::filesystem::rename(path, aside, error);
  PC_CHECK(!error);
  std::filesystem::create_directories(path / "inside", error);
  PC_CHECK(!error);

  const std::string before = picture(*engine);
  MutationContext blocked = context_for(*engine, Tick(9));
  blocked.expected_source_generations[topology] = Generation(1);
  blocked.advanced_source_generations[topology] = Generation(2);
  blocked.idempotency_key = key_of("op.1");
  PC_CHECK(!engine->put_domain(plain_domain("pdu.b"), PresenceExpectation::MustNotExist, blocked)
                .ok());
  PC_CHECK(!engine->revalidate_recovered_state(binding(1, 0, Tick(9))).ok());
  PC_CHECK_EQ(picture(*engine), before);

  std::filesystem::remove_all(path, error);
  std::filesystem::rename(aside, path, error);
  PC_CHECK(!error);
  // The very same request goes through: neither its key nor its source was used up.
  const CommitResult again = PC_REQUIRE_OK(engine->put_domain(
      plain_domain("pdu.b"), PresenceExpectation::MustNotExist, blocked));
  PC_CHECK(!again.already_applied);
  PC_CHECK_EQ(again.generation, Generation(3));
  PC_CHECK_EQ(PC_REQUIRE_OK(engine->revalidate_recovered_state(binding(1, 0, Tick(9)))).generation,
              Generation(4));
  PC_CHECK(engine->close().ok());
  const auto stored = PC_REQUIRE_OK(CapacityStore::read_file(path, {}));
  PC_CHECK_EQ(stored->generation(), Generation(4));
  PC_CHECK_EQ(stored->domain_count(), std::size_t{2});
  PC_CHECK_EQ(stored->epoch(), Epoch(1));
}

PC_TEST(mutation, a_model_above_the_store_bound_is_refused_and_can_shrink_again) {
  TempDir directory;
  EngineOptions options = on_disk(directory.file("small.pcstore"));
  options.limits.max_store_bytes = 4096;
  auto engine = open_engine(options);
  int accepted = 0;
  Status last = Status::success();
  for (int index = 0; index < 64 && last.ok(); ++index) {
    const std::string before = picture(*engine);
    last = engine
               ->put_domain(DomainBuilder("pdu." + std::to_string(index))
                                .nominal_watts(1000)
                                .usable_watts(1000)
                                .label(std::string(200, 'x'))
                                .build(),
                            PresenceExpectation::MustNotExist, context_for(*engine, Tick(0)))
               .status();
    if (last.ok()) {
      ++accepted;
    } else {
      PC_CHECK_EQ(picture(*engine), before);
    }
  }
  PC_CHECK_EQ(last.code(), StatusCode::LimitExceeded);
  PC_CHECK(accepted > 2);
  PC_CHECK(engine->erase_domain(domain_id("pdu.0"), context_for(*engine, Tick(0))).ok());
  PC_CHECK(engine
               ->put_domain(plain_domain("pdu.small"), PresenceExpectation::MustNotExist,
                            context_for(*engine, Tick(0)))
               .ok());
}

// ---------------------------------------------------------------------------
// The plain model
// ---------------------------------------------------------------------------

PC_TEST(mutation, random_requests_in_memory_agree_with_a_plain_model) {
  std::set<StatusCode> seen;
  std::uint64_t commits = 0;
  std::uint64_t replays = 0;
  for (std::uint64_t seed = 1; seed <= (kFullRounds ? 6U : 2U); ++seed) {
    RandomRun run(seed * 7919, std::nullopt);
    if (!run.run(kFullRounds ? 2000 : 400, 0)) {
      return;
    }
    seen.insert(run.seen().begin(), run.seen().end());
    commits += run.commits();
    replays += run.replays();
  }
  PC_CHECK(commits > (kFullRounds ? 200U : 50U));
  if (kFullRounds) {
    PC_CHECK(replays > 50);
    for (const StatusCode code :
         {StatusCode::InvalidArgument, StatusCode::NotFound, StatusCode::AlreadyExists,
          StatusCode::DuplicateIdentity, StatusCode::Conflict, StatusCode::StaleGeneration,
          StatusCode::StaleAuthority, StatusCode::StaleSourceGeneration,
          StatusCode::InvariantViolation}) {
      PC_CHECK_MSG(seen.count(code) == 1, std::string("never answered ") + to_string(code));
    }
  }
}

PC_TEST(mutation, random_requests_on_disk_agree_with_a_plain_model_across_reopens) {
  TempDir directory;
  RandomRun run(20261229, directory.file("random.pcstore"));
  PC_CHECK(run.run(kFullRounds ? 400 : 150, 23));
  PC_CHECK(run.commits() > 20);
}

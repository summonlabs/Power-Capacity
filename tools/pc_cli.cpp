// Power Capacity administration and inspection tool.
//
// Every command is deterministic: it reads only the named store, the named
// instant, and the authority binding given on the command line, and it never
// consults a wall clock for an authoritative decision.

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <shellapi.h>
#endif

#include "cli_json.hpp"
#include "power_capacity/engine.hpp"
#include "power_capacity/store.hpp"
#include "power_capacity/version.hpp"

namespace {

using power_capacity::CapacityEngine;
using power_capacity::CapacityQuery;
using power_capacity::CandidateLoad;
using power_capacity::DomainId;
using power_capacity::EngineLifecycle;
using power_capacity::EngineOptions;
using power_capacity::Epoch;
using power_capacity::EvaluationContext;
using power_capacity::EvidenceId;
using power_capacity::EvidenceRef;
using power_capacity::Generation;
using power_capacity::GroupId;
using power_capacity::IdempotencyKey;
using power_capacity::Incarnation;
using power_capacity::LoadId;
using power_capacity::LoadRecord;
using power_capacity::MutationContext;
using power_capacity::Power;
using power_capacity::PowerDomain;
using power_capacity::Ratio;
using power_capacity::ReasonCode;
using power_capacity::RedundancyGroup;
using power_capacity::ResourceLimits;
using power_capacity::Revision;
using power_capacity::SourceId;
using power_capacity::Status;
using power_capacity::StatusCode;
using power_capacity::StoreIdentity;
using power_capacity::StoreReadOptions;
using power_capacity::Tick;

constexpr int kExitOk = 0;
constexpr int kExitFailure = 1;
constexpr int kExitUsage = 2;

/// The options that stand alone. Every other option takes a value.
constexpr std::string_view kFlagOptions[] = {
    "json",       "read-only",      "writable", "create", "enforce-path-binding",
    "must-exist", "must-not-exist", "help",     "version"};

bool is_flag_option(std::string_view name) {
  return std::find(std::begin(kFlagOptions), std::end(kFlagOptions), name) !=
         std::end(kFlagOptions);
}

class Arguments {
 public:
  static Arguments parse(const std::vector<std::string>& tokens) {
    Arguments arguments;
    for (std::size_t index = 0; index < tokens.size(); ++index) {
      std::string token = tokens[index];
      if (token.rfind("--", 0) != 0) {
        arguments.positional_.push_back(std::move(token));
        continue;
      }
      token.erase(0, 2);
      const std::size_t equals = token.find('=');
      if (equals != std::string::npos) {
        arguments.values_[token.substr(0, equals)].push_back(token.substr(equals + 1));
        continue;
      }
      if (!is_flag_option(token) && index + 1 < tokens.size() &&
          tokens[index + 1].rfind("--", 0) != 0) {
        arguments.values_[token].push_back(tokens[index + 1]);
        ++index;
      } else {
        arguments.flags_.insert(std::move(token));
      }
    }
    return arguments;
  }

  bool has(std::string_view name) const {
    return values_.find(std::string(name)) != values_.end() ||
           flags_.find(std::string(name)) != flags_.end();
  }
  bool flag(std::string_view name) const { return flags_.find(std::string(name)) != flags_.end(); }

  std::optional<std::string> get(std::string_view name) const {
    const auto found = values_.find(std::string(name));
    if (found == values_.end() || found->second.empty()) {
      return std::nullopt;
    }
    return found->second.back();
  }

  std::vector<std::string> get_all(std::string_view name) const {
    const auto found = values_.find(std::string(name));
    if (found == values_.end()) {
      return {};
    }
    return found->second;
  }

  std::string require(std::string_view name) const {
    const std::optional<std::string> value = get(name);
    return value.has_value() ? *value : std::string();
  }

  const std::vector<std::string>& positional() const { return positional_; }
  /// Every option that was given with a value, and every one that was given without.
  const std::map<std::string, std::vector<std::string>>& values() const { return values_; }
  const std::set<std::string>& flags() const { return flags_; }

 private:
  std::map<std::string, std::vector<std::string>> values_;
  std::set<std::string> flags_;
  std::vector<std::string> positional_;
};

/// Reads a decimal integer that fills the whole text: digits, with at most one
/// sign in front of them.
template <typename Integer>
Status parse_integer(std::string_view name, const std::string& text, Integer& out) {
  if (text.empty()) {
    return Status::error(StatusCode::InvalidArgument, std::string(name) + " must not be empty");
  }
  const std::size_t sign = text.front() == '+' || text.front() == '-' ? 1 : 0;
  if (text.size() == sign || text.find_first_not_of("0123456789", sign) != std::string::npos) {
    return Status::error(StatusCode::InvalidArgument,
                         std::string(name) + " must be a decimal integer, got '" + text + "'");
  }
  if constexpr (!std::numeric_limits<Integer>::is_signed) {
    if (text.front() == '-') {
      return Status::error(StatusCode::InvalidArgument,
                           std::string(name) + " must not be negative");
    }
  }
  const char* const first = text.data() + (text.front() == '+' ? 1 : 0);
  Integer value = 0;
  if (std::from_chars(first, text.data() + text.size(), value, 10).ec != std::errc()) {
    return Status::error(StatusCode::InvalidArgument,
                         std::string(name) + " is outside the supported range, got '" + text + "'");
  }
  out = value;
  return Status::success();
}

Status parse_i64(std::string_view name, const std::string& text, std::int64_t& out) {
  return parse_integer(name, text, out);
}

Status parse_u64(std::string_view name, const std::string& text, std::uint64_t& out) {
  return parse_integer(name, text, out);
}

Status parse_tick(std::string_view name, const std::string& text, std::int64_t& out) {
  const Status status = parse_i64(name, text, out);
  if (status.ok() && out < 0) {
    return Status::error(StatusCode::InvalidArgument,
                         std::string(name) + " must not be negative");
  }
  return status;
}

Status required_flag(const Arguments& arguments, std::string_view name, std::string& out) {
  if (!arguments.has(name)) {
    return Status::error(StatusCode::InvalidArgument, "missing required option --" + std::string(name));
  }
  out = arguments.require(name);
  return Status::success();
}

Status required_tick(const Arguments& arguments, std::string_view name, Tick& out) {
  std::string text;
  const Status status = required_flag(arguments, name, text);
  if (!status.ok()) {
    return status;
  }
  std::int64_t value = 0;
  const Status parsed = parse_tick(name, text, value);
  if (!parsed.ok()) {
    return parsed;
  }
  out = Tick(value);
  return Status::success();
}

Status required_generation(const Arguments& arguments, std::string_view name, Generation& out) {
  std::string text;
  const Status status = required_flag(arguments, name, text);
  if (!status.ok()) {
    return status;
  }
  std::uint64_t value = 0;
  const Status parsed = parse_u64(name, text, value);
  if (!parsed.ok()) {
    return parsed;
  }
  out = Generation(value);
  return Status::success();
}

Status required_watts(const Arguments& arguments, std::string_view name, Power& out) {
  std::string text;
  const Status status = required_flag(arguments, name, text);
  if (!status.ok()) {
    return status;
  }
  std::int64_t value = 0;
  const Status parsed = parse_i64(name, text, value);
  if (!parsed.ok()) {
    return parsed;
  }
  const power_capacity::Result<Power> watts = Power::from_watts(value);
  if (!watts.ok()) {
    return watts.status();
  }
  out = watts.value();
  return Status::success();
}

Status optional_ratio(const Arguments& arguments, std::string_view name, std::int32_t fallback,
                      Ratio& out) {
  if (!arguments.has(name)) {
    const power_capacity::Result<Ratio> ratio = Ratio::from_basis_points(fallback);
    if (!ratio.ok()) {
      return ratio.status();
    }
    out = ratio.value();
    return Status::success();
  }
  std::int64_t value = 0;
  const Status parsed = parse_i64(name, arguments.require(name), value);
  if (!parsed.ok()) {
    return parsed;
  }
  if (value < 0 || value > Ratio::scale) {
    return Status::error(StatusCode::InvalidArgument,
                         std::string(name) + " must be in [0, 10000]");
  }
  const power_capacity::Result<Ratio> ratio = Ratio::from_basis_points(static_cast<std::int32_t>(value));
  if (!ratio.ok()) {
    return ratio.status();
  }
  out = ratio.value();
  return Status::success();
}

/// True when everything written so far has reached standard output. The stream
/// alone does not tell: the C library below it may still hold, or have lost, the
/// bytes.
bool output_written() {
  std::cout.flush();
  return static_cast<bool>(std::cout) && std::fflush(stdout) == 0 && std::ferror(stdout) == 0;
}

/// The exit code of a command whose answer was written. A caller that did not get
/// the answer must not read a success.
int answered(int exit_code) {
  if (output_written()) {
    return exit_code;
  }
  std::cerr << "power-capacity: the answer could not be written to standard output\n";
  return exit_code == kExitOk ? kExitFailure : exit_code;
}

void emit(const power_capacity::cli::Report& report, bool json) {
  std::cout << (json ? report.render_json() : report.render_text());
}

void emit_error(const Status& status, bool json) {
  power_capacity::cli::Report report;
  report.boolean("ok", false);
  report.text("error", power_capacity::to_string(status.code()));
  report.text("message", status.message());
  emit(report, json);
}

void emit_ok(const power_capacity::cli::Report& report, bool json) {
  power_capacity::cli::Report combined;
  combined.boolean("ok", true);
  combined.append(report);
  emit(combined, json);
}

std::filesystem::path store_path(const Arguments& arguments) {
  const std::string text = arguments.require("store");
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

Status expected_identity(const Arguments& arguments, std::optional<StoreIdentity>& out) {
  if (!arguments.has("store-id")) {
    return Status::success();
  }
  const power_capacity::Result<StoreIdentity> identity =
      StoreIdentity::parse(arguments.require("store-id"));
  if (!identity.ok()) {
    return Status::error(identity.status().code(), "store-id: " + identity.status().message());
  }
  out = identity.value();
  return Status::success();
}

Status apply_authority_options(const Arguments& arguments, Epoch& epoch, Incarnation& incarnation) {
  if (arguments.has("epoch")) {
    std::uint64_t value = 0;
    const Status status = parse_u64("epoch", arguments.require("epoch"), value);
    if (!status.ok()) {
      return status;
    }
    epoch = Epoch(value);
  }
  if (arguments.has("incarnation")) {
    std::uint64_t value = 0;
    const Status status = parse_u64("incarnation", arguments.require("incarnation"), value);
    if (!status.ok()) {
      return status;
    }
    incarnation = Incarnation(value);
  }
  return Status::success();
}

/// What a command needs from the state it recovers from a store.
enum class Qualification {
  /// The command asks or changes something at `--as-of-tick`.
  Required,
  /// The command only describes the engine; it qualifies it when an instant is given.
  WhenInstantGiven,
  /// The command qualifies the state itself.
  ByCommand,
};

/// Qualifies recovered state for the authority binding the store already
/// records.
///
/// Implicit qualification never moves the binding. A caller that supplies a
/// different `--epoch` or `--incarnation` is told so and pointed at the
/// `revalidate` command, because moving the binding is itself an authoritative
/// act that advances the generation and must be stated explicitly.
///
/// The generation the caller expects is not compared here. The command itself
/// compares it, and a mutation does so only after it has answered the replay of an
/// idempotency key.
Status qualify(CapacityEngine& engine, const Arguments& arguments, Qualification qualification) {
  if (qualification == Qualification::ByCommand ||
      engine.lifecycle() == EngineLifecycle::Current) {
    return Status::success();
  }
  if (engine.lifecycle() == EngineLifecycle::Closed) {
    return Status::error(StatusCode::Closed, "engine is closed");
  }
  const power_capacity::Result<power_capacity::EngineStatus> current = engine.status();
  if (!current.ok()) {
    return current.status();
  }
  Epoch requested_epoch = current.value().epoch;
  Incarnation requested_incarnation = current.value().incarnation;
  const Status parsed = apply_authority_options(arguments, requested_epoch, requested_incarnation);
  if (!parsed.ok()) {
    return parsed;
  }
  if (requested_epoch != current.value().epoch ||
      requested_incarnation != current.value().incarnation) {
    return Status::error(
        StatusCode::StaleAuthority,
        "the store is bound to epoch " + std::to_string(current.value().epoch.value()) +
            " incarnation " + std::to_string(current.value().incarnation.value()) +
            "; moving the binding is an authoritative act, so use the revalidate command");
  }
  if (qualification == Qualification::WhenInstantGiven && !arguments.has("as-of-tick")) {
    return Status::success();
  }

  Tick as_of;
  Status status = required_tick(arguments, "as-of-tick", as_of);
  if (!status.ok()) {
    return Status::error(status.code(),
                         "opening recovered state requires --as-of-tick: " + status.message());
  }
  power_capacity::RevalidationRequest request;
  request.as_of = as_of;
  request.epoch = requested_epoch;
  request.incarnation = requested_incarnation;
  const power_capacity::Result<power_capacity::RevalidationReport> report =
      engine.revalidate_recovered_state(request);
  if (!report.ok()) {
    return report.status();
  }
  return Status::success();
}

/// Reads every `<id>=<generation>` value of one option. A second generation for
/// the same source would silently replace a precondition the caller stated.
Status parse_source_generations(const Arguments& arguments, const std::string& name,
                                std::map<SourceId, Generation>& out) {
  for (const std::string& entry : arguments.get_all(name)) {
    const std::size_t equals = entry.find('=');
    if (equals == std::string::npos) {
      return Status::error(StatusCode::InvalidArgument,
                           "--" + name + " expects <id>=<generation>, got '" + entry + "'");
    }
    const power_capacity::Result<SourceId> source =
        SourceId::parse(entry.substr(0, equals), ResourceLimits::defaults().max_identifier_bytes);
    if (!source.ok()) {
      return source.status();
    }
    std::uint64_t value = 0;
    const Status status = parse_u64(name + " generation", entry.substr(equals + 1), value);
    if (!status.ok()) {
      return status;
    }
    const auto recorded = out.emplace(source.value(), Generation(value));
    if (!recorded.second && recorded.first->second != Generation(value)) {
      return Status::error(StatusCode::InvalidArgument,
                           "--" + name + " states two generations for source '" +
                               source.value().value() + "'");
    }
  }
  return Status::success();
}

/// The part of a mutation context that the command line alone decides.
Status parse_mutation_options(const Arguments& arguments, MutationContext& context) {
  Status status =
      parse_source_generations(arguments, "expect-source", context.expected_source_generations);
  if (!status.ok()) {
    return status;
  }
  status =
      parse_source_generations(arguments, "advance-source", context.advanced_source_generations);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("idempotency-key")) {
    const power_capacity::Result<IdempotencyKey> key = IdempotencyKey::parse(
        arguments.require("idempotency-key"), ResourceLimits::defaults().max_idempotency_key_bytes);
    if (!key.ok()) {
      return key.status();
    }
    context.idempotency_key = key.value();
  }
  return Status::success();
}

power_capacity::Result<std::unique_ptr<CapacityEngine>> open_engine(
    const Arguments& arguments, bool read_only,
    Qualification qualification = Qualification::Required) {
  // Whatever the command line alone can be refused for is refused before the store
  // is touched.
  MutationContext unbound;
  const Status readable = parse_mutation_options(arguments, unbound);
  if (!readable.ok()) {
    return readable;
  }
  EngineOptions options;
  const Status identity = expected_identity(arguments, options.expected_store_identity);
  if (!identity.ok()) {
    return identity;
  }
  options.store_path = store_path(arguments);
  options.create_if_missing = arguments.flag("create");
  options.read_only = read_only;
  options.enforce_path_binding = arguments.flag("enforce-path-binding");
  if (arguments.has("tick")) {
    std::int64_t value = 0;
    const Status status = parse_i64("tick", arguments.require("tick"), value);
    if (!status.ok()) {
      return status;
    }
    options.initial_tick = Tick(value);
  }
  Epoch epoch;
  Incarnation incarnation;
  Status status = apply_authority_options(arguments, epoch, incarnation);
  if (!status.ok()) {
    return status;
  }
  options.epoch = epoch;
  options.incarnation = incarnation;

  power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = CapacityEngine::open(options);
  if (!engine.ok()) {
    return engine.status();
  }
  const Status qualified = qualify(*engine.value(), arguments, qualification);
  if (!qualified.ok()) {
    return qualified;
  }
  return engine;
}

/// Builds a mutation context. The authority binding defaults to the binding this
/// engine currently accepts, so a caller only states it when it means to assert
/// one; an assertion that disagrees is refused by the engine.
Status build_mutation_context(const Arguments& arguments, const CapacityEngine& engine,
                              MutationContext& context) {
  Status status = required_tick(arguments, "as-of-tick", context.as_of);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<power_capacity::EngineStatus> current = engine.status();
  if (!current.ok()) {
    return current.status();
  }
  context.epoch = current.value().epoch;
  context.incarnation = current.value().incarnation;
  status = apply_authority_options(arguments, context.epoch, context.incarnation);
  if (!status.ok()) {
    return status;
  }
  Generation generation;
  status = required_generation(arguments, "expected-generation", generation);
  if (!status.ok()) {
    return status;
  }
  context.expected_generation = generation;
  return parse_mutation_options(arguments, context);
}

Status build_evidence(const Arguments& arguments, std::optional<EvidenceRef>& out) {
  if (!arguments.has("evidence-id")) {
    return Status::success();
  }
  const ResourceLimits limits = ResourceLimits::defaults();
  const power_capacity::Result<EvidenceId> id =
      EvidenceId::parse(arguments.require("evidence-id"), limits.max_identifier_bytes);
  if (!id.ok()) {
    return id.status();
  }
  std::string source_text;
  Status status = required_flag(arguments, "evidence-source", source_text);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<SourceId> source =
      SourceId::parse(source_text, limits.max_identifier_bytes);
  if (!source.ok()) {
    return source.status();
  }
  Tick observed;
  status = required_tick(arguments, "observed-tick", observed);
  if (!status.ok()) {
    return status;
  }
  Tick valid_until;
  status = required_tick(arguments, "valid-until-tick", valid_until);
  if (!status.ok()) {
    return status;
  }
  std::uint64_t revision = 0;
  if (arguments.has("revision")) {
    status = parse_u64("revision", arguments.require("revision"), revision);
    if (!status.ok()) {
      return status;
    }
  }
  std::uint64_t source_generation = 0;
  if (arguments.has("evidence-generation")) {
    status = parse_u64("evidence-generation", arguments.require("evidence-generation"),
                       source_generation);
    if (!status.ok()) {
      return status;
    }
  }
  EvidenceRef evidence;
  evidence.id = id.value();
  evidence.source = source.value();
  evidence.observed_at = observed;
  evidence.valid_until = valid_until;
  evidence.revision = Revision(revision);
  evidence.source_generation = Generation(source_generation);
  out = evidence;
  return Status::success();
}

Status build_domain(const Arguments& arguments, PowerDomain& domain) {
  const ResourceLimits limits = ResourceLimits::defaults();
  std::string id;
  Status status = required_flag(arguments, "id", id);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<DomainId> parsed =
      DomainId::parse(id, limits.max_identifier_bytes);
  if (!parsed.ok()) {
    return parsed.status();
  }
  domain.id = parsed.value();

  if (arguments.has("kind")) {
    const power_capacity::Result<power_capacity::DomainKind> kind =
        power_capacity::parse_domain_kind(arguments.require("kind"));
    if (!kind.ok()) {
      return kind.status();
    }
    domain.kind = kind.value();
  }
  if (arguments.has("label")) {
    domain.label = arguments.require("label");
  }
  if (arguments.has("parent")) {
    const power_capacity::Result<DomainId> parent =
        DomainId::parse(arguments.require("parent"), limits.max_identifier_bytes);
    if (!parent.ok()) {
      return parent.status();
    }
    domain.parent = parent.value();
  }
  status = required_watts(arguments, "nominal-w", domain.nominal_capacity);
  if (!status.ok()) {
    return status;
  }
  status = required_watts(arguments, "usable-w", domain.usable_capacity);
  if (!status.ok()) {
    return status;
  }
  status = optional_ratio(arguments, "derate-bp", Ratio::scale, domain.derate_ratio);
  if (!status.ok()) {
    return status;
  }
  status = optional_ratio(arguments, "degrade-bp", Ratio::scale, domain.degradation_ratio);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("reserve-mode")) {
    const power_capacity::Result<power_capacity::ReservePolicy::Mode> mode =
        power_capacity::parse_reserve_mode(arguments.require("reserve-mode"));
    if (!mode.ok()) {
      return mode.status();
    }
    domain.reserve.mode = mode.value();
  }
  if (arguments.has("reserve-w")) {
    status = required_watts(arguments, "reserve-w", domain.reserve.absolute);
    if (!status.ok()) {
      return status;
    }
  }
  if (arguments.has("reserve-bp")) {
    Ratio ratio = Ratio::zero();
    status = optional_ratio(arguments, "reserve-bp", 0, ratio);
    if (!status.ok()) {
      return status;
    }
    domain.reserve.ratio = ratio;
  }
  if (arguments.has("state")) {
    const power_capacity::Result<power_capacity::OperationalState> state =
        power_capacity::parse_operational_state(arguments.require("state"));
    if (!state.ok()) {
      return state.status();
    }
    domain.state = state.value();
  }
  if (arguments.has("cause")) {
    const power_capacity::Result<power_capacity::StateCause> cause =
        power_capacity::parse_state_cause(arguments.require("cause"));
    if (!cause.ok()) {
      return cause.status();
    }
    domain.state_cause = cause.value();
  }
  status = build_evidence(arguments, domain.evidence);
  if (!status.ok()) {
    return status;
  }
  return Status::success();
}

Status build_group(const Arguments& arguments, RedundancyGroup& group) {
  const ResourceLimits limits = ResourceLimits::defaults();
  std::string id;
  Status status = required_flag(arguments, "id", id);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<GroupId> parsed = GroupId::parse(id, limits.max_identifier_bytes);
  if (!parsed.ok()) {
    return parsed.status();
  }
  group.id = parsed.value();

  const std::vector<std::string> members = arguments.get_all("member");
  if (members.size() < 2) {
    return Status::error(StatusCode::InvalidArgument,
                         "--member must be given at least twice for a redundancy group");
  }
  for (const std::string& member : members) {
    const power_capacity::Result<DomainId> domain =
        DomainId::parse(member, limits.max_identifier_bytes);
    if (!domain.ok()) {
      return domain.status();
    }
    group.members.push_back(domain.value());
  }
  if (arguments.has("class")) {
    const power_capacity::Result<power_capacity::RedundancyClass> declared =
        power_capacity::parse_redundancy_class(arguments.require("class"));
    if (!declared.ok()) {
      return declared.status();
    }
    group.declared_class = declared.value();
  }
  std::string tolerance_text;
  status = required_flag(arguments, "tolerance", tolerance_text);
  if (!status.ok()) {
    return status;
  }
  std::uint64_t tolerance = 0;
  status = parse_u64("tolerance", tolerance_text, tolerance);
  if (!status.ok()) {
    return status;
  }
  if (tolerance > std::numeric_limits<std::uint32_t>::max()) {
    return Status::error(StatusCode::LimitExceeded,
                         "tolerance " + tolerance_text + " is above every supported tolerance");
  }
  group.required_simultaneous_failures = static_cast<std::uint32_t>(tolerance);

  std::string authority;
  status = required_flag(arguments, "policy-authority", authority);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<power_capacity::AuthorityRef> parsed_authority =
      power_capacity::AuthorityRef::parse(authority, limits.max_identifier_bytes);
  if (!parsed_authority.ok()) {
    return parsed_authority.status();
  }
  group.policy_authority = parsed_authority.value();
  status = build_evidence(arguments, group.evidence);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("label")) {
    group.label = arguments.require("label");
  }
  return Status::success();
}

void report_commit(const power_capacity::CommitResult& commit, power_capacity::cli::Report& report) {
  report.unsigned_integer("generation", commit.generation.value());
  report.unsigned_integer("attempt", commit.attempt.value());
  report.boolean("already_applied", commit.already_applied);
  report.unsigned_integer("bytes_written", commit.metrics.bytes_written);
  report.unsigned_integer("commit_total_nanos", commit.metrics.total_nanos);
  report.unsigned_integer("commit_flush_nanos", commit.metrics.staging_write_nanos);
}

// ---------------------------------------------------------------------------
// Commands
// ---------------------------------------------------------------------------

Status command_init(const Arguments& arguments, power_capacity::cli::Report& report) {
  power_capacity::StoreOpenOptions options;
  options.path = store_path(arguments);
  options.create_if_missing = true;
  options.access = power_capacity::StoreAccess::ReadWrite;
  const Status identity = expected_identity(arguments, options.expected_store_identity);
  if (!identity.ok()) {
    return identity;
  }
  Tick tick;
  const Status status = required_tick(arguments, "tick", tick);
  if (!status.ok()) {
    return status;
  }
  options.created_at = tick;
  Epoch epoch;
  Incarnation incarnation;
  const Status authority = apply_authority_options(arguments, epoch, incarnation);
  if (!authority.ok()) {
    return authority;
  }
  options.epoch = epoch;
  options.incarnation = incarnation;

  const power_capacity::Result<std::shared_ptr<power_capacity::CapacityStore>> store =
      power_capacity::CapacityStore::open(options);
  if (!store.ok()) {
    return store.status();
  }
  const power_capacity::StoreInfo& info = store.value()->info();
  report.text("store", power_capacity::path_to_utf8(info.path));
  report.text("store_id", info.store_identity.to_hex());
  report.unsigned_integer("generation", info.generation.value());
  report.unsigned_integer("epoch", info.epoch.value());
  report.unsigned_integer("incarnation", info.incarnation.value());
  report.boolean("created", info.created);
  report.unsigned_integer("file_bytes", info.file_bytes);
  report.unsigned_integer("format_version", info.format_version);
  report.boolean("path_binding_matches", info.path_binding_matches);
  return store.value()->close();
}

Status command_verify(const Arguments& arguments, power_capacity::cli::Report& report) {
  StoreReadOptions options;
  const Status identity = expected_identity(arguments, options.expected_store_identity);
  if (!identity.ok()) {
    return identity;
  }
  options.enforce_path_binding = arguments.flag("enforce-path-binding");
  const Status status =
      power_capacity::CapacityStore::verify_file(store_path(arguments), options);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<std::shared_ptr<const power_capacity::CapacityState>> state =
      power_capacity::CapacityStore::read_file(store_path(arguments), options);
  if (!state.ok()) {
    return state.status();
  }
  report.text("store", power_capacity::path_to_utf8(store_path(arguments)));
  report.text("store_id", state.value()->store_identity().to_hex());
  report.unsigned_integer("generation", state.value()->generation().value());
  report.unsigned_integer("domains", state.value()->domain_count());
  report.unsigned_integer("loads", state.value()->load_count());
  report.unsigned_integer("groups", state.value()->group_count());
  report.unsigned_integer("sources", state.value()->source_count());
  report.boolean("integrity_verified", true);
  return Status::success();
}

Status command_inspect(const Arguments& arguments, power_capacity::cli::Report& report) {
  power_capacity::StoreOpenOptions options;
  options.path = store_path(arguments);
  options.access = power_capacity::StoreAccess::ReadOnly;
  const Status identity = expected_identity(arguments, options.expected_store_identity);
  if (!identity.ok()) {
    return identity;
  }
  options.enforce_path_binding = arguments.flag("enforce-path-binding");
  const power_capacity::Result<std::shared_ptr<power_capacity::CapacityStore>> store =
      power_capacity::CapacityStore::open(options);
  if (!store.ok()) {
    return store.status();
  }
  const power_capacity::StoreInfo& info = store.value()->info();
  report.text("store", power_capacity::path_to_utf8(info.path));
  report.text("store_id", info.store_identity.to_hex());
  report.unsigned_integer("generation", info.generation.value());
  report.unsigned_integer("epoch", info.epoch.value());
  report.unsigned_integer("incarnation", info.incarnation.value());
  report.integer("created_at", info.created_at.value());
  report.integer("updated_at", info.updated_at.value());
  report.integer("last_revalidated_at", info.last_revalidated_at.value());
  report.text("recorded_path", info.recorded_path);
  report.boolean("path_binding_matches", info.path_binding_matches);
  report.boolean("writable", info.writable);
  report.unsigned_integer("format_version", info.format_version);
  report.unsigned_integer("file_bytes", info.file_bytes);
  report.unsigned_integer("payload_crc32c", info.payload_crc32c);
  report.unsigned_integer("domains", info.domain_count);
  report.unsigned_integer("loads", info.load_count);
  report.unsigned_integer("groups", info.group_count);
  report.unsigned_integer("sources", info.source_count);
  report.unsigned_integer("applied_operations", info.applied_operation_count);
  return store.value()->close();
}

Status command_put_domain(const Arguments& arguments, power_capacity::cli::Report& report) {
  PowerDomain domain;
  Status status = build_domain(arguments, domain);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = open_engine(arguments, false);
  if (!engine.ok()) {
    return engine.status();
  }
  MutationContext context;
  status = build_mutation_context(arguments, *engine.value(), context);
  if (!status.ok()) {
    return status;
  }
  power_capacity::PresenceExpectation presence = power_capacity::PresenceExpectation::Any;
  if (arguments.flag("must-exist")) {
    presence = power_capacity::PresenceExpectation::MustExist;
  } else if (arguments.flag("must-not-exist")) {
    presence = power_capacity::PresenceExpectation::MustNotExist;
  }
  const power_capacity::Result<power_capacity::CommitResult> committed =
      engine.value()->put_domain(domain, presence, context);
  if (!committed.ok()) {
    return committed.status();
  }
  report.text("domain", domain.id.value());
  report_commit(committed.value(), report);
  return Status::success();
}

Status command_erase_domain(const Arguments& arguments, power_capacity::cli::Report& report) {
  const power_capacity::Result<DomainId> id = DomainId::parse(
      arguments.require("id"), ResourceLimits::defaults().max_identifier_bytes);
  if (!id.ok()) {
    return id.status();
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = open_engine(arguments, false);
  if (!engine.ok()) {
    return engine.status();
  }
  MutationContext context;
  Status status = build_mutation_context(arguments, *engine.value(), context);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<power_capacity::CommitResult> committed =
      engine.value()->erase_domain(id.value(), context);
  if (!committed.ok()) {
    return committed.status();
  }
  report.text("domain", id.value().value());
  report_commit(committed.value(), report);
  return Status::success();
}

Status command_put_load(const Arguments& arguments, power_capacity::cli::Report& report) {
  const ResourceLimits limits = ResourceLimits::defaults();
  LoadRecord load;
  const power_capacity::Result<LoadId> id =
      LoadId::parse(arguments.require("id"), limits.max_identifier_bytes);
  if (!id.ok()) {
    return id.status();
  }
  load.id = id.value();
  const power_capacity::Result<DomainId> domain =
      DomainId::parse(arguments.require("domain"), limits.max_identifier_bytes);
  if (!domain.ok()) {
    return domain.status();
  }
  load.domain = domain.value();
  if (arguments.has("class")) {
    const power_capacity::Result<power_capacity::LoadClass> load_class =
        power_capacity::parse_load_class(arguments.require("class"));
    if (!load_class.ok()) {
      return load_class.status();
    }
    load.load_class = load_class.value();
  }
  Status status = required_watts(arguments, "load-w", load.load);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<power_capacity::AuthorityRef> authority = power_capacity::AuthorityRef::parse(
      arguments.require("authority"), limits.max_identifier_bytes);
  if (!authority.ok()) {
    return authority.status();
  }
  load.authority = authority.value();
  status = build_evidence(arguments, load.evidence);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("label")) {
    load.label = arguments.require("label");
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = open_engine(arguments, false);
  if (!engine.ok()) {
    return engine.status();
  }
  MutationContext context;
  status = build_mutation_context(arguments, *engine.value(), context);
  if (!status.ok()) {
    return status;
  }
  power_capacity::PresenceExpectation presence = power_capacity::PresenceExpectation::Any;
  if (arguments.flag("must-exist")) {
    presence = power_capacity::PresenceExpectation::MustExist;
  } else if (arguments.flag("must-not-exist")) {
    presence = power_capacity::PresenceExpectation::MustNotExist;
  }
  const power_capacity::Result<power_capacity::CommitResult> committed =
      engine.value()->put_load(load, presence, context);
  if (!committed.ok()) {
    return committed.status();
  }
  report.text("load", load.id.value());
  report.text("domain", load.domain.value());
  report_commit(committed.value(), report);
  return Status::success();
}

Status command_erase_load(const Arguments& arguments, power_capacity::cli::Report& report) {
  const power_capacity::Result<LoadId> id = LoadId::parse(
      arguments.require("id"), ResourceLimits::defaults().max_identifier_bytes);
  if (!id.ok()) {
    return id.status();
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = open_engine(arguments, false);
  if (!engine.ok()) {
    return engine.status();
  }
  MutationContext context;
  Status status = build_mutation_context(arguments, *engine.value(), context);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<power_capacity::CommitResult> committed =
      engine.value()->erase_load(id.value(), context);
  if (!committed.ok()) {
    return committed.status();
  }
  report.text("load", id.value().value());
  report_commit(committed.value(), report);
  return Status::success();
}

Status command_put_group(const Arguments& arguments, power_capacity::cli::Report& report) {
  RedundancyGroup group;
  Status status = build_group(arguments, group);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = open_engine(arguments, false);
  if (!engine.ok()) {
    return engine.status();
  }
  MutationContext context;
  status = build_mutation_context(arguments, *engine.value(), context);
  if (!status.ok()) {
    return status;
  }
  power_capacity::PresenceExpectation presence = power_capacity::PresenceExpectation::Any;
  if (arguments.flag("must-exist")) {
    presence = power_capacity::PresenceExpectation::MustExist;
  } else if (arguments.flag("must-not-exist")) {
    presence = power_capacity::PresenceExpectation::MustNotExist;
  }
  const power_capacity::Result<power_capacity::CommitResult> committed =
      engine.value()->put_group(group, presence, context);
  if (!committed.ok()) {
    return committed.status();
  }
  report.text("group", group.id.value());
  report.unsigned_integer("members", group.members.size());
  report.unsigned_integer("tolerance", group.required_simultaneous_failures);
  report_commit(committed.value(), report);
  return Status::success();
}

Status command_erase_group(const Arguments& arguments, power_capacity::cli::Report& report) {
  const power_capacity::Result<GroupId> id = GroupId::parse(
      arguments.require("id"), ResourceLimits::defaults().max_identifier_bytes);
  if (!id.ok()) {
    return id.status();
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = open_engine(arguments, false);
  if (!engine.ok()) {
    return engine.status();
  }
  MutationContext context;
  Status status = build_mutation_context(arguments, *engine.value(), context);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<power_capacity::CommitResult> committed =
      engine.value()->erase_group(id.value(), context);
  if (!committed.ok()) {
    return committed.status();
  }
  report.text("group", id.value().value());
  report_commit(committed.value(), report);
  return Status::success();
}

Status command_advance_source(const Arguments& arguments, power_capacity::cli::Report& report) {
  const power_capacity::Result<SourceId> source = SourceId::parse(
      arguments.require("source"), ResourceLimits::defaults().max_identifier_bytes);
  if (!source.ok()) {
    return source.status();
  }
  std::uint64_t next = 0;
  Status status = parse_u64("to-generation", arguments.require("to-generation"), next);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine = open_engine(arguments, false);
  if (!engine.ok()) {
    return engine.status();
  }
  MutationContext context;
  status = build_mutation_context(arguments, *engine.value(), context);
  if (!status.ok()) {
    return status;
  }
  const power_capacity::Result<power_capacity::CommitResult> committed =
      engine.value()->advance_source_generation(source.value(), Generation(next), context);
  if (!committed.ok()) {
    return committed.status();
  }
  report.text("source", source.value().value());
  report.unsigned_integer("source_generation", next);
  report_commit(committed.value(), report);
  return Status::success();
}

Status command_revalidate(const Arguments& arguments, power_capacity::cli::Report& report) {
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine =
      open_engine(arguments, false, Qualification::ByCommand);
  if (!engine.ok()) {
    return engine.status();
  }
  const power_capacity::Result<power_capacity::EngineStatus> current = engine.value()->status();
  if (!current.ok()) {
    return current.status();
  }
  Tick as_of;
  Status status = required_tick(arguments, "as-of-tick", as_of);
  if (!status.ok()) {
    return status;
  }
  power_capacity::RevalidationRequest request;
  request.as_of = as_of;
  request.epoch = current.value().epoch;
  request.incarnation = current.value().incarnation;
  status = apply_authority_options(arguments, request.epoch, request.incarnation);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("expected-generation")) {
    Generation generation;
    status = required_generation(arguments, "expected-generation", generation);
    if (!status.ok()) {
      return status;
    }
    request.expected_generation = generation;
  }
  const power_capacity::Result<power_capacity::RevalidationReport> revalidated =
      engine.value()->revalidate_recovered_state(request);
  if (!revalidated.ok()) {
    return revalidated.status();
  }
  report.integer("as_of", revalidated.value().as_of.value());
  report.unsigned_integer("generation", revalidated.value().generation.value());
  report.unsigned_integer("epoch", revalidated.value().epoch.value());
  report.unsigned_integer("incarnation", revalidated.value().incarnation.value());
  report.unsigned_integer("domains_total", revalidated.value().domains_total);
  report.unsigned_integer("domains_current", revalidated.value().domains_current);
  report.unsigned_integer("domains_stale", revalidated.value().domains_stale);
  report.unsigned_integer("domains_missing_evidence", revalidated.value().domains_missing_evidence);
  report.boolean("all_evidence_current", revalidated.value().all_evidence_current);
  return Status::success();
}

void report_assessment(const power_capacity::DomainAssessment& assessment,
                       power_capacity::cli::Report& report) {
  report.text("domain", assessment.domain.value());
  report.text("store_id", assessment.store.to_hex());
  report.integer("as_of", assessment.as_of.value());
  report.unsigned_integer("generation", assessment.generation.value());
  report.unsigned_integer("epoch", assessment.epoch.value());
  report.unsigned_integer("incarnation", assessment.incarnation.value());
  report.boolean("known", assessment.known);
  report.text("reason", power_capacity::to_string(assessment.reason));
  report.unsigned_integer("depth", assessment.depth);
  report.boolean("path_degraded", assessment.path_degraded);
  report.unsigned_integer("digest", assessment.digest);
  if (assessment.derivation.has_value()) {
    const power_capacity::CapacityDerivation& derivation = *assessment.derivation;
    report.watts("nominal_w", derivation.nominal.milliwatts());
    report.watts("usable_w", derivation.usable.milliwatts());
    report.watts("derated_w", derivation.derated.milliwatts());
    report.watts("operational_w", derivation.operational.milliwatts());
    report.watts("reserve_w", derivation.reserve.milliwatts());
    report.watts("protected_w", derivation.protected_load.milliwatts());
    report.watts("committed_w", derivation.committed_load.milliwatts());
    report.watts("safe_w", derivation.safe_capacity.milliwatts());
    report.watts("carryable_w", derivation.carryable_capacity.milliwatts());
    report.watts("allocatable_w", derivation.allocatable_headroom.milliwatts());
    report.boolean("reserve_clamped", derivation.reserve_clamped);
    report.boolean("protected_clamped", derivation.protected_clamped);
    report.boolean("committed_clamped", derivation.committed_clamped);
    report.boolean("load_on_unavailable", derivation.load_on_unavailable);
  } else {
    report.unknown("nominal_w");
    report.unknown("allocatable_w");
  }
  if (assessment.effective_allocatable_headroom.has_value()) {
    report.watts("effective_allocatable_w",
                 assessment.effective_allocatable_headroom->milliwatts());
  } else {
    report.unknown("effective_allocatable_w");
  }
  if (assessment.redundancy_group.has_value()) {
    report.text("group", assessment.redundancy_group->value());
  } else {
    report.unknown("group");
  }
  if (assessment.group_effective_headroom.has_value()) {
    report.watts("group_effective_w", assessment.group_effective_headroom->milliwatts());
  } else {
    report.unknown("group_effective_w");
  }
  if (assessment.bottleneck.has_value()) {
    report.text("bottleneck", assessment.bottleneck->value());
  } else {
    report.unknown("bottleneck");
  }
  if (assessment.bottleneck_headroom.has_value()) {
    report.watts("bottleneck_w", assessment.bottleneck_headroom->milliwatts());
  } else {
    report.unknown("bottleneck_w");
  }
  report.unsigned_integer("path_length", assessment.path.size());
  for (std::size_t index = 0; index < assessment.path.size(); ++index) {
    const power_capacity::PathNode& node = assessment.path[index];
    const std::string prefix = "path." + std::to_string(index) + ".";
    report.text(prefix + "domain", node.domain.value());
    report.unsigned_integer(prefix + "depth", node.depth);
    report.watts(prefix + "allocatable_w", node.derivation.allocatable_headroom.milliwatts());
    report.watts(prefix + "effective_w", node.effective_headroom.milliwatts());
    report.text(prefix + "reason", power_capacity::to_string(node.reason));
    if (node.redundancy_group.has_value()) {
      report.text(prefix + "group", node.redundancy_group->value());
    }
  }
}

Status command_assess(const Arguments& arguments, power_capacity::cli::Report& report) {
  const power_capacity::Result<DomainId> domain = DomainId::parse(
      arguments.require("domain"), ResourceLimits::defaults().max_identifier_bytes);
  if (!domain.ok()) {
    return domain.status();
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine =
      open_engine(arguments, true);
  if (!engine.ok()) {
    return engine.status();
  }
  CapacityQuery query;
  query.domain = domain.value();
  Status status = required_tick(arguments, "as-of-tick", query.as_of);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("expected-generation")) {
    Generation generation;
    status = required_generation(arguments, "expected-generation", generation);
    if (!status.ok()) {
      return status;
    }
    query.expected_generation = generation;
  }
  const power_capacity::Result<power_capacity::DomainAssessment> assessment =
      engine.value()->assess(query);
  if (!assessment.ok()) {
    return assessment.status();
  }
  report_assessment(assessment.value(), report);
  return Status::success();
}

Status command_evaluate(const Arguments& arguments, power_capacity::cli::Report& report) {
  const ResourceLimits limits = ResourceLimits::defaults();
  CandidateLoad candidate;
  const power_capacity::Result<LoadId> id =
      LoadId::parse(arguments.require("id"), limits.max_identifier_bytes);
  if (!id.ok()) {
    return id.status();
  }
  candidate.id = id.value();
  const power_capacity::Result<DomainId> domain =
      DomainId::parse(arguments.require("domain"), limits.max_identifier_bytes);
  if (!domain.ok()) {
    return domain.status();
  }
  candidate.domain = domain.value();
  Status status = required_watts(arguments, "load-w", candidate.load);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("class")) {
    const power_capacity::Result<power_capacity::LoadClass> load_class =
        power_capacity::parse_load_class(arguments.require("class"));
    if (!load_class.ok()) {
      return load_class.status();
    }
    candidate.load_class = load_class.value();
  }
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine =
      open_engine(arguments, true);
  if (!engine.ok()) {
    return engine.status();
  }
  EvaluationContext context;
  status = required_tick(arguments, "as-of-tick", context.as_of);
  if (!status.ok()) {
    return status;
  }
  if (arguments.has("expected-generation")) {
    Generation generation;
    status = required_generation(arguments, "expected-generation", generation);
    if (!status.ok()) {
      return status;
    }
    context.expected_generation = generation;
  }
  const power_capacity::Result<power_capacity::CandidateEvaluation> evaluation =
      engine.value()->evaluate(candidate, context);
  if (!evaluation.ok()) {
    return evaluation.status();
  }
  report.text("load", evaluation.value().id.value());
  report.text("domain", evaluation.value().domain.value());
  report.text("class", power_capacity::to_string(evaluation.value().load_class));
  report.text("verdict", power_capacity::to_string(evaluation.value().verdict));
  report.text("reason", power_capacity::to_string(evaluation.value().reason));
  report.text("cause", power_capacity::to_string(evaluation.value().cause));
  report.watts("requested_w", evaluation.value().requested.milliwatts());
  if (evaluation.value().bottleneck.has_value()) {
    report.text("bottleneck", evaluation.value().bottleneck->value());
  } else {
    report.unknown("bottleneck");
  }
  if (evaluation.value().remaining_at_bottleneck.has_value()) {
    report.watts("remaining_w", evaluation.value().remaining_at_bottleneck->milliwatts());
  } else {
    report.unknown("remaining_w");
  }
  report.boolean("redundancy_limited", evaluation.value().redundancy_limited);
  report.text("explanation", evaluation.value().explanation);
  return Status::success();
}

Status command_status(const Arguments& arguments, power_capacity::cli::Report& report) {
  const power_capacity::Result<std::unique_ptr<CapacityEngine>> engine =
      open_engine(arguments, !arguments.flag("writable"), Qualification::WhenInstantGiven);
  if (!engine.ok()) {
    return engine.status();
  }
  const power_capacity::Result<power_capacity::EngineStatus> status = engine.value()->status();
  if (!status.ok()) {
    return status.status();
  }
  if (arguments.has("expected-generation")) {
    Generation generation;
    const Status expected = required_generation(arguments, "expected-generation", generation);
    if (!expected.ok()) {
      return expected;
    }
    if (generation != status.value().store.generation) {
      return Status::error(StatusCode::StaleGeneration,
                           "status expects generation " + std::to_string(generation.value()) +
                               " but the current generation is " +
                               std::to_string(status.value().store.generation.value()));
    }
  }
  report.text("lifecycle", power_capacity::to_string(status.value().lifecycle));
  report.boolean("durable", status.value().durable);
  report.boolean("read_only", status.value().read_only);
  report.text("session", status.value().session.to_hex());
  report.unsigned_integer("epoch", status.value().epoch.value());
  report.unsigned_integer("incarnation", status.value().incarnation.value());
  report.integer("qualified_at", status.value().qualified_at.value());
  report.boolean("store_open", !status.value().store.path.empty());
  if (!status.value().store.path.empty()) {
    report.text("store_id", status.value().store.store_identity.to_hex());
    report.unsigned_integer("generation", status.value().store.generation.value());
    report.boolean("path_binding_matches", status.value().store.path_binding_matches);
  }
  report.unsigned_integer("domains", status.value().domain_count);
  report.unsigned_integer("loads", status.value().load_count);
  report.unsigned_integer("groups", status.value().group_count);
  report.unsigned_integer("sources", status.value().source_count);
  report.unsigned_integer("applied_operations", status.value().applied_operation_count);
  return Status::success();
}

void print_usage() {
  std::cout <<
      "power-capacity " POWER_CAPACITY_VERSION_STRING "\n"
      "\n"
      "Electrical capacity authority for the Data Center Control Plane.\n"
      "\n"
      "Usage: power-capacity <command> [options]\n"
      "\n"
      "Commands:\n"
      "  version             Print the library version.\n"
      "  init                Create a store and print its identity.\n"
      "  verify              Verify a store artifact end to end.\n"
      "  inspect             Print committed store metadata.\n"
      "  status              Open an engine and print its lifecycle and binding.\n"
      "  put-domain          Commit a power domain.\n"
      "  erase-domain        Remove a power domain that has no dependents.\n"
      "  put-load            Commit a load attributed to one domain.\n"
      "  erase-load          Remove a load.\n"
      "  put-group           Commit a redundancy group.\n"
      "  erase-group         Remove a redundancy group.\n"
      "  advance-source      Record that a source advanced; cite its old generation\n"
      "                      with --expect-source.\n"
      "  revalidate          Qualify recovered state, or move the authority binding.\n"
      "  assess              Answer the capacity question for one domain.\n"
      "  evaluate            Evaluate a proposed load against current authority.\n"
      "\n"
      "Common options:\n"
      "  --store <path>            Store file. Required by every command but version.\n"
      "  --store-id <hex>          Expected store identity; a mismatch is refused.\n"
      "  --json                    Emit one JSON object instead of key=value lines.\n"
      "  --tick <n>                Creation instant. init only.\n"
      "  --epoch <n>               Control-plane epoch. Default: 0 for init, else the store's.\n"
      "  --incarnation <n>         Controller incarnation. Default: like --epoch.\n"
      "  --as-of-tick <n>          Logical instant of the question or the evidence.\n"
      "  --expected-generation <n> Required precondition on every mutation.\n"
      "  --expect-source <id>=<n>  Source generation the caller read. Repeatable.\n"
      "  --advance-source <id>=<n> Source generation to record. Repeatable.\n"
      "  --idempotency-key <key>   Bounded replay key for a mutation.\n"
      "  --read-only               assess and evaluate only: read without the writer lock.\n"
      "\n"
      "Evidence options (the first four together, or none; the last two default to 0):\n"
      "  --evidence-id, --evidence-source, --observed-tick, --valid-until-tick,\n"
      "  --revision, --evidence-generation\n"
      "\n"
      "Exit codes: 0 success, 1 typed error, 2 usage error.\n";
}

using Names = std::vector<std::string_view>;

struct CommandOptions {
  Names required;
  Names accepted;
};

Names join(std::initializer_list<Names> parts) {
  Names all;
  for (const Names& part : parts) {
    all.insert(all.end(), part.begin(), part.end());
  }
  return all;
}

/// What each command takes besides `--store`, `--store-id`, and `--json`.
const std::map<std::string_view, CommandOptions>& command_options() {
  static const Names authority = {"epoch", "incarnation"};
  static const Names evidence = {"evidence-id",      "evidence-source", "observed-tick",
                                 "valid-until-tick", "revision",        "evidence-generation"};
  static const Names binding = {"enforce-path-binding"};
  static const Names opening = join({authority, binding});
  static const Names question = join({opening, Names{"expected-generation", "read-only"}});
  static const Names mutation =
      join({opening, Names{"expect-source", "advance-source", "idempotency-key", "create", "tick"}});
  static const Names replacement =
      join({mutation, evidence, Names{"must-exist", "must-not-exist"}});
  static const Names erasure = {"id", "as-of-tick", "expected-generation"};
  static const std::map<std::string_view, CommandOptions> table = {
      {"version", CommandOptions{Names{}, Names{}}},
      {"init", CommandOptions{Names{"tick"}, authority}},
      {"verify", CommandOptions{Names{}, binding}},
      {"inspect", CommandOptions{Names{}, binding}},
      {"status",
       CommandOptions{Names{}, join({opening, Names{"as-of-tick", "expected-generation",
                                                    "writable", "create", "tick"}})}},
      {"put-domain",
       CommandOptions{Names{"id", "nominal-w", "usable-w", "as-of-tick", "expected-generation"},
                      join({replacement, Names{"kind", "label", "parent", "derate-bp",
                                               "degrade-bp", "reserve-mode", "reserve-w",
                                               "reserve-bp", "state", "cause"}})}},
      {"erase-domain", CommandOptions{erasure, mutation}},
      {"put-load", CommandOptions{Names{"id", "domain", "load-w", "authority", "as-of-tick",
                                        "expected-generation"},
                                  join({replacement, Names{"class", "label"}})}},
      {"erase-load", CommandOptions{erasure, mutation}},
      {"put-group", CommandOptions{Names{"id", "member", "tolerance", "policy-authority",
                                         "as-of-tick", "expected-generation"},
                                   join({replacement, Names{"class", "label"}})}},
      {"erase-group", CommandOptions{erasure, mutation}},
      {"advance-source",
       CommandOptions{Names{"source", "to-generation", "as-of-tick", "expected-generation"},
                      mutation}},
      {"revalidate", CommandOptions{Names{"as-of-tick"},
                                    join({opening, Names{"expected-generation", "create", "tick"}})}},
      {"assess", CommandOptions{Names{"domain", "as-of-tick"}, question}},
      {"evaluate", CommandOptions{Names{"id", "domain", "load-w", "as-of-tick"},
                                  join({question, Names{"class"}})}},
  };
  return table;
}

bool contains(const Names& names, std::string_view name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

/// Checks the text of a number, whatever the model later says about its value.
Status check_number(const std::string& name, const std::string& text) {
  static const Names ticks = {"tick", "as-of-tick", "observed-tick", "valid-until-tick"};
  static const Names counters = {"epoch",         "incarnation",         "expected-generation",
                                 "revision",      "evidence-generation", "tolerance",
                                 "to-generation"};
  static const Names quantities = {"nominal-w", "usable-w",   "reserve-w", "load-w",
                                   "derate-bp", "degrade-bp", "reserve-bp"};
  std::int64_t signed_value = 0;
  std::uint64_t unsigned_value = 0;
  if (contains(ticks, name)) {
    return parse_tick(name, text, signed_value);
  }
  if (contains(counters, name)) {
    return parse_u64(name, text, unsigned_value);
  }
  if (contains(quantities, name)) {
    return parse_i64(name, text, signed_value);
  }
  return Status::success();
}

Status usage_error(const std::string& message) {
  return Status::error(StatusCode::InvalidArgument, message);
}

/// Refuses a command line that does not say exactly one thing, before anything is
/// opened. An option the command would not read is refused instead of ignored,
/// because the caller believes that it holds.
Status check_command_line(const Arguments& arguments, const std::string& command,
                          const CommandOptions& options) {
  if (arguments.positional().size() > 1) {
    return usage_error("command '" + command + "' does not take the word '" +
                       arguments.positional()[1] + "'");
  }
  static const Names common = {"store", "store-id", "json"};
  static const Names repeatable = {"expect-source", "advance-source", "member"};
  const auto taken = [&options](const std::string& name) {
    return contains(common, name) || contains(options.required, name) ||
           contains(options.accepted, name);
  };
  for (const std::string& name : arguments.flags()) {
    if (!taken(name)) {
      return usage_error("command '" + command + "' does not take --" + name);
    }
    if (!is_flag_option(name)) {
      return usage_error("option --" + name + " needs a value; a value that begins with -- is given as --" +
                         name + "=<value>");
    }
  }
  for (const auto& entry : arguments.values()) {
    const std::string& name = entry.first;
    if (!taken(name)) {
      return usage_error("command '" + command + "' does not take --" + name);
    }
    if (is_flag_option(name)) {
      return usage_error("option --" + name + " takes no value");
    }
    if (entry.second.size() > 1 && !contains(repeatable, name)) {
      return usage_error("option --" + name + " is given more than once");
    }
    for (const std::string& value : entry.second) {
      const Status number = check_number(name, value);
      if (!number.ok()) {
        return number;
      }
    }
  }
  for (const std::string_view name : options.required) {
    if (!arguments.has(name)) {
      return usage_error("missing required option --" + std::string(name));
    }
  }
  if (command == "put-group" && arguments.get_all("member").size() < 2) {
    return usage_error("--member must be given at least twice for a redundancy group");
  }
  static const Names evidence = {"evidence-id", "evidence-source", "observed-tick",
                                 "valid-until-tick"};
  const auto given = [&arguments](std::string_view name) { return arguments.has(name); };
  if ((given("revision") || given("evidence-generation") ||
       std::any_of(evidence.begin(), evidence.end(), given)) &&
      !std::all_of(evidence.begin(), evidence.end(), given)) {
    return usage_error(
        "--evidence-id, --evidence-source, --observed-tick, and --valid-until-tick are given "
        "together or not at all");
  }
  if (given("must-exist") && given("must-not-exist")) {
    return usage_error("--must-exist and --must-not-exist exclude each other");
  }
  if (given("tick") && command != "init" && !given("create")) {
    return usage_error("--tick is the creation instant of a store, and command '" + command +
                       "' creates none");
  }
  return Status::success();
}

Status run_command(const Arguments& arguments, const std::string& command,
                   power_capacity::cli::Report& report) {
  if (command == "init") {
    return command_init(arguments, report);
  }
  if (command == "verify") {
    return command_verify(arguments, report);
  }
  if (command == "inspect") {
    return command_inspect(arguments, report);
  }
  if (command == "status") {
    return command_status(arguments, report);
  }
  if (command == "put-domain") {
    return command_put_domain(arguments, report);
  }
  if (command == "erase-domain") {
    return command_erase_domain(arguments, report);
  }
  if (command == "put-load") {
    return command_put_load(arguments, report);
  }
  if (command == "erase-load") {
    return command_erase_load(arguments, report);
  }
  if (command == "put-group") {
    return command_put_group(arguments, report);
  }
  if (command == "erase-group") {
    return command_erase_group(arguments, report);
  }
  if (command == "advance-source") {
    return command_advance_source(arguments, report);
  }
  if (command == "revalidate") {
    return command_revalidate(arguments, report);
  }
  if (command == "assess") {
    return command_assess(arguments, report);
  }
  return command_evaluate(arguments, report);
}

/// The arguments after the program name, as UTF-8. On Windows `argv` holds them in
/// the active code page, which cannot name every store path and would hand the
/// model labels that are not UTF-8.
std::vector<std::string> utf8_arguments(int argc, char** argv) {
  std::vector<std::string> tokens;
#if defined(_WIN32)
  int count = 0;
  wchar_t** const wide = ::CommandLineToArgvW(::GetCommandLineW(), &count);
  if (wide != nullptr) {
    for (int index = 1; index < count; ++index) {
      const int size =
          ::WideCharToMultiByte(CP_UTF8, 0, wide[index], -1, nullptr, 0, nullptr, nullptr);
      std::string token(static_cast<std::size_t>(size > 0 ? size : 1), '\0');
      ::WideCharToMultiByte(CP_UTF8, 0, wide[index], -1, token.data(), size, nullptr, nullptr);
      token.pop_back();
      tokens.push_back(std::move(token));
    }
    ::LocalFree(wide);
    return tokens;
  }
#endif
  for (int index = 1; index < argc; ++index) {
    tokens.emplace_back(argv[index]);
  }
  return tokens;
}

}  // namespace

int main(int argc, char** argv) {
  const Arguments arguments = Arguments::parse(utf8_arguments(argc, argv));
  const std::vector<std::string>& positional = arguments.positional();
  std::string command;
  if (!positional.empty()) {
    command = positional.front();
  } else if (arguments.flag("help")) {
    command = "help";
  } else if (arguments.flag("version")) {
    command = "version";
  } else {
    print_usage();
    return answered(kExitUsage);
  }
  const bool json = arguments.flag("json");

  if (command == "help") {
    print_usage();
    return answered(kExitOk);
  }
  const auto options = command_options().find(command);
  if (options == command_options().end()) {
    emit_error(Status::error(StatusCode::Unsupported, "unknown command '" + command + "'"), json);
    return answered(kExitUsage);
  }
  if (command != "version" && !arguments.has("store")) {
    emit_error(Status::error(StatusCode::InvalidArgument,
                             "command '" + command + "' requires --store <path>"),
               json);
    return answered(kExitUsage);
  }
  if (!positional.empty()) {
    const Status understood = check_command_line(arguments, command, options->second);
    if (!understood.ok()) {
      emit_error(understood, json);
      return answered(kExitUsage);
    }
  }

  power_capacity::cli::Report report;
  if (command == "version") {
    report.text("name", "power-capacity");
    report.text("version", POWER_CAPACITY_VERSION_STRING);
    report.integer("version_major", power_capacity::Version::major);
    report.integer("version_minor", power_capacity::Version::minor);
    report.integer("version_patch", power_capacity::Version::patch);
    emit_ok(report, json);
    return answered(kExitOk);
  }

  Status status = Status::success();
  try {
    status = run_command(arguments, command, report);
  } catch (const std::filesystem::filesystem_error& error) {
    status = Status::error(StatusCode::IoFailure, error.what());
  } catch (const std::exception& error) {
    status = Status::error(StatusCode::Unknown, error.what());
  }
  if (!status.ok()) {
    emit_error(status, json);
    return answered(kExitFailure);
  }
  emit_ok(report, json);
  return answered(kExitOk);
}

// The primitives of the artifact, their bounds and the checksum: what the writer lets
// through the reader takes, under the default limits and under any other.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <new>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "detail/codec.hpp"
#include "detail/crc32c.hpp"
#include "detail/serialization.hpp"
#include "power_capacity/engine.hpp"
#include "power_capacity/store.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::make_group;
using pc_test::make_load;
using pc_test::TempDir;

namespace {

/// The largest single request for memory since it was last set to zero.
std::atomic<std::size_t> largest_request{0};

}  // namespace

#if defined(__GNUC__) || defined(__clang__)
#define PC_KEEP_CALL __attribute__((noinline))
#else
#define PC_KEEP_CALL
#endif

PC_KEEP_CALL void* operator new(std::size_t size) {
  std::size_t seen = largest_request.load();
  while (size > seen && !largest_request.compare_exchange_weak(seen, size)) {
  }
  if (void* memory = std::malloc(size == 0 ? 1 : size)) {
    return memory;
  }
  throw std::bad_alloc();
}
PC_KEEP_CALL void operator delete(void* memory) noexcept { std::free(memory); }
PC_KEEP_CALL void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

using Bytes = std::vector<std::byte>;

constexpr std::size_t kHeader = 72;
constexpr std::size_t kFooter = 16;

std::uint32_t crc_of(std::string_view text) {
  return detail::crc32c(std::as_bytes(std::span<const char>(text.data(), text.size())));
}

void put_u32(Bytes& bytes, std::size_t offset, std::uint32_t value) {
  for (unsigned index = 0; index < 4; ++index) {
    bytes[offset + index] = static_cast<std::byte>((value >> (8u * index)) & 0xFFu);
  }
}

void seal(Bytes& bytes) {
  const std::span<const std::byte> all(bytes);
  const std::uint32_t payload =
      detail::crc32c(all.subspan(kHeader, bytes.size() - kHeader - kFooter));
  const std::size_t footer = bytes.size() - kFooter;
  put_u32(bytes, 32, payload);
  put_u32(bytes, 36, detail::crc32c(all.first(36)));
  put_u32(bytes, footer + 8, payload);
  put_u32(bytes, footer + 12, detail::crc32c(all.subspan(footer, 12)));
}

Status decode_status(const Bytes& bytes, const ResourceLimits& limits) {
  return detail::decode_artifact(std::span<const std::byte>(bytes), limits).status();
}

Bytes encoded(const CapacityContent& content) {
  return PC_REQUIRE_OK(detail::encode_artifact(content, ResourceLimits::defaults())).bytes;
}

std::string file_text(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

/// Three domains, two loads, one group of two, two sources, three keys.
CapacityContent model() {
  CapacityContent content;
  content.store_identity = PC_REQUIRE_OK(StoreIdentity::parse("0123456789abcdef00000000000000aa"));
  content.created_path = "e:/some/where/one.pcstore";
  content.generation = Generation(9);
  for (const PowerDomain& domain :
       {DomainBuilder("feed").nominal_watts(9000).usable_watts(9000).label("short").build(),
        DomainBuilder("pdu.left").nominal_watts(900).usable_watts(900).parent("feed").build(),
        DomainBuilder("pdu.right.with.the.longest.name")
            .nominal_watts(900)
            .usable_watts(900)
            .parent("feed")
            .label("the longest label of them all, longer than any name")
            .build()}) {
    content.domains.emplace(domain.id, domain);
  }
  for (const LoadRecord& load : {make_load("load.a", "pdu.left", 5), make_load("load.b", "feed", 5)}) {
    content.loads.emplace(load.id, load);
  }
  const RedundancyGroup group =
      make_group("only.group", {"pdu.left", "pdu.right.with.the.longest.name"}, 1);
  content.groups.emplace(group.id, group);
  content.source_generations[PC_REQUIRE_OK(SourceId::parse("s.one"))] = Generation(1);
  content.source_generations[PC_REQUIRE_OK(SourceId::parse("s.two"))] = Generation(2);
  for (const char* key : {"k1", "k2", "key.of.twenty.bytes!"}) {
    std::string text(key);
    if (text.back() == '!') {
      text.back() = '.';
    }
    content.applied_operations.push_back({PC_REQUIRE_OK(IdempotencyKey::parse(text)), Generation(3)});
  }
  return content;
}

}  // namespace

PC_TEST(codec, the_checksum_is_the_published_crc32c) {
  PC_CHECK_EQ(crc_of(""), 0u);
  PC_CHECK_EQ(crc_of("123456789"), 0xE3069283u);
  // RFC 3720, appendix B.4.
  PC_CHECK_EQ(crc_of(std::string(32, '\0')), 0x8A9136AAu);
  PC_CHECK_EQ(crc_of(std::string(32, '\xFF')), 0x62A8AB43u);
  std::string rising;
  std::string falling;
  for (int value = 0; value < 32; ++value) {
    rising.push_back(static_cast<char>(value));
    falling.push_back(static_cast<char>(31 - value));
  }
  PC_CHECK_EQ(crc_of(rising), 0x46DD794Eu);
  PC_CHECK_EQ(crc_of(falling), 0x113FDB5Cu);
  // Continued from the checksum of what came before.
  for (std::size_t cut = 0; cut <= rising.size(); ++cut) {
    const std::string first = rising.substr(0, cut);
    const std::string rest = rising.substr(cut);
    PC_CHECK_EQ(detail::crc32c(std::as_bytes(std::span<const char>(rest.data(), rest.size())),
                               crc_of(first)),
                0x46DD794Eu);
  }
}

PC_TEST(codec, integers_and_texts_keep_their_extremes) {
  detail::ByteWriter writer;
  writer.u8(255);
  writer.u32(0x01020304u);
  writer.u64(~std::uint64_t{0});
  writer.i64(INT64_MIN);
  writer.i64(INT64_MAX);
  PC_CHECK(writer.text("abc", 3).ok());
  PC_REQUIRE_STATUS(writer.text("abcd", 3), StatusCode::LimitExceeded);
  PC_CHECK_EQ(writer.size(), std::size_t{1 + 4 + 8 + 8 + 8 + 7});
  PC_CHECK(writer.buffer()[1] == std::byte{4} && writer.buffer()[4] == std::byte{1});

  detail::ByteReader reader(writer.buffer());
  PC_CHECK_EQ(PC_REQUIRE_OK(reader.u8()), std::uint8_t{255});
  PC_CHECK_EQ(PC_REQUIRE_OK(reader.u32()), 0x01020304u);
  PC_CHECK_EQ(PC_REQUIRE_OK(reader.u64()), ~std::uint64_t{0});
  PC_CHECK_EQ(PC_REQUIRE_OK(reader.i64()), std::int64_t{INT64_MIN});
  PC_CHECK_EQ(PC_REQUIRE_OK(reader.i64()), std::int64_t{INT64_MAX});
  PC_CHECK_EQ(PC_REQUIRE_OK(reader.text(3)), std::string("abc"));
  PC_CHECK(reader.at_end());
  PC_REQUIRE_STATUS(reader.u8(), StatusCode::Corruption);
  PC_REQUIRE_STATUS(reader.raw(1), StatusCode::Corruption);
  PC_CHECK(reader.raw(0).ok());

  detail::ByteWriter lengths;
  lengths.u32(5);
  lengths.u32(0);
  PC_REQUIRE_STATUS(detail::ByteReader(lengths.buffer()).text(4), StatusCode::LimitExceeded);
  PC_REQUIRE_STATUS(detail::ByteReader(lengths.buffer()).text(5), StatusCode::Corruption);
}

PC_TEST(codec, writer_and_reader_keep_the_same_bounds) {
  const CapacityContent content = model();
  const Bytes good = encoded(content);
  struct Bound {
    const char* name;
    std::size_t exact;
    std::function<void(ResourceLimits&, std::size_t)> set;
  };
  const std::vector<Bound> bounds{
      {"domains", 3, [](ResourceLimits& l, std::size_t v) { l.max_domains = v; }},
      {"loads", 2, [](ResourceLimits& l, std::size_t v) { l.max_loads = v; }},
      {"groups", 1, [](ResourceLimits& l, std::size_t v) { l.max_groups = v; }},
      {"members", 2, [](ResourceLimits& l, std::size_t v) { l.max_members_per_group = v; }},
      {"sources", 2, [](ResourceLimits& l, std::size_t v) { l.max_sources = v; }},
      {"identifier", 31, [](ResourceLimits& l, std::size_t v) { l.max_identifier_bytes = v; }},
      {"label", 51, [](ResourceLimits& l, std::size_t v) { l.max_label_bytes = v; }},
      {"path", 25, [](ResourceLimits& l, std::size_t v) { l.max_path_bytes = v; }},
      {"applied", 3, [](ResourceLimits& l, std::size_t v) { l.max_applied_operations = v; }},
      {"key", 20, [](ResourceLimits& l, std::size_t v) { l.max_idempotency_key_bytes = v; }},
      {"payload", good.size() - kHeader - kFooter,
       [](ResourceLimits& l, std::size_t v) { l.max_payload_bytes = v; }}};
  for (const Bound& bound : bounds) {
    ResourceLimits limits = ResourceLimits::defaults();
    bound.set(limits, bound.exact);
    const auto fits = detail::encode_artifact(content, limits);
    PC_CHECK_MSG(fits.ok() && fits.value().bytes == good, bound.name);
    const Status read = decode_status(good, limits);
    PC_CHECK_MSG(read.ok(), std::string(bound.name) + ": " + read.to_string());

    bound.set(limits, bound.exact - 1);
    const Status written = detail::encode_artifact(content, limits).status();
    PC_CHECK_MSG(written.code() == StatusCode::LimitExceeded,
                 std::string(bound.name) + ", writing: " + written.to_string());
    const Status refused = decode_status(good, limits);
    PC_CHECK_MSG(refused.code() == StatusCode::LimitExceeded,
                 std::string(bound.name) + ", reading: " + refused.to_string());
  }
}

PC_TEST(codec, a_text_bound_beyond_32_bits_is_no_bound_at_all) {
  if constexpr (sizeof(std::size_t) > 4) {
    ResourceLimits limits = ResourceLimits::defaults();
    limits.max_identifier_bytes = std::size_t{1} << 32;
    limits.max_label_bytes = std::size_t{1} << 32;
    limits.max_path_bytes = std::size_t{1} << 32;
    limits.max_idempotency_key_bytes = std::size_t{1} << 32;
    const CapacityContent content = model();
    PC_CHECK(CapacityState::build(content, limits).ok());
    const auto written = detail::encode_artifact(content, limits);
    PC_CHECK_MSG(written.ok(), written.status().to_string());
    const Status read = decode_status(encoded(content), limits);
    PC_CHECK_MSG(read.ok(), read.to_string());
  }
}

PC_TEST(codec, a_declared_count_reserves_no_more_than_the_bytes_can_hold) {
  constexpr std::uint32_t kDeclared = 1u << 22;
  constexpr std::size_t kEnough = std::size_t{1} << 20;
  ResourceLimits limits = ResourceLimits::defaults();
  limits.max_members_per_group = kDeclared;
  limits.max_applied_operations = kDeclared;

  CapacityContent content = model();
  Bytes members = encoded(content);
  std::string text(members.size(), '\0');
  std::memcpy(text.data(), members.data(), members.size());
  // The identity, one byte of the declared class, then the count.
  put_u32(members, text.find("only.group") + 10 + 1, kDeclared);
  seal(members);

  content.applied_operations.clear();
  Bytes applied = encoded(content);
  put_u32(applied, applied.size() - kFooter - 4, kDeclared);
  seal(applied);

  for (const Bytes* bytes : {&members, &applied}) {
    largest_request.store(0);
    const Status status = decode_status(*bytes, limits);
    const std::size_t largest = largest_request.load();
    PC_CHECK(!status.ok());
    PC_CHECK_MSG(largest < kEnough, "asked for " + std::to_string(largest) + " bytes at once");
  }
  PC_REQUIRE_STATUS(decode_status(applied, limits), StatusCode::Corruption);
}

PC_TEST(codec, a_model_above_the_payload_bound_is_refused_as_such) {
  const TempDir directory;
  EngineOptions options;
  options.store_path = directory.file("tiny.pcstore");
  options.limits.max_payload_bytes = 100;
  PC_REQUIRE_STATUS(CapacityEngine::open(options), StatusCode::LimitExceeded);
  PC_CHECK(!std::filesystem::exists(*options.store_path));

  options.store_path = directory.file("small.pcstore");
  options.limits.max_payload_bytes = 700;
  auto opened = CapacityEngine::open(options);
  PC_CHECK_MSG(opened.ok(), opened.status().to_string());
  if (!opened.ok()) {
    return;
  }
  CapacityEngine& engine = *opened.value();
  Status status = Status::success();
  std::string before;
  int committed = 0;
  while (status.ok() && committed < 20) {
    before = file_text(*options.store_path);
    MutationContext context;
    context.expected_generation = PC_REQUIRE_OK(engine.state())->generation();
    status = engine
                 .put_domain(DomainBuilder("pdu." + std::to_string(committed))
                                 .nominal_watts(10)
                                 .usable_watts(10)
                                 .build(),
                             PresenceExpectation::MustNotExist, context)
                 .status();
    if (status.ok()) {
      ++committed;
    }
  }
  PC_CHECK(committed > 0);
  PC_CHECK_MSG(status.code() == StatusCode::LimitExceeded, status.to_string());
  PC_CHECK_EQ(PC_REQUIRE_OK(engine.state())->domain_count(), static_cast<std::size_t>(committed));
  PC_CHECK(file_text(*options.store_path) == before);
  PC_CHECK(engine.close().ok());
  StoreReadOptions reading;
  reading.limits = options.limits;
  PC_CHECK(CapacityStore::verify_file(*options.store_path, reading).ok());
}

PC_TEST(codec, the_ends_of_the_64_bit_range_come_back) {
  CapacityContent content = model();
  content.generation = Generation(~std::uint64_t{0});
  content.epoch = Epoch(~std::uint64_t{0});
  content.incarnation = Incarnation(std::uint64_t{1} << 63);
  content.created_at = Tick(INT64_MIN);
  content.updated_at = Tick(INT64_MAX);
  content.last_revalidated_at = Tick(-1);
  content.applied_operations.front().generation = Generation(~std::uint64_t{0});
  EvidenceRef& evidence = *content.domains.begin()->second.evidence;
  evidence.observed_at = Tick(INT64_MIN);
  evidence.valid_until = Tick(INT64_MAX);
  evidence.revision = Revision(~std::uint64_t{0});
  evidence.source_generation = Generation(~std::uint64_t{0});
  content.domains.begin()->second.nominal_capacity = Power(INT64_MAX);
  content.domains.begin()->second.usable_capacity = Power(INT64_MIN);

  const Bytes bytes = encoded(content);
  const auto decoded = detail::decode_artifact(bytes, ResourceLimits::defaults());
  PC_CHECK_MSG(decoded.ok(), decoded.status().to_string());
  if (!decoded.ok()) {
    return;
  }
  const CapacityContent& back = decoded.value().content;
  const PowerDomain& domain = back.domains.begin()->second;
  PC_CHECK(back.generation == content.generation && back.epoch == content.epoch);
  PC_CHECK(back.incarnation == content.incarnation && back.created_at == content.created_at);
  PC_CHECK(back.updated_at == content.updated_at);
  PC_CHECK(back.last_revalidated_at == content.last_revalidated_at);
  PC_CHECK(back.applied_operations.front().generation == Generation(~std::uint64_t{0}));
  PC_CHECK(domain.evidence.has_value() && domain.evidence->observed_at == Tick(INT64_MIN) &&
           domain.evidence->valid_until == Tick(INT64_MAX) &&
           domain.evidence->revision == Revision(~std::uint64_t{0}) &&
           domain.evidence->source_generation == Generation(~std::uint64_t{0}));
  PC_CHECK_EQ(domain.nominal_capacity.milliwatts(), std::int64_t{INT64_MAX});
  PC_CHECK_EQ(domain.usable_capacity.milliwatts(), std::int64_t{INT64_MIN});
  PC_CHECK(encoded(back) == bytes);
}

// Quantities, identities and outcomes at the ends of their ranges, compared with
// arithmetic that is written here once more and shares nothing with the library.

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "power_capacity/evidence.hpp"
#include "power_capacity/ids.hpp"
#include "power_capacity/status.hpp"
#include "power_capacity/units.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;

namespace {

constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr std::uint64_t kAll = std::numeric_limits<std::uint64_t>::max();

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr int kRandomRounds = 20000;
#else
constexpr int kRandomRounds = 300000;
#endif

const std::vector<std::int64_t>& extremes() {
  static const std::vector<std::int64_t> values = {
      kMin,      kMin + 1, kMin + 999, kMin / 2 - 1, kMin / 2,  kMin / 2 + 1,
      -10000,    -1000,    -2,         -1,           0,         1,
      2,         1000,     10000,      kMax / 2,     kMax / 2 + 1,
      kMax - 999, kMax - 1, kMax,      100'000'000'000'000, 1'000'000'000'000'000,
      -1'000'000'000'000'000};
  return values;
}

/// A 128-bit two's complement number, enough for the exact sum or difference of two
/// signed 64-bit numbers.
struct Wide {
  std::uint64_t high = 0;
  std::uint64_t low = 0;

  bool negative() const { return (high >> 63) != 0; }
  bool fits() const { return high == ((low >> 63) != 0 ? kAll : 0); }
};

Wide widen(std::int64_t value) {
  return Wide{value < 0 ? kAll : 0, static_cast<std::uint64_t>(value)};
}

Wide add(Wide left, Wide right, std::uint64_t carry_in) {
  Wide sum;
  sum.low = left.low + right.low;
  std::uint64_t carry = sum.low < left.low ? 1U : 0U;
  sum.low += carry_in;
  carry += sum.low < carry_in ? 1U : 0U;
  sum.high = left.high + right.high + carry;
  return sum;
}

Wide exact_sum(std::int64_t left, std::int64_t right) {
  return add(widen(left), widen(right), 0);
}

Wide exact_difference(std::int64_t left, std::int64_t right) {
  const Wide other = widen(right);
  return add(widen(left), Wide{~other.high, ~other.low}, 1);
}

std::string pair_text(std::int64_t left, std::int64_t right) {
  return std::to_string(left) + " and " + std::to_string(right);
}

/// An unsigned product of 64-bit numbers, computed in digits of 16 bits.
Wide exact_product(std::uint64_t left, std::uint64_t right) {
  std::array<std::uint64_t, 8> digits{};
  for (std::size_t i = 0; i < 4; ++i) {
    std::uint64_t carry = 0;
    for (std::size_t j = 0; j < 4; ++j) {
      const std::uint64_t a = (left >> (16 * i)) & 0xFFFFU;
      const std::uint64_t b = (right >> (16 * j)) & 0xFFFFU;
      const std::uint64_t cell = digits[i + j] + a * b + carry;
      digits[i + j] = cell & 0xFFFFU;
      carry = cell >> 16;
    }
    digits[i + 4] += carry;
  }
  Wide product;
  for (std::size_t index = 0; index < 4; ++index) {
    product.low |= digits[index] << (16 * index);
    product.high |= digits[index + 4] << (16 * index);
  }
  return product;
}

/// True when `result` is floor(value * multiplier / divisor), or the refusal that the
/// exact quotient deserves.
bool quotient_is_exact(std::uint64_t value, std::uint64_t multiplier, std::uint64_t divisor,
                       const Result<std::uint64_t>& result) {
  if (divisor == 0) {
    return !result.ok() && result.status().code() == StatusCode::InvalidArgument;
  }
  const Wide product = exact_product(value, multiplier);
  if (product.high >= divisor) {
    return !result.ok() && result.status().code() == StatusCode::LimitExceeded;
  }
  if (!result.ok()) {
    return false;
  }
  const Wide taken = exact_product(result.value(), divisor);
  const bool not_above =
      taken.high < product.high || (taken.high == product.high && taken.low <= product.low);
  const Wide rest = add(product, Wide{~taken.high, ~taken.low}, 1);
  return not_above && rest.high == 0 && rest.low < divisor;
}

// ---------------------------------------------------------------------------
// The first two words of a 64-bit Mersenne Twister, taken back to its seed.
// ---------------------------------------------------------------------------

std::uint64_t untemper(std::uint64_t word) {
  word ^= word >> 43;
  word ^= (word << 37) & 0xfff7eee000000000ULL;
  std::uint64_t left = word;
  for (int round = 0; round < 4; ++round) {
    left = word ^ ((left << 17) & 0x71d67fffeda60000ULL);
  }
  std::uint64_t right = left;
  for (int round = 0; round < 3; ++round) {
    right = left ^ ((right >> 29) & 0x5555555555555555ULL);
  }
  return right;
}

std::uint64_t twist(std::uint64_t word) {
  return (word >> 1) ^ ((word & 1) != 0 ? 0xb5026f5aa96619e9ULL : 0ULL);
}

/// The seed below 2^49 with which std::mt19937_64 starts with exactly these two words,
/// or nothing. The low bits of the seed decide the low bits of the state, so the search
/// goes on bit by bit and drops every wrong branch after a few steps.
std::vector<std::uint64_t> seeds_below_49_bits(std::uint64_t first, std::uint64_t second) {
  constexpr std::uint64_t factor = 6364136223846793005ULL;
  const std::uint64_t x0 = untemper(first);
  const std::uint64_t x1 = untemper(second);
  std::vector<std::uint64_t> found;
  for (std::uint64_t top = 0; top < 4; ++top) {
    std::vector<std::uint64_t> branches = {0};
    for (unsigned bits = 1; bits <= 31; ++bits) {
      const std::uint64_t known = (std::uint64_t{1} << (bits - 1)) - 1;
      std::vector<std::uint64_t> next;
      for (const std::uint64_t branch : branches) {
        for (std::uint64_t bit = 0; bit < 2; ++bit) {
          const std::uint64_t s0 = branch | (bit << (bits - 1));
          const std::uint64_t s1 = factor * s0 + 1;
          const std::uint64_t s2 = factor * (s1 ^ top) + 2;
          const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
          const std::uint64_t s156 = x0 ^ twist(s1 & mask);
          const std::uint64_t s157 = factor * (s156 ^ (s156 >> 62)) + 157;
          if (((s157 ^ twist(s2 & mask) ^ x1) & known) == 0) {
            next.push_back(s0);
          }
        }
      }
      branches = std::move(next);
    }
    for (const std::uint64_t low : branches) {
      for (std::uint64_t high = 0; high < (std::uint64_t{1} << 18); ++high) {
        const std::uint64_t s0 = low | (high << 31);
        const std::uint64_t s1 = factor * s0 + 1;
        if ((s1 >> 62) != top) {
          continue;
        }
        constexpr std::uint64_t lower = 0x7FFFFFFFULL;
        const std::uint64_t s2 = factor * (s1 ^ top) + 2;
        const std::uint64_t s156 = x0 ^ twist((s0 & ~lower) | (s1 & lower));
        const std::uint64_t s157 = factor * (s156 ^ (s156 >> 62)) + 157;
        if ((s157 ^ twist((s1 & ~lower) | (s2 & lower))) != x1) {
          continue;
        }
        std::mt19937_64 engine(s0);
        const std::uint64_t one = engine();
        const std::uint64_t two = engine();
        if (one == first && two == second) {
          found.push_back(s0);
        }
      }
    }
  }
  return found;
}

/// UTF-8 decided by arithmetic: the code point is computed and has to need exactly the
/// number of bytes it was written with.
bool reference_utf8(std::string_view text) {
  std::size_t index = 0;
  while (index < text.size()) {
    const unsigned lead = static_cast<unsigned char>(text[index]);
    std::size_t length = 0;
    std::uint32_t point = 0;
    if ((lead & 0x80U) == 0) {
      length = 1;
      point = lead;
    } else if ((lead & 0xE0U) == 0xC0U) {
      length = 2;
      point = lead & 0x1FU;
    } else if ((lead & 0xF0U) == 0xE0U) {
      length = 3;
      point = lead & 0x0FU;
    } else if ((lead & 0xF8U) == 0xF0U) {
      length = 4;
      point = lead & 0x07U;
    } else {
      return false;
    }
    if (index + length > text.size()) {
      return false;
    }
    for (std::size_t next = 1; next < length; ++next) {
      const unsigned byte = static_cast<unsigned char>(text[index + next]);
      if ((byte & 0xC0U) != 0x80U) {
        return false;
      }
      point = (point << 6) | (byte & 0x3FU);
    }
    const std::size_t needed = point < 0x80U ? 1U : point < 0x800U ? 2U : point < 0x10000U ? 3U : 4U;
    if (needed != length || point > 0x10FFFFU || (point >= 0xD800U && point <= 0xDFFFU)) {
      return false;
    }
    index += length;
  }
  return true;
}

bool has_control_byte(std::string_view text) {
  for (const char character : text) {
    const unsigned byte = static_cast<unsigned char>(character);
    if (byte < 0x20U || byte == 0x7FU) {
      return true;
    }
  }
  return false;
}

std::string bytes_text(std::string_view text) {
  static const char digits[] = "0123456789abcdef";
  std::string shown;
  for (const char character : text) {
    const unsigned byte = static_cast<unsigned char>(character);
    shown.push_back(digits[byte >> 4]);
    shown.push_back(digits[byte & 15U]);
  }
  return shown;
}

/// Counts the sequences on which the library and the reference disagree.
void compare_label(std::string_view text, std::size_t& wrong, std::string& example) {
  const bool expected = reference_utf8(text) && !has_control_byte(text);
  if (validate_label(text, 256).ok() != expected) {
    if (wrong == 0) {
      example = bytes_text(text) + (expected ? " refused" : " accepted");
    }
    ++wrong;
  }
}

EvidenceRef window(std::int64_t observed_at, std::int64_t valid_until) {
  EvidenceRef evidence;
  evidence.id = PC_REQUIRE_OK(EvidenceId::parse("ev.1"));
  evidence.source = PC_REQUIRE_OK(SourceId::parse("source.1"));
  evidence.observed_at = Tick(observed_at);
  evidence.valid_until = Tick(valid_until);
  evidence.revision = Revision(1);
  evidence.source_generation = Generation(1);
  return evidence;
}

}  // namespace

// ---------------------------------------------------------------------------
// Power and ratios
// ---------------------------------------------------------------------------

PC_TEST(values, sums_and_differences_are_exact_or_refused_at_every_pair_of_extremes) {
  for (const std::int64_t left : extremes()) {
    for (const std::int64_t right : extremes()) {
      const Wide sum = exact_sum(left, right);
      const Result<Power> added = add_power(Power(left), Power(right));
      PC_CHECK_MSG(added.ok() == sum.fits(), pair_text(left, right));
      if (added.ok()) {
        PC_CHECK_MSG(static_cast<std::uint64_t>(added.value().milliwatts()) == sum.low,
                     pair_text(left, right));
      } else {
        PC_CHECK_EQ(added.status().code(), StatusCode::LimitExceeded);
      }
      const Wide difference = exact_difference(left, right);
      const Result<Power> subtracted = subtract_power(Power(left), Power(right));
      PC_CHECK_MSG(subtracted.ok() == difference.fits(), pair_text(left, right));
      if (subtracted.ok()) {
        PC_CHECK_MSG(static_cast<std::uint64_t>(subtracted.value().milliwatts()) == difference.low,
                     pair_text(left, right));
      } else {
        PC_CHECK_EQ(subtracted.status().code(), StatusCode::LimitExceeded);
      }
      PC_CHECK_EQ(max_power(Power(left), Power(right)).milliwatts(), left < right ? right : left);
      PC_CHECK_EQ(min_power(Power(left), Power(right)).milliwatts(), left < right ? left : right);
    }
  }
}

PC_TEST(values, a_clamp_is_reported_for_negative_differences_and_for_no_other) {
  for (const std::int64_t left : extremes()) {
    for (const std::int64_t right : extremes()) {
      const Wide exact = exact_difference(left, right);
      const ClampedDifference difference = subtract_power_clamped(Power(left), Power(right));
      PC_CHECK_MSG(difference.clamped == exact.negative(), pair_text(left, right));
      const std::int64_t expected =
          exact.negative() ? 0 : exact.fits() ? static_cast<std::int64_t>(exact.low) : kMax;
      PC_CHECK_MSG(difference.value.milliwatts() == expected,
                   pair_text(left, right) + " gives " +
                       std::to_string(difference.value.milliwatts()));
    }
  }
}

PC_TEST(values, scaled_construction_is_exact_up_to_the_last_value_that_fits) {
  struct Unit {
    Result<Power> (*make)(std::int64_t) noexcept;
    std::int64_t factor;
  };
  const Unit units[] = {{&Power::from_watts, 1000},
                        {&Power::from_kilowatts, 1'000'000},
                        {&Power::from_megawatts, 1'000'000'000}};
  for (const Unit& unit : units) {
    const std::int64_t highest = kMax / unit.factor;
    const std::int64_t lowest = kMin / unit.factor;
    for (const std::int64_t value :
         {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1}, highest, highest - 1, lowest, lowest + 1}) {
      const Result<Power> power = unit.make(value);
      PC_CHECK_MSG(power.ok(), std::to_string(value));
      if (power.ok()) {
        PC_CHECK_EQ(power.value().milliwatts(), value * unit.factor);
      }
    }
    for (const std::int64_t value : {highest + 1, lowest - 1, kMax, kMin}) {
      PC_REQUIRE_STATUS(unit.make(value), StatusCode::LimitExceeded);
    }
  }
}

PC_TEST(values, the_text_of_a_power_is_its_exact_decimal_value) {
  const std::pair<std::int64_t, const char*> known[] = {
      {kMin, "-9223372036854775.808"}, {kMin + 1, "-9223372036854775.807"},
      {kMax, "9223372036854775.807"},  {-1, "-0.001"},
      {-10, "-0.010"},                 {-999, "-0.999"},
      {-1000, "-1.000"},               {-1001, "-1.001"},
      {0, "0.000"},                    {1, "0.001"},
      {99, "0.099"},                   {999, "0.999"},
      {1000, "1.000"},                 {1'000'000'000'000'000, "1000000000000.000"}};
  for (const auto& entry : known) {
    PC_CHECK_EQ(Power(entry.first).to_watts_string(), std::string(entry.second));
  }
  std::mt19937_64 random(2261);
  for (int round = 0; round < 5000; ++round) {
    const auto value = static_cast<std::int64_t>(random() >> (random() % 64));
    const std::string text = Power(value).to_watts_string();
    const std::size_t dot = text.find('.');
    PC_CHECK(dot != std::string::npos && text.size() == dot + 4);
    std::string digits = text.substr(0, dot) + text.substr(dot + 1);
    PC_CHECK_EQ(std::stoll(digits), static_cast<long long>(value));
  }
}

PC_TEST(values, a_ratio_exists_only_between_zero_and_ten_thousand) {
  for (const std::int32_t outside :
       {std::numeric_limits<std::int32_t>::min(), -10000, -1, 10001, 20000,
        std::numeric_limits<std::int32_t>::max()}) {
    PC_REQUIRE_STATUS(Ratio::from_basis_points(outside), StatusCode::InvalidArgument);
    PC_REQUIRE_STATUS(Ratio::from_percent(outside), StatusCode::InvalidArgument);
  }
  std::size_t wrong = 0;
  for (std::int32_t points = 0; points <= Ratio::scale; ++points) {
    const Ratio ratio = PC_REQUIRE_OK(Ratio::from_basis_points(points));
    std::string expected = std::to_string(points / 100) + ".";
    expected.push_back(static_cast<char>('0' + points / 10 % 10));
    expected.push_back(static_cast<char>('0' + points % 10));
    if (ratio.basis_points() != points || ratio.to_percent_string() != expected ||
        ratio.is_zero() != (points == 0) || ratio.is_full() != (points == Ratio::scale)) {
      ++wrong;
    }
    if (points % 100 == 0 && PC_REQUIRE_OK(Ratio::from_percent(points / 100)) != ratio) {
      ++wrong;
    }
  }
  PC_CHECK_EQ(wrong, std::size_t{0});
}

PC_TEST(values, a_derated_power_is_the_exact_floor_at_every_ratio) {
  std::size_t wrong = 0;
  for (const std::int64_t value :
       {std::int64_t{0}, std::int64_t{1}, std::int64_t{9999}, std::int64_t{10001},
        std::int64_t{100'000'000'000'000}, std::int64_t{999'999'999'999'999}, kMax - 1, kMax}) {
    for (std::int32_t points = 0; points <= Ratio::scale; ++points) {
      const Result<Power> derated =
          apply_ratio(Power(value), PC_REQUIRE_OK(Ratio::from_basis_points(points)));
      if (!derated.ok() || derated.value().is_negative() ||
          !quotient_is_exact(static_cast<std::uint64_t>(value), static_cast<std::uint64_t>(points),
                             10000, static_cast<std::uint64_t>(derated.value().milliwatts()))) {
        ++wrong;
      }
    }
  }
  PC_CHECK_EQ(wrong, std::size_t{0});
  for (const std::int64_t negative : {kMin, std::int64_t{-1}}) {
    for (const Ratio ratio : {Ratio::zero(), Ratio::full(), PC_REQUIRE_OK(Ratio::from_percent(50))}) {
      PC_REQUIRE_STATUS(apply_ratio(Power(negative), ratio), StatusCode::InvalidArgument);
    }
  }
}

PC_TEST(values, a_quotient_is_the_exact_floor_or_refused_because_it_does_not_fit) {
  const std::vector<std::uint64_t> numbers = {0,
                                              1,
                                              2,
                                              3,
                                              9999,
                                              10000,
                                              0xFFFFFFFFULL,
                                              0x100000000ULL,
                                              0x100000001ULL,
                                              100'000'000'000'000ULL,
                                              1'000'000'000'000'000ULL,
                                              0x7FFFFFFFFFFFFFFFULL,
                                              0x8000000000000000ULL,
                                              0x8000000000000001ULL,
                                              kAll - 1,
                                              kAll};
  for (const std::uint64_t value : numbers) {
    for (const std::uint64_t multiplier : numbers) {
      for (const std::uint64_t divisor : numbers) {
        PC_CHECK_MSG(quotient_is_exact(value, multiplier, divisor,
                                       mul_div_floor(value, multiplier, divisor)),
                     std::to_string(value) + " * " + std::to_string(multiplier) + " / " +
                         std::to_string(divisor));
      }
    }
  }
  // The largest quotient that fits, and the first that does not.
  PC_CHECK_EQ(PC_REQUIRE_OK(mul_div_floor(kAll, 7, 7)), kAll);
  PC_REQUIRE_STATUS(mul_div_floor(0x8000000000000000ULL, 2, 1), StatusCode::LimitExceeded);
  std::mt19937_64 random(2262);
  std::size_t wrong = 0;
  for (int round = 0; round < kRandomRounds; ++round) {
    const std::uint64_t value = random() >> (random() % 64);
    const std::uint64_t multiplier = random() >> (random() % 64);
    const std::uint64_t divisor = random() >> (random() % 64);
    wrong += quotient_is_exact(value, multiplier, divisor,
                               mul_div_floor(value, multiplier, divisor))
                 ? 0U
                 : 1U;
  }
  PC_CHECK_EQ(wrong, std::size_t{0});
}

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------

PC_TEST(values, a_result_without_a_value_is_never_ok) {
  const Result<std::string> text = Status::success();
  PC_CHECK(!text.ok());
  const Result<int> number = Status::error(StatusCode::Ok, "not an error at all");
  PC_CHECK(!number.ok());
  if (!text.ok() && !number.ok()) {
    PC_CHECK_EQ(text.status().code(), StatusCode::InvariantViolation);
    bool thrown = false;
    try {
      static_cast<void>(number.value());
    } catch (const std::logic_error&) {
      thrown = true;
    }
    PC_CHECK(thrown);
  }
}

PC_TEST(values, results_keep_their_outcome_through_copies_and_moves) {
  Result<std::string> good(std::string("kept"));
  Result<std::string> bad = Status::error(StatusCode::Conflict, "why");
  Result<std::string> copy = good;
  PC_CHECK_EQ(copy.value(), std::string("kept"));
  PC_CHECK_EQ(good.value(), std::string("kept"));
  copy = bad;
  PC_CHECK_EQ(copy.status().to_string(), std::string("conflict: why"));
  copy = std::move(good);
  PC_CHECK_EQ(*copy, std::string("kept"));
  PC_CHECK_EQ(copy->size(), std::size_t{4});
  const Result<std::string> moved = std::move(bad);
  PC_CHECK_EQ(moved.status().to_string(), std::string("conflict: why"));
  PC_CHECK(!bad.ok());  // NOLINT(bugprone-use-after-move): a refusal stays a refusal
  Result<std::unique_ptr<int>> owner(std::make_unique<int>(7));
  const std::unique_ptr<int> taken = std::move(owner.value());
  PC_CHECK_EQ(*taken, 7);
}

PC_TEST(values, status_codes_keep_their_numbers_and_tokens) {
  const char* const tokens[] = {"ok",
                                "invalid_argument",
                                "not_found",
                                "already_exists",
                                "duplicate_identity",
                                "conflict",
                                "precondition_failed",
                                "stale_generation",
                                "stale_authority",
                                "stale_source_generation",
                                "incompatible_version",
                                "corruption",
                                "limit_exceeded",
                                "unsupported",
                                "unavailable",
                                "unknown",
                                "indeterminate",
                                "permission_denied",
                                "io_failure",
                                "lock_conflict",
                                "invariant_violation",
                                "capacity_exceeded",
                                "redundancy_violated",
                                "evidence_missing",
                                "evidence_stale",
                                "not_revalidated",
                                "closed",
                                "endian_mismatch",
                                "read_only"};
  std::set<std::string> seen;
  std::int32_t number = 0;
  for (const char* const token : tokens) {
    PC_CHECK_EQ(std::string(to_string(static_cast<StatusCode>(number))), std::string(token));
    PC_CHECK(seen.insert(token).second);
    ++number;
  }
  for (const std::int32_t outside : {number, -1, std::numeric_limits<std::int32_t>::max()}) {
    PC_CHECK(seen.count(to_string(static_cast<StatusCode>(outside))) == 0);
  }
  PC_CHECK_EQ(Status::error(StatusCode::Closed, "").to_string(), std::string("closed"));
}

// ---------------------------------------------------------------------------
// Identities
// ---------------------------------------------------------------------------

PC_TEST(values, an_identifier_holds_only_the_documented_bytes_at_every_position) {
  const std::string allowed =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-:@";
  for (unsigned byte = 0; byte < 256; ++byte) {
    const char character = static_cast<char>(static_cast<unsigned char>(byte));
    const bool expected = allowed.find(character) != std::string::npos;
    PC_CHECK_MSG(DomainId::parse(std::string(1, character)).ok() == expected, std::to_string(byte));
    for (const std::size_t position : {std::size_t{0}, std::size_t{64}, std::size_t{127}}) {
      std::string text(128, 'x');
      text[position] = character;
      const Result<SourceId> parsed = SourceId::parse(text, 128);
      PC_CHECK_MSG(parsed.ok() == expected, std::to_string(byte) + " at " + std::to_string(position));
      if (parsed.ok()) {
        PC_CHECK(parsed.value().value() == text);
      } else {
        PC_CHECK_EQ(parsed.status().code(), StatusCode::InvalidArgument);
      }
    }
  }
  PC_REQUIRE_STATUS(LoadId::parse(""), StatusCode::InvalidArgument);
  PC_CHECK(GroupId::parse(std::string(127, 'g')).ok());
  PC_CHECK(GroupId::parse(std::string(128, 'g')).ok());
  PC_REQUIRE_STATUS(GroupId::parse(std::string(129, 'g')), StatusCode::LimitExceeded);
  PC_CHECK(IdempotencyKey::parse(std::string(64, 'k'), 64).ok());
  PC_REQUIRE_STATUS(IdempotencyKey::parse(std::string(65, 'k'), 64), StatusCode::LimitExceeded);
  PC_CHECK(EvidenceId().empty());
}

PC_TEST(values, identifiers_differ_in_every_byte_and_order_like_their_text) {
  const std::vector<std::string> texts = {"-", ".", "..", "0", "A", "Z", "_", "a", "a.", "a.b",
                                          "aa", "b", std::string(128, 'c'),
                                          std::string(127, 'c') + "d"};
  for (const std::string& left : texts) {
    for (const std::string& right : texts) {
      const DomainId a = PC_REQUIRE_OK(DomainId::parse(left));
      const DomainId b = PC_REQUIRE_OK(DomainId::parse(right));
      PC_CHECK((a == b) == (left == right));
      PC_CHECK((a < b) == (left < right));
    }
  }
}

PC_TEST(values, a_label_is_well_formed_utf8) {
  std::size_t wrong = 0;
  std::string example;
  std::string text;
  for (unsigned first = 0; first < 256; ++first) {
    text.assign(1, static_cast<char>(static_cast<unsigned char>(first)));
    compare_label(text, wrong, example);
    text.push_back('\0');
    for (unsigned second = 0; second < 256; ++second) {
      text[1] = static_cast<char>(static_cast<unsigned char>(second));
      compare_label(text, wrong, example);
    }
  }
  // Every border of the continuation bytes behind every lead byte of three and four bytes.
  const unsigned char borders[] = {0x20, 0x7E, 0x80, 0x8F, 0x90, 0x9F, 0xA0, 0xBF, 0xC0, 0xC2, 0xFF};
  for (unsigned first = 0xE0; first < 256; ++first) {
    for (const unsigned char second : borders) {
      for (const unsigned char third : borders) {
        text.assign(1, static_cast<char>(static_cast<unsigned char>(first)));
        text.push_back(static_cast<char>(second));
        text.push_back(static_cast<char>(third));
        compare_label(text, wrong, example);
        for (const unsigned char fourth : borders) {
          text.resize(3);
          text.push_back(static_cast<char>(fourth));
          compare_label(text, wrong, example);
          compare_label("a" + text + "b", wrong, example);
        }
      }
    }
  }
  PC_CHECK_MSG(wrong == 0, std::to_string(wrong) + " sequences, for example " + example);
  for (const char* const broken :
       {"\xff", "\x80", "cut \xc3", "\xc0\xaf", "\xe0\x80\xaf", "\xf0\x80\x80\xaf", "\xed\xa0\x80",
        "\xed\xbf\xbf", "\xf4\x90\x80\x80", "\xe2\x82", "\xf0\x9f\x94"}) {
    PC_REQUIRE_STATUS(validate_label(broken, 256), StatusCode::InvalidArgument);
  }
}

PC_TEST(values, a_label_has_at_most_its_bound_of_bytes_and_no_control_byte) {
  PC_CHECK(validate_label("", 0).ok());
  PC_CHECK(validate_label(std::string(256, 'l'), 256).ok());
  PC_REQUIRE_STATUS(validate_label(std::string(257, 'l'), 256), StatusCode::LimitExceeded);
  // The bound counts bytes, not characters.
  PC_CHECK(validate_label(std::string(254, 'l') + "\xc3\xa9", 256).ok());
  PC_REQUIRE_STATUS(validate_label(std::string(255, 'l') + "\xc3\xa9", 256),
                    StatusCode::LimitExceeded);
  PC_CHECK(validate_label("Halle 3 \xe2\x80\x93 \xc3\xb6stlich \xf0\x9f\x94\x8c", 256).ok());
  for (unsigned byte = 0; byte < 0x80; ++byte) {
    std::string text = "ab";
    text[1] = static_cast<char>(static_cast<unsigned char>(byte));
    PC_CHECK_MSG(validate_label(text, 256).ok() == (byte >= 0x20 && byte != 0x7F),
                 std::to_string(byte));
  }
}

PC_TEST(values, a_fingerprint_is_32_lowercase_digits_and_never_zero) {
  const std::string valid = "0123456789abcdeffedcba9876543210";
  for (std::size_t position = 0; position < valid.size(); ++position) {
    for (unsigned byte = 0; byte < 256; ++byte) {
      const char character = static_cast<char>(static_cast<unsigned char>(byte));
      std::string text = valid;
      text[position] = character;
      const bool digit =
          std::string("0123456789abcdef").find(character) != std::string::npos;
      const Result<StoreIdentity> parsed = StoreIdentity::parse(text);
      PC_CHECK_MSG(parsed.ok() == digit, bytes_text(text));
      if (parsed.ok()) {
        PC_CHECK(parsed.value().to_hex() == text);
      }
    }
  }
  for (const std::string& wrong :
       {std::string(), valid.substr(1), valid + "0", " " + valid.substr(1), std::string(32, '0')}) {
    PC_REQUIRE_STATUS(SessionId::parse(wrong), StatusCode::InvalidArgument);
  }
  PC_REQUIRE_STATUS(SessionId::from_components(0, 0), StatusCode::InvalidArgument);
  const std::uint64_t words[] = {0, 1, 0x8000000000000000ULL, kAll};
  for (const std::uint64_t high : words) {
    for (const std::uint64_t low : words) {
      if (high == 0 && low == 0) {
        continue;
      }
      const StoreIdentity one = PC_REQUIRE_OK(StoreIdentity::from_components(high, low));
      PC_CHECK(!one.is_zero());
      PC_CHECK(PC_REQUIRE_OK(StoreIdentity::parse(one.to_hex())) == one);
      PC_CHECK(one != StoreIdentity());
      for (const std::uint64_t other : words) {
        if (high != 0 || other != 0) {
          PC_CHECK((PC_REQUIRE_OK(StoreIdentity::from_components(high, other)) == one) ==
                   (other == low));
        }
        if (other != 0 || low != 0) {
          PC_CHECK((PC_REQUIRE_OK(StoreIdentity::from_components(other, low)) == one) ==
                   (other == high));
        }
      }
    }
  }
}

PC_TEST(values, random_identities_do_not_repeat) {
  std::set<StoreIdentity> stores;
  std::set<SessionId> sessions;
  for (int round = 0; round < 5000; ++round) {
    const StoreIdentity store = StoreIdentity::generate();
    PC_CHECK(!store.is_zero());
    PC_CHECK(stores.insert(store).second);
    PC_CHECK(sessions.insert(SessionId::generate()).second);
  }
}

PC_TEST(values, a_random_identity_holds_128_bits_of_the_platform_source) {
  // An identity that is the start of a seeded engine can be taken back to its seed, and
  // there are then no more identities than seeds.
  std::mt19937_64 engine(0x1234567890abcULL);
  const std::uint64_t first = engine();
  const std::uint64_t second = engine();
  PC_CHECK(seeds_below_49_bits(first, second) == std::vector<std::uint64_t>{0x1234567890abcULL});
  for (int round = 0; round < 4; ++round) {
    const StoreIdentity store = StoreIdentity::generate();
    PC_CHECK_MSG(seeds_below_49_bits(store.high(), store.low()).empty(),
                 "the identity follows from a seed of 49 bits");
    const SessionId session = SessionId::generate();
    PC_CHECK_MSG(seeds_below_49_bits(session.high(), session.low()).empty(),
                 "the session follows from a seed of 49 bits");
  }
}

PC_TEST(values, ordinals_compare_over_their_whole_range) {
  PC_CHECK(Generation(kAll) > Generation(kAll - 1));
  PC_CHECK(Generation(kAll) > Generation(0));
  PC_CHECK(Epoch(0x8000000000000000ULL) > Epoch(0x7FFFFFFFFFFFFFFFULL));
  PC_CHECK(Tick(kMin) < Tick(-1));
  PC_CHECK(Tick(-1) < Tick(0));
  PC_CHECK(Tick(kMax) > Tick(kMin));
  PC_CHECK(Revision().is_zero());
  PC_CHECK_EQ(AttemptId(kAll).value(), kAll);
}

// ---------------------------------------------------------------------------
// Evidence at its borders
// ---------------------------------------------------------------------------

PC_TEST(values, evidence_is_current_from_its_observation_until_just_before_its_end) {
  struct Moment {
    std::int64_t observed_at;
    std::int64_t valid_until;
    std::int64_t as_of;
    EvidenceState state;
  };
  const Moment moments[] = {
      {10, 20, 9, EvidenceState::NotYetValid},   {10, 20, 10, EvidenceState::Current},
      {10, 20, 19, EvidenceState::Current},      {10, 20, 20, EvidenceState::Stale},
      {10, 20, 21, EvidenceState::Stale},        {10, 11, 10, EvidenceState::Current},
      {0, kMax, 0, EvidenceState::Current},      {0, kMax, kMax - 1, EvidenceState::Current},
      {0, kMax, kMax, EvidenceState::Stale},     {0, kMax, -1, EvidenceState::NotYetValid},
      {0, kMax, kMin, EvidenceState::NotYetValid},
      {kMax - 1, kMax, kMax - 1, EvidenceState::Current},
      {kMax - 1, kMax, kMax - 2, EvidenceState::NotYetValid},
      {kMin, kMax, kMin, EvidenceState::Current}};
  for (const Moment& moment : moments) {
    const std::optional<EvidenceRef> evidence = window(moment.observed_at, moment.valid_until);
    const EvidenceState state = evaluate_evidence(evidence, Tick(moment.as_of));
    PC_CHECK_MSG(state == moment.state, std::to_string(moment.observed_at) + ".." +
                                            std::to_string(moment.valid_until) + " at " +
                                            std::to_string(moment.as_of) + ": " + to_string(state));
    PC_CHECK_EQ(evidence_is_current(evidence, Tick(moment.as_of)),
                moment.state == EvidenceState::Current);
  }
  PC_CHECK(evaluate_evidence(std::nullopt, Tick(0)) == EvidenceState::Missing);
  PC_CHECK(!evidence_is_current(std::nullopt, Tick(0)));
  // A window that ends before it begins is never current.
  for (const std::int64_t as_of : {std::int64_t{4}, std::int64_t{5}, std::int64_t{7}, std::int64_t{10},
                                   std::int64_t{11}}) {
    PC_CHECK(!evidence_is_current(window(10, 5), Tick(as_of)));
    PC_CHECK(!evidence_is_current(window(5, 5), Tick(as_of)));
  }
  std::set<std::string> tokens;
  for (std::uint8_t value = 0; value < 5; ++value) {
    PC_CHECK(tokens.insert(to_string(static_cast<EvidenceState>(value))).second);
  }
}

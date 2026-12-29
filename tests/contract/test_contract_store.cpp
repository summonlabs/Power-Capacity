// README "Persistence", "Anti-rollback generation floors", "Identity and path binding" and
// "Process authority": what the store promises to its writers and readers.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <atomic>
#include <chrono>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "detail/serialization.hpp"
#include "power_capacity/store.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::Facility;
using pc_test::TempDir;

namespace {

StoreOpenOptions creating(const std::filesystem::path& path) {
  StoreOpenOptions options;
  options.path = path;
  options.create_if_missing = true;
  return options;
}

StoreOpenOptions reading(const std::filesystem::path& path) {
  StoreOpenOptions options;
  options.path = path;
  options.access = StoreAccess::ReadOnly;
  return options;
}

std::string bytes_of(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream bytes;
  bytes << in.rdbuf();
  return bytes.str();
}

/// Restores the working directory when the case ends.
class WorkingDirectory {
 public:
  explicit WorkingDirectory(const std::filesystem::path& path)
      : before_(std::filesystem::current_path()) {
    std::filesystem::current_path(path);
  }
  ~WorkingDirectory() {
    std::error_code ignored;
    std::filesystem::current_path(before_, ignored);
  }
  WorkingDirectory(const WorkingDirectory&) = delete;
  WorkingDirectory& operator=(const WorkingDirectory&) = delete;

 private:
  std::filesystem::path before_;
};

}  // namespace

PC_TEST(store, a_missing_store_does_not_satisfy_a_generation_floor) {
  const TempDir directory;
  const std::filesystem::path path = directory.file("facility.pcstore");
  StoreOpenOptions options = creating(path);
  options.minimum_generation = Generation(2);
  PC_REQUIRE_STATUS(CapacityStore::open(options), StatusCode::StaleGeneration);
  PC_CHECK_EQ(directory.entry_count(), std::size_t{0});
  // A floor every store satisfies does not stand in the way of a new one.
  options.minimum_generation = Generation(1);
  const auto created = PC_REQUIRE_OK(CapacityStore::open(options));
  PC_CHECK(created->info().created);
  PC_CHECK_EQ(created->info().generation, Generation(1));
}

PC_TEST(store, creators_at_the_same_moment_end_up_with_one_store) {
  for (int round = 0; round < 30; ++round) {
    const TempDir directory;
    const std::filesystem::path path = directory.file("facility.pcstore");
    constexpr int kCreators = 8;
    std::atomic<int> ready{0};
    std::vector<std::string> identities(kCreators);
    std::vector<std::thread> creators;
    for (int index = 0; index < kCreators; ++index) {
      creators.emplace_back([&, index] {
        ++ready;
        while (ready.load() < kCreators) {
          std::this_thread::yield();
        }
        for (;;) {
          auto opened = CapacityStore::open(creating(path));
          if (opened.ok()) {
            identities[static_cast<std::size_t>(index)] =
                opened.value()->info().store_identity.to_hex();
            (void)opened.value()->close();
            return;
          }
          if (opened.status().code() != StatusCode::LockConflict) {
            identities[static_cast<std::size_t>(index)] = opened.status().to_string();
            return;
          }
        }
      });
    }
    for (std::thread& creator : creators) {
      creator.join();
    }
    const std::set<std::string> distinct(identities.begin(), identities.end());
    PC_CHECK_EQ(distinct.size(), std::size_t{1});
    if (distinct.size() != 1) {
      return;
    }
  }
}

PC_TEST(store, a_reader_beside_a_writer_sees_whole_generations) {
  const TempDir directory;
  const std::filesystem::path path = directory.file("facility.pcstore");
  Facility facility(path);
  std::atomic<bool> done{false};
  std::atomic<int> reads{0};
  std::atomic<int> refused{0};
  std::string first_refusal;
  std::atomic<bool> noted{false};
  std::vector<std::thread> readers;
  for (int index = 0; index < 4; ++index) {
    readers.emplace_back([&] {
      while (!done.load()) {
        const auto state = CapacityStore::read_file(path, StoreReadOptions{});
        ++reads;
        if (!state.ok()) {
          ++refused;
          if (!noted.exchange(true)) {
            first_refusal = state.status().to_string();
          }
        }
      }
    });
  }
  // Every generation has another size than the one before it.
  for (int index = 0; index < 150; ++index) {
    facility.add_domain(DomainBuilder("pdu." + std::to_string(index))
                            .label(std::string(static_cast<std::size_t>(200 - index), 'x'))
                            .nominal_watts(1000)
                            .usable_watts(1000));
  }
  done = true;
  for (std::thread& reader : readers) {
    reader.join();
  }
  PC_CHECK(reads.load() > 0);
  PC_CHECK_MSG(refused.load() == 0, first_refusal);
}

PC_TEST(store, a_store_created_by_a_bare_name_knows_its_own_path) {
  const TempDir directory;
  const WorkingDirectory here(directory.path());
  {
    const auto created = PC_REQUIRE_OK(CapacityStore::open(creating("facility.pcstore")));
    PC_CHECK(created->info().path_binding_matches);
    PC_REQUIRE_STATUS(created->close(), StatusCode::Ok);
  }
  for (const std::filesystem::path& name :
       {std::filesystem::path("facility.pcstore"), directory.file("facility.pcstore")}) {
    StoreOpenOptions options = creating(name);
    options.enforce_path_binding = true;
    const auto opened = PC_REQUIRE_OK(CapacityStore::open(options));
    PC_CHECK(!opened->info().created);
    PC_CHECK(opened->info().path_binding_matches);
  }
  // A copy under another name is still a move.
  std::filesystem::copy_file("facility.pcstore", "copy.pcstore");
  StoreReadOptions options;
  options.enforce_path_binding = true;
  PC_REQUIRE_STATUS(CapacityStore::read_file("copy.pcstore", options), StatusCode::Conflict);
}

PC_TEST(store, an_opened_store_describes_the_artifact_it_read) {
  const TempDir directory;
  const std::filesystem::path path = directory.file("facility.pcstore");
  std::uint32_t written = 0;
  {
    Facility facility(path);
    facility.add_domain(DomainBuilder("pdu.a").nominal_watts(1000).usable_watts(1000));
    written = PC_REQUIRE_OK(facility.engine().status()).store.payload_crc32c;
  }
  PC_CHECK(written != 0);
  const std::string bytes = bytes_of(path);
  for (const StoreOpenOptions& options : {reading(path), creating(path)}) {
    const auto opened = PC_REQUIRE_OK(CapacityStore::open(options));
    PC_CHECK_EQ(opened->info().payload_crc32c, written);
    PC_CHECK_EQ(opened->info().file_bytes, static_cast<std::uint64_t>(bytes.size()));
    PC_CHECK_EQ(opened->info().publish_count, std::uint64_t{0});
  }
}

PC_TEST(store, a_lock_file_that_may_not_be_written_is_not_another_process) {
  const TempDir directory;
  const std::filesystem::path path = directory.file("facility.pcstore");
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  std::filesystem::path lock = path;
  lock += ".lock";
  PC_CHECK(std::filesystem::exists(lock));
  constexpr std::filesystem::perms kWrite = std::filesystem::perms::owner_write |
                                            std::filesystem::perms::group_write |
                                            std::filesystem::perms::others_write;
  std::filesystem::permissions(lock, kWrite, std::filesystem::perm_options::remove);
  const Status refused = CapacityStore::open(creating(path)).status();
  std::filesystem::permissions(lock, kWrite, std::filesystem::perm_options::add);
  PC_REQUIRE_STATUS(refused, StatusCode::PermissionDenied);
  const auto holder = PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  PC_REQUIRE_STATUS(CapacityStore::open(creating(path)), StatusCode::LockConflict);
  PC_CHECK(CapacityStore::open(reading(path)).ok());
}

#ifdef _WIN32
PC_TEST(store, a_file_with_any_name_beside_the_store_is_left_alone) {
  const TempDir directory;
  // A name the file system accepts although it is no text: half of a surrogate pair.
  const std::filesystem::path strange = directory.path() / std::wstring(L"\xD800-foreign");
  {
    std::ofstream out(strange, std::ios::binary);
    out << "of somebody else";
  }
  const std::filesystem::path path = directory.file("facility.pcstore");
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  std::filesystem::path residue = path;
  residue += ".stg-1-abc-1";
  {
    std::ofstream out(residue, std::ios::binary);
    out << "left by a dead process";
  }
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  PC_CHECK(!std::filesystem::exists(residue));
  PC_CHECK_EQ(bytes_of(strange), std::string("of somebody else"));
}

PC_TEST(store, a_scan_that_has_the_store_file_for_a_moment_is_waited_for) {
  const TempDir directory;
  const std::filesystem::path path = directory.file("facility.pcstore");
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  const HANDLE scan = ::CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
  PC_CHECK(scan != INVALID_HANDLE_VALUE);
  std::thread end([scan] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    ::CloseHandle(scan);
  });
  const Status read = CapacityStore::open(reading(path)).status();
  end.join();
  PC_REQUIRE_STATUS(read, StatusCode::Ok);
}
#endif

PC_TEST(store, the_last_generation_has_no_successor) {
  const TempDir directory;
  const std::filesystem::path path = directory.file("facility.pcstore");
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  CapacityContent content = PC_REQUIRE_OK(CapacityStore::read_file(path, {}))->content();
  content.generation = Generation(std::numeric_limits<std::uint64_t>::max());
  const auto encoded =
      PC_REQUIRE_OK(detail::encode_artifact(content, ResourceLimits::defaults()));
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(encoded.bytes.data()),
              static_cast<std::streamsize>(encoded.bytes.size()));
  }
  const auto store = PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  content.generation = Generation(0);
  const auto next = PC_REQUIRE_OK(CapacityState::build(content, ResourceLimits::defaults()));
  PC_REQUIRE_STATUS(store->commit(*next), StatusCode::LimitExceeded);
  PC_CHECK_EQ(PC_REQUIRE_OK(CapacityStore::read_file(path, {}))->generation().value(),
              std::numeric_limits<std::uint64_t>::max());
}

PC_TEST(store, a_refused_open_leaves_nothing_behind) {
  const TempDir directory;
  StoreOpenOptions options = creating(directory.file("facility.pcstore"));
  options.create_if_missing = false;
  PC_REQUIRE_STATUS(CapacityStore::open(options), StatusCode::NotFound);
  options.create_if_missing = true;
  options.access = StoreAccess::ReadOnly;
  PC_REQUIRE_STATUS(CapacityStore::open(options), StatusCode::NotFound);
  options = creating(directory.path() / "missing" / "facility.pcstore");
  PC_REQUIRE_STATUS(CapacityStore::open(options), StatusCode::NotFound);
  options = creating(directory.path());
  PC_REQUIRE_STATUS(CapacityStore::open(options), StatusCode::InvalidArgument);
  PC_CHECK_EQ(directory.entry_count(), std::size_t{0});
}

PC_TEST(store, a_sweep_takes_only_its_own_staging_files_and_at_most_sixty_four) {
  const TempDir directory;
  const std::filesystem::path path = directory.file("facility.pcstore");
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  for (const char* name : {"other.pcstore.stg-1-a-1", "facility.pcstore.stg-", "facility.pcstore.bak"}) {
    std::ofstream out(directory.file(name), std::ios::binary);
    out << "kept";
  }
  std::filesystem::create_directory(directory.file("facility.pcstore.stg-folder"));
  for (int index = 0; index < 70; ++index) {
    std::ofstream out(directory.file("facility.pcstore.stg-1-a-" + std::to_string(index)));
    out << "residue";
  }
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  PC_CHECK_EQ(directory.entry_count(), std::size_t{2 + 3 + 1 + 6});
  PC_REQUIRE_OK(CapacityStore::open(creating(path)));
  PC_CHECK_EQ(directory.entry_count(), std::size_t{2 + 3 + 1});
}

// Queries, mutations, revalidation, status, and close from several real threads.
// The checks run after the join; the threads only count.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "power_capacity/engine.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::make_load;
using pc_test::TempDir;

namespace {

#if defined(__SANITIZE_ADDRESS__) || !defined(NDEBUG)
constexpr bool kFullRounds = false;
#else
constexpr bool kFullRounds = true;
#endif

PowerDomain plain_domain(const std::string& id) {
  return DomainBuilder(id).nominal_watts(1000).usable_watts(1000).build();
}

std::unique_ptr<CapacityEngine> open_engine(const EngineOptions& options) {
  return PC_REQUIRE_OK(CapacityEngine::open(options));
}

/// A context built from one snapshot, so that generation and binding agree.
MutationContext context_of(const CapacityState& state) {
  MutationContext context;
  context.as_of = Tick(1);
  context.epoch = state.epoch();
  context.incarnation = state.incarnation();
  context.expected_generation = state.generation();
  return context;
}

RevalidationRequest epoch_request(std::uint64_t epoch) {
  RevalidationRequest request;
  request.as_of = Tick(1);
  request.epoch = Epoch(epoch);
  return request;
}

CapacityQuery query_of(const DomainId& domain) {
  CapacityQuery query;
  query.domain = domain;
  query.as_of = Tick(1);
  return query;
}

}  // namespace

PC_TEST(threads, closing_beside_running_calls_answers_or_refuses_each_of_them) {
  const DomainId domain = PC_REQUIRE_OK(DomainId::parse("pdu.a", 128));
  CandidateLoad candidate;
  candidate.id = PC_REQUIRE_OK(LoadId::parse("cand", 128));
  candidate.domain = domain;
  candidate.load = Power(1000);
  std::atomic<int> unexpected{0};
  std::atomic<int> reopened{0};
  std::atomic<std::uint64_t> answered{0};

  for (int round = 0; round < (kFullRounds ? 300 : 60); ++round) {
    auto engine = open_engine(EngineOptions{});
    PC_CHECK(engine
                 ->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                              context_of(*PC_REQUIRE_OK(engine->state())))
                 .ok());
    std::atomic<int> ready{0};
    const auto judge = [&](const Status& status) {
      if (status.ok()) {
        answered.fetch_add(1);
      } else if (status.code() != StatusCode::Closed) {
        unexpected.fetch_add(1);
      }
      return status.code() != StatusCode::Closed;
    };
    std::vector<std::thread> threads;
    threads.emplace_back([&] {
      ready.fetch_add(1);
      while (judge(engine->assess(query_of(domain)).status())) {
      }
    });
    threads.emplace_back([&] {
      ready.fetch_add(1);
      EvaluationContext context;
      context.as_of = Tick(1);
      while (judge(engine->status().status()) &&
             judge(engine->evaluate(candidate, context).status())) {
      }
    });
    threads.emplace_back([&] {
      ready.fetch_add(1);
      for (std::uint64_t epoch = 1;
           judge(engine->revalidate_recovered_state(epoch_request(epoch)).status()); ++epoch) {
      }
    });
    while (ready.load() < 3) {
      std::this_thread::yield();
    }
    if (!engine->close().ok()) {
      unexpected.fetch_add(1);
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    // A revalidation that was under way did not open the engine again.
    if (engine->lifecycle() != EngineLifecycle::Closed) {
      reopened.fetch_add(1);
    }
  }
  PC_CHECK_EQ(unexpected.load(), 0);
  PC_CHECK_EQ(reopened.load(), 0);
  PC_CHECK(answered.load() > 0);
}

PC_TEST(threads, closing_beside_a_commit_keeps_what_was_acknowledged) {
  TempDir directory;
  std::atomic<int> unexpected{0};
  for (int round = 0; round < (kFullRounds ? 12 : 5); ++round) {
    EngineOptions options;
    options.store_path = directory.file("close." + std::to_string(round) + ".pcstore");
    auto engine = open_engine(options);
    std::atomic<std::uint64_t> acknowledged{1};
    std::vector<std::thread> writers;
    for (int writer = 0; writer < 2; ++writer) {
      writers.emplace_back([&, writer] {
        for (int index = 0;; ++index) {
          const auto state = engine->state();
          if (!state.ok()) {
            break;
          }
          const auto committed = engine->put_domain(
              plain_domain("d." + std::to_string(writer) + "." + std::to_string(index)),
              PresenceExpectation::MustNotExist, context_of(*state.value()));
          if (committed.ok()) {
            std::uint64_t highest = acknowledged.load();
            const std::uint64_t mine = committed.value().generation.value();
            while (mine > highest && !acknowledged.compare_exchange_weak(highest, mine)) {
            }
          } else if (committed.status().code() == StatusCode::Closed) {
            break;
          } else if (committed.status().code() != StatusCode::StaleGeneration) {
            unexpected.fetch_add(1);
            break;
          }
        }
      });
    }
    while (acknowledged.load() < 3 && unexpected.load() == 0) {
      std::this_thread::yield();
    }
    // One commit takes some milliseconds; each round closes at another point of it.
    std::this_thread::sleep_for(std::chrono::microseconds(250 * (1 + round % 8)));
    const Status closed = engine->close();
    // The store is free as soon as close returns, whatever the writers still do.
    const auto again = CapacityEngine::open(options);
    for (std::thread& writer : writers) {
      writer.join();
    }
    PC_CHECK(closed.ok());
    PC_CHECK_MSG(again.ok(), again.status().to_string());
    if (again.ok()) {
      PC_CHECK_EQ(PC_REQUIRE_OK(again.value()->state())->generation().value(),
                  acknowledged.load());
    }
  }
  PC_CHECK_EQ(unexpected.load(), 0);
}

PC_TEST(threads, an_assessment_names_the_binding_of_the_generation_it_read) {
  TempDir directory;
  EngineOptions options;
  options.store_path = directory.file("binding.pcstore");
  auto engine = open_engine(options);
  const DomainId domain = PC_REQUIRE_OK(DomainId::parse("pdu.a", 128));
  PC_CHECK(engine
               ->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                            context_of(*PC_REQUIRE_OK(engine->state())))
               .ok());
  // From here on every commit moves the binding by one epoch, so that the epoch
  // follows from the generation.
  std::atomic<bool> stop{false};
  std::atomic<int> failed{0};
  std::atomic<int> mixed{0};
  std::vector<std::thread> readers;
  for (int index = 0; index < 3; ++index) {
    readers.emplace_back([&] {
      do {
        const auto assessment = engine->assess(query_of(domain));
        if (!assessment.ok()) {
          failed.fetch_add(1);
        } else if (assessment.value().epoch.value() + 2 !=
                   assessment.value().generation.value()) {
          mixed.fetch_add(1);
        }
      } while (!stop.load());
    });
  }
  int refused = 0;
  for (std::uint64_t epoch = 1; epoch <= (kFullRounds ? 150U : 60U); ++epoch) {
    if (!engine->revalidate_recovered_state(epoch_request(epoch)).ok()) {
      ++refused;
    }
  }
  stop.store(true);
  for (std::thread& reader : readers) {
    reader.join();
  }
  PC_CHECK_EQ(refused, 0);
  PC_CHECK_EQ(failed.load(), 0);
  PC_CHECK_EQ(mixed.load(), 0);
}

PC_TEST(threads, status_describes_one_moment_beside_a_writer) {
  TempDir directory;
  EngineOptions options;
  options.store_path = directory.file("status.pcstore");
  auto engine = open_engine(options);
  std::atomic<bool> stop{false};
  std::atomic<int> failed{0};
  std::atomic<int> mixed{0};
  std::vector<std::thread> readers;
  for (int index = 0; index < 3; ++index) {
    readers.emplace_back([&] {
      do {
        const auto answer = engine->status();
        if (!answer.ok()) {
          failed.fetch_add(1);
          continue;
        }
        // Every commit adds one domain or moves the binding by one epoch.
        const EngineStatus& status = answer.value();
        if (status.store.generation.value() != 1 + status.domain_count + status.epoch.value() ||
            status.store.epoch != status.epoch ||
            status.store.domain_count != status.domain_count ||
            status.lifecycle != EngineLifecycle::Current) {
          mixed.fetch_add(1);
        }
      } while (!stop.load());
    });
  }
  int refused = 0;
  std::uint64_t epoch = 0;
  for (int index = 0; index < (kFullRounds ? 150 : 60); ++index) {
    const bool accepted =
        index % 2 == 0
            ? engine
                  ->put_domain(plain_domain("d." + std::to_string(index)),
                               PresenceExpectation::MustNotExist,
                               context_of(*PC_REQUIRE_OK(engine->state())))
                  .ok()
            : engine->revalidate_recovered_state(epoch_request(++epoch)).ok();
    refused += accepted ? 0 : 1;
  }
  stop.store(true);
  for (std::thread& reader : readers) {
    reader.join();
  }
  PC_CHECK_EQ(refused, 0);
  PC_CHECK_EQ(failed.load(), 0);
  PC_CHECK_EQ(mixed.load(), 0);
}

PC_TEST(threads, racing_writers_and_binding_moves_lose_no_commit) {
  auto engine = open_engine(EngineOptions{});
  PC_CHECK(engine
               ->put_domain(plain_domain("pdu.a"), PresenceExpectation::MustNotExist,
                            context_of(*PC_REQUIRE_OK(engine->state())))
               .ok());
  std::atomic<std::uint64_t> loads{0};
  std::atomic<std::uint64_t> moves{0};
  std::atomic<int> unexpected{0};
  std::vector<std::thread> threads;
  for (int writer = 0; writer < 3; ++writer) {
    threads.emplace_back([&, writer] {
      for (int index = 0; index < 150; ++index) {
        const auto state = engine->state();
        const auto committed = engine->put_load(
            make_load("l." + std::to_string(writer) + "." + std::to_string(index), "pdu.a", 1),
            PresenceExpectation::MustNotExist, context_of(*state.value()));
        if (committed.ok()) {
          loads.fetch_add(1);
        } else if (committed.status().code() != StatusCode::StaleGeneration &&
                   committed.status().code() != StatusCode::StaleAuthority) {
          unexpected.fetch_add(1);
        }
      }
    });
  }
  threads.emplace_back([&] {
    for (std::uint64_t epoch = 1; epoch <= 60; ++epoch) {
      if (engine->revalidate_recovered_state(epoch_request(epoch)).ok()) {
        moves.fetch_add(1);
      } else {
        unexpected.fetch_add(1);
      }
      std::this_thread::yield();
    }
  });
  for (std::thread& thread : threads) {
    thread.join();
  }
  const auto state = PC_REQUIRE_OK(engine->state());
  PC_CHECK_EQ(unexpected.load(), 0);
  PC_CHECK_EQ(moves.load(), std::uint64_t{60});
  PC_CHECK_EQ(static_cast<std::uint64_t>(state->load_count()), loads.load());
  // Generation 2 held the one domain; every accepted request added exactly one.
  PC_CHECK_EQ(state->generation().value(), 2 + loads.load() + moves.load());
  PC_CHECK_EQ(state->epoch(), Epoch(60));
}

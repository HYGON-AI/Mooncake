#include "client_liveness.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>

namespace mooncake::test {
namespace {

using namespace std::chrono_literals;

TEST(ClientLivenessRecordTest, ConsumerDoesNotRequireMetadataCleanup) {
    ClientLivenessRecord record(ClientLivenessRecord::Clock::now());
    EXPECT_EQ(record.MaxMemorySegmentBytes(), 0u);
    EXPECT_FALSE(record.NeedsMetadataCleanup());
    record.RecordMemorySegmentSize(0);
    EXPECT_FALSE(record.NeedsMetadataCleanup());
}

TEST(ClientLivenessRecordTest, MemoryOwnershipHistoryCannotBeResetByEmptyRemount) {
    ClientLivenessRecord record(ClientLivenessRecord::Clock::now());
    record.RecordMemorySegmentSize(4096);
    record.RecordMemorySegmentSize(0);
    record.RecordMemorySegmentSize(1024);
    EXPECT_EQ(record.MaxMemorySegmentBytes(), 4096u);
    EXPECT_TRUE(record.NeedsMetadataCleanup());
}

TEST(ClientLivenessRecordTest, DiskOrRestoredOwnerRequiresCleanupWithoutMemory) {
    ClientLivenessRecord record(ClientLivenessRecord::Clock::now());
    record.RequireMetadataCleanup();
    EXPECT_EQ(record.MaxMemorySegmentBytes(), 0u);
    EXPECT_TRUE(record.NeedsMetadataCleanup());
}

TEST(ClientLivenessRecordTest, SuspicionWindowStartsAtActualTransition) {
    const auto initial = ClientLivenessRecord::TimePoint{};
    ClientLivenessRecord record(initial);

    EXPECT_EQ(record.Evaluate(initial + 30s, 10s, 20s),
              ClientLivenessTransition::BECAME_SUSPECTED);
    EXPECT_EQ(record.state(), ClientLivenessState::SUSPECTED);
    EXPECT_EQ(record.Evaluate(initial + 49s, 10s, 20s),
              ClientLivenessTransition::NONE);
    EXPECT_EQ(record.Evaluate(initial + 50s, 10s, 20s),
              ClientLivenessTransition::BECAME_OFFLINE);
}

TEST(ClientLivenessRecordTest, ObservationRecoversSuspectedButNotOffline) {
    const auto initial = ClientLivenessRecord::TimePoint{};
    ClientLivenessRecord record(initial);

    ASSERT_EQ(record.Evaluate(initial + 10s, 10s, 20s),
              ClientLivenessTransition::BECAME_SUSPECTED);
    EXPECT_EQ(record.Observe(initial + 11s),
              ClientLivenessObservation::RECOVERED_ACTIVE);
    EXPECT_TRUE(record.IsServing());

    ASSERT_EQ(record.Evaluate(initial + 21s, 10s, 20s),
              ClientLivenessTransition::BECAME_SUSPECTED);
    ASSERT_EQ(record.Evaluate(initial + 41s, 10s, 20s),
              ClientLivenessTransition::BECAME_OFFLINE);
    EXPECT_EQ(record.Observe(initial + 42s),
              ClientLivenessObservation::REJECTED_OFFLINE);
    EXPECT_FALSE(record.ShouldRetainResources());
}

TEST(ClientLivenessRecordTest, FailedOperationDoesNotRecoverOrRefresh) {
    const auto initial = ClientLivenessRecord::TimePoint{};
    ClientLivenessRecord record(initial);

    ASSERT_EQ(record.Evaluate(initial + 10s, 10s, 20s),
              ClientLivenessTransition::BECAME_SUSPECTED);
    EXPECT_EQ(record.ObserveAndRun(initial + 11s, [] { return false; }),
              ClientLivenessObservation::OBSERVATION_WITHHELD);
    EXPECT_EQ(record.state(), ClientLivenessState::SUSPECTED);
    EXPECT_EQ(record.Evaluate(initial + 30s, 10s, 20s),
              ClientLivenessTransition::BECAME_OFFLINE);
}

TEST(ClientLivenessRecordTest, RetireCallbackRunsAfterTransitionGuardRelease) {
    const auto initial = ClientLivenessRecord::TimePoint{};
    ClientLivenessRecord record(initial);
    ASSERT_EQ(record.Evaluate(initial + 10s, 10s, 20s),
              ClientLivenessTransition::BECAME_SUSPECTED);

    std::mutex completion_mutex;
    std::condition_variable completion_cv;
    bool completed = false;
    bool rejected_offline = false;
    std::thread probe;

    EXPECT_EQ(
        record.EvaluateAndRetire(
            initial + 30s, 10s, 20s,
            [&] {
                probe = std::thread([&] {
                    rejected_offline =
                        !record.TryAcquireRetainingGuard().has_value();
                    {
                        std::lock_guard<std::mutex> lock(completion_mutex);
                        completed = true;
                    }
                    completion_cv.notify_one();
                });

                std::unique_lock<std::mutex> lock(completion_mutex);
                EXPECT_TRUE(completion_cv.wait_for(lock, 1s,
                                                   [&] { return completed; }));
            }),
        ClientLivenessTransition::BECAME_OFFLINE);

    probe.join();
    EXPECT_TRUE(rejected_offline);
}

TEST(ClientLivenessRecordTest, RetirementIsReservedBeforeOfflineIsPublished) {
    const auto initial = ClientLivenessRecord::TimePoint{};
    ClientLivenessRecord record(initial);
    ASSERT_EQ(record.Evaluate(initial + 10s, 10s, 20s),
              ClientLivenessTransition::BECAME_SUSPECTED);

    bool reserved = false;
    EXPECT_EQ(record.EvaluateAndRetire(
                  initial + 30s, 10s, 20s,
                  [&] {
                      EXPECT_EQ(record.state(), ClientLivenessState::SUSPECTED);
                      reserved = true;
                  },
                  [&] {
                      EXPECT_TRUE(reserved);
                      EXPECT_EQ(record.state(), ClientLivenessState::OFFLINE);
                  }),
              ClientLivenessTransition::BECAME_OFFLINE);
}

}  // namespace
}  // namespace mooncake::test

/**
 * @file dfe_run_planner_test.cpp
 * @brief Standalone check for the write-run planning rules.
 *
 * The provider decides where a merged run ends, and the caller trusts that
 * every request it asked for was transferred in full before it commits the
 * object. The assertions here pin the rules that make that safe: a run never
 * exceeds the cap, a cut lands on a batch boundary, a request split across runs
 * is still covered byte for byte, and a zero alignment disables boundary cuts
 * while retaining the intentional 4 MiB run cap.
 *
 * The boundary arithmetic is shared with the provider through
 * dfe_run_planner.h; this file re-implements only the merge loop around it,
 * which is the part that reads the ABI request array.
 *
 * Build and run:
 *   c++ -std=c++17 -O2 -o /tmp/dfe_run_planner_test dfe_run_planner_test.cpp
 *   /tmp/dfe_run_planner_test
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "dfe_run_planner.h"

namespace {

using mooncake::dfe::CutToBoundary;
using mooncake::dfe::kMaxIovChunk;
using mooncake::dfe::kMaxMergedRun;
using mooncake::dfe::UsableAlignment;

constexpr uint64_t kBatchAlignment = 512ULL * 1024;

struct Contribution {
    size_t position = 0;
    uint64_t bytes = 0;
};

struct Run {
    uint64_t offset = 0;
    uint64_t total = 0;
    uint64_t iov_count = 0;
    std::vector<Contribution> contributions;
};

struct Request {
    uint64_t offset = 0;
    uint64_t total = 0;
    uint64_t iov_count = 1;
    // Bytes the iovecs actually cover. Normally equal to `total`; a caller that
    // declares more than it backs must not make the planner spin.
    uint64_t iov_bytes = 0;
    bool mergeable = true;
};

struct Window {
    uint64_t offset = 0;
    uint64_t remaining = 0;
    uint64_t iov_remaining = 0;
};

uint64_t TakeFront(Window& window, uint64_t bytes) {
    uint64_t take = bytes < window.remaining ? bytes : window.remaining;
    if (take > window.iov_remaining) take = window.iov_remaining;
    window.offset += take;
    window.remaining -= take;
    window.iov_remaining -= take;
    return take;
}

// The merge loop from IoBatchImpl with the fd/iovec plumbing factored out. The
// arithmetic it calls is the shared, production one.
std::vector<Run> PlanRuns(const std::vector<Request>& requests,
                          uint64_t raw_alignment, bool is_write = true) {
    const uint64_t alignment =
        is_write ? UsableAlignment(raw_alignment) : 0;
    std::vector<Run> runs;
    for (size_t position = 0; position < requests.size(); ++position) {
        const auto& request = requests[position];
        const uint64_t iov_bytes =
            request.iov_bytes != 0 ? request.iov_bytes : request.total;
        Window window{request.offset, request.total, iov_bytes};
        while (window.remaining > 0) {
            if (request.mergeable && !runs.empty()) {
                Run& previous = runs.back();
                const bool contiguous =
                    previous.offset + previous.total == window.offset;
                const bool iov_count_fits =
                    !is_write ||
                    request.iov_count <=
                        kMaxIovChunk -
                            std::min(previous.iov_count,
                                     static_cast<uint64_t>(kMaxIovChunk));
                if (contiguous && previous.total < kMaxMergedRun &&
                    iov_count_fits) {
                    const uint64_t room = kMaxMergedRun - previous.total;
                    const uint64_t end = previous.offset + previous.total;
                    uint64_t take = 0;
                    if (window.remaining <= room) {
                        take = window.remaining;
                    } else {
                        take = CutToBoundary(end, room, alignment);
                    }
                    if (take > 0) {
                        const uint64_t moved = TakeFront(window, take);
                        // A request may declare more bytes than its iovecs
                        // cover; stop instead of spinning on an exhausted
                        // window.
                        if (moved == 0) break;
                        previous.total += moved;
                        previous.iov_count += request.iov_count;
                        previous.contributions.push_back({position, moved});
                        continue;
                    }
                }
            }
            Run run;
            run.offset = window.offset;
            uint64_t limit = window.remaining;
            if (is_write) {
                limit = std::min(limit, kMaxMergedRun);
                if (alignment != 0 && window.remaining > kMaxMergedRun) {
                    const uint64_t to_boundary =
                        CutToBoundary(window.offset, kMaxMergedRun, alignment);
                    if (to_boundary != 0) limit = std::min(limit, to_boundary);
                }
            }
            const uint64_t moved = TakeFront(window, limit);
            if (moved == 0) break;
            run.total = moved;
            run.iov_count = request.iov_count;
            run.contributions.push_back({position, moved});
            runs.push_back(std::move(run));
        }
    }
    return runs;
}

int failures = 0;

void Check(bool condition, const std::string& what) {
    if (condition) return;
    std::printf("  [FAIL] %s\n", what.c_str());
    ++failures;
}

void CheckEqual(uint64_t actual, uint64_t expected, const std::string& what) {
    if (actual == expected) return;
    std::printf("  [FAIL] %s: got %llu, want %llu\n", what.c_str(),
                static_cast<unsigned long long>(actual),
                static_cast<unsigned long long>(expected));
    ++failures;
}

// Every run except the last must end on a batch boundary.
void CheckAlignedExcludingLast(const std::vector<Run>& runs,
                               uint64_t alignment) {
    for (size_t i = 0; i + 1 < runs.size(); ++i) {
        CheckEqual((runs[i].offset + runs[i].total) % alignment, 0,
                   "run " + std::to_string(i) + " end is not aligned");
    }
}

void CheckCapAndContribution(const std::vector<Run>& runs,
                             const std::vector<Request>& requests) {
    std::vector<uint64_t> summed(requests.size(), 0);
    for (const auto& run : runs) {
        Check(run.total <= kMaxMergedRun, "run exceeds the merge cap");
        Check(run.total > 0, "empty run");
        for (const auto& contribution : run.contributions) {
            summed[contribution.position] += contribution.bytes;
        }
    }
    for (size_t i = 0; i < requests.size(); ++i) {
        CheckEqual(summed[i], requests[i].total,
                   "request " + std::to_string(i) + " byte total");
    }
}

std::vector<Request> EqualBatch(uint64_t object_size, uint64_t count) {
    std::vector<Request> requests;
    uint64_t offset = 0;
    for (uint64_t i = 0; i < count; ++i) {
        requests.push_back({offset, object_size, 1, object_size, true});
        offset += object_size;
    }
    return requests;
}

}  // namespace

int main() {
    // 1. A batch smaller than the cap is one run, exactly as before.
    {
        auto requests = EqualBatch(96 * 1024, 10);  // 960 KiB
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 1, "small batch stays one run");
        CheckCapAndContribution(runs, requests);
    }

    // 2. A single object larger than the cap is split into cap-sized runs
    //    instead of one oversized transfer.
    {
        std::vector<Request> requests{{0, 10 * 1024 * 1024, 1,
                                       10 * 1024 * 1024, true}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 3, "10 MiB object splits into 3 runs");
        if (runs.size() == 3) {
            CheckEqual(runs[0].total, kMaxMergedRun, "first chunk is the cap");
            CheckEqual(runs[1].total, kMaxMergedRun, "second chunk is the cap");
            CheckEqual(runs[2].total, 2 * 1024 * 1024,
                       "tail keeps the remainder");
        }
        CheckCapAndContribution(runs, requests);
    }

    // 3. The case this change exists for: the last key of a run would cross the
    //    cap, so it is cut at the batch boundary instead of being pushed whole
    //    into the next run.
    {
        // 96 KiB objects: 42 fill 4032 KiB, and the 43rd would end at
        // 4128 KiB. The run must be cut at 4096 KiB, splitting that key.
        auto requests = EqualBatch(96 * 1024, 50);
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 2, "the batch still needs only two writes");
        if (runs.size() == 2) {
            CheckEqual(runs[0].offset + runs[0].total, 4096 * 1024,
                       "first run ends on the boundary");
            CheckEqual(runs[0].total % kBatchAlignment, 0,
                       "first run length is a boundary multiple");
            CheckEqual(runs[1].offset % kBatchAlignment, 0,
                       "the tail run starts on the boundary");
            CheckAlignedExcludingLast(runs, kBatchAlignment);
        }
        CheckCapAndContribution(runs, requests);
        // The 43rd key must have bytes in both runs.
        uint64_t first_part = 0;
        uint64_t second_part = 0;
        for (size_t index = 0; index < runs.size(); ++index) {
            for (const auto& contribution : runs[index].contributions) {
                if (contribution.position != 42) continue;
                if (index == 0) first_part += contribution.bytes;
                if (index == 1) second_part += contribution.bytes;
            }
        }
        Check(first_part > 0 && second_part > 0,
              "the straddling key has bytes in both runs");
        CheckEqual(first_part + second_part, 96 * 1024,
                   "the straddling key keeps all bytes");
    }

    // 4. Alignment zero disables boundary cuts but keeps the intentional 4 MiB
    //    run cap, so a large object is still split into bounded writes.
    {
        std::vector<Request> requests{{0, 10 * 1024 * 1024, 1,
                                       10 * 1024 * 1024, true}};
        auto runs = PlanRuns(requests, 0);
        CheckEqual(runs.size(), 3, "zero alignment keeps the 4 MiB cap");
        if (runs.size() == 3) {
            CheckEqual(runs[0].total, kMaxMergedRun,
                       "zero-alignment first chunk is capped");
            CheckEqual(runs[1].total, kMaxMergedRun,
                       "zero-alignment second chunk is capped");
        }
        CheckCapAndContribution(runs, requests);
    }
    {
        auto requests = EqualBatch(96 * 1024, 120);
        auto runs = PlanRuns(requests, 0);
        std::vector<int> pieces(requests.size(), 0);
        for (const auto& run : runs) {
            for (const auto& contribution : run.contributions) {
                ++pieces[contribution.position];
            }
        }
        for (size_t i = 0; i < pieces.size(); ++i) {
            CheckEqual(pieces[i], 1,
                       "zero alignment keeps each small request whole");
        }
        CheckCapAndContribution(runs, requests);
    }

    // 5. A batch can start at an unaligned file offset. The first new run must
    //    stop at the next absolute boundary, then later cap-sized runs start on
    //    boundaries as well.
    {
        std::vector<Request> requests{{96 * 1024, 10 * 1024 * 1024, 1,
                                       10 * 1024 * 1024, true}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 3, "unaligned large object uses three runs");
        if (runs.size() == 3) {
            CheckEqual(runs[0].offset + runs[0].total, 4 * 1024 * 1024,
                       "unaligned first run stops at the absolute boundary");
            CheckEqual(runs[1].offset % kBatchAlignment, 0,
                       "second run starts aligned");
            CheckEqual(runs[2].offset % kBatchAlignment, 0,
                       "third run starts aligned");
        }
        CheckCapAndContribution(runs, requests);
    }

    // 6. A boundary the writer can use must be a power of two, matching the
    //    master-side validation; malformed values disable boundary cuts.
    {
        CheckEqual(UsableAlignment(kBatchAlignment), kBatchAlignment,
                   "the default boundary is usable");
        CheckEqual(UsableAlignment(2048), 2048,
                   "a small power of two is still accepted");
        CheckEqual(UsableAlignment(3 * 1024 * 1024), 0,
                   "a non-power-of-two boundary is rejected");
        CheckEqual(UsableAlignment(0), 0, "zero stays off");
        auto requests = EqualBatch(96 * 1024, 120);
        auto runs = PlanRuns(requests, 3 * 1024 * 1024);
        std::vector<int> pieces(requests.size(), 0);
        for (const auto& run : runs) {
            for (const auto& contribution : run.contributions) {
                ++pieces[contribution.position];
            }
        }
        for (size_t i = 0; i < pieces.size(); ++i) {
            CheckEqual(pieces[i], 1,
                       "invalid alignment keeps each request whole");
        }
        CheckCapAndContribution(runs, requests);
    }

    // 7. Objects that exactly fill a boundary still fill the cap in one run.
    {
        auto requests = EqualBatch(kBatchAlignment, 12);  // 6 MiB
        auto runs = PlanRuns(requests, kBatchAlignment);
        Check(!runs.empty(), "aligned objects produce a run");
        if (!runs.empty()) {
            CheckEqual(runs[0].total, kMaxMergedRun,
                       "aligned objects fill the cap");
            CheckAlignedExcludingLast(runs, kBatchAlignment);
        }
        CheckCapAndContribution(runs, requests);
    }

    // 8. mergeable == 0 objects must never be absorbed into a neighbour.
    {
        std::vector<Request> requests{{0, 1024, 1, 1024, false},
                                      {1024, 1024, 1, 1024, false}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 2, "unmergeable requests stay separate");
        CheckCapAndContribution(runs, requests);
    }

    // 8. An unmergeable request can start a fresh run even when a fitting tail
    //    would otherwise be merged by the production write shape.
    {
        std::vector<Request> requests{{96 * 1024, 4 * 1024 * 1024, 1,
                                       4 * 1024 * 1024, false}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 1,
                   "a non-mergeable request remains one capped run");
        CheckCapAndContribution(runs, requests);
    }

    // 9. Do not let a request push a run over the kernel iovec limit. The
    //    1023+2 case must start a new run; 1023+1 may still merge.
    {
        std::vector<Request> requests{{0, 1024, 1023, 1024, true},
                                      {1024, 1024, 2, 1024, true}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 2,
                   "1023 plus 2 iovecs does not exceed the limit");
        if (runs.size() == 2) {
            CheckEqual(runs[0].iov_count, 1023,
                       "first run keeps its 1023 iovecs");
            CheckEqual(runs[1].iov_count, 2,
                       "second request starts a new run");
        }
        CheckCapAndContribution(runs, requests);
    }
    {
        std::vector<Request> requests{{0, 1024, 1023, 1024, true},
                                      {1024, 1024, 1, 1024, true}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 1, "1023 plus 1 iovec reaches the limit");
        if (runs.size() == 1) {
            CheckEqual(runs[0].iov_count, 1024,
                       "merged run stays within the iovec limit");
        }
        CheckCapAndContribution(runs, requests);
    }

    // 10. Read merging keeps its original ability to combine runs even when
    //     the combined iovec count exceeds the kernel per-syscall limit;
    //     PositionalIo owns that internal read-side chunking.
    {
        std::vector<Request> requests{{0, 1024, 1023, 1024, true},
                                      {1024, 1024, 2, 1024, true}};
        auto runs = PlanRuns(requests, kBatchAlignment, false);
        CheckEqual(runs.size(), 1,
                   "read requests still merge past iovec limit");
        if (runs.size() == 1) {
            CheckEqual(runs[0].iov_count, 1025,
                       "read run retains all request iovecs");
        }
        CheckCapAndContribution(runs, requests);
    }

    // 11. A request that declares more bytes than its iovecs cover must be
    //    planned once and then stop, not spin. The provider has to report it as
    //    a failure; before the moved==0 guard this looped forever.
    {
        // 2000 bytes declared, 1000 backed by iovecs, and a neighbour run to
        // make the merge branch reachable.
        std::vector<Request> requests{{0, 1000, 1, 1000, true},
                                      {1000, 2000, 1, 1000, true}};
        // Reaching this point at all proves the planner terminated.
        auto runs = PlanRuns(requests, kBatchAlignment);
        Check(!runs.empty(), "an under-backed request terminates");
        uint64_t covered = 0;
        for (const auto& run : runs) {
            for (const auto& contribution : run.contributions) {
                if (contribution.position == 1) covered += contribution.bytes;
            }
        }
        CheckEqual(covered, 1000,
                   "only the backed bytes are planned for an under-backed "
                   "request");
    }

    // 12. Nothing may be lost or reordered: the runs cover the batch
    //     contiguously.
    {
        auto requests = EqualBatch(64 * 1024 + 4096, 200);
        auto runs = PlanRuns(requests, kBatchAlignment);
        uint64_t expected_offset = 0;
        for (const auto& run : runs) {
            CheckEqual(run.offset, expected_offset,
                       "run offsets stay contiguous");
            expected_offset += run.total;
        }
        CheckEqual(expected_offset,
                   requests.back().offset + requests.back().total,
                   "runs cover the whole batch");
        CheckCapAndContribution(runs, requests);
    }

    // 13. An alignment larger than the cap can still be reached. Starting at
    //     13 MiB (not a multiple of 8 MiB) distinguishes the last reachable
    //     absolute boundary (16 MiB) from a naive cap-only cut (17 MiB).
    {
        std::vector<Request> requests{{13 * 1024 * 1024, 6 * 1024 * 1024, 1,
                                       6 * 1024 * 1024, true}};
        auto runs = PlanRuns(requests, 8 * 1024 * 1024);
        CheckEqual(runs.size(), 2,
                   "large alignment cuts at a reachable absolute boundary");
        if (runs.size() == 2) {
            CheckEqual(runs[0].offset + runs[0].total, 16 * 1024 * 1024,
                       "large alignment cut reaches 16 MiB");
        }
        CheckCapAndContribution(runs, requests);
    }

    if (failures == 0) {
        std::printf("PASS: all run-planner checks\n");
        return 0;
    }
    std::printf("FAILED: %d check(s)\n", failures);
    return 1;
}

/**
 * @file dfe_run_planner_test.cpp
 * @brief Standalone check for the write-run planning rules.
 *
 * The provider decides where a merged run ends, and the caller trusts that every
 * request it asked for was transferred in full before it commits the object. The
 * assertions here pin the rules that make that safe: a run never exceeds the cap,
 * a cut lands on a batch boundary, a request split across runs is still covered
 * byte for byte, and a zero alignment reproduces the pre-change merge.
 *
 * The boundary arithmetic is shared with the provider through
 * dfe_run_planner.h; this file re-implements only the merge loop around it, which
 * is the part that reads the ABI request array.
 *
 * Build and run:
 *   c++ -std=c++17 -O2 -o /tmp/dfe_run_planner_test dfe_run_planner_test.cpp
 *   /tmp/dfe_run_planner_test
 */

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "dfe_run_planner.h"

namespace {

using mooncake::dfe::CutToBoundary;
using mooncake::dfe::kMaxMergedRun;
using mooncake::dfe::RunCapacity;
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
                          uint64_t raw_alignment) {
    const uint64_t alignment = UsableAlignment(raw_alignment);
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
                    request.iov_count <=
                    1024 - std::min(previous.iov_count, uint64_t{1024});
                if (contiguous && previous.total < kMaxMergedRun &&
                    iov_count_fits) {
                    const uint64_t room = kMaxMergedRun - previous.total;
                    const uint64_t end = previous.offset + previous.total;
                    uint64_t take = 0;
                    if (window.remaining <= room) {
                        take = window.remaining;
                    } else {
                        take = CutToBoundary(end, room, alignment);
                        if (take > window.remaining) take = window.remaining;
                    }
                    if (take > 0) {
                        const uint64_t moved = TakeFront(window, take);
                        // A request may declare more bytes than its iovecs
                        // cover; stop instead of spinning on an exhausted window.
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
            const uint64_t capacity = RunCapacity(alignment);
            const uint64_t limit =
                window.remaining < capacity ? window.remaining : capacity;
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
        CheckEqual(runs[0].total, kMaxMergedRun, "first chunk is the cap");
        CheckEqual(runs[1].total, kMaxMergedRun, "second chunk is the cap");
        CheckEqual(runs[2].total, 2 * 1024 * 1024, "tail keeps the remainder");
        CheckCapAndContribution(runs, requests);
    }

    // 3. The case this change exists for: the last key of a run would cross the
    //    cap, so it is cut at the batch boundary instead of being pushed whole
    //    into the next run.
    {
        // 96 KiB objects: 42 fill 4032 KiB, the 43rd would reach 4224 KiB. The
        // run must be cut at 4096 KiB, splitting that key.
        auto requests = EqualBatch(96 * 1024, 50);
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 2, "the batch still needs only two writes");
        CheckEqual(runs[0].offset + runs[0].total, 4096 * 1024,
                   "first run ends on the boundary");
        CheckEqual(runs[0].total % kBatchAlignment, 0,
                   "first run length is a boundary multiple");
        CheckEqual(runs[1].offset % kBatchAlignment, 0,
                   "the tail run starts on the boundary");
        CheckAlignedExcludingLast(runs, kBatchAlignment);
        CheckCapAndContribution(runs, requests);
        // The 43rd key must be the one that spans both runs.
        bool spanned = false;
        for (const auto& run : runs) {
            for (const auto& contribution : run.contributions) {
                if (contribution.position == 42 && run.total > 0) {
                    spanned = spanned || (run.offset > 0);
                }
            }
        }
        Check(spanned, "the straddling key continues in the second run");
    }

    // 4. Alignment zero reproduces the pre-change whole-run merge: nothing is
    //    ever cut, so every request lands in exactly one run.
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
                       "zero alignment keeps request " + std::to_string(i) +
                           " whole");
        }
        CheckCapAndContribution(runs, requests);
    }

    // 5. A boundary the direct path cannot use disables cutting, so the shipped
    //    configuration is the only one that opts in.
    {
        CheckEqual(UsableAlignment(kBatchAlignment), kBatchAlignment,
                   "the default boundary is usable");
        CheckEqual(UsableAlignment(1000), 0, "a non-block-multiple is rejected");
        CheckEqual(UsableAlignment(0), 0, "zero stays off");
        auto requests = EqualBatch(96 * 1024, 120);
        auto runs = PlanRuns(requests, 1000);
        std::vector<int> pieces(requests.size(), 0);
        for (const auto& run : runs) {
            for (const auto& contribution : run.contributions) {
                ++pieces[contribution.position];
            }
        }
        for (size_t i = 0; i < pieces.size(); ++i) {
            CheckEqual(pieces[i], 1, "unusable alignment still merges whole");
        }
    }

    // 6. Objects that exactly fill a boundary still fill the cap in one run.
    {
        auto requests = EqualBatch(kBatchAlignment, 12);  // 6 MiB
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs[0].total, kMaxMergedRun, "aligned objects fill the cap");
        CheckAlignedExcludingLast(runs, kBatchAlignment);
        CheckCapAndContribution(runs, requests);
    }

    // 7. mergeable == 0 objects must never be absorbed into a neighbour.
    {
        std::vector<Request> requests{{0, 1024, 1, 1024, false},
                                      {1024, 1024, 1, 1024, false}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 2, "unmergeable requests stay separate");
        CheckCapAndContribution(runs, requests);
    }

    // 8. Do not let a request push a run over the kernel iovec limit. The
    //    1023+2 case must start a new run; 1023+1 may still merge.
    {
        std::vector<Request> requests{{0, 1024, 1023, 1024, true},
                                      {1024, 1024, 2, 1024, true}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 2,
                   "1023 plus 2 iovecs does not exceed the limit");
        CheckEqual(runs[0].iov_count, 1023,
                   "first run keeps its 1023 iovecs");
        CheckEqual(runs[1].iov_count, 2, "second request starts a new run");
        CheckCapAndContribution(runs, requests);
    }
    {
        std::vector<Request> requests{{0, 1024, 1023, 1024, true},
                                      {1024, 1024, 1, 1024, true}};
        auto runs = PlanRuns(requests, kBatchAlignment);
        CheckEqual(runs.size(), 1, "1023 plus 1 iovec reaches the limit");
        CheckEqual(runs[0].iov_count, 1024,
                   "merged run stays within the iovec limit");
        CheckCapAndContribution(runs, requests);
    }

    // 9. A request that declares more bytes than its iovecs cover must be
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

    // 10. Nothing may be lost or reordered: the runs cover the batch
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

    // 11. An alignment larger than the cap cannot be reached by any cut; the
    //     planner must degrade to the pre-change merge instead of spinning.
    {
        auto requests = EqualBatch(96 * 1024, 120);
        auto runs = PlanRuns(requests, 8ULL * 1024 * 1024);
        std::vector<int> pieces(requests.size(), 0);
        for (const auto& run : runs) {
            for (const auto& contribution : run.contributions) {
                ++pieces[contribution.position];
            }
        }
        for (size_t i = 0; i < pieces.size(); ++i) {
            CheckEqual(pieces[i], 1,
                       "oversized alignment degrades to whole-run merge");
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

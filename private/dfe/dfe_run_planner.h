/**
 * @file dfe_run_planner.h
 * @brief Boundary arithmetic for the private DFS data-plane provider.
 *
 * A merged run is capped and, on the write path, is expected to end on a batch
 * boundary. Both rules are pure arithmetic and both are easy to get subtly
 * wrong, so they live here where the provider and its standalone test share one
 * implementation.
 *
 * Self-contained on purpose: libc only, no ABI types, no project headers.
 */

#pragma once

#include <cstdint>

namespace mooncake {
namespace dfe {

// Bound one merged run so a single syscall round trip never pins a large
// temporary buffer or a long latency.
inline constexpr uint64_t kMaxMergedRun = 4ULL * 1024 * 1024;
// Upper bound on iovecs per syscall: the kernel caps IOV_MAX at 1024.
inline constexpr uint64_t kMaxIovChunk = 1024;
// Smallest alignment the direct-I/O bounce path relies on.
inline constexpr uint64_t kDirectAlignment = 4096;

// Largest multiple of `alignment` that still fits the merge cap. An alignment
// that does not divide the cap evenly, or that exceeds it, keeps the full cap so
// a run can always make progress.
inline uint64_t RunCapacity(uint64_t alignment) {
    if (alignment == 0 || alignment > kMaxMergedRun) return kMaxMergedRun;
    const uint64_t aligned = kMaxMergedRun - (kMaxMergedRun % alignment);
    return aligned == 0 ? kMaxMergedRun : aligned;
}

// Bytes to move into a run that currently ends at `end`, out of the `room` bytes
// still available under the cap. The run grows to the largest batch boundary
// that fits, so it ends aligned and the request's tail starts one too. Returns 0
// when no boundary is reachable without crossing the cap, or when alignment is
// off; the caller then starts a fresh run, which is the pre-change behavior.
inline uint64_t CutToBoundary(uint64_t end, uint64_t room, uint64_t alignment) {
    if (alignment == 0 || room == 0) return 0;
    const uint64_t max_end = end + room;
    const uint64_t aligned_end = max_end - (max_end % alignment);
    if (aligned_end <= end) return 0;
    return aligned_end - end;
}

// A batch boundary is only usable when it is also a multiple of the direct-I/O
// block size: the direct path rejects a run it cannot align, so a boundary the
// file system's stripe does not share would produce runs that are refused.
inline uint64_t UsableAlignment(uint64_t alignment) {
    return alignment % kDirectAlignment == 0 ? alignment : 0;
}

}  // namespace dfe
}  // namespace mooncake

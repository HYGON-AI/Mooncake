/**
 * Private DFS data-plane extension.
 *
 * Owns the read/write merge algorithm, the batch-boundary policy, and the
 * storage write-handle contract. The public tree only knows the C ABI in
 * ext/mooncake_private_ext_abi.h and must keep working without this library.
 */

#include "ext/mooncake_private_ext_abi.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "dfe_run_planner.h"
#include "storage_ioctl_private.h"

namespace {

using mooncake::dfe::kDirectAlignment;
using mooncake::dfe::kMaxIovChunk;
using mooncake::dfe::kMaxMergedRun;
using mooncake::dfe::CutToBoundary;
using mooncake::dfe::UsableAlignment;
// Batch boundary applied inside a bucket. Kept private together with the
// rollover policy that depends on it.
constexpr uint64_t kBatchAlignment = 512ULL * 1024;

// Unified DFS buffer admission policy. Kept private: the protection depth, the
// prefetch cap and the high-usage watermark are the tuning this extension
// exists to own.
constexpr uint64_t kReadProtectionChunks = 4;
constexpr uint64_t kWriteProtectionChunks = 1;
constexpr double kPrefetchCapacityRatio = 0.5;
constexpr uint32_t kHighWatermarkNumerator = 8;
constexpr uint32_t kHighWatermarkDenominator = 10;

uint64_t ReadPositiveEnv(const char* name, uint64_t fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return fallback;
    errno = 0;
    char* end = nullptr;
    const long long value = std::strtoll(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0' || value <= 0) return fallback;
    return static_cast<uint64_t>(value);
}

// Boolean parser with the same rules as mooncake-common/bool_parser.h
// TryParseBool: ASCII case-insensitive, trimmed, and it accepts 1/0,
// true/false, yes/no, on/off and enable/disable. Anything else keeps the
// default. Kept local because the private provider only links against the ABI
// header and must not depend on the public build tree.
std::optional<bool> ParseBool(std::string_view value) {
    while (!value.empty() &&
           std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() &&
           std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    if (value.empty()) return std::nullopt;
    const auto equals_ci = [value](std::string_view token) {
        if (token.size() != value.size()) return false;
        for (size_t i = 0; i < token.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(value[i])) !=
                std::tolower(static_cast<unsigned char>(token[i]))) {
                return false;
            }
        }
        return true;
    };
    if (equals_ci("1") || equals_ci("true") || equals_ci("yes") ||
        equals_ci("on") || equals_ci("enable")) {
        return true;
    }
    if (equals_ci("0") || equals_ci("false") || equals_ci("no") ||
        equals_ci("off") || equals_ci("disable")) {
        return false;
    }
    return std::nullopt;
}

bool EnvFlag(const char* name, bool fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr) return fallback;
    const auto parsed = ParseBool(raw);
    return parsed.has_value() ? *parsed : fallback;
}

double ReadRatioEnv(const char* name, double fallback) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return fallback;
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(raw, &end);
    if (errno != 0 || end == raw || *end != '\0' || !std::isfinite(value) ||
        value < 0.0 || value > 1.0) {
        return fallback;
    }
    return value;
}

uint64_t ScaleBytes(uint64_t bytes, uint64_t count) {
    if (bytes == 0 || count == 0) return 0;
    return bytes > UINT64_MAX / count ? UINT64_MAX : bytes * count;
}

uint64_t BatchAlignment() {
    static const uint64_t alignment = [] {
        const char* raw = std::getenv("MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT");
        if (raw == nullptr || *raw == '\0') return kBatchAlignment;
        errno = 0;
        char* end = nullptr;
        // Parse as signed: strtoull would turn "-1" into 2^64-1 and silently
        // disable the boundary instead of rejecting it.
        const long long value = std::strtoll(raw, &end, 10);
        if (errno != 0 || end == raw || *end != '\0' || value < 0) {
            return kBatchAlignment;
        }
        // Zero keeps the baseline per-key layout.
        return static_cast<uint64_t>(value);
    }();
    return alignment;
}

bool MergingAllowed() {
    static const bool allowed = [] {
        // Pre-change default is disabled: merging only turns on with an
        // explicit enabled value (1/true/on).
        return EnvFlag("MOONCAKE_DFS_BATCH_READ_MERGE_ENABLED", false);
    }();
    return allowed;
}

size_t BatchReadThreads() {
    static const size_t threads = [] {
        // Pre-change default is a fixed 128 threads (validated to [1, 256]).
        const size_t fallback = 128;
        const char* raw = std::getenv("MOONCAKE_DFS_BATCH_READ_THREADS");
        if (raw == nullptr || raw[0] == '\0') return fallback;
        errno = 0;
        char* end = nullptr;
        const long long value = std::strtoll(raw, &end, 10);
        if (errno != 0 || end == raw || *end != '\0' || value < 1) {
            return fallback;
        }
        return std::min<size_t>(256, static_cast<size_t>(value));
    }();
    return threads;
}

struct BatchState {
    std::mutex mutex;
    std::condition_variable cv;
    size_t remaining = 0;
};

class WorkerPool {
   public:
    static WorkerPool& Instance() {
        static WorkerPool* pool = new WorkerPool();
        return *pool;
    }

    // Runs every job and blocks until all of them finished.
    void Run(std::vector<std::function<void()>> jobs) {
        if (jobs.empty()) return;
        if (!EnsureStarted()) {
            // No worker could be started: run inline so the caller still
            // makes progress instead of waiting forever.
            for (auto& job : jobs) {
                try {
                    job();
                } catch (...) {
                }
            }
            return;
        }
        auto state = std::make_shared<BatchState>();
        state->remaining = jobs.size();
        size_t queued = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (; queued < jobs.size(); ++queued) {
                try {
                    std::function<void()> wrapper = [job = jobs[queued],
                                                     state]() {
                        try {
                            job();
                        } catch (...) {
                            // Never let a job escape: a thrown exception
                            // must still settle the batch, otherwise Run
                            // would wait forever.
                        }
                        std::lock_guard<std::mutex> done(state->mutex);
                        if (--state->remaining == 0) state->cv.notify_all();
                    };
                    queue_.push_back(std::move(wrapper));
                } catch (...) {
                    // Allocation failed while enqueuing. Keep the jobs that
                    // are already queued and run the rest on this thread, so
                    // no job ever outlives the caller's stack.
                    break;
                }
            }
        }
        if (queued < jobs.size()) {
            for (size_t i = queued; i < jobs.size(); ++i) {
                try {
                    jobs[i]();
                } catch (...) {
                }
            }
            std::lock_guard<std::mutex> done(state->mutex);
            state->remaining -= jobs.size() - queued;
        }
        cv_.notify_all();
        std::unique_lock<std::mutex> lock(state->mutex);
        state->cv.wait(lock, [&state] { return state->remaining == 0; });
    }

   private:
    WorkerPool() = default;

    // Returns true when jobs can be dispatched to background workers.
    bool EnsureStarted() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_) return true;
        if (synchronous_fallback_) return false;
        size_t count = BatchReadThreads();
        if (count == 0) count = 1;
        workers_.reserve(count);
        try {
            for (size_t i = 0; i < count; ++i) {
                workers_.emplace_back([this]() { Loop(); });
            }
        } catch (...) {
            // Keep whatever threads were created; decide below.
        }
        if (workers_.empty()) {
            synchronous_fallback_ = true;
            return false;
        }
        started_ = true;
        return true;
    }

    void Loop() {
        while (true) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return !queue_.empty(); });
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            try {
                job();
            } catch (...) {
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool started_ = false;
    bool synchronous_fallback_ = false;
};

// Bytes one run carries for one caller request. A request normally lands in a
// single run, but a run that would cross the merge cap is cut at the batch
// boundary and its tail continues in the next run, so a request can own several
// contributions. Outcome reporting needs the byte count to prove that a request
// was transferred in full before it may be reported successful.
struct Contribution {
    size_t position = 0;
    uint64_t bytes = 0;
};

struct Run {
    int64_t fd = -1;
    uint64_t offset = 0;
    bool direct = false;
    uint64_t total = 0;
    mooncake_ext_io_executor executor = nullptr;
    void* executor_context = nullptr;
    std::vector<iovec> iovs;
    std::vector<Contribution> contributions;
};

uint64_t AlignUp(uint64_t value, uint64_t alignment) {
    const uint64_t remainder = value % alignment;
    return remainder == 0 ? value : value + (alignment - remainder);
}

// One positional transfer whose front is being consumed into runs. A cut may
// land in the middle of an iovec, so the window tracks how far into the current
// one the next run starts.
struct IovWindow {
    const mooncake_ext_iovec* iovs = nullptr;
    uint64_t count = 0;
    uint64_t offset = 0;
    uint64_t remaining = 0;
    size_t index = 0;
    uint64_t consumed = 0;
};

// Move up to `bytes` off the front of `window` into `out`, advancing it. The
// caller never asks for more than `window.remaining`, so a short result means
// the window ran out. Returns the bytes actually moved.
uint64_t TakeFront(IovWindow& window, uint64_t bytes, std::vector<iovec>& out) {
    const uint64_t take = std::min(bytes, window.remaining);
    uint64_t left = take;
    while (left > 0 && window.index < window.count) {
        const auto& iov = window.iovs[window.index];
        const uint64_t available = iov.length - window.consumed;
        const uint64_t step = std::min(left, available);
        if (step > 0) {
            out.push_back({static_cast<char*>(iov.base) + window.consumed,
                           static_cast<size_t>(step)});
            window.consumed += step;
            left -= step;
        }
        if (window.consumed == iov.length) {
            ++window.index;
            window.consumed = 0;
        }
    }
    const uint64_t moved = take - left;
    window.offset += moved;
    window.remaining -= moved;
    return moved;
}

// Positional read/write that walks the iov chain and handles short transfers.
// On failure `*io_errno` receives the errno of the failing syscall (or 0 for a
// short read at EOF), never a stale value left on the worker thread.
bool PositionalIo(Run& run, bool write, int* io_errno) {
    std::vector<iovec> pending;
    pending.reserve(std::min(kMaxIovChunk, run.iovs.size()));
    uint64_t done = 0;
    size_t index = 0;
    uint64_t consumed = 0;
    while (done < run.total && index < run.iovs.size()) {
        pending.clear();
        pending.push_back(
            {static_cast<char*>(run.iovs[index].iov_base) + consumed,
             run.iovs[index].iov_len - consumed});
        for (size_t j = index + 1;
             j < run.iovs.size() && pending.size() < kMaxIovChunk; ++j) {
            pending.push_back(run.iovs[j]);
        }
        ssize_t transferred = 0;
        do {
            transferred = write
                              ? ::pwritev(run.fd, pending.data(),
                                          static_cast<int>(pending.size()),
                                          static_cast<off_t>(run.offset + done))
                              : ::preadv(run.fd, pending.data(),
                                         static_cast<int>(pending.size()),
                                         static_cast<off_t>(run.offset + done));
        } while (transferred < 0 && errno == EINTR);
        if (transferred <= 0) {
            *io_errno = transferred < 0 ? errno : 0;
            return false;
        }

        uint64_t advanced = static_cast<uint64_t>(transferred);
        done += advanced;
        while (advanced != 0 && index < run.iovs.size()) {
            const uint64_t available = run.iovs[index].iov_len - consumed;
            const uint64_t step = std::min<uint64_t>(advanced, available);
            consumed += step;
            advanced -= step;
            if (consumed == run.iovs[index].iov_len) {
                ++index;
                consumed = 0;
            }
        }
    }
    return done == run.total;
}

// Direct I/O cannot address an unaligned buffer, so stage through an aligned
// bounce buffer. The caller guarantees aligned offset and length before we get
// here.
bool DirectIo(Run& run, bool write, int* io_errno) {
    // Zero-copy fast path: a block-aligned offset with block-aligned buffers
    // and lengths can be handed straight to preadv/pwritev, matching the
    // pre-change direct read path. Only unaligned runs are staged.
    if (run.offset % kDirectAlignment == 0) {
        bool aligned = true;
        for (const auto& iov : run.iovs) {
            if (reinterpret_cast<uintptr_t>(iov.iov_base) % kDirectAlignment !=
                    0 ||
                iov.iov_len % kDirectAlignment != 0) {
                aligned = false;
                break;
            }
        }
        if (aligned) return PositionalIo(run, write, io_errno);
    }
    void* raw = nullptr;
    const int alloc_error = ::posix_memalign(&raw, kDirectAlignment,
                                             static_cast<size_t>(run.total));
    if (alloc_error != 0) {
        // posix_memalign returns the error number instead of setting errno.
        *io_errno = alloc_error;
        return false;
    }
    std::unique_ptr<void, decltype(&::free)> bounce(raw, &::free);
    char* buffer = static_cast<char*>(raw);

    if (write) {
        size_t offset = 0;
        for (const auto& iov : run.iovs) {
            std::memcpy(buffer + offset, iov.iov_base, iov.iov_len);
            offset += iov.iov_len;
        }
    }

    iovec iov{buffer, static_cast<size_t>(run.total)};
    uint64_t done = 0;
    while (done < run.total) {
        ssize_t transferred = 0;
        do {
            transferred = write
                              ? ::pwritev(run.fd, &iov, 1,
                                          static_cast<off_t>(run.offset + done))
                              : ::preadv(run.fd, &iov, 1,
                                         static_cast<off_t>(run.offset + done));
        } while (transferred < 0 && errno == EINTR);
        if (transferred <= 0) {
            *io_errno = transferred < 0 ? errno : 0;
            return false;
        }
        done += static_cast<uint64_t>(transferred);
        iov.iov_base = buffer + done;
        iov.iov_len = static_cast<size_t>(run.total - done);
    }

    if (!write) {
        size_t offset = 0;
        for (const auto& target : run.iovs) {
            std::memcpy(target.iov_base, buffer + offset, target.iov_len);
            offset += target.iov_len;
        }
    }
    return true;
}

// Execute one physical run. The public Store always supplies an executor, so
// the executor branch is the production path; the provider-owned POSIX branch
// below it exists only for provider-side self-tests and must not be reached in
// a deployed process. Keeping it costs a pointer check and preserves the
// standalone io_batch coverage in dfe_io_batch_test.cpp.
int ExecuteRun(Run& run, bool write, int* io_errno) {
    *io_errno = 0;
    if (run.total == 0) return MOONCAKE_EXT_STATUS_OK;
    if (run.executor != nullptr) {
        if (run.direct &&
            ((run.offset % kDirectAlignment) != 0 ||
             (run.total % kDirectAlignment) != 0)) {
            return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
        }
        try {
            std::vector<mooncake_ext_iovec> iovs;
            iovs.reserve(run.iovs.size());
            for (const auto& iov : run.iovs) {
                iovs.push_back({iov.iov_base, iov.iov_len});
            }
            uint64_t bytes_done = 0;
            int32_t error_code = 0;
            const int status = run.executor(
                run.executor_context, run.fd, iovs.data(), iovs.size(),
                run.offset, run.total,
                write ? MOONCAKE_EXT_IO_WRITE : MOONCAKE_EXT_IO_READ,
                run.direct ? 1u : 0u, &bytes_done, &error_code);
            *io_errno = error_code;
            if (status == MOONCAKE_EXT_STATUS_OK &&
                bytes_done != run.total) {
                return MOONCAKE_EXT_STATUS_IO_ERROR;
            }
            return status;
        } catch (...) {
            return MOONCAKE_EXT_STATUS_IO_ERROR;
        }
    }
    if (run.direct) {
        if ((run.offset % kDirectAlignment) != 0 ||
            (run.total % kDirectAlignment) != 0) {
            // The baseline adapter bounces unaligned direct I/O; ask the
            // caller to take that path rather than guessing here. This is a
            // shape rejection, not an I/O failure, so errno stays 0.
            return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
        }
        return DirectIo(run, write, io_errno) ? MOONCAKE_EXT_STATUS_OK
                                              : MOONCAKE_EXT_STATUS_IO_ERROR;
    }
    return PositionalIo(run, write, io_errno) ? MOONCAKE_EXT_STATUS_OK
                                              : MOONCAKE_EXT_STATUS_IO_ERROR;
}

int IoBatchImpl(void*, const mooncake_ext_io_request* requests,
                mooncake_ext_io_result* results, size_t request_count) {
    if (requests == nullptr || results == nullptr) {
        return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < request_count; ++i) {
        results[i].status = MOONCAKE_EXT_STATUS_IO_ERROR;
        results[i].error_code = 0;
        results[i].bytes_done = 0;
    }
    if (request_count == 0) return MOONCAKE_EXT_STATUS_OK;
    const uint32_t op = requests[0].op;
    if (op != MOONCAKE_EXT_IO_READ && op != MOONCAKE_EXT_IO_WRITE) {
        return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
    }
    for (size_t i = 1; i < request_count; ++i) {
        if (requests[i].op != op) return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
    }

    std::vector<size_t> order(request_count);
    for (size_t i = 0; i < request_count; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (requests[a].fd != requests[b].fd) {
            return requests[a].fd < requests[b].fd;
        }
        return requests[a].offset < requests[b].offset;
    });

    const bool write = requests[0].op == MOONCAKE_EXT_IO_WRITE;
    const uint64_t raw_alignment = write ? BatchAlignment() : 0;
    const uint64_t alignment = UsableAlignment(raw_alignment);

    struct Tally {
        uint64_t ok_bytes = 0;
        bool failed = false;
        int status = MOONCAKE_EXT_STATUS_OK;
        int error_code = 0;
    };
    std::vector<Run> runs;
    runs.reserve(request_count);
    std::vector<Tally> tallies(request_count);
    for (size_t position : order) {
        const auto& request = requests[position];
        IovWindow window{request.iovecs, request.iovec_count, request.offset,
                         request.total_size};
        while (window.remaining > 0) {
            const bool mergeable_here =
                (write || MergingAllowed()) && request.mergeable != 0;
            if (mergeable_here && !runs.empty()) {
                Run& previous = runs.back();
                const bool contiguous =
                    previous.fd == request.fd &&
                    previous.direct == (request.direct_io != 0) &&
                    previous.executor == request.executor &&
                    previous.executor_context == request.executor_context &&
                    previous.offset + previous.total == window.offset;
                // The 1024-iovec guard applies to writes only. Writes pack one
                // object per iovec, so a run must stay within the syscall limit
                // to keep its planned cut points. Reads keep their original
                // semantics: whichever layer executes the run splits any
                // oversized iovec chain itself -- PositionalIo in the
                // provider-owned path, ExecuteDfeAdapterIo when an executor is
                // set -- and a merged read run shares one status, so a short
                // read in it fails every key in that run.
                const bool iov_count_fits =
                    !write ||
                    request.iovec_count <=
                        kMaxIovChunk -
                            std::min(previous.iovs.size(), kMaxIovChunk);
                if (contiguous && previous.total < kMaxMergedRun &&
                    iov_count_fits) {
                    const uint64_t room = kMaxMergedRun - previous.total;
                    const uint64_t end = previous.offset + previous.total;
                    uint64_t take = 0;
                    if (window.remaining <= room) {
                        take = window.remaining;
                    } else {
                        // The request no longer fits whole. Take only up to the
                        // last batch boundary inside the cap so this run ends
                        // aligned and the request's tail starts on a boundary
                        // too. Zero means no boundary is reachable without
                        // crossing the cap, so the request starts a fresh run,
                        // which keeps the existing whole-request merge
                        // behavior until the intentional 4 MiB cap.
                        take = CutToBoundary(end, room, alignment);
                    }
                    if (take > 0) {
                        const uint64_t moved =
                            TakeFront(window, take, previous.iovs);
                        // The request can declare more bytes than its iovecs
                        // cover. The window is then exhausted while bytes
                        // remain, and continuing would spin forever because
                        // neither the run nor the window advances. Stop here:
                        // the request's tally stays short of its length and is
                        // reported as a failure instead of hanging the caller.
                        if (moved == 0) break;
                        previous.total += moved;
                        previous.contributions.push_back({position, moved});
                        continue;
                    }
                }
            }
            // The production write path has mergeable=1 and one iovec per
            // request. For those requests, a fitting tail is merged back into
            // this run; other ABI shapes may legitimately start a new run.
            // Reads keep their previous uncapped single-request run. On the
            // write path a new run also stops at the last boundary inside the
            // cap when it starts off a boundary, but only when the request is
            // larger than the cap; a request that fits is merged back into the
            // same run by the branch above, so the cut would not survive.
            Run run;
            run.fd = request.fd;
            run.offset = window.offset;
            run.direct = request.direct_io != 0;
            run.executor = request.executor;
            run.executor_context = request.executor_context;
            uint64_t limit = window.remaining;
            if (write) {
                limit = std::min(limit, kMaxMergedRun);
                if (alignment != 0 && window.remaining > kMaxMergedRun) {
                    const uint64_t to_boundary =
                        CutToBoundary(window.offset, kMaxMergedRun, alignment);
                    if (to_boundary != 0) limit = std::min(limit, to_boundary);
                }
            }
            const uint64_t moved = TakeFront(window, limit, run.iovs);
            if (moved == 0) break;  // defensive: never spin on a stalled window
            run.total = moved;
            run.contributions.push_back({position, moved});
            runs.push_back(std::move(run));
        }
    }
    // Start from the failure state: a run whose job never executes (or throws)
    // must never be reported as successful.
    std::vector<int> run_status(runs.size(), MOONCAKE_EXT_STATUS_IO_ERROR);
    std::vector<int> run_errno(runs.size(), 0);
    std::vector<std::function<void()>> jobs;
    jobs.reserve(runs.size());
    // Keep mainline's interleaved claim order after moving merged reads into
    // the provider. Write runs retain their sequential ordering.
    const size_t stride =
        write || !MergingAllowed() || runs.empty()
            ? 1
            : std::min<size_t>(
                  ReadPositiveEnv("MOONCAKE_DFS_BATCH_READ_STRIDE", 2),
                  std::min<size_t>(256, runs.size()));
    const size_t short_lane_size = runs.size() / stride;
    const size_t long_lane_count = runs.size() % stride;
    const size_t long_lane_slots = long_lane_count * (short_lane_size + 1);
    for (size_t slot = 0; slot < runs.size(); ++slot) {
        size_t i = slot;
        if (stride > 1) {
            if (slot < long_lane_slots) {
                i = slot / (short_lane_size + 1) +
                    (slot % (short_lane_size + 1)) * stride;
            } else {
                const size_t short_slot = slot - long_lane_slots;
                i = long_lane_count + short_slot / short_lane_size +
                    (short_slot % short_lane_size) * stride;
            }
        }
        jobs.push_back([&, i]() {
            int status = MOONCAKE_EXT_STATUS_IO_ERROR;
            int status_errno = 0;
            try {
                status = ExecuteRun(runs[i], write, &status_errno);
            } catch (...) {
                // An exception (e.g. bad_alloc) means the run did not finish:
                // report an I/O failure instead of leaving the initial value
                // to be misread as success by the caller.
                status = MOONCAKE_EXT_STATUS_IO_ERROR;
                status_errno = 0;
            }
            run_status[i] = status;
            run_errno[i] = status == MOONCAKE_EXT_STATUS_OK ? 0 : status_errno;
        });
    }
    if (write) {
        // Pre-split parity: writes are merged into runs and issued
        // sequentially in the calling thread. Fanning the runs out across the
        // worker pool makes several threads write the same bucket file at
        // once, and the DFS serialises them on per-file range locks, which is
        // measurably slower than one sequential merged pass.
        for (auto& job : jobs) job();
    } else if (jobs.size() == 1) {
        // One run needs no pool hop.
        jobs.front()();
    } else {
        WorkerPool::Instance().Run(std::move(jobs));
    }

    // A request can now span several runs, so its outcome is the sum of its
    // contributions and any single failing run fails the whole request. The
    // first failure wins: a later run succeeding must not overwrite it, which
    // would report a half-written object as complete and let the caller commit
    // it. A request whose contributions total less than its length also fails
    // here, which keeps a run whose job never executed from being read as
    // success.
    for (size_t i = 0; i < runs.size(); ++i) {
        const bool ok = run_status[i] == MOONCAKE_EXT_STATUS_OK;
        for (const auto& contribution : runs[i].contributions) {
            Tally& tally = tallies[contribution.position];
            if (ok) {
                tally.ok_bytes += contribution.bytes;
            } else if (!tally.failed) {
                tally.failed = true;
                tally.status = run_status[i];
                tally.error_code = run_errno[i];
            }
        }
    }
    for (size_t i = 0; i < request_count; ++i) {
        const Tally& tally = tallies[i];
        if (tally.failed) {
            results[i].status = tally.status;
            results[i].error_code = tally.error_code;
            results[i].bytes_done = 0;
        } else if (tally.ok_bytes == requests[i].total_size) {
            results[i].status = MOONCAKE_EXT_STATUS_OK;
            results[i].error_code = 0;
            results[i].bytes_done = requests[i].total_size;
        } else {
            results[i].status = MOONCAKE_EXT_STATUS_IO_ERROR;
            results[i].error_code = 0;
            results[i].bytes_done = 0;
        }
    }
    return MOONCAKE_EXT_STATUS_OK;
}

// C ABI boundary: never let a C++ exception cross into the public tree.
int IoBatch(void* handle, const mooncake_ext_io_request* requests,
            mooncake_ext_io_result* results, size_t request_count) {
    try {
        return IoBatchImpl(handle, requests, results, request_count);
    } catch (...) {
        if (results != nullptr) {
            for (size_t i = 0; i < request_count; ++i) {
                results[i].status = MOONCAKE_EXT_STATUS_IO_ERROR;
                results[i].error_code = 0;
                results[i].bytes_done = 0;
            }
        }
        return MOONCAKE_EXT_STATUS_IO_ERROR;
    }
}

int AlignBatchOffset(void*, uint64_t append_offset, uint64_t capacity,
                     uint64_t object_size, uint64_t* out_offset,
                     uint64_t* out_alignment, uint32_t* fits) {
    if (out_offset == nullptr || out_alignment == nullptr || fits == nullptr ||
        object_size == 0) {
        return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
    }
    const uint64_t alignment = BatchAlignment();
    const auto compact_fits = [&] {
        return append_offset <= capacity &&
                       object_size <= capacity - append_offset
                   ? 1
                   : 0;
    };
    if (alignment == 0) {
        // Zero explicitly keeps the compact bucket placement hint disabled.
        *out_offset = append_offset;
        *out_alignment = 0;
        *fits = compact_fits();
        return MOONCAKE_EXT_STATUS_OK;
    }
    if (alignment > capacity || capacity % alignment != 0) {
        // The boundary is a placement hint, not a correctness requirement.
        // Report the boundary as configured instead of masking it as 0: the
        // caller validates it, warns once at startup, and keeps the compact
        // layout. Returning 0 here would silently disable the feature.
        *out_offset = append_offset;
        *out_alignment = alignment;
        *fits = compact_fits();
        return MOONCAKE_EXT_STATUS_OK;
    }
    *out_alignment = alignment;
    const uint64_t aligned = AlignUp(append_offset, alignment);
    *out_offset = aligned;
    *fits = aligned <= capacity && object_size <= capacity - aligned ? 1 : 0;
    return MOONCAKE_EXT_STATUS_OK;
}

int PrepareBucketWrite(void*, int fd, uint64_t max_write_bytes,
                       const char* dfs_root) {
    try {
        static const bool enabled =
            EnvFlag("MOONCAKE_DFS_POSIX_WRITE_CONTEXT_ENABLED", true);
        if (!enabled) return MOONCAKE_EXT_STATUS_DISABLED;
#if defined(__linux__)
        if (fd < 0 || dfs_root == nullptr) {
            return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
        }
        const std::string capability = std::string(dfs_root) +
                                       "/.mooncake_dfs_write_context_capability";
        const int cap_fd = ::open(capability.c_str(), O_RDONLY | O_CLOEXEC);
        if (cap_fd < 0) return MOONCAKE_EXT_STATUS_NOT_SUPPORTED;
        char payload[64] = {};
        ssize_t n = 0;
        do {
            n = ::read(cap_fd, payload, sizeof(payload) - 1);
        } while (n < 0 && errno == EINTR);
        const int close_result = ::close(cap_fd);
        if (close_result != 0 || n <= 0 ||
            std::string_view(payload, static_cast<size_t>(n)) !=
                "mooncake-dfs-write-context-v1\n1\n") {
            return MOONCAKE_EXT_STATUS_NOT_SUPPORTED;
        }
        mooncake::storage_ioctl::WriteContext context{};
        context.is_iorank = 0;
        context.size = max_write_bytes;
        context.stage_flags = mooncake::storage_ioctl::kWriteStageSkipTime |
                              mooncake::storage_ioctl::kWriteStageNoExtendLock;
        if (::ioctl(fd, STORAGE_MPIO_SET_WRCONTEXT, &context) == 0) {
            return MOONCAKE_EXT_STATUS_OK;
        }
        const int saved_errno = errno;
        if (saved_errno == ENOTTY || saved_errno == EINVAL ||
            saved_errno == EOPNOTSUPP) {
            return MOONCAKE_EXT_STATUS_NOT_SUPPORTED;
        }
        return MOONCAKE_EXT_STATUS_IO_ERROR;
#else
        (void)fd;
        (void)max_write_bytes;
        (void)dfs_root;
        return MOONCAKE_EXT_STATUS_NOT_SUPPORTED;
#endif
    } catch (...) {
        return MOONCAKE_EXT_STATUS_IO_ERROR;
    }
}

int SealBucket(void*, const char* bucket_path) {
    try {
        static const bool enabled =
            EnvFlag("MOONCAKE_DFS_POSIX_WRITE_CONTEXT_ENABLED", true);
        if (!enabled) return MOONCAKE_EXT_STATUS_DISABLED;
#if defined(__linux__)
        if (bucket_path == nullptr) return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
        const int fd = ::open(bucket_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) return errno == ENOENT ? MOONCAKE_EXT_STATUS_OK
                                           : MOONCAKE_EXT_STATUS_IO_ERROR;
        unsigned int arg = 0;
        const int rc = ::ioctl(fd, STORAGE_UPDATE_TIME, &arg);
        const int saved_errno = errno;
        ::close(fd);
        if (rc >= 0 || saved_errno == ENOENT) return MOONCAKE_EXT_STATUS_OK;
        if (saved_errno == ENOTTY || saved_errno == EINVAL ||
            saved_errno == EOPNOTSUPP) return MOONCAKE_EXT_STATUS_NOT_SUPPORTED;
        return MOONCAKE_EXT_STATUS_IO_ERROR;
#else
        (void)bucket_path;
        return MOONCAKE_EXT_STATUS_NOT_SUPPORTED;
#endif
    } catch (...) {
        return MOONCAKE_EXT_STATUS_IO_ERROR;
    }
}

int BufferPolicy(void*, const mooncake_ext_buffer_policy_query* query,
                 mooncake_ext_buffer_policy* result) {
    if (query == nullptr || result == nullptr || query->capacity_bytes == 0) {
        return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
    }
    const uint64_t read_chunks = ReadPositiveEnv(
        "MC_STORE_DFS_READ_PROTECTION_CHUNKS", kReadProtectionChunks);
    const uint64_t write_chunks = ReadPositiveEnv(
        "MC_STORE_DFS_WRITE_PROTECTION_CHUNKS", kWriteProtectionChunks);
    const double prefetch_ratio = ReadRatioEnv(
        "MC_STORE_DFS_PREFETCH_CAPACITY_RATIO", kPrefetchCapacityRatio);

    // Reads may never hold back more than half the buffer: the rest has to
    // serve prefetch and write staging.
    result->read_min_protection_bytes =
        std::min(ScaleBytes(query->read_chunk_bytes, read_chunks),
                 query->capacity_bytes / 2);
    result->write_min_protection_bytes =
        ScaleBytes(query->write_chunk_bytes, write_chunks);
    result->prefetch_limit_bytes = static_cast<uint64_t>(
        static_cast<double>(query->capacity_bytes) * prefetch_ratio);
    result->high_watermark_numerator = kHighWatermarkNumerator;
    result->high_watermark_denominator = kHighWatermarkDenominator;
    return MOONCAKE_EXT_STATUS_OK;
}

}  // namespace

extern "C" __attribute__((visibility("default"))) int
mooncake_dfe_extension_get(mooncake_dfe_ext* extension) {
    if (extension == nullptr ||
        extension->abi_version != MOONCAKE_DFE_ABI_VERSION ||
        extension->struct_size != sizeof(mooncake_dfe_ext)) {
        return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
    }
    extension->user_data = nullptr;
    extension->io_batch = &IoBatch;
    extension->align_batch_offset = &AlignBatchOffset;
    extension->prepare_bucket_write = &PrepareBucketWrite;
    extension->seal_bucket = &SealBucket;
    extension->buffer_policy = &BufferPolicy;
    return MOONCAKE_EXT_STATUS_OK;
}

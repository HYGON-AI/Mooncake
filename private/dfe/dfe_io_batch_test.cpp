/**
 * @file dfe_io_batch_test.cpp
 * @brief ABI-level smoke test for the private DFE I/O planner.
 *
 * This test loads the provider that CMake built, submits real ABI requests,
 * and verifies data rather than reimplementing the planner. In particular, the
 * write request uses several iovecs and crosses both the batch boundary and the
 * 4 MiB run cap, so a bad pointer offset or contribution split is observable.
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "ext/mooncake_private_ext_abi.h"

namespace {

using GetExtension = int (*)(mooncake_dfe_ext*);

// Exit code used when a case could not run in this environment. CMake maps it
// to SKIP_RETURN_CODE so ctest reports "skipped" instead of a false PASS.
constexpr int kSkipExitCode = 77;

constexpr uint64_t kMiB = 1024 * 1024;
constexpr uint64_t kWriteSize = 10 * kMiB;
constexpr uint64_t kAlignment = 512 * 1024;
// Mirror of the provider's 4 MiB run cap: the failure injection needs the first
// run to fit under the file-size limit and the next one to exceed it.
constexpr uint64_t kMaxMergedRunBytes = 4 * kMiB;
constexpr int kOk = MOONCAKE_EXT_STATUS_OK;

struct Provider {
    void* handle = nullptr;
    mooncake_dfe_ext extension{};

    Provider() = default;
    Provider(const Provider&) = delete;
    Provider& operator=(const Provider&) = delete;
    Provider(Provider&& other) noexcept
        : handle(other.handle), extension(other.extension) {
        other.handle = nullptr;
    }
    Provider& operator=(Provider&& other) noexcept {
        if (this == &other) return *this;
        if (handle != nullptr) dlclose(handle);
        handle = other.handle;
        extension = other.extension;
        other.handle = nullptr;
        return *this;
    }

    ~Provider() {
        if (handle != nullptr) dlclose(handle);
    }
};

bool ReadExact(int fd, void* buffer, size_t size, off_t offset) {
    size_t done = 0;
    while (done < size) {
        const ssize_t result = pread(fd, static_cast<char*>(buffer) + done,
                                     size - done, offset + done);
        if (result <= 0) return false;
        done += static_cast<size_t>(result);
    }
    return true;
}

Provider LoadProvider(const char* path) {
    Provider provider;
    provider.handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (provider.handle == nullptr) {
        std::fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return provider;
    }
    auto get_extension = reinterpret_cast<GetExtension>(
        dlsym(provider.handle, "mooncake_dfe_extension_get"));
    if (get_extension == nullptr) {
        std::fprintf(stderr, "provider entry point is missing\n");
        dlclose(provider.handle);
        provider.handle = nullptr;
        return provider;
    }
    provider.extension.abi_version = MOONCAKE_DFE_ABI_VERSION;
    provider.extension.struct_size = sizeof(provider.extension);
    if (get_extension(&provider.extension) != MOONCAKE_EXT_STATUS_OK) {
        std::fprintf(stderr, "provider handshake failed\n");
        dlclose(provider.handle);
        provider.handle = nullptr;
    }
    return provider;
}

// The position-dependent pattern repeats every 251 bytes, but a MiB-scale
// offset error still changes the observed bytes and is easy to diagnose.
char ByteAt(uint64_t offset) {
    return static_cast<char>(offset % 251);
}

// Fill a memory buffer with the bytes that belong at [base, base + size).
void FillPattern(std::vector<char>& buffer, uint64_t base) {
    for (size_t index = 0; index < buffer.size(); ++index) {
        buffer[index] = ByteAt(base + index);
    }
}

bool VerifyPattern(const std::vector<char>& buffer, uint64_t base,
                   const char* what, size_t index) {
    for (size_t offset = 0; offset < buffer.size(); ++offset) {
        if (buffer[offset] == ByteAt(base + offset)) continue;
        std::fprintf(stderr,
                     "%s: byte mismatch in iovec %zu at file offset %llu "
                     "(got %d, want %d)\n",
                     what, index,
                     static_cast<unsigned long long>(base + offset),
                     static_cast<int>(buffer[offset]),
                     static_cast<int>(ByteAt(base + offset)));
        return false;
    }
    return true;
}

struct ExecutorProbe {
    size_t calls = 0;
    uint64_t bytes = 0;
};

int ProbeExecutor(void* raw_context, int64_t fd, mooncake_ext_iovec* iovecs,
                  uint64_t iovec_count, uint64_t offset, uint64_t total_size,
                  uint32_t op, uint32_t, uint64_t* bytes_done,
                  int32_t* error_code) {
    auto* probe = static_cast<ExecutorProbe*>(raw_context);
    if (probe == nullptr || iovecs == nullptr || iovec_count == 0 ||
        bytes_done == nullptr || error_code == nullptr ||
        op != MOONCAKE_EXT_IO_WRITE) {
        return MOONCAKE_EXT_STATUS_INVALID_ARGUMENT;
    }
    std::vector<iovec> native_iovs;
    native_iovs.reserve(iovec_count);
    for (uint64_t i = 0; i < iovec_count; ++i) {
        native_iovs.push_back(
            {iovecs[i].base, static_cast<size_t>(iovecs[i].length)});
    }
    const ssize_t written = pwritev(fd, native_iovs.data(),
                                    static_cast<int>(native_iovs.size()),
                                    static_cast<off_t>(offset));
    ++probe->calls;
    if (written < 0) {
        *bytes_done = 0;
        *error_code = errno;
        return MOONCAKE_EXT_STATUS_IO_ERROR;
    }
    *bytes_done = static_cast<uint64_t>(written);
    *error_code = 0;
    probe->bytes += *bytes_done;
    return *bytes_done == total_size ? MOONCAKE_EXT_STATUS_OK
                                     : MOONCAKE_EXT_STATUS_IO_ERROR;
}

bool CheckAdapterExecutor(const mooncake_dfe_ext& extension, int fd) {
    std::vector<char> buffer(kWriteSize, 'x');
    mooncake_ext_iovec iovec{buffer.data(), buffer.size()};
    ExecutorProbe probe;
    mooncake_ext_io_request request{};
    request.fd = fd;
    request.total_size = buffer.size();
    request.op = MOONCAKE_EXT_IO_WRITE;
    request.mergeable = 1;
    request.iovecs = &iovec;
    request.iovec_count = 1;
    request.executor = &ProbeExecutor;
    request.executor_context = &probe;
    mooncake_ext_io_result result{};
    if (extension.io_batch(extension.user_data, &request, &result, 1) != kOk ||
        result.status != kOk || result.bytes_done != buffer.size() ||
        probe.calls < 3 || probe.bytes != buffer.size()) {
        std::fprintf(stderr,
                     "adapter executor failed: status=%d bytes=%llu calls=%zu "
                     "executor_bytes=%llu\n",
                     result.status,
                     static_cast<unsigned long long>(result.bytes_done),
                     probe.calls,
                     static_cast<unsigned long long>(probe.bytes));
        return false;
    }
    return true;
}

bool CheckWriteSplit(const mooncake_dfe_ext& extension, int fd) {
    const std::vector<size_t> sizes = {3 * kMiB, 2 * kMiB, 5 * kMiB};
    std::vector<std::vector<char>> buffers;
    std::vector<mooncake_ext_iovec> iovecs;
    buffers.reserve(sizes.size());
    iovecs.reserve(sizes.size());
    uint64_t base = 0;
    for (size_t index = 0; index < sizes.size(); ++index) {
        buffers.emplace_back(sizes[index]);
        FillPattern(buffers.back(), base);
        iovecs.push_back({buffers.back().data(), buffers.back().size()});
        base += sizes[index];
    }

    mooncake_ext_io_request request{};
    request.fd = fd;
    request.offset = 0;
    request.total_size = kWriteSize;
    request.op = MOONCAKE_EXT_IO_WRITE;
    request.mergeable = 1;
    request.iovecs = iovecs.data();
    request.iovec_count = iovecs.size();
    mooncake_ext_io_result result{};
    if (extension.io_batch(extension.user_data, &request, &result, 1) != kOk ||
        result.status != kOk || result.bytes_done != kWriteSize) {
        std::fprintf(stderr, "split write failed: status=%d bytes=%llu\n",
                     result.status,
                     static_cast<unsigned long long>(result.bytes_done));
        return false;
    }

    std::vector<char> actual(kWriteSize);
    if (!ReadExact(fd, actual.data(), actual.size(), 0)) return false;
    if (!VerifyPattern(actual, 0, "split write", 0)) return false;
    return true;
}

bool WriteAll(int fd, const void* buffer, size_t size, off_t offset) {
    size_t done = 0;
    while (done < size) {
        const ssize_t result =
            pwrite(fd, static_cast<const char*>(buffer) + done,
                   size - done, offset + done);
        if (result <= 0) return false;
        done += static_cast<size_t>(result);
    }
    return true;
}

// One request with 1025 iovecs must be chunked as 1024 + 1 by PositionalIo,
// independently of whether read merging is enabled. This keeps the direct ABI
// coverage for the per-syscall iovec limit.
bool CheckSingleReadIovecChunking(const mooncake_dfe_ext& extension, int fd) {
    constexpr size_t kIovecCount = 1025;
    constexpr size_t kChunk = 4096;
    const uint64_t total = kIovecCount * kChunk;
    std::vector<char> pattern(total);
    FillPattern(pattern, 0);
    if (!WriteAll(fd, pattern.data(), pattern.size(), 0)) return false;

    std::vector<std::vector<char>> buffers(kIovecCount,
                                           std::vector<char>(kChunk));
    std::vector<mooncake_ext_iovec> iovecs;
    iovecs.reserve(kIovecCount);
    for (auto& buffer : buffers)
        iovecs.push_back({buffer.data(), buffer.size()});
    mooncake_ext_io_request request{};
    request.fd = fd;
    request.total_size = total;
    request.op = MOONCAKE_EXT_IO_READ;
    request.mergeable = 1;
    request.iovecs = iovecs.data();
    request.iovec_count = iovecs.size();
    mooncake_ext_io_result result{};
    if (extension.io_batch(extension.user_data, &request, &result, 1) != kOk ||
        result.status != kOk || result.bytes_done != total) {
        std::fprintf(
            stderr,
            "single read chunking failed: status=%d bytes=%llu\n",
                     result.status,
                     static_cast<unsigned long long>(result.bytes_done));
        return false;
    }
    for (size_t index = 0; index < buffers.size(); ++index) {
        if (!VerifyPattern(buffers[index], index * kChunk,
                           "single read chunking", index)) {
            return false;
        }
    }
    return true;
}

// Two adjacent reads whose combined iovec count exceeds the kernel per-syscall
// limit, but whose combined size stays below 4 MiB. They must merge into one
// 1200-iovec run and PositionalIo must issue 1024 + 176 iovec chunks.
bool CheckReadMerging(const mooncake_dfe_ext& extension, int fd) {
    constexpr size_t kPerRequest = 600;
    constexpr size_t kChunk = 2048;
    const uint64_t total = 2 * kPerRequest * kChunk;

    std::vector<char> pattern(total);
    FillPattern(pattern, 0);
    size_t written = 0;
    while (written < pattern.size()) {
        const ssize_t result = pwrite(fd, pattern.data() + written,
                                      pattern.size() - written,
                                      static_cast<off_t>(written));
        if (result <= 0) return false;
        written += static_cast<size_t>(result);
    }

    std::vector<std::vector<char>> buffers(2 * kPerRequest,
                                           std::vector<char>(kChunk));
    std::vector<std::vector<mooncake_ext_iovec>> iovec_sets(2);
    std::vector<mooncake_ext_io_request> requests(2);
    for (size_t request_index = 0; request_index < 2; ++request_index) {
        auto& set = iovec_sets[request_index];
        set.reserve(kPerRequest);
        for (size_t index = 0; index < kPerRequest; ++index) {
            auto& buffer = buffers[request_index * kPerRequest + index];
            set.push_back({buffer.data(), buffer.size()});
        }
        auto& request = requests[request_index];
        request.fd = fd;
        request.offset = request_index * kPerRequest * kChunk;
        request.total_size = kPerRequest * kChunk;
        request.op = MOONCAKE_EXT_IO_READ;
        request.mergeable = 1;
        request.iovecs = set.data();
        request.iovec_count = set.size();
    }

    std::vector<mooncake_ext_io_result> results(2);
    if (extension.io_batch(extension.user_data, requests.data(), results.data(),
                           2) != kOk) {
        std::fprintf(stderr, "read merging: io_batch rejected the batch\n");
        return false;
    }
    for (size_t request_index = 0; request_index < 2; ++request_index) {
        if (results[request_index].status != kOk ||
            results[request_index].bytes_done != requests[request_index]
                                                 .total_size) {
            std::fprintf(stderr,
                         "read merging: request %zu status=%d bytes=%llu\n",
                         request_index, results[request_index].status,
                         static_cast<unsigned long long>(
                             results[request_index].bytes_done));
            return false;
        }
    }
    for (size_t index = 0; index < buffers.size(); ++index) {
        if (!VerifyPattern(buffers[index], index * kChunk, "read merging",
                           index)) {
            return false;
        }
    }
    return true;
}

// Writes 10 MiB across several runs while the file-size limit stops the write
// partway, so one run succeeds and a later run fails with EFBIG. The whole
// request must be reported as failed with bytes_done == 0: a caller commits an
// object only on success, so a partially written multi-run object must never
// look like a complete one.
// Returns 0 on success, 1 on failure, or kSkipExitCode when the file-size limit
// cannot be installed. CheckCrossRunFailure and CheckEarlyRunFailure use int so
// main can report a skip instead of a false PASS.
int CheckCrossRunFailure(const mooncake_dfe_ext& extension) {
    char path[] = "/tmp/mooncake_dfe_failure_test.XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) return 1;
    unlink(path);

    // The limit must cap the *extended* size, so the file starts empty. 4 MiB
    // is exactly the first run, which then fits; the next run extends past it.
    struct sigaction ignore {};
    struct sigaction previous_action {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGXFSZ, &ignore, &previous_action) != 0) {
        close(fd);
        return 1;
    }
    struct rlimit previous_limit {};
    const bool have_limit = getrlimit(RLIMIT_FSIZE, &previous_limit) == 0;
    struct rlimit limit = previous_limit;
    limit.rlim_cur = kMaxMergedRunBytes;
    if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < limit.rlim_cur) {
        limit.rlim_cur = limit.rlim_max;
    }
    const bool limit_set = have_limit && setrlimit(RLIMIT_FSIZE, &limit) == 0;

    const std::vector<size_t> sizes = {3 * kMiB, 2 * kMiB, 5 * kMiB};
    std::vector<std::vector<char>> buffers;
    std::vector<mooncake_ext_iovec> iovecs;
    buffers.reserve(sizes.size());
    iovecs.reserve(sizes.size());
    uint64_t base = 0;
    for (size_t index = 0; index < sizes.size(); ++index) {
        buffers.emplace_back(sizes[index]);
        FillPattern(buffers.back(), base);
        iovecs.push_back({buffers.back().data(), buffers.back().size()});
        base += sizes[index];
    }
    mooncake_ext_io_request request{};
    request.fd = fd;
    request.total_size = kWriteSize;
    request.op = MOONCAKE_EXT_IO_WRITE;
    request.mergeable = 1;
    request.iovecs = iovecs.data();
    request.iovec_count = iovecs.size();
    mooncake_ext_io_result result{};
    const int call_status =
        extension.io_batch(extension.user_data, &request, &result, 1);
    // The scenario is only meaningful if a leading run actually reached the
    // file before the limit stopped a later one. Capture the size for that
    // check.
    struct stat file_stat {};
    const bool have_stat = fstat(fd, &file_stat) == 0;
    // Read back what did land so a partial write is not just counted but
    // verified to hold the right bytes up to the limit.
    std::vector<char> landed;
    if (have_stat && file_stat.st_size > 0) {
        landed.resize(static_cast<size_t>(file_stat.st_size));
        if (!ReadExact(fd, landed.data(), landed.size(), 0)) landed.clear();
    }

    if (have_limit) setrlimit(RLIMIT_FSIZE, &previous_limit);
    sigaction(SIGXFSZ, &previous_action, nullptr);
    close(fd);

    if (!limit_set) {
        // The environment refused the limit; without it the write would succeed
        // and there is nothing to assert. Report rather than fail the suite.
        std::fprintf(stderr,
                     "skip: RLIMIT_FSIZE injection unavailable, "
                     "cross-run failure not exercised\n");
        return kSkipExitCode;
    }
    if (call_status != kOk) {
        std::fprintf(stderr, "cross-run failure: io_batch returned %d\n",
                     call_status);
        return 1;
    }
    if (result.status != MOONCAKE_EXT_STATUS_IO_ERROR ||
        result.error_code != EFBIG) {
        std::fprintf(stderr,
                     "cross-run failure: expected IO_ERROR/EFBIG, got "
                     "status=%d errno=%d\n",
                     result.status, result.error_code);
        return 1;
    }
    if (result.bytes_done != 0) {
        std::fprintf(
            stderr,
            "cross-run failure: failed request reported bytes_done=%llu\n",
            static_cast<unsigned long long>(result.bytes_done));
        return 1;
    }
    // Guard against a weakened test: if nothing reached the file, the write
    // failed before any run succeeded, which does not exercise "one run wrote,
    // a later run failed". Require a partial write strictly between empty and
    // the full length, and require those bytes to be correct.
    if (have_stat &&
        (file_stat.st_size <= 0 ||
         static_cast<uint64_t>(file_stat.st_size) >= kWriteSize)) {
        std::fprintf(stderr,
                     "cross-run failure: expected a partial write, "
                     "got size=%lld\n",
                     static_cast<long long>(file_stat.st_size));
        return 1;
    }
    if (!VerifyPattern(landed, 0, "cross-run failure partial data", 0)) {
        return 1;
    }
    return 0;
}

// Fails the *first* run and lets a later one succeed, the ordering the EFBIG
// case cannot produce. One iovec tail points at a PROT_NONE page, so the run
// covering that range fails with EFAULT while a trailing run of clean buffers
// still writes. The whole request must fail even though a later run succeeded,
// which is exactly what the "first failure wins" tally protects.
int CheckEarlyRunFailure(const mooncake_dfe_ext& extension) {
    constexpr size_t kPage = 4096;
    const std::vector<size_t> sizes = {3 * kMiB, 2 * kMiB, 5 * kMiB};
    std::vector<std::vector<char>> buffers;
    std::vector<mooncake_ext_iovec> iovecs;
    buffers.reserve(sizes.size());
    iovecs.reserve(sizes.size());
    uint64_t base = 0;
    for (size_t index = 0; index < sizes.size(); ++index) {
        buffers.emplace_back(sizes[index]);
        FillPattern(buffers.back(), base);
        iovecs.push_back({buffers.back().data(), buffers.back().size()});
        base += sizes[index];
    }

    // A protected page placed so the *first* run (bytes [0,4 MiB)) reads
    // through it and fails, while the trailing run (bytes at 8 MiB and beyond)
    // stays on ordinary buffers. iovec 0 covers [0,3 MiB); replace its last
    // page with the guard page so the fault lands inside the first run.
    void* guarded = mmap(nullptr, kPage, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guarded == MAP_FAILED) {
        std::fprintf(stderr,
                     "skip: mmap unavailable, early-failure order not "
                     "exercised\n");
        return kSkipExitCode;
    }
    iovecs[0].length -= kPage;
    std::vector<mooncake_ext_iovec> with_guard;
    with_guard.reserve(iovecs.size() + 1);
    with_guard.push_back(iovecs[0]);
    with_guard.push_back({guarded, kPage});
    for (size_t index = 1; index < iovecs.size(); ++index) {
        with_guard.push_back(iovecs[index]);
    }

    char path[] = "/tmp/mooncake_dfe_early_failure.XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) {
        munmap(guarded, kPage);
        return 1;
    }
    unlink(path);
    mooncake_ext_io_request request{};
    request.fd = fd;
    request.total_size = kWriteSize;
    request.op = MOONCAKE_EXT_IO_WRITE;
    request.mergeable = 1;
    request.iovecs = with_guard.data();
    request.iovec_count = with_guard.size();

    // Keep the first-run EFAULT and make the final run fail differently: the
    // middle run can write up to 8 MiB, then the last run gets EFBIG. This pins
    // the first-error-wins behavior rather than merely checking any failure.
    struct sigaction ignore {};
    struct sigaction previous_action {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGXFSZ, &ignore, &previous_action) != 0) {
        close(fd);
        munmap(guarded, kPage);
        return 1;
    }
    struct rlimit previous_limit {};
    const bool have_limit = getrlimit(RLIMIT_FSIZE, &previous_limit) == 0;
    struct rlimit limit = previous_limit;
    limit.rlim_cur = 8 * kMiB;
    if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < limit.rlim_cur) {
        limit.rlim_cur = limit.rlim_max;
    }
    const bool limit_set = have_limit && setrlimit(RLIMIT_FSIZE, &limit) == 0;
    if (!limit_set) {
        if (have_limit) setrlimit(RLIMIT_FSIZE, &previous_limit);
        sigaction(SIGXFSZ, &previous_action, nullptr);
        close(fd);
        munmap(guarded, kPage);
        std::fprintf(stderr,
                     "skip: RLIMIT_FSIZE unavailable for ordered failure\n");
        return kSkipExitCode;
    }

    mooncake_ext_io_result result{};
    const int call_status =
        extension.io_batch(extension.user_data, &request, &result, 1);
    struct stat file_stat {};
    const bool have_stat = fstat(fd, &file_stat) == 0;
    std::vector<char> landed;
    if (have_stat && file_stat.st_size > 0) {
        landed.resize(static_cast<size_t>(file_stat.st_size));
        if (!ReadExact(fd, landed.data(), landed.size(), 0)) landed.clear();
    }
    if (have_limit) setrlimit(RLIMIT_FSIZE, &previous_limit);
    sigaction(SIGXFSZ, &previous_action, nullptr);
    close(fd);
    munmap(guarded, kPage);

    if (call_status != kOk) {
        std::fprintf(stderr, "early-failure: io_batch returned %d\n",
                     call_status);
        return 1;
    }
    if (result.status != MOONCAKE_EXT_STATUS_IO_ERROR ||
        result.error_code != EFAULT) {
        std::fprintf(stderr,
                     "early-failure: expected IO_ERROR/EFAULT, got "
                     "status=%d errno=%d\n",
                     result.status, result.error_code);
        return 1;
    }
    if (result.bytes_done != 0) {
        std::fprintf(stderr,
                     "early-failure: failed request reported bytes_done=%llu\n",
                     static_cast<unsigned long long>(result.bytes_done));
        return 1;
    }
    if (!have_stat ||
        file_stat.st_size < static_cast<off_t>(8 * kMiB) ||
        static_cast<uint64_t>(file_stat.st_size) >= kWriteSize) {
        std::fprintf(stderr,
                     "early-failure: expected later runs to write through "
                     "8 MiB, got size=%lld\n",
                     static_cast<long long>(file_stat.st_size));
        return 1;
    }
    if (!VerifyPattern(
            std::vector<char>(landed.begin() + 4 * kMiB,
                              landed.begin() + 8 * kMiB),
            4 * kMiB, "early-failure trailing data", 0)) {
        return 1;
    }
    return 0;
}

// The failed request must not poison a neighboring request that lands in a
// later successful run. Request A fails in its first run; request B is placed
// immediately after A and must still report success.
int CheckNeighborSuccess(const mooncake_dfe_ext& extension) {
    constexpr size_t kPage = 4096;
    constexpr size_t kNeighborSize = 64 * 1024;
    const uint64_t object_a_size = kWriteSize;
    const uint64_t object_b_offset = object_a_size;
    const std::vector<size_t> sizes = {3 * kMiB, 2 * kMiB, 5 * kMiB};
    std::vector<std::vector<char>> buffers;
    std::vector<mooncake_ext_iovec> iovecs;
    buffers.reserve(sizes.size() + 1);
    iovecs.reserve(sizes.size() + 1);
    uint64_t base = 0;
    for (size_t index = 0; index < sizes.size(); ++index) {
        buffers.emplace_back(sizes[index]);
        FillPattern(buffers.back(), base);
        iovecs.push_back({buffers.back().data(), buffers.back().size()});
        base += sizes[index];
    }
    buffers.emplace_back(kNeighborSize);
    FillPattern(buffers.back(), object_b_offset);
    iovecs.push_back({buffers.back().data(), buffers.back().size()});

    void* guarded = mmap(nullptr, kPage, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guarded == MAP_FAILED) return kSkipExitCode;
    iovecs[0].length -= kPage;
    std::vector<mooncake_ext_iovec> a_iovecs;
    a_iovecs.reserve(iovecs.size());
    a_iovecs.push_back(iovecs[0]);
    a_iovecs.push_back({guarded, kPage});
    for (size_t index = 1; index < sizes.size(); ++index) {
        a_iovecs.push_back(iovecs[index]);
    }

    char path[] = "/tmp/mooncake_dfe_neighbor_success.XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) {
        munmap(guarded, kPage);
        return 1;
    }
    unlink(path);
    if (ftruncate(fd, static_cast<off_t>(object_b_offset +
                                           kNeighborSize)) != 0) {
        close(fd);
        munmap(guarded, kPage);
        return 1;
    }

    mooncake_ext_io_request requests[2]{};
    requests[0].fd = fd;
    requests[0].offset = 0;
    requests[0].total_size = object_a_size;
    requests[0].op = MOONCAKE_EXT_IO_WRITE;
    requests[0].mergeable = 1;
    requests[0].iovecs = a_iovecs.data();
    requests[0].iovec_count = a_iovecs.size();
    requests[1].fd = fd;
    requests[1].offset = object_b_offset;
    requests[1].total_size = kNeighborSize;
    requests[1].op = MOONCAKE_EXT_IO_WRITE;
    requests[1].mergeable = 1;
    requests[1].iovecs = &iovecs.back();
    requests[1].iovec_count = 1;
    mooncake_ext_io_result results[2]{};
    const int call_status =
        extension.io_batch(extension.user_data, requests, results, 2);
    close(fd);
    munmap(guarded, kPage);

    if (call_status != kOk) return 1;
    if (results[0].status != MOONCAKE_EXT_STATUS_IO_ERROR ||
        results[0].bytes_done != 0 || results[0].error_code != EFAULT) {
        std::fprintf(stderr,
                     "neighbor test: failed request status=%d errno=%d "
                     "bytes=%llu\n",
                     results[0].status, results[0].error_code,
                     static_cast<unsigned long long>(results[0].bytes_done));
        return 1;
    }
    if (results[1].status != kOk || results[1].bytes_done != kNeighborSize) {
        std::fprintf(stderr,
                     "neighbor test: successful request status=%d bytes=%llu\n",
                     results[1].status,
                     static_cast<unsigned long long>(results[1].bytes_done));
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <libmooncake_dfe.so.1>\n", argv[0]);
        return 2;
    }
    setenv("MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT", "524288", 1);
    // Read merging is off by default; enable it before the provider caches the
    // flag so the read case exercises the merge path (and the write-only iovec
    // guard no longer applying to reads).
    setenv("MOONCAKE_DFS_BATCH_READ_MERGE_ENABLED", "1", 1);
    Provider provider = LoadProvider(argv[1]);
    if (provider.handle == nullptr || provider.extension.io_batch == nullptr) {
        return 1;
    }

    char path[] = "/tmp/mooncake_dfe_io_batch_test.XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) return 1;
    unlink(path);
    const size_t file_size = static_cast<size_t>(kWriteSize + kAlignment);
    if (ftruncate(fd, static_cast<off_t>(file_size)) != 0) {
        close(fd);
        return 1;
    }

    const bool write_ok = CheckWriteSplit(provider.extension, fd);
    const bool executor_ok = CheckAdapterExecutor(provider.extension, fd);
    const bool single_read_ok =
        CheckSingleReadIovecChunking(provider.extension, fd);
    const bool merged_read_ok = CheckReadMerging(provider.extension, fd);
    close(fd);
    const int failure = CheckCrossRunFailure(provider.extension);
    const int early_failure = CheckEarlyRunFailure(provider.extension);
    const int neighbor = CheckNeighborSuccess(provider.extension);
    if (!write_ok || !executor_ok || !single_read_ok || !merged_read_ok ||
        failure == 1 || early_failure == 1 || neighbor == 1) {
        return 1;
    }
    if (failure == kSkipExitCode || early_failure == kSkipExitCode ||
        neighbor == kSkipExitCode) {
        std::fprintf(stderr,
                     "SKIP: some failure-injection cases did not run\n");
        return kSkipExitCode;
    }
    std::printf("PASS: ABI-level DFE I/O checks\n");
    return 0;
}

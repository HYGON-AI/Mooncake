/**
 * @file dfe_io_batch_test.cpp
 * @brief ABI-level smoke test for the private DFE I/O planner.
 *
 * This test loads the provider that CMake built, submits real ABI requests, and
 * verifies data rather than reimplementing the planner. In particular, the write
 * request uses several iovecs and crosses both the batch boundary and the 4 MiB
 * run cap, so a bad pointer offset or contribution split is observable.
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ext/mooncake_private_ext_abi.h"

namespace {

using GetExtension = int (*)(mooncake_dfe_ext*);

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

bool CheckWriteSplit(const mooncake_dfe_ext& extension, int fd) {
    const std::vector<size_t> sizes = {3 * kMiB, 2 * kMiB, 5 * kMiB};
    std::vector<std::vector<char>> buffers;
    std::vector<mooncake_ext_iovec> iovecs;
    buffers.reserve(sizes.size());
    iovecs.reserve(sizes.size());
    for (size_t index = 0; index < sizes.size(); ++index) {
        buffers.emplace_back(sizes[index], static_cast<char>('A' + index));
        iovecs.push_back({buffers.back().data(), buffers.back().size()});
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
    size_t offset = 0;
    for (size_t index = 0; index < buffers.size(); ++index) {
        if (!std::equal(buffers[index].begin(), buffers[index].end(),
                        actual.begin() + offset)) {
            std::fprintf(stderr, "split write data mismatch in iovec %zu\n", index);
            return false;
        }
        offset += buffers[index].size();
    }
    return true;
}

bool CheckReadIovecChunking(const mooncake_dfe_ext& extension, int fd) {
    constexpr size_t kIovecCount = 1025;
    constexpr size_t kChunk = 4096;
    std::vector<std::vector<char>> buffers(kIovecCount,
                                           std::vector<char>(kChunk));
    std::vector<mooncake_ext_iovec> iovecs;
    iovecs.reserve(kIovecCount);
    for (auto& buffer : buffers) iovecs.push_back({buffer.data(), buffer.size()});

    mooncake_ext_io_request request{};
    request.fd = fd;
    request.total_size = kIovecCount * kChunk;
    request.op = MOONCAKE_EXT_IO_READ;
    request.mergeable = 1;
    request.iovecs = iovecs.data();
    request.iovec_count = iovecs.size();
    mooncake_ext_io_result result{};
    if (extension.io_batch(extension.user_data, &request, &result, 1) != kOk ||
        result.status != kOk || result.bytes_done != request.total_size) {
        std::fprintf(stderr, "read iovec chunking failed: status=%d bytes=%llu\n",
                     result.status,
                     static_cast<unsigned long long>(result.bytes_done));
        return false;
    }
    return true;
}

// Writes 10 MiB across several runs while the file-size limit stops the write
// partway, so one run succeeds and a later run fails with EFBIG. The whole
// request must be reported as failed with bytes_done == 0: a caller commits an
// object only on success, so a partially written multi-run object must never
// look like a complete one.
bool CheckCrossRunFailure(const mooncake_dfe_ext& extension) {
    char path[] = "/tmp/mooncake_dfe_failure_test.XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) return false;
    unlink(path);

    // The limit must cap the *extended* size, so the file starts empty. 4 MiB
    // is exactly the first run, which then fits; the next run extends past it.
    struct sigaction ignore {};
    struct sigaction previous_action {};
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGXFSZ, &ignore, &previous_action) != 0) {
        close(fd);
        return false;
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
    for (size_t index = 0; index < sizes.size(); ++index) {
        buffers.emplace_back(sizes[index], static_cast<char>('A' + index));
        iovecs.push_back({buffers.back().data(), buffers.back().size()});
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
    // The scenario is only meaningful if a leading run actually reached the file
    // before the limit stopped a later one. Capture the size for that check.
    struct stat file_stat {};
    const bool have_stat = fstat(fd, &file_stat) == 0;

    if (have_limit) setrlimit(RLIMIT_FSIZE, &previous_limit);
    sigaction(SIGXFSZ, &previous_action, nullptr);
    close(fd);

    if (!limit_set) {
        // The environment refused the limit; without it the write would succeed
        // and there is nothing to assert. Report rather than fail the suite.
        std::fprintf(stderr,
                     "skip: RLIMIT_FSIZE injection unavailable, "
                     "cross-run failure not exercised\n");
        return true;
    }
    if (call_status != kOk) {
        std::fprintf(stderr, "cross-run failure: io_batch returned %d\n",
                     call_status);
        return false;
    }
    if (result.status == kOk) {
        std::fprintf(stderr,
                     "cross-run failure: partial write reported success\n");
        return false;
    }
    if (result.bytes_done != 0) {
        std::fprintf(stderr,
                     "cross-run failure: failed request reported bytes_done=%llu\n",
                     static_cast<unsigned long long>(result.bytes_done));
        return false;
    }
    // Guard against a weakened test: if nothing reached the file, the write
    // failed before any run succeeded, which does not exercise "one run wrote,
    // a later run failed". Require a partial write strictly between empty and
    // the full length.
    if (have_stat &&
        (file_stat.st_size <= 0 ||
         static_cast<uint64_t>(file_stat.st_size) >= kWriteSize)) {
        std::fprintf(stderr,
                     "cross-run failure: expected a partial write, got size=%lld\n",
                     static_cast<long long>(file_stat.st_size));
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <libmooncake_dfe.so.1>\n", argv[0]);
        return 2;
    }
    setenv("MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT", "524288", 1);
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
    const bool read_ok = CheckReadIovecChunking(provider.extension, fd);
    close(fd);
    const bool failure_ok = CheckCrossRunFailure(provider.extension);
    if (!write_ok || !read_ok || !failure_ok) return 1;
    std::printf("PASS: ABI-level DFE I/O checks\n");
    return 0;
}

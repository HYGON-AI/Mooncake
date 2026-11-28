#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>

#include "client_service.h"
#include "embedded_master.h"
#include "real_client.h"
#include "storage/distributed/dfs_root_identity.h"

namespace mooncake {
namespace {

class DfsConfigTest : public ::testing::Test {
   protected:
    void SetUp() override {
        char name[] = "/tmp/mooncake-master-dfs-XXXXXX";
        auto* dir = ::mkdtemp(name);
        ASSERT_NE(dir, nullptr);
        root_ = dir;
        SetEnv("MC_NOF_BACKEND", "none");
        SetEnv("MOONCAKE_DFS_FS_ADAPTER", "posix");
        SetEnv("MOONCAKE_DFS_ALLOCATOR_TYPE", "bucket");
        SetEnv("MOONCAKE_DFS_BUCKET_CAPACITY", "1048576");
        SetEnv("MOONCAKE_DFS_MAX_BUCKET_COUNT", "16");
        SetEnv("MOONCAKE_DFS_READY_BUCKET_COUNT", "0");
        SetEnv("MOONCAKE_DFS_EVICTION_ENABLED", "0");
        SetEnv("MOONCAKE_DFS_SINGLE_TENANT", "true");
    }
    void TearDown() override {
        for (const auto& [name, value] : original_) {
            if (value)
                ::setenv(name.c_str(), value->c_str(), 1);
            else
                ::unsetenv(name.c_str());
        }
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }
    void SetEnv(const std::string& name, const std::string& value) {
        if (!original_.contains(name)) {
            const char* old = ::getenv(name.c_str());
            original_[name] =
                old ? std::optional<std::string>(old) : std::nullopt;
        }
        ::setenv(name.c_str(), value.c_str(), 1);
    }
    void Configure(const std::string& root, const std::string& alignment) {
        std::filesystem::create_directories(root);
        SetEnv("MOONCAKE_ENABLE_DFS", "1");
        SetEnv("MOONCAKE_DFS_ROOT_DIR", root);
        SetEnv("MOONCAKE_DFS_ALIGNMENT", alignment);
    }
    std::optional<std::shared_ptr<Client>> Create(const EmbeddedMaster& master,
                                                  const DfsOptions& options) {
        return Client::Create("127.0.0.1:1", "", "rpc_only", std::nullopt,
                              master.master_address(), nullptr, {}, "default",
                              nullptr, "", options);
    }
    std::string root_;
    std::unordered_map<std::string, std::optional<std::string>> original_;
};

TEST_F(DfsConfigTest, L3OnlyIgnoresDistributedLocalSelection) {
    SetEnv("MOONCAKE_ENABLE_DFS", "0");
    EmbeddedMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
    DfsOptions local;
    local.storage_backend_type = StorageBackendType::kDistributed;
    local.storage.fsdir = root_ + "/unrelated";
    auto client = Create(master, local);
    ASSERT_TRUE(client.has_value());
    EXPECT_FALSE((*client)->GetMasterDfsOptions().has_value());
    EXPECT_FALSE(std::filesystem::exists(root_ + "/unrelated"));
}

TEST_F(DfsConfigTest, DisabledDfsWithOffloadFlagKeepsL3Only) {
    SetEnv("MOONCAKE_ENABLE_DFS", "0");
    EmbeddedMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
    DfsOptions options;
    options.storage_backend_type = StorageBackendType::kDistributed;
    options.storage.fsdir = root_ + "/unrelated";
    options.local_buffer_size = 16 * 1024 * 1024;
    options.unified_buffer_size = 0;
    auto client = RealClient::create();
    ASSERT_TRUE(client->setup_internal(
        "127.0.0.1", "P2PHANDSHAKE", 16 * 1024 * 1024, 16 * 1024 * 1024, "tcp",
        "", master.master_address(), nullptr, "", 0, true, true,
        root_ + "/offload", "default", false, 0, false, false, "", options));
    const std::string value(4096, 'M');
    ASSERT_EQ(client->put("l3-with-disabled-dfs", value), 0);
    std::string output(value.size(), '\0');
    ASSERT_EQ(client->register_buffer(output.data(), output.size()), 0);
    EXPECT_EQ(
        client->get_into("l3-with-disabled-dfs", output.data(), output.size()),
        static_cast<int64_t>(output.size()));
    EXPECT_EQ(output, value);
    EXPECT_EQ(client->unregister_buffer(output.data()), 0);
    EXPECT_FALSE(std::filesystem::exists(root_ + "/unrelated"));
    EXPECT_FALSE(std::filesystem::exists(root_ + "/offload"));
}

TEST_F(DfsConfigTest, TwoMastersBindIsolatedSnapshotsDespiteLocalConflict) {
    const auto root_a = root_ + "/a";
    const auto root_b = root_ + "/b";
    Configure(root_a, "4096");
    EmbeddedMaster master_a;
    ASSERT_TRUE(master_a.Start(InProcMasterConfigBuilder().build()));
    Configure(root_b, "8192");
    EmbeddedMaster master_b;
    ASSERT_TRUE(master_b.Start(InProcMasterConfigBuilder().build()));

    DfsOptions local;
    local.storage_backend_type = StorageBackendType::kBucket;
    local.storage.fsdir = root_ + "/wrong";
    local.storage.fs_adapter_type = "s3";
    local.storage.allocator_type = DfsAllocatorType::SHARD;
    local.storage.alignment = 512;
    local.storage.bucket_capacity = 512;
    local.dfs_batch_timeout_fixed_ms = 321;
    local.storage.batch_timeout_fixed_ms = 999;
    local.use_master_dfs_root_dir = false;
    // In-process Master RPC reads process env at query time.
    Configure(root_a, "4096");
    auto a = Create(master_a, local);
    ASSERT_TRUE(a.has_value());
    Configure(root_b, "8192");
    auto b = Create(master_b, local);
    ASSERT_TRUE(b.has_value());
    ASSERT_TRUE((*a)->GetMasterDfsOptions());
    ASSERT_TRUE((*b)->GetMasterDfsOptions());
    const auto& sa = *(*a)->GetMasterDfsOptions();
    const auto& sb = *(*b)->GetMasterDfsOptions();
    EXPECT_EQ(sa.storage.fsdir, root_a);
    EXPECT_EQ(sb.storage.fsdir, root_b);
    EXPECT_EQ(sa.storage.fs_adapter_type, "posix");
    EXPECT_EQ(sb.storage.allocator_type, DfsAllocatorType::BUCKET);
    EXPECT_EQ(sa.storage.alignment, 4096);
    EXPECT_EQ(sb.storage.alignment, 8192);
    EXPECT_EQ(sa.storage.batch_timeout_fixed_ms, 999);
    EXPECT_EQ(sb.storage.batch_timeout_fixed_ms, 999);
    EXPECT_EQ((*a)->GetDfsWriteAlignment(), 4096);
    EXPECT_EQ((*b)->GetDfsWriteAlignment(), 8192);
    EXPECT_FALSE(sa.root_identity.empty());
    EXPECT_NE(sa.root_identity, sb.root_identity);
    EXPECT_FALSE(std::filesystem::exists(root_ + "/wrong"));

    local.descriptor_root_dir = root_b;
    local.storage.fsdir = root_ + "/wrong";
    Configure(root_a, "4096");
    EXPECT_FALSE(Create(master_a, local).has_value());
}

TEST_F(DfsConfigTest,
       ExplicitMappingRejectsMissingOrWrongGuardWithoutModification) {
    const auto root = root_ + "/master";
    const auto mount = root_ + "/local";
    Configure(root, "4096");
    EmbeddedMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
    std::filesystem::create_directories(mount);
    const auto guard = std::filesystem::path(mount) / kDfsRootIdentityFileName;
    const std::string wrong = "not-the-master-identity\n";
    {
        std::ofstream out(guard, std::ios::binary);
        out << wrong;
    }
    DfsOptions local;
    local.storage_backend_type = StorageBackendType::kDistributed;
    local.descriptor_root_dir = root;
    local.storage.fsdir = mount;
    local.unified_buffer_size = 0;
    auto client = RealClient::create();
    auto result = client->setup_internal(
        "127.0.0.1", "P2PHANDSHAKE", 0, 0, "tcp", "", master.master_address(),
        nullptr, "", 0, false, false, "", "default", false, 0, false, false, "",
        local);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::INVALID_PARAMS);
    std::ifstream in(guard, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), wrong);
    size_t entries = 0;
    for (const auto& entry : std::filesystem::directory_iterator(mount)) {
        (void)entry;
        ++entries;
    }
    EXPECT_EQ(entries, 1);

    client.reset();
    ASSERT_TRUE(std::filesystem::remove(guard));
    auto missing_guard_client = RealClient::create();
    auto missing_guard_result = missing_guard_client->setup_internal(
        "127.0.0.1", "P2PHANDSHAKE", 0, 0, "tcp", "", master.master_address(),
        nullptr, "", 0, false, false, "", "default", false, 0, false, false, "",
        local);
    ASSERT_FALSE(missing_guard_result.has_value());
    EXPECT_EQ(missing_guard_result.error(), ErrorCode::INVALID_PARAMS);
    EXPECT_TRUE(std::filesystem::is_empty(mount));
}

// The embedded Master reads process env at RPC time, so change these fields
// after its valid initialization to exercise Client-side response validation.
TEST_F(DfsConfigTest, RejectsInvalidLayoutAndMissingMasterIdentity) {
    const auto root = root_ + "/invalid";
    Configure(root, "4096");
    EmbeddedMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
    DfsOptions local;
    SetEnv("MOONCAKE_DFS_ALIGNMENT", "3");
    EXPECT_FALSE(Create(master, local).has_value());
    SetEnv("MOONCAKE_DFS_ALIGNMENT", "4096");
    SetEnv("MOONCAKE_DFS_ALLOCATOR_TYPE", "shard");
    EXPECT_FALSE(Create(master, local).has_value());

    SetEnv("MOONCAKE_ENABLE_DFS", "0");
    SetEnv("MOONCAKE_DFS_ALLOCATOR_TYPE", "bucket");
    EmbeddedMaster l3_master;
    ASSERT_TRUE(l3_master.Start(InProcMasterConfigBuilder().build()));
    SetEnv("MOONCAKE_ENABLE_DFS", "1");
    EXPECT_FALSE(Create(l3_master, local).has_value());
}

TEST_F(DfsConfigTest, RealClientWritesAndReadsMasterConfiguredDfs) {
    const auto root = root_ + "/io";
    Configure(root, "4096");
    EmbeddedMaster master;
    ASSERT_TRUE(master.Start(
        InProcMasterConfigBuilder().set_default_kv_lease_ttl(1000).build()));
    DfsOptions local;
    local.storage_backend_type = StorageBackendType::kDistributed;
    local.storage.fsdir = root_ + "/wrong";
    local.storage.fs_adapter_type = "s3";
    local.storage.allocator_type = DfsAllocatorType::SHARD;
    local.storage.alignment = 512;
    local.local_buffer_size = 16 * 1024 * 1024;
    local.unified_buffer_size = 0;
    auto client = RealClient::create();
    auto setup = client->setup_internal(
        "127.0.0.1", "P2PHANDSHAKE", 0, 16 * 1024 * 1024, "tcp", "",
        master.master_address(), nullptr, "", 0, false, false, "", "default",
        false, 0, false, false, "", local);
    ASSERT_TRUE(setup.has_value());

    std::string value(65573, '\0');
    for (size_t i = 0; i < value.size(); ++i)
        value[i] = static_cast<char>((i * 17) % 251);
    ReplicateConfig config;
    config.replica_num = 0;
    config.dfs_replica_num = 1;
    ASSERT_EQ(client->put("master-config-io", value, config), 0);
    auto replicas = client->get_replica_desc("master-config-io");
    ASSERT_EQ(replicas.size(), 1);
    ASSERT_TRUE(replicas[0].is_dfs_replica());
    EXPECT_TRUE(
        replicas[0].get_dfs_descriptor().file_path.starts_with(root + "/"));
    std::string output(value.size(), '\0');
    ASSERT_EQ(client->register_buffer(output.data(), output.size()), 0);
    EXPECT_EQ(
        client->get_into("master-config-io", output.data(), output.size()),
        static_cast<int64_t>(output.size()));
    EXPECT_EQ(output, value);
    EXPECT_EQ(client->unregister_buffer(output.data()), 0);
    EXPECT_FALSE(std::filesystem::exists(root_ + "/wrong"));
}

TEST_F(DfsConfigTest, MasterDfsDoesNotReplaceSelectedLocalBucket) {
    const auto dfs_root = root_ + "/dfs";
    const auto local_root = root_ + "/local-bucket";
    Configure(dfs_root, "4096");
    std::filesystem::create_directories(local_root);
    SetEnv("MOONCAKE_OFFLOAD_BUCKET_KEYS_LIMIT", "1");
    EmbeddedMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder()
                                 .set_enable_offload(true)
                                 .set_default_kv_lease_ttl(1000)
                                 .build()));
    DfsOptions options;
    options.storage_backend_type = StorageBackendType::kBucket;
    options.local_buffer_size = 16 * 1024 * 1024;
    options.unified_buffer_size = 0;
    auto probe = Create(master, options);
    ASSERT_TRUE(probe.has_value());
    ASSERT_TRUE((*probe)->GetMasterDfsOptions().has_value());
    EXPECT_EQ((*probe)->GetMasterDfsOptions()->storage.fsdir, dfs_root);
    probe.reset();

    auto client = RealClient::create();
    auto setup = client->setup_internal(
        "127.0.0.1", "P2PHANDSHAKE", 16 * 1024 * 1024, 16 * 1024 * 1024, "tcp",
        "", master.master_address(), nullptr, "", 0, true, true, local_root,
        "default", false, 0, false, false, "", options);
    ASSERT_TRUE(setup.has_value());
    const std::string value(4096, 'S');
    ReplicateConfig replication;
    replication.replica_num = 1;
    replication.dfs_replica_num = 0;
    ASSERT_EQ(client->put("local-bucket-with-master-dfs", value, replication),
              0);
    bool local_disk_ready = false;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    do {
        for (const auto& replica :
             client->get_replica_desc("local-bucket-with-master-dfs")) {
            if (replica.is_local_disk_replica() &&
                replica.status == ReplicaStatus::COMPLETE) {
                local_disk_ready = true;
            }
        }
        if (!local_disk_ready)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    } while (!local_disk_ready && std::chrono::steady_clock::now() < deadline);
    ASSERT_TRUE(local_disk_ready)
        << "Master did not report a local disk replica";
    bool local_file = false;
    for (const auto& entry :
         std::filesystem::recursive_directory_iterator(local_root)) {
        if (entry.is_regular_file()) local_file = true;
    }
    EXPECT_TRUE(local_file);
}

}  // namespace
}  // namespace mooncake

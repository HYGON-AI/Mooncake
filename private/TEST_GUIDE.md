# 私有扩展（DFE / AHE）测试指导

> 适用版本：ABI DFE v5、AHE v1。本文所有命令均以
> `/stortest/wangrui_space/HYGON-AI/mooncake-das` 为仓库根目录。

## 0. 前置准备

```bash
cd /stortest/wangrui_space/HYGON-AI/mooncake-das

# 1) 公有侧编译（含契约测试）
GOPROXY='https://goproxy.cn,https://goproxy.io,direct' \
  bash scripts/variant_build.sh --shca --hip --etcd --skip-deps

# 2) 打开单元测试开关（variant_build.sh 默认 BUILD_UNIT_TESTS=OFF）
cmake -S . -B build -DBUILD_UNIT_TESTS=ON
cmake --build build -j"$(nproc)"

# 3) 私有 provider 打包（默认 DFE + AHE，并自动跑发布验证）
bash private/package_private_ext.sh
# 产物：private/dist/{libmooncake_dfe.so.1, libmooncake_ahe.so.1, mc_copy_kernel.co}
```

> 每次重跑 `variant_build.sh` 都会把 `BUILD_UNIT_TESTS` 重置为 `OFF`，
> 需要再执行一次上面的 `cmake -S . -B build -DBUILD_UNIT_TESTS=ON`。
> 测试二进制位于 `build/mooncake-store/tests/`。

安装内部 wheel 后，Mooncake 从包内的 `mooncake/plugins/` 加载扩展。
设置 `MOONCAKE_ENABLE_EXT=0` 可关闭两个 provider。

### DFS 批次对齐参数的进程侧配置

`MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT` 由 `libmooncake_dfe.so.1` 在各进程
中分别读取，不是 master 下发给 client 的动态参数。使用默认值以外的配置时，
**建议 master 和所有 client 设置相同的值，以获得预期的对齐收益**：

```bash
# master 和每个 client 都设置，例如：
export MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT=524288
```

- master 使用该值决定 bucket 内批次起始 offset 是否对齐；
- client 使用该值决定写入聚合超过 4 MiB 时的切分边界；
- 环境变量在每个进程内首次使用时解析并缓存，运行中修改环境变量不会影响
  已启动的进程，修改后需要重启对应进程；
- 未设置时两侧都使用默认值 `524288`（512 KiB）；
- 设置为 `0` 时，master 关闭 bucket placement 的批次边界，client 关闭
  写入 run 的边界切分，但 client 仍保留 4 MiB 的单 run 上限；`0` 不是完整
  恢复旧版 I/O 行为的开关。若要恢复紧凑 bucket 布局，master 设置为 `0` 即可；
  若要同时关闭 client 的边界切分，则 client 也设置为 `0`；
- master 与 client 使用不同的非零值时，功能仍然正确，但写入切分边界
  与 bucket 放置边界不一致，可能损失预期的对齐收益。bucket 物理布局只由
  master 的配置决定；

> 私有库**自身不打任何日志**（避免泄露）。效果通过"加载状态日志 + 行为差异 +
> 性能"三类证据判断。

---

## 1. 第一层：包自检（不启动服务，1 分钟）

```bash
cd private/dist
bash ./verify_release.sh
bash ./check_environment.sh
```

期望结尾：

```
[6] ABI 握手冒烟（dlopen + 入口调用）
  [ OK ] mooncake_dfe_extension_get 握手成功
  [ OK ] mooncake_ahe_extension_get 握手成功
RESULT: PASS
```

失败对照：

| 输出 | 原因 | 处理 |
|---|---|---|
| `缺少 libmooncake_dfe.so.1` | 当前目录不是 dist | `cd private/dist` 后再跑 |
| `ABI 握手返回 2` | 私有 .so 与公有 ABI 头/版本不一致（INVALID_ARGUMENT） | 重编私有库 |
| `加载失败 ... galaxyhip` | 目标机缺 DTK | 检查 `/opt/dtk/hip/lib`、`LD_LIBRARY_PATH` |
| `RESULT: FAIL` | 按上方逐项修复 | — |

---

## 1.1 私有 DFE 自测

`package_private_ext.sh` 在构建 DFE 后会自动运行两个私有测试：

- `dfe_run_planner_test`：覆盖 4 MiB 上限、绝对 batch boundary、跨 run
  字节归属、读侧 iovec 合并和异常输入终止；
- `dfe_io_batch_test`：通过真实 DFE ABI 验证 provider-owned I/O、executor run 回调的多 run
  切分，以及单请求超过 1024 个 iovec 的读侧内部分块和相邻请求合并后的读侧分块。

手动运行：

```bash
cd private/build
ctest --output-on-failure
```

---

## 2. 第二层：公有契约测试（不依赖真实 .so）

```bash
ctest --test-dir build --output-on-failure -R "extension_loader"
```

两个 CTest 测试项合计覆盖 4 个场景。

| 用例 | 验证点 |
|---|---|
| `Loaded` | fake provider 全部回调（io_batch / align / fd / mtime / buffer_policy）契约 |
| `Absent` | 包内没有 provider，即使环境残留旧路径也走兜底 |
| `Disabled` | `MOONCAKE_ENABLE_EXT=0` → 不加载 |
| `AbiMismatch` | provider 返回 ABI 错误 → 安全降级、不崩溃 |

这一步与真实 `.so` 无关；即使没打私有包也应通过。

---

## 3. 第三层：无 .so 基线（降级正确性）

```bash
MOONCAKE_ENABLE_EXT=0 ctest --test-dir build --output-on-failure \
      -R "dfs_immutable_bucket|file_storage|distributed_storage_config"
```

通过标准：全部 PASS。这些用例覆盖读合并回落、写逐对象 `pwrite`、bucket
分配不推进对齐等基线行为。

---

## 4. 第四层：有 .so 私有路径（功能一致性）

默认对齐（512K）下现在可以直接跑：分配器不再盲信 provider 的 `fits`，
而是自己按桶几何计算起点和容量，`ConcurrentFreeAndUpdateAccessAreSafe`
与 `ConcurrentAllocateProducesDisjointRegions` 在 4 MiB 桶上都能通过，并新增
了 `DefaultAlignmentPacksPastHalfAndCrossesBuckets` 覆盖“写过半、跨桶”。

只有断言**精确紧凑偏移**（0/4096/8192…）的用例仍需关掉对齐：

共享库构建的测试使用 `build/mooncake-store/src/libmooncake_store.so`。
把真实 DFE 插件放到它旁边的 `plugins/`，以复现 wheel 内的相对布局。

```bash
mkdir -p build/mooncake-store/src/plugins
install -m 0644 private/dist/libmooncake_dfe.so.1 build/mooncake-store/src/plugins/
# 先按默认对齐跑一遍（含跨桶回归）：
ctest --test-dir build --output-on-failure \
      -R "dfs_immutable_bucket|file_storage|distributed_storage_config"
# 再关掉对齐跑紧凑布局一致性：
export MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT=0
ctest --test-dir build --output-on-failure \
      -R "dfs_immutable_bucket|file_storage|distributed_storage_config"
```

通过标准：与第三层结果一致（数量、通过率相同）。
一致性即证明"有/无私有实现，功能正确性不变"。

`BatchReadIssuesOneReadPerObjectWhenMergingOff` 校验"每个对象一次 adapter 读"。读合并默认关闭，
provider 按与公共 `TryParseBool` 相同的规则解析 `MOONCAKE_DFS_BATCH_READ_MERGE_ENABLED`：只有
大小写不敏感的 `1`/`true`/`yes`/`on`/`enable` 才打开，不设或其余取值都保持关闭。因此 provider
加载但未开启合并时该用例照常运行；只有在**已加载 provider 且开启了读合并**时才自动 `SKIP`。

用例在第三个对象前留了空隙（`allocator_->Allocate("merged_task_spacer", ...)`），所以即使开启
合并，前两个对象最多合成一个 run，第三个必然独立，调用次数会从 3 降到 2——契约仍然不成立，
这就是跳过条件必须覆盖合并开关的原因。用 `MOONCAKE_DFS_BATCH_READ_MERGE_ENABLED=0` 可回到
逐对象基线。

注意 ctest 不会把 provider 的 `LOG(INFO)` 转发到测试输出，也不能只靠用例通过来断言 executor
已加载；需要 `dfe_provider=loaded` 证据时，按 4.0 末尾说明直接运行测试二进制并收集日志。

### 4.1 已知失败基线（与私有化无关）

以下用例在**无 `.so` 时同样失败**，属于本机既有问题，不参与"有/无一致性"判定：

| 套件 | 用例 |
|---|---|
| `file_storage_test` | `RemoveAllOrdinarySsdReclaimedAtWatermark`、`RemoveAllReclaimsOrdinaryFileBesideManagedFiles`、`RemoveAllReclaimsOrdinaryFileAfterProtectedPrefix`（走 `file_per_key_dir`/`managed_ssd`，不经过 DFE；`StoredFileBytes` 统计为 0） |
| `dfs_immutable_bucket_client_test` | `UpsertKeepsSynchronousDfsSemantics`、`BatchUpsertKeepsSynchronousDfsSemantics`、`StaleDfsReadRetryAllowsExistenceFilteredDfs`、`DfsBucketEpochClientTest.HealthyRestartRefreshesOnlyUnchangedReadViews` |

以下用例在 provider 加载时也会运行，并经过公共 adapter executor；不再因 provider
加载而自动 `SKIP`：

| 套件 | 用例 |
|---|---|
| `DfsImmutableBucketClientTest` | `UpsertReturnsAfterWriteAndFailureRevokes`、`DfsOnlyObjectsLiveAndDieWithTheirBucket` |
| `DfsBucketClientSlotTimeoutTest` | `SlotTimeoutKeepsMemoryReplicasForUnsubmittedChunks` |
| `DfsBucketClientTest` | `ChecksumReusesDfsD2hBeforeMemoryPublication`、`BatchIoFailureRevokesAllKeysInBatch`、`BatchPutDeadlineKeepsMemoryAndLateDfsWriteIsRevoked`、`DuplicateKeyTimeoutKeepsEveryBufferAlive`、`FailedBoundedAsyncWriteKeepsMemoryReplica`、`ServiceMetricsAsyncWriteMovesFromPendingToPhysicalOutcome`、`ServiceMetricsDeadlineSettlesBlockedWriteAndIgnoresLateResult`、`ServiceMetricsSynchronousDualWriteReportsPhysicalPartialOutcome` |
| `DfsBucketDirectWriteTest` | `WritesThroughDirectHandleAndReadsBack` |

第 4 层测试进程不会把 provider 的 `LOG(INFO)` 自动显示在 ctest 输出中；因此不能仅凭 ctest
通过断言 executor 已加载。应在服务日志中确认 `dfe_provider=loaded`；若测试进程无法取得
服务日志，则应直接运行测试二进制并收集日志。POSIX 指标应通过客户端 `/metrics` 或
`get_client_metrics()` 单独核对。

### 4.2 验证 512K 对齐生效（已并入发布门禁）

对齐只在桶几何兼容时启用（`capacity % alignment == 0` 且 `alignment <= capacity`），
测试桶（4 KiB / 1 MiB）不具代表性，因此该项不在单测里验证。

`verify_release.sh` 的 `[7] DFE 批放置策略冒烟` 已自动覆盖：

- 以 4 GiB 桶 + 4096 起始偏移询问 provider，断言 `alignment > 0` 且
  `out_offset` 等于上报的对齐值（默认即 524288）；
- 设 `MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT=0` 再询问，断言回到紧凑布局
  （`out_offset == 4096`、`alignment == 0`）。

```bash
cd private/dist && ./verify_release.sh
# 期望:
# [7] DFE 批放置策略冒烟（生产尺寸桶）
#   [ OK ] 对齐生效: offset=524288 alignment=524288
#   [ OK ] 对齐可关闭并回到紧凑布局
```

若要在真实服务上复核，可用 4 GiB 桶启动 master，写两个小对象后对比
`MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT` 默认与 `=0` 时的对象起始偏移。

> 实测记录（2026-11-26，DTK 环境）：`offset=524288 alignment=524288`；
> `MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT=0` 时 `offset=4096 alignment=0`。

---

## 5. 第五层：服务级冒烟与日志确认

按[打包说明](../plugins/README.md)安装内部 wheel 后，启动 master 和 client。

### 升级顺序约束（写上下文 / mtime）

master 启动后在 DFS 根目录**原子发布**
`.mooncake_dfs_write_context_capability`（内容
`mooncake-dfs-write-context-v1\n0\n` 或 `...\n1\n`：`1` 表示 master 能在 seal 时刷新桶
mtime；`0` 表示不能）。默认 `bucket_recovery_enabled=false` 时值为 `0`，因此
mtime 跳过和 NoExtendLock 优化都会关闭；发布前需记录与拆分前的性能对比。
client 冷开时读取该文件：

- **新 client**：只有解析到 `1` 才跳过“每次写更新 mtime”；文件缺失、损坏或为
  `0` 时一律保留每次写的 mtime 更新（安全默认，mtime 不会冻结）。
- **旧 client**（不读该文件，如基线 `fe0e9011`）：只要
  `MOONCAKE_DFS_POSIX_WRITE_CONTEXT_ENABLED` 开启且文件系统 ioctl 成功，就跳过
  每次写 mtime，完全依赖 master 在 seal 时刷新。

不安全组合：**不装 DFE 的 master（不在 seal 刷新 mtime）+ 旧 client** → 桶 mtime
冻结在最后一次真实写入。

安全升级顺序：

1. 先升 client：新 client 会读能力文件，面对不装库的 master 自动保留每次写
   mtime，无冻结风险；
2. client 全部升级完成后，再允许 master 不带 DFE 运行；
3. 过渡期若必须让旧 client 对接不装库的 master，在旧 client 上设
   `MOONCAKE_DFS_POSIX_WRITE_CONTEXT_ENABLED=0`，强制走每次写 mtime 的安全兜底。

### 关键日志（glog INFO 级别，默认可见）

| 日志 | 含义 | 期望 |
|---|---|---|
| `dfe_provider=loaded path=.../libmooncake_dfe.so.1` | DFE 加载成功 | master、client 都应有 |
| `ahe_provider=loaded path=.../libmooncake_ahe.so.1` | AHE 加载成功 | client（HIP 环境）应有 |
| `dfe_provider=absent file=libmooncake_dfe.so.1` | 目录里没有 DFE | 未部署时正常 |
| `ahe_provider=absent file=libmooncake_ahe.so.1` | 目录里没有 AHE | CPU-only 环境正常 |
| `dfe_provider=disabled reason=not_enabled` | `MOONCAKE_ENABLE_EXT=0` | 主动关闭时出现 |
| `dfe_provider=disabled reason=abi_mismatch path=... status=...` | ABI 不一致 | **必须重编私有库** |
| `dfe_provider=disabled reason=load_failed path=... detail=...` | 依赖缺失 | 看 `detail`，多为 `ldd` 问题 |
| `dfe_provider=disabled reason=symbol_not_found path=...` | 包不完整/文件被替换 | 重新打包 |
| `ahe_provider=disabled reason=abi_mismatch ...` | AHE 同上 | 重编 |
| `Failed to synchronize a DFS H2D stream during shutdown` | 退出时 stream 同步失败 | 偶发可接受，复现则排查 |

快速过滤：

```bash
grep -E "dfe_provider|ahe_provider" master.log client.log
```

### 一次功能冒烟

1. client `put` 一批对象（建议 ≥ 2 MiB，含多 key），再 `get` 回来比对内容；
2. 检查 master 日志出现 `dfe_provider=loaded`；
3. 客户端写入时观察 bucket 文件布局：`MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT=0`
   与默认值 512K 两次对比（文件内对象起始偏移是否 512K 对齐）。

---

## 6. 效果对照表（同一负载，改环境变量即可 A/B）

| 观测点 | 无 .so / 关闭 | 有 .so | 验证方式 |
|---|---|---|---|
| 读路径 | 多 task 并发读（RunParallel 上限 128 线程，不合并相邻 range） | provider 合并相邻 range + 并行 | 大 batch_get 吞吐、CPU 利用率 |
| 写路径 | 逐对象 `pwrite` | provider run 合并 + 并行 | 批量 put 吞吐、iowait |
| 写 batch 对齐 | 紧凑追加 | 512K 对齐 | bucket 文件内偏移 |
| buffer 准入 | 固定 2 读 / 1 写 chunk | provider 策略 | 高水位告警日志、OOM/复制次数 |
| H2D | 逐 range `hipMemcpyAsync` | scatter kernel（≥32 range） | 批量上卡耗时、`ahe_provider=loaded` |

常用私有侧开关（只对私有库生效，公有树不解析）：

```bash
export MOONCAKE_DFS_BUCKET_BATCH_ALIGNMENT=0        # 退回旧紧凑布局
export MOONCAKE_DFS_BATCH_READ_MERGE_ENABLED=0      # 关闭读合并
export MOONCAKE_DFS_BATCH_READ_THREADS=32           # 读并发上限
export MOONCAKE_DFS_BATCH_READ_STRIDE=2             # 合并读任务交错步长，1 为顺序
```

### 6.1 1209 功能迁入回归

H2D descriptor 复用、分组 kernel 和非对齐向量拷贝保留在 AHE。
公有 wheel 不携带 provider 或 kernel，ABI 为 DFE v5、AHE v1。

在同一 DTK 测试环境完成 `bash private/package_private_ext.sh` 后运行：

```bash
HSA_USERPTR_FOR_PAGED_MEM=0 \
  python3 private/tests/ahe_provider_smoke.py "$PWD/private/dist"
```

AHE 用例覆盖 kernel 入口、descriptor 重用、稀疏尾批次、非对齐源/目标和 DMA 回退。
仍需按第 2–4 层验证公有 loader、无 provider 回退和有 provider 的完整调用链。

---

## 7. 性能对比步骤

1. 固定同一构建产物、同一数据、同一并发，清 page cache 或统一预热；
2. 先设 `MOONCAKE_ENABLE_EXT=0` 启动服务，跑 3 轮取中位数；
3. 取消该变量并重启服务，再跑 3 轮取中位数；
4. 关注：batch_get QPS、put 吞吐、p99 延迟、CPU 使用率、iowait；
5. 预期：有 `.so` 不明显退化；私有路径在批量读/写上应更优。

---

## 8. 验收清单

- [ ] `verify_release.sh` RESULT: PASS
- [ ] `check_environment.sh` RESULT: PASS（目标机）
- [ ] `ctest -R extension_loader` 覆盖的 4 个场景全过
- [ ] 无 `.so` 与有 `.so` 两轮 DFS 相关测试结果一致
- [ ] master/client 日志出现 `dfe_provider=loaded`（HIP 环境另有 `ahe_provider=loaded`）
- [ ] `MOONCAKE_ENABLE_EXT=0` 时两个 provider 都不加载，功能仍正确
- [ ] 冒烟 put/get 内容一致，无 `abi_mismatch` / `load_failed`

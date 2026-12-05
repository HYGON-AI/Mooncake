# 私有扩展发布检查清单 / Private-Extension Release Checklist

本清单同时适用于中文与英文发布评审。任何一项不满足都不得发布私有 `.so`。

This checklist applies to both Chinese and English release reviews. Do not ship
the private `.so` files unless every item passes.

## 1. 构建与 ABI / Build and ABI

- [ ] `cmake -S private -B private/build -DMOONCAKE_ENABLE_AHE=ON` 构建成功。
- [ ] `bash private/package_private_ext.sh` 在 `private/dist` 生成
      `libmooncake_dfe.so.1`；启用 AHE 时同时生成 `libmooncake_ahe.so.1` 与
      `mc_copy_kernel.co`，且三者同目录。
- [ ] 私有库 ABI 版本与公有 `mooncake_private_ext_abi.h` 一致
      （DFE v5、AHE v1）；不一致时公有侧必须安全降级。
- [ ] 写上下文不再跨进程协商：master 不发布 capability 文件，client 不读取；
      是否跳过每次写 mtime 仅由本地适配器类型、私有库加载状态和
      `MOONCAKE_DFS_POSIX_WRITE_CONTEXT_ENABLED` 决定。bucket mtime 不被
      Mooncake 消费。seal 时的 mtime 刷新只在 `bucket_recovery_enabled=true`
      时执行，因为 recovery 关闭时 `FlushDirtyMetadata()` 不做任何文件系统 I/O。
- [ ] 符号收窄：`nm -D --defined-only private/dist/libmooncake_dfe.so.1`
      只暴露 `mooncake_dfe_extension_get`；AHE 同理只暴露
      `mooncake_ahe_extension_get`。
- [ ] `libmooncake_dfe.so.1` 不依赖设备运行时（`ldd` 无 HIP/CUDA）；
      `libmooncake_ahe.so.1` 仅依赖 HIP 运行时。

## 1.1 门禁覆盖边界 / Gate Coverage Gaps

`private/verify_release.sh` 在打包前运行。门禁会**计失败**的项：文件布局、架构、导出符号、
依赖边界、`ldd` 无法解析、ABI 握手、DFE 批放置策略。只**打印不计失败**的项：AHE 的 `RUNPATH`
（缺失或未指向设备运行时目录只告警）和 glibc/GLIBCXX 版本下限（仅打印，不设阈值比对），
这两项需人工判读。另外门禁有三处覆盖不到，发布时需人工确认：

- [ ] **ABI 头与宿主二进制同源**：握手程序编译时用的是工作树里的
      `mooncake-store/include/ext/mooncake_private_ext_abi.h`，宿主二进制却是从
      `BUILD_DIR` 复制的。旧构建目录可能通过握手却带着旧 ABI。打包前用同一
      revision 重新构建 `BUILD_DIR`，或用最终装进 wheel 的宿主实际加载一次插件。
- [ ] **打包机能直接解析 DTK 运行库**：门禁对 AHE 执行 `ldd` 和 `RTLD_NOW` 加载，
      发生在 `scripts/build_wheel.sh` 扩充 `LD_LIBRARY_PATH` 之前，因此打包机必须
      自身能解析 DTK/HIP 运行库；否则失败原因是环境而非产物。
- [ ] **门禁不覆盖真实宿主内的加载**：门禁只隔离验证 provider。确认装好的宿主日志
      出现 `dfe_provider=loaded`（HIP 机器另有 `ahe_provider=loaded`）是独立步骤，
      见 `private/TEST_GUIDE.md`。

## 2. 部署布局 / Deployment Layout

- [ ] master 只需要 `libmooncake_dfe.so.1`；client 需要两个 provider。
- [ ] 安装内部 wheel 后，进程从包内 `mooncake/plugins/` 按固定文件名加载。
- [ ] `MOONCAKE_ENABLE_EXT=0` 可整体关闭两个 provider。
- [ ] `mc_copy_kernel.co` 与 `libmooncake_ahe.so.1` 同目录。

## 3. 无 .so 降级 / Fallback Without Providers

- [ ] 启动日志出现 `dfe_provider=absent`，进程正常提供服务。
- [ ] 读、写、bucket 分配、mapped 分配全部走公有基线，功能正确、仅性能下降。
- [ ] master 无 DFE 时 bucket 使用旧逐 key 布局，且无 mtime ioctl 告警刷屏。
- [ ] client 无 AHE 时逐 range `hipMemcpyAsync` 回退生效。

## 4. 有 .so 冒烟 / Smoke Test With Providers

- [ ] 日志出现 `dfe_provider=loaded path=...`；HIP 环境出现 AHE 加载成功。
- [ ] `io_batch`（读/写）、`align_batch_offset`、`prepare_bucket_write`、
      `seal_bucket`、`buffer_policy` 均被调用且有预期效果。
- [ ] ABI 不匹配（版本或 struct_size 不一致）时安全降级，不崩溃。
- [ ] 性能不低于拆分前的 HYGON-AI 树（记录 baseline benchmark）。

## 5. 保密 / Confidentiality

- [ ] 私有源码、`.so`、`.co` 均未进入公有提交与公有 wheel。
- [ ] 公有树不含私有常量、私有环境变量名与私有日志字符串（执行泄露审计）。
- [ ] 公有 CI 使用 fake provider 验证契约与降级，不包含真实算法。

## 6. 可替换性 / Replaceability

- [ ] DFE 与 AHE 可独立升级、独立回滚；一方 ABI 变化不影响另一方。
- [ ] 升级私有库前已确认公有侧 ABI 版本，不匹配时先升级公有。

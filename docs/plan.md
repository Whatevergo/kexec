# warsaw 上用 kexec-lkm 启动 AuxiliaryOS —— 方案

日期：2026-12-01。状态：设计文档。实施进度见 [progress.md](progress.md)。

## 0. 硬约束

- **禁止刷入/修改任何分区**：不 fastboot flash、不 dd 到 /dev/block、不改 boot/vendor_boot/dtbo。
  一切通过"Android 运行中 insmod 模块 → kexec 跳转"完成；回 Android 只靠重启。
- 被 kexec 的系统也不能写分区：AuxiliaryOS 的 UFS **只读**（`qcom_ufs.readonly=1` 防火墙，见 §4.2），MMC 驱动关闭。
- 设备上有用户正在跑的 DroidVM（crosvm，RSS≈7 GB）。kexec 会终结整个 Android，
  **每次真正执行 kexec 前都要先征得用户同意**，并由用户关掉 VM。

## 1. 设备事实（2026-12-01 实测）

| 项 | 值 |
|---|---|
| 机型 | Redmi warsaw（M332BF），SM8750 "sun"，HyperOS 3 / Android 17 |
| 内核 | 6.6.118-android15-8 GKI，4K 页，VA_BITS=39，3 级页表，MAX_ORDER=10 |
| EL | Linux 在 EL1，Gunyah 在 EL2（`hypervisor` 节点；`kvm-arm.mode=protected` 无效） |
| kexec | `CONFIG_KEXEC/KEXEC_FILE` 均未开；`TRANS_TABLE=y`（因 HIBERNATION=y） |
| 安全特性 | `CFI_CLANG=y`（非 permissive）、SCS、PAC；`MODULE_SIG` 不强制；`KPROBES=y`；`STRICT_DEVMEM` 关但无 /dev/mem |
| root | KernelSU（`u:r:ksu:s0`），insmod 已有先例（gunyah_halt_poll） |
| 导出符号 | `remove_cpu/add_cpu/cpu_hotplug_disable/alloc_contig_range/free_contig_range/register_kprobe/caches_clean_inval_pou` 有 ksymtab；`kallsyms_lookup_name/device_shutdown/syscore_shutdown/kernel_restart_prepare/migrate_to_reboot_cpu/dcache_clean_inval_poc` **无**，需 kprobe 取 `kallsyms_lookup_name` 再解析 |
| GIC | GICv3 + ITS（`msi-controller@0x16040000`）→ LPI 表在 kexec 后仍被硬件引用 |
| 内存 | DT `/memory` 多段，最高到 0xb_ffff_ffff（< 2^36，恒等映射不受 39 位 VA 限制） |
| ramoops | `/reserved-memory/ramoops-region` @0xa3500000 size 4 MiB，console-size=2 MiB、pmsg 2 MiB、无 ecc |
| splash | `cont_splash_region` @0xfc800000 size 0x2b00000；面板 cmd mode、dual-LM DSC（见 [[host-drm-kms-topology-warsaw]]） |
| 其他 VM | `qcrosvm`（高通 OEM/TUI VM，静态 carveout `oem_vm_region`/`trust_ui_vm_region`，no-map） |
| 碎片 | buddyinfo 无 order≥8 空闲块；可用内存紧（VM 在跑） |

## 2. 现有实现调研

| 项目 | 结论 |
|---|---|
| [fabianishere/kexec-mod](https://github.com/fabianishere/kexec-mod) | 结构清晰：内核 kexec_core + arm64 machine_kexec 拷入模块，`/dev/kexec` ioctl + `redir.so` 让原版 kexec-tools 可用。只支持到 4.19/5.x，未处理 CFI、未处理 Gunyah。 |
| [sarabpal-dev/kexec_mod](https://github.com/sarabpal-dev/kexec_mod) | Android 6.1 GKI，Cuttlefish 验证，作者自称"未完全修好"。可借鉴：kprobe 取 `kallsyms_lookup_name`、`no_sanitize("cfi")`、自写 dcache 刷。缺点：IPI 停核后 PSCI 直接 hvc/smc 乱试、页表/MMU 关闭路径粗糙。 |
| [BigfootACA/AuxiliaryOS](https://github.com/BigfootACA/AuxiliaryOS) | 自研内核+用户态。arm64 产物带 Linux Image 头（`ARM\x64`），入口 x0=DTB；有 `sm8750_defconfig`，驱动认 downstream `qcom,sun*` compatible；**已为"被 kexec 进入"设计**：`gic_v3_preserve_boot_tables()` 读 GICR_PROPBASER/PENDBASER 预留继承的 LPI 表；有 ramoops 控制台（读 DT `ramoops` 节点）、gunyah watchdog、downstream splash→simplefb。 |

**结论**：不直接搬上面任一模块，而是**自写一个精简模块 `kexec-lkm`**，思路取自两者：
因为我们的场景比通用 kexec 简单得多，可以省掉 kexec_core 的重定位链表和 trans_pgd。

## 3. kexec-lkm 设计

### 3.1 关键简化：内存"沙盒"直接装载，免重定位

Gunyah 平台上 HLOS 的部分页面在运行期被借给别的 VM / TZ（安全 dma-heap、crosvm guest 内存、mem_buf），
stage-2 已对 HLOS 取消映射。新系统若按 boot DT 的完整 `/memory` 使用内存，碰到这些页会同步外部中止。
无法从 Linux 可靠枚举"哪些页现在被借出"，所以反过来做：

1. 模块先 `drop_caches` + `compact_memory`（用户态做），再按三级策略申请若干 **2 MiB 对齐的大块**
   （目标总量默认 512 MiB；单块 ≤ 64 MiB，块数 ≤ 32）。buddy/CMA 里空闲的页一定是 HLOS 自己的、可访问的。
   1. 向 buddy 要大量 order-10（4 MiB）页，排序后保留物理相邻的最长段，其余退还；
   2. 按 zone 扫描，对自然对齐的块调用导出的 `alloc_contig_range()`；
   3. 回退 `cma_alloc()`（遍历所有 CMA 区）。
   实测三条路结果随内存状态变化很大（VM 关机前后、刚释放大页时），所以都保留。
   - 只尝试**不含大 folio** 的块：本机 mTHP 各档全为 always，迁移大 folio 需要同阶空闲块做目标，
     碎片化时 `alloc_contig_range` 必返回 `-ENOMEM`（`alloc_contig_pages` 不导出且不报原因，已弃用）。
2. 用户态传入的 Image / initramfs / DTB **直接拷进这些块的最终物理位置**，不需要 kexec 的重定位链表。
3. DTB 由模块（或加载器）改写：
   - `/memory` 只保留这些块（AuxiliaryOS `MEM_MAP_MAX=256`，块数要少）；
   - `/chosen`：`bootargs`、`linux,initrd-start/end`、删 `kaslr-seed`、补 `rng-seed`；
   - `/reserved-memory`：带 `reg` 的静态节点保留（ramoops、splash 等靠 reg 直接映射）；
     **动态节点（无 reg，只有 size/alloc-ranges）及与沙盒重叠的节点一律 `status="disabled"`**——
     AuxiliaryOS 的 `mm_fdt_alloc_reserved_memory()` 会在可用内存里重新给它们划地，等于吃掉沙盒
     （本机 14 个动态节点，含 linux,cma、qseecom、adsp_heap 等，合计数百 MiB）。
4. 跳转桩只做：关 MMU、刷 I-cache、`x0=dtb, x1..x3=0` 跳到 Image 入口。

### 3.2 执行序列（`/dev/kexec_lkm` ioctl `KEXEC_LKM_EXEC`）

1. 校验已装载；把当前线程迁到 CPU0。
2. `lock_system_sleep()` + `freeze_processes()` 冻结全部用户态（失败则解冻、返回错误，Android 不受影响）。
   不冻结的话 UFS 关掉后 init 读 erofs 代码页拿到 SIGBUS → "Attempted to kill init" panic（P2 首次实测）。
3. 默认 `system_state = SYSTEM_RESTART` + `device_shutdown()`，**不跑 reboot notifier**：
   warsaw 的 notifier 链里有小米 mtdoops，会把内核日志写进 `oops` 分区。需要时用 `KEXEC_LKM_F_NOTIFIERS`
   改走 `kernel_restart_prepare()`。脚本在 exec 前还会 `rmmod mtdoops`，保证即使 panic 也不写分区。
4. `syscore_shutdown()`，再 `machine_shutdown()`（= `smp_shutdown_nonboot_cpus(0)`）下线 CPU1..7：
   走内核正规 `cpu_die → psci CPU_OFF`（Gunyah 虚拟化的 PSCI），新系统可用 PSCI CPU_ON 再拉起。
   不用 IPI+自旋（sarabpal 做法），避免 CPU 卡在旧内核代码里。之后若仍有次核在线则 `emergency_restart()`。
5. `msr daifset,#0xf` 屏蔽全部异常（GIC 不逐个 mask，由新系统重新初始化）。
6. 跳转桩拷到普通内核页（不在沙盒内，新系统看不到），对**整个沙盒** + 桩 + 页表做 `dc civac` 到 PoC
   （沙盒里旧的脏行若在关缓存后被逐出会覆盖新数据）；`ic iallu`。
7. 用一页自建 **1 GiB block 恒等映射**（L1 表，T0SZ=25 足够，物理地址 <2^36），写 TTBR0_EL1 → `tlbi vmalle1` → 跳到桩的物理地址。
8. 桩（idmap 内执行）：`SCTLR_EL1` 清 M/C/I（`pre_disable_mmu_workaround` 同内核），`ic iallu; dsb; isb`，跳入口。

### 3.3 CFI / 符号

- 所有经 kallsyms 拿到的函数指针调用点用与内核声明**完全一致**的原型；跨 CFI 的间接调用放在
  `__nocfi` 小函数里（gunyah_halt_poll 已验证过的做法）。
- `kallsyms_lookup_name` 用 kprobe 取地址（同 sarabpal / halt_poll）。

### 3.4 用户态加载器 `kexec-lkm`（静态 aarch64，aarch64-linux-gnu-gcc -static）

```
kexec-lkm load --kernel Image --initrd initramfs.cpio [--dtb /sys/firmware/fdt]
               [--cmdline "..."|--append "..."] [--mem 512M] [--exec]
```
- 默认 DTB 取 `/sys/firmware/fdt`（ABL 交给内核的原始 DTB，含 downstream 全部节点）。
- 用 vendored libfdt（AuxiliaryOS 子模块 dtc 里已有）改 `/chosen`；`/memory` 由模块在拿到块后改写
  （或模块回报块列表，加载器改写后再写回）。
- 先 `load`（自带写后回读校验、`--dump-dtb`）、再 `info`、最后单独 `exec`，方便分步验证。
- 一键脚本：`scripts/kexec-run.sh hello|auxos [--exec]`、`scripts/kexec-run.sh pstore`。

### 3.5 编译

复用 `~/crosvm/gunyah_host_mod/build.sh` 的 DDK 方式：
`ghcr.io/ylarod/ddk-min:android15-6.6`（本机已有镜像），`make -C $K M=... ARCH=arm64 LLVM=1 LLVM_IAS=1`。
多文件模块，脚本放 `~/kexec/scripts/build-module.sh`。**不用 cargo check / 不跑格式化工具**。

## 4. AuxiliaryOS 适配

### 4.1 产物
`make O=build-sm8750 ARCH=arm64 sm8750_defconfig && make O=build-sm8750 ARCH=arm64 LTO=0`
→ `kernel.kern`（带 Image 头的裸镜像）+ `initramfs.cpio`。上游 run.sh 用 `fastboot boot` 加附加 fdt，
我们改为 kexec，DTB 用设备原始 DTB。

### 4.2 安全配置（`~/kexec/configs/warsaw-kexec_defconfig`，由 `scripts/build-auxos.sh` 使用）
- `CONFIG_UFS=y` 但只读（2026-12-11 起）：`kexec-run.sh` 固定带 `qcom_ufs.readonly=1`（UFS 层只读防火墙，任何写/UNMAP/SYNC 都拒绝并停盘）；Android 关机不停 DSP，AuxOS 首次加载前检测 SMP2P ready 位、走 stop 握手 + PAS shutdown 回收后再启动；`# CONFIG_MMC is not set`。脚本断言 UFS 必须开启。
- 关：`CHARGER_SC96231`、`BATTERY_BQ27XXX`、`QCOM_FASTRPC`。
- `CHARGER_QCOM` **必须保留**：`pmic-glink.c` 无条件引用 battmgr，关掉会链接失败（上游 Kconfig 缺依赖）。
- remoteproc 没有开关；它从存储读固件，存储关了就起不来，等效关闭。
- 构建坑：直接调 `conf --defconfig` 必须带 `ARCH=arm64`，否则所有 `depends on ARM64` 静默掉光；
  gcc 15 需 `CFLAGS=-Wno-error=format-security`；子模块 `--depth 1` 会拿不到固定提交（tinycc/wamr/webp/zlib/zstd
  要补 fetch 再 checkout），libcxx 子模块指向作者本地路径，不需要。
- 保留：GIC、串口框架+ramoops、gunyah watchdog、PSCI SMP、显示（第二阶段才指望）。
- cmdline 追加 `panic=10`，让崩溃后自动 PSCI 复位回 Android。

### 4.2b 显示（本机面板）
- 面板 `qcom,mdss_dsi_p12x_42_02_0a_dsc_cmd`（单 DSI0/PHY0、命令模式、DSC 1.2、1280x2772）走 AuxiliaryOS 下游 DSI 通用路径。
- kexec 进入时屏已被 Linux 关掉，必须冷启动：命令行加 `display_no_firmware_fb`；MDSS GDSC / MDP 核心时钟从
  `qcom,sde-cesta` 节点借；DSI RCG 改挂到 PHY0 PLL；链路速率用 DT `panel-clockrate`。细节见 progress.md。

### 4.3 日志回读通道
1. **ramoops（主通道）**：AuxiliaryOS ramoops 控制台写 `ramoops-region` 的 console 区；
   重启回 Android 后读 `/sys/fs/pstore/console-ramoops*`。实测只有**看门狗 bite** 复位保留 DDR，
   普通 reboot / PSCI 复位都会清空，所以测试载荷与 AuxiliaryOS 都要以"让 Gunyah 看门狗咬"结束
   （AuxiliaryOS 用 `panic=0` 卡住 + 不喂狗，或关掉 gunyah-wdt 驱动让 Android 遗留的狗咬）。
2. **显示**：cmd mode 面板会保持最后一帧；AuxiliaryOS 能否重新驱动 DPU 未知，第二阶段处理。
   AuxiliaryOS 自带 logqr（日志转二维码）可在显示可用后使用。
3. **沙盒内标记**：跳转桩/第一阶段测试载荷在沙盒内固定偏移写魔数，复位后若 DDR 保留也能读到（需模块读物理页）。

## 5. 分阶段计划

| 阶段 | 内容 | 上机动作 | 通过判据 |
|---|---|---|---|
| P0 | 验证日志通道：`echo test > /dev/pmsg0` 后 `reboot`，看 `/sys/fs/pstore/pmsg-ramoops-0` | 普通重启（用户同意后） | 重启后能读到 |
| P1 | 编译 kexec-lkm + 加载器；只做 load/info/unload，不 exec | insmod/rmmod | 沙盒块分配成功、DTB 改写正确（dump 出来 dtc 反编译核对）、rmmod 释放干净 |
| P2 | 最小测试载荷：裸机桩（写 ramoops console 头 + 文本，然后 PSCI SYSTEM_RESET） | 第一次 exec（用户同意、VM 已关） | 重启后 pstore 里看到载荷写的文本 → 关 MMU/跳转/段放置全对 |
| P3 | 载荷加 PSCI CPU_ON 拉起 1 个次核并写标记 | 同上 | 次核能上线 → hotplug 下线路径正确 |
| P4 | kexec AuxiliaryOS（存储关、充电关） | 同上 | pstore 看到 AuxiliaryOS 启动日志；panic=10 自动回 Android |
| P5 | 按日志修 AuxiliaryOS 在"非冷启动"下的问题（GIC/SMMU/时钟/显示接管） | 迭代 | 能稳定进入 init / 桌面 |

每一阶段先推演到有把握再上机（少做烟测）。

## 6. 风险与对策

| 风险 | 对策 |
|---|---|
| 借出页（安全堆、VM）被新系统访问 → 外部中止 | §3.1 沙盒内存；执行前关 VM、退出视频/相机类应用 |
| reboot notifier 里厂商驱动写分区（mtdoops→`oops` 分区）、写 PMIC/IMEM 重启原因 | 默认不跑 notifier；exec 前 `rmmod mtdoops` |
| 关设备时用户态仍在运行，读已关闭的 UFS → init SIGBUS → panic | exec 前 `freeze_processes()` |
| 远端处理器（modem/adsp/cdsp）仍在跑，持有 carveout 与 SMMU | 其 carveout 在 reserved-memory no-map，沙盒不会覆盖；AuxiliaryOS 首轮关 remoteproc |
| SMMU 仍按旧页表转换（显示、GPU 等），旧页表所在内存被新系统复用 | `device_shutdown` 停 DMA；沙盒只用 buddy 空闲页，旧内核页表不在其中（旧内存整体不交给新系统） |
| GIC LPI 表被继续写 | 旧 LPI 表不在沙盒内；AuxiliaryOS 也会按 GICR 寄存器预留 |
| Gunyah/系统 watchdog 超时 bite | 交接时间短（秒级）；AuxiliaryOS 有 gunyah watchdog 驱动；bite 只会复位回 Android |
| 新系统挂死无输出 | `panic=10`；最坏长按电源键强制重启——不涉及分区 |
| f2fs /data 未卸载 | `sync` + `device_shutdown`（UFS 刷缓存）；下次启动 f2fs 自行回滚检查点，与掉电同级 |
| CFI 在函数指针调用处 panic | 原型严格一致 + `__nocfi` 包装；P1 只 load 不 exec 先覆盖大部分调用路径 |

## 7. 目录

```
~/kexec/
  docs/plan.md            本文档
  src/AuxiliaryOS         上游（构建目录 build-sm8750/）
  src/kexec-mod           fabianishere 参考
  src/kexec_mod           sarabpal 参考
  kexec-lkm/kernel/       模块源码
  kexec-lkm/user/         静态加载器 + 测试载荷
  scripts/                build-module.sh、build-auxos.sh、push/run 脚本
```

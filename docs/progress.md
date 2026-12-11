# kexec-lkm / AuxiliaryOS 实施进度

设计见 [plan.md](plan.md)。本文件只记录做了什么、结果如何、下一步是什么。

### 2026-12-01 P1 完成（未 exec，未重启）
- 产物：`dist/android15-6.6/kexec_lkm.ko`（DDK 镜像编译）、`dist/kexec-lkm`（静态加载器）、
  `dist/hello.Image`（P2 载荷）、AuxiliaryOS `src/AuxiliaryOS/build-warsaw/{kernel.kern 36.9 MB, initramfs.cpio}`。
- insmod 成功；kprobe→kallsyms 解析 `kernel_restart_prepare/device_shutdown/syscore_shutdown/machine_shutdown` 全部成功。
- `TCR_EL1=0x11001f4b5593519`：T0SZ=25、TG0=4K、EPD0=0，与 §3.2 第 6 步的 L1 1 GiB 块恒等映射假设一致。
- `remove_cpu(7)/add_cpu(7)` 正常（PSCI CPU_OFF/ON 经 Gunyah 可用）。
- VM 运行时（shmem 大页 3.6 GB、mlock 3.6 GB）可移动区**一个 2 MiB 块都拿不到**，CMA 回退拿到
  2×32 MiB（qseecom_ta_region / qseecom_region）。写入+回读校验通过；DTB 改写用 dtc 反编译核对正确。
  测试后已 free + rmmod（qseecom CMA 留着会影响 TEE 加载 TA）。
- AuxiliaryOS 镜像 36.9 MB，需要单块 ≥ 40 MiB → **P4 前必须关 DroidVM**，否则沙盒凑不出。

### 2026-12-01 P1 时的下一步（已执行，见下）
- P2：关 DroidVM → `scripts/kexec-run.sh hello --exec` → 手机自动复位回 Android →
  `scripts/kexec-run.sh pstore`。判读：`pmsg-ramoops-0` 有 marker = DDR 保留；`console-ramoops-0`
  有 "[kexec-lkm hello payload] landed" = 跳转、关 MMU、DTB 传递全对。
- 风险提示：exec 会像重启一样终止 Android（`kernel_restart_prepare` + `device_shutdown`），不涉及任何分区写入。

### 2026-12-01 P2 第 1 次：失败，Android 内核 panic（未跳转）
- 用户同意后经 ssh `shutdown /s` 让 Windows 正常关机，crosvm 退出（ShmemHuge 3.6 GB 释放）。
- 沙盒分配：VM 关后 `alloc_contig_range` 能成功，得 512 MiB / 25 块（最大 64 MiB），其中 qdss_apps_region、
  qseecom* 几块来自 CMA，对应 reserved-memory 节点已被加载器 disable。buddy 直接拿 order-10 页这次得 0 块，原因未查。
- exec 后约 0.5 s：`device_shutdown()` 关了 UFS，用户态 init 继续读 erofs（dm-10）代码页失败
  → SIGBUS（exitcode 0x7）→ `Kernel panic - not syncing: Attempted to kill init` → gh-watchdog bite 复位。
  开机原因 `kernel_panic,init`。kexec_lkm 的 `exec:` 日志之后再无本模块输出，说明停在关设备阶段，未到跳转。
- **分区写入（如实记录）**：`kernel_restart_prepare` 的 reboot notifier 触发小米 mtdoops，
  向 `oops` 分区（block2mtd，`/dev/block/by-name/oops`）写了一次内核日志；随后的 panic 又写了一次。
  这是手机自带的日志机制（正常重启也会写），但确实由本次 exec 引起。
- 收获：pmsg 区的 marker 在复位后仍在 → **热复位保留 DDR，ramoops 回读通道可用**。
- 修正（已编译，见 plan §3.2）：exec 前 `lock_system_sleep()+freeze_processes()`；默认不跑 notifier，
  改 `system_state=SYSTEM_RESTART`+`device_shutdown()`；脚本 exec 前 `rmmod mtdoops`（卸不掉就拒绝 exec）。
  `lock_system_sleep/unlock_system_sleep` GKI 未导出，走 kallsyms + `__nocfi`。
- 手机 WiFi adb（192.168.1.203:33445）重启后未恢复，改用 USB（序列号 b784178b）。

### 2026-12-01 P2 第 2 次：复位了，但结果无法判读
- 带上述修正再次 exec（512 MiB 沙盒，entry=0x83000000 dtb=0x83400000），181 s 后回到 Android。
- 开机原因 `reboot`（不是 panic / 看门狗），说明没有再走 panic 路径。
- 但 `/sys/fs/pstore` 全空，连 pmsg marker 也没有 → 这次复位没保留 DDR。载荷用的是 PSCI
  `SYSTEM_RESET`（冷复位）；第 1 次是看门狗复位，DDR 保留了。所以无法区分"载荷跑了冷复位"和
  "旧内核里 emergency_restart"。
- 修正：载荷改用 PSCI 1.1 `SYSTEM_RESET2` 类型 0（warm），不支持再回退 `SYSTEM_RESET`。

### 2026-12-01 P2 第 3 次：同第 2 次
- 载荷改 `SYSTEM_RESET2` warm 后，114 s 回到 Android，开机原因 `reboot`，pstore 仍全空。

### 2026-12-01 P0（补做）：普通 reboot 也清 pstore
- `echo marker > /dev/pmsg0; reboot`（开机原因 `reboot,shell`）→ pstore 全空。
- 结论：warsaw 上普通重启、PSCI 冷/热复位都不保留 ramoops；**只有看门狗 bite（崩溃复位）保留 DDR**
  （P2 第 1 次实证）。第 2、3 次因此无法判读。
- 注：这次普通 reboot 时 mtdoops 已随开机重新加载，它会像每次正常重启一样写 `oops` 分区（系统自身行为）。
- 修正：载荷写完日志后用 SMCCC vendor-hyp 调用开 Gunyah 看门狗（0x86000005/0x86000008，3 s），
  空转等 bite；调用失败才退回 PSCI。

### 2026-12-01 P2 第 4 次：同上
- 载荷写日志后开 Gunyah 看门狗（3 s）空转；117 s 回来，开机原因 `reboot`，pstore 全空。
- 说明复位不是这只看门狗咬的（或看门狗复位同样不保留 DDR），仍无法判读。

### 2026-12-01 P2 第 5 次：同上
- 模块改为 `machine_shutdown()` 之后自己开看门狗（bark 3 s / bite 6 s），次核未下线时不再
  `emergency_restart()` 而是空转；每一步都 `pr_emerg`；载荷去掉 PSCI 复位，只空转。
- 109 s 回来，开机原因 `reboot`，pstore 全空——连模块的日志都没留下。
- 推翻"看门狗 bite 保留 DDR"：第 1 次保留，更可能是 panic 路径把复位类型切成了 warm。
  `/sys/kernel/reboot/mode` 默认是 `cold`。

### 2026-12-01 P0'：warm reboot 也清 pstore
- `rmmod mtdoops` 后 `echo warm > /sys/kernel/reboot/mode; reboot` → pstore 仍空（mode 开机后又回到 cold）。
- 结论：只有 panic 路径保留 DDR；panic 会触发 minidump/mtdoops 写分区，不能拿来当日志通道。

### 2026-12-01 IMEM 通道：不可用
- 模块加 `imem` / `crumb` 读写共享 IMEM（0x14680000，4 KiB）；0x780 写测试标记后普通重启 → 被清零。
  前后对比 IMEM 大部分内容每次开机都被引导程序重写。

### 2026-12-01 fastboot 通道：可用
- PMIC 重启原因 = `qcom,reboot-reason` 节点的 `restart_reason` nvmem cell（pmk8550 SDAM@0x7100 偏移 0x48，bit1–7）。
  sysfs 的 spmi_sdam 大小为 0 无法读写，改为模块 `of_nvmem_cell_get + nvmem_cell_write`（`kexec-lkm reason [N]`）。
- 写 0x02 后普通 `reboot` → 正常进 Android（Android 关机路径把它清掉了）。
- 写 0x02 后 `rmmod mtdoops; sync; echo b > /proc/sysrq-trigger`（不走 reboot notifier）→ **进入 fastboot**（用户确认）。
- 坑：手机 USB 经 usbip 接到本机，进 fastboot 后设备号变化，本机看不到 fastboot 设备，`fastboot reboot` 发不出去，
  需要在手机上手动重启。
- 用法（实验 E1/E2，模块 `exec_reason=2`、`wdt_bite_ms=0` 关闭 Gunyah 看门狗）：
  - E1 `hang.Image`：载荷空转。卡死（需长按电源键，之后会进 fastboot）= 旧内核没有自行复位；直接进 fastboot = 旧内核关机路径里自行复位。
  - E2 `reset.Image`：载荷发 PSCI 复位。E1 卡死且 E2 很快进 fastboot ⇒ 复位来自载荷 ⇒ 跳转成功。

### 2026-12-01 E1 第 1 次：未执行（freeze_processes -EBUSY）
- `Freezing user space processes aborted after 0.033 seconds`：Android 挂起守护进程写过 `/sys/power/wakeup_count`，
  `events_check_enabled` 常开，任何唤醒事件都会中止冻结。exec 按设计回退，Android 未受影响。
- 失败路径多调了一次 `thaw_processes()` → 内核 WARN（process.c:215，freeze_processes 失败时已自行 thaw），无害。
- 当时重启原因已写成 0x2，手动清回 0。
- 修正：冻结前经 kallsyms 把 `events_check_enabled` 清零，最多重试 5 次；失败不再额外 thaw；
  重启原因改为冻结成功后才写。

### 2026-12-01 E1 第 2 次：卡死黑屏（符合"旧内核没有自行复位"）
- `exec_reason=2 wdt_bite_ms=0`，载荷 `hang.Image`（落地后只写 IMEM 标记 + 空转）。
- 用户确认：手机黑屏卡住。说明冻结、关设备（黑屏）、下线次核等步骤之后没有任何来源再复位；
  P2 第 2–5 次的 `reboot` 基本可以确定是 Android 的 Gunyah 看门狗无人喂而咬（DDR 不保留）。
- 仍需 E2 区分"载荷在空转"和"卡在跳转桩"。
- 长按电源键（PMIC 硬复位）后**没有进 fastboot**，直接回 Android：硬复位不采用 SDAM 重启原因。
  不影响 E2：sysrq-b 验证走的是 PSCI 复位（进了 fastboot），E2 载荷同样走 PSCI。

### 2026-12-01 E2：载荷自行复位 → 直接回 Android（未进 fastboot）
- 前一次 E2 尝试冻结 5 次全 -EBUSY（`events_check_enabled` 清零后仍在 ~30 ms 内中止，应是 `pm_abort_suspend`
  硬唤醒事件），exec 回退。随后本想开 `pm_debug_messages` 诊断再跑一次 exec，这次冻结成功，
  E2 实际执行了（模块参数与载荷正是 E2 配置）。
- 结果：没有卡死，也没进 fastboot，直接回到 Android（开机原因 `reboot`，SDAM 重启原因已为 0，pureason 0x20011）。
- 判读：E1 与 E2 的唯一差别是载荷最后是否执行 PSCI `SYSTEM_RESET`。E1 卡死、E2 复位
  ⇒ **复位来自载荷 ⇒ 跳转、关 MMU、执行新镜像都成功，P2 通过**（间接证据）。
  没进 fastboot 说明裸机 PSCI `SYSTEM_RESET` 不像 Linux 重启路径那样让 ABL 采用 SDAM 重启原因（原因未查）。
- 冻结成功率不稳：重试改为 50 次 × 100 ms。

### P4 计划：AuxiliaryOS + `kernel_only_test`
- AuxiliaryOS 没有本机面板（p12x_42_02_0a DSC cmd）驱动，Linux `device_shutdown` 已关屏，P4 预计黑屏。
- 用 `kernel_only_test`：设备探测全部完成后 `kern_reboot(REBOOT_POWER_OFF)` → PSCI `SYSTEM_OFF`。
  判读：关机（插 USB 有关机充电画面、短按电源键可开机）= 内核完整跑完；回 Android = panic（`panic=10`）或复位；
  黑屏卡死 = 早期挂住。

### 2026-12-01 本机面板（p12x_42_02_0a DSC cmd）冷启动支持（已编译，未上机）
面板本身走 AuxiliaryOS 已有的下游 DSI 通用路径（`downstream-binding.c` 解析 DT 的上电/命令序列、DSC、TE），
不需要新面板驱动。缺的是"不是从 UEFI/ABL 接手亮屏、而是 kexec 冷启动"这条路。改了 `src/AuxiliaryOS` 五处：

| # | 文件 | 改动 |
|---|------|------|
| a | `qcom-dsi/downstream-splash.c` | 命令行带 `display_no_firmware_fb` 时不认 `cont_splash_region`：不发布 simplefb、不按"固件在扫描输出"接管，走冷启动（复位面板 + 完整编程）。`kexec-run.sh auxos` 默认追加 |
| b | `qcom-dsi/hardware.c` `dsi_set_link_parents` | 支持下游命名：`byte_clk_rcg`/`pixel_clk_rcg` 改挂到 `pll_byte_clk<N>`/`pll_dsi_clk<N>`（N=控制器号）。Android 关屏后 RCG 可能停在 XO |
| c | `qcom-dsi/resources.c` | 显示节点的时钟里跳过另一个控制器的 PLL（单链路时不碰 phy1）和 `esync_clk_rcg` |
| d,e | `mdss.c` + `pmdomain/core.c` | `qcom,sde-kms` 节点没有 `power-domains` 也没有 MDP 核心时钟，二者在 `qcom,sde-cesta` 上。新增 `power_domain_get_index_from_node()`，MDSS 探测时借 CESTA 的 `power-domains`（dispcc 0 = MDSS GDSC）上电，并取其 `branch_clk`（dispcc 0x41 MDP_CLK）按 `clock-rate` 575 MHz 开启 |
| f | `qcom-dsi/rates.c` + `downstream-binding.c` | 命令模式链路速率改用 timing 的 `qcom,mdss-dsi-panel-clockrate`（本机 "R~*" = 1.384 GHz，DT PHY timings 按此生成），仅当它不低于按 transfer-time 算出的下限 |

风险（上机才能知道）：
- Android 关机路径后 CESTA/CRM 若仍持有 GDSC/RCG（硬件投票），AuxiliaryOS 的 dispcc 直接写寄存器可能不生效。
- DSI ctrl 的 `esync_clk`/`osc_clk`（dispcc 0）会被一并开启，没设频率。
- 选的是第一个 timing（60 Hz）；TE/亮度未验证。
- 判读同 P4：屏幕亮出 AuxiliaryOS 控制台 = 成功；黑屏但关机/回 Android 见上一节。

### 2026-12-01 日志通道打通 + 之前所有 exec 的真实死因
**纠正**：前面"warsaw 上各种复位都清 DDR、只有 panic 保留"的结论是错的。DDR（ramoops）其实一直保留，
只是开机后小米服务把 pstore 转存到 `/data/vendor/diag/last_kmsg*`（10 份轮转，含 `last_hyplog` hypervisor 日志）
并清空 `/sys/fs/pstore`。读日志要看那里（`last_kmsg` 开头一行 `=== Dump occured at ... ===`）。

**之前每次 exec 都死在 Android 里，没跳到新内核**：`last_kmsg_*` 显示 `device_shutdown → platform_shutdown`
读 `drv->shutdown` 时 level-3 translation fault → Oops → panic → gh-watchdog bite。原因是脚本 exec 前
`rmmod mtdoops`：小米 mtdoops 卸载时不注销自己的 platform 驱动，`a3500000.mtdoops_pmsg` 设备仍绑着已释放的模块内存。
（之前 E1/E2"P2 通过"的判读因此不成立；唯一确认跳成功的是跳过 device_shutdown 的 hello，`last_kmsg` 有 "landed"。）

修复（kexec_lkm）：
- exec 前遍历 platform 总线，`copy_from_kernel_nofault` 试读 `drv->shutdown`，读不了就解绑并打印（insmod 时只读扫描）。
- `keep_scm`（默认开）：从 `qcom_scm_driver` 摘掉 `qcom_scm_shutdown`——它会关 SDI、**停 SPMI PMIC 仲裁器**、把下载模式设 NODUMP。
- `run_min_mb`（默认 16）：buddy 小碎块不再占满 32 个 chunk 位，给 CMA 大块留位置。

AuxiliaryOS 命令行（kexec-run.sh 默认）：`panic=${PANIC:-10} qcom_scm.download_mode=mini bootserial=ramoops display_no_firmware_fb`。
`bootserial=ramoops` 让它把控制台写进 ramoops；`panic=0` 冻结后由它自己的 Gunyah 看门狗（15 s）bite，走保 DDR 的路径。
PSCI 正常重启不触发 ramdump 流程，日志可能保不住，所以调试时用 `PANIC=0`。

**第一份 AuxiliaryOS 日志**（tmp/auxos-run4.log）：EL1、8 核全部起来、Gunyah 看门狗接管、SPMI 仲裁器 probe 正常，
1.23 s 在 `arm_smmu_probe` 写 `apps-smmu@15000000` +0xc20（SMMUv2 S2CR[8]）时同步外部中止（ESR 0x96000010），panic。
APPS SMMU 全局寄存器归 Gunyah，EL1 不能写。下一步：让 AuxiliaryOS 在 Gunyah 下跳过/只读 apps-smmu（或 DT 里禁用该节点）。

### 2026-12-01 晚：SMMU 根因 + 整块内存 + 进到 DSI 面板命令
**"随机卡死"其实是 apps-smmu 一切 FAULT 整机就挂**。前几轮死点各不相同（SMMU / i2c / spi pinctrl / icc），
日志断在行中间。排查过程：
- 时钟轮询都有上限、日志里没有任何时钟错误；中断进出成对、没有风暴（`IRQT` 跟踪）。
- 看门狗：kexec_lkm `wdt_bite_ms=20000` 设诊断定时器 + AuxOS `gunyah_wdt.disable=1` 不碰看门狗 +
  `IRQHB` 每秒心跳 → 心跳在约 1.3 s 就停了，15 s 后才被咬 → 是真卡死，不是被看门狗误杀。
- 8 轮全部死在 apps-smmu 把全部 S2CR 设 FAULT 后 6–90 ms 内；`arm_smmu.skip=apps-smmu` 后心跳持续到约 20 s。
  Android 留下仍在跑的 DMA 主设备（`qcom,handoff-smrs`、GPI 等）一遇到 FAULT 就把整颗 SoC 挂住。
- 修复：`arm_smmu.handoff=1`（hyp 模式下走 `qcom,skip-init` 路径）：保留 Android 不认领的 stream
  映射和上下文，AuxOS 的设备复用原上下文号、换自己的页表。apps-smmu 保留 96 条、kgsl-smmu 保留 4 条，整机不再挂。

**整块内存（`EXECFLAGS=4` = `KEXEC_LKM_F_FULL_MEM`）**：参考 Goldzxcbug/sm8750_Droidspaces 的教训
（把整块 /memory 交出去后清页碰到安全堆、CMA 里的 TZ 日志、GPU 安全页就 SEA），反过来只交"能证明归 HLOS"的页：
buddy 空闲 / LRU（排除 pin、mlock、unevictable）/ slab / 页表，加沙盒；2 MiB 粒度整块合格才给。
exec 时在只剩 CPU0 后现场扫描（之前先 `drain_all_pages`），用内核 libfdt（kallsyms）就地改写 /memory；
用户工具给 DTB 留 64 KiB；最多 600 段（AuxOS `MEM_MAP_MAX` 256→1024）。`kexec-lkm memscan` 只统计不执行。
实测：RAM 15479 MiB，交出 11106 MiB / 568 段，AuxOS 可用 10.74 GiB，没有 SEA（但 AuxOS 没整片写过一遍）。

**handoff + 整块内存那一轮**（tmp/auxlog-1201-212358）：5.95 s 内核启动完成，MDSS probe 成功
（复用 SMMU 上下文、DPU v12.0），dsi-ctrl-0 走到面板冷启动复位，**第一条 DSI 命令（DCS 长写 0x39，2 字节）完成失败 EIO**：
ACK/TIMEOUT/PHY 无错，error IRQ 0x2000002，CLOCK 0x2343。另：两个 GPI 的命令全部 250 ms 无完成中断（Android 留下的
GPII 状态，xper5/Goldzxcbug 都遇到过，需要先 STOP/RESET/DEALLOC）；i2c@a98000 的 SE 实际是 UART（proto 2）。

用法：`EXECFLAGS=4 MODARGS="wdt_bite_ms=20000" PANIC=0 AUXARGS="gunyah_wdt.disable=1 arm_smmu.handoff=1" scripts/kexec-run.sh auxos --exec`
临时诊断代码（之后要清理）：`IRQT`/`IRQHB`（irq/dispatch.c）、`WDHB`（watchdog/core.c）、spi/geni-se/pinctrl trace、
smmu `hyp-debug`、`arm_smmu.skip`。

### 2026-12-01 22:00 DSI 第一条命令 LP0 争用：离线分析（未上机）

- 对照主线 Linux `dsi_phy_7nm.c`（V7_2 分支）+ `dsi_host.c` 与 Android 寄存器：
  - PHY 的 lane 寄存器（`LN0-4`）、`LPTX_STR`、`LANE_CFG` 与 Android 完全一致。
  - 只差 HS 强度（`HSTX_STR` 0x66 对 0x88，`STR_SWI_CAL` 0 对 1）和 PLL 速率，这两项不影响 LP 传输。
  - 控制器余下差异：`DMA_FIFO_CTRL` 水位、`ERR_INT_MASK0`、`CLKOUT_TIMING`、DSC 压缩寄存器（还没配），都和 LP 命令无关。
- 面板（p12x，cmd+DSC，单 DSI，LP 发 on 命令）的电源：
  - vddio = ldog2 1.8 V，vci = ldob13 3.0 V（这两路走 RPMh VRM，下游驱动会真发投票）。
  - vddd = GPIO120 regulator-fixed，探测成功。
- 上电顺序和下游 lp11-init 等价：先上电，然后复位拉低，再起 PHY/控制器进 LP11，最后跑复位序列 `<1 5 0 5 1 10>`。复位序列结束后立刻发第一条命令。
- 结论：寄存器层面找不到原因，剩下两个嫌疑：
  1. 面板电源或 GPIO 实际没到位；
  2. DDIC 复位后还没就绪。
- 已编译（未上机）的诊断版：
  - `PANELPWR` 在复位后、出错时打印各电源 enabled/uV，以及 GPIO98/120/86 的 TLMM CFG 和 IN_OUT。
  - 第一条 LP 命令失败时重新复位，等 120 ms 后重试一次，打印重试结果。

### 2026-12-01 23:00 两次上机：排除电源/时序/时钟，转向"错误判定过严"
- auxlog-1201-223900：三路电源全开且电压正确，GPIO98(复位)/120(vddd) 为高；复位后 120 ms 重试同样失败 → 不是供电、不是 DDIC 未就绪。
- auxlog-1201-225558：esc 19.2 MHz、byte 121 MHz（≈968 Mbps/lane）、pixel 129 MHz、mdp 575 MHz，均合理。
- 关键：失败日志里 `error IRQ 0x2000002` 只有中断使能位、无 ERROR 状态位；`dsi_wait_command()` 已返回成功（DMA 引擎已空闲），EIO 来自事后 `dsi_check_command_errors()` 把残留的 DLN0 LP0 争用位当致命错误。主线 Linux `dsi_err_worker()` 对 DLN0 PHY 错误只清除+打印，从不让命令失败。
- 已改（未上机）：`dsi_command_view()` 把 DLN0 PHY 错误降为警告（最多打印 8 次），命令结果只看 DMA 完成/ACK/超时。

# s2probe：用「上一系统赋权、AuxOS 只读探测」验证探测机制

目的：确认 AuxiliaryOS 读一页「已被 hypervisor 从 HLOS stage-2 拿掉」的内存时，拿到的是
**可恢复**的同步异常（ESR `0x96000010`），由 `arm64_probe_fixup()` 接住并继续运行，而不是
把内核打死。这是「全量探测被借出页、回收其中可访问的」扩内存路线（方案 3）的地基。

日期：2026-12-12。设备：warsaw / SM8750，Gunyah（QHEE）。状态：已实现，上机一次**未跑到探测**（见下）。暂时挂起，优先做不依赖探测的扩内存方案 1/2（[mem-mixed-pages.md](mem-mixed-pages.md)）。

## 第一次上机（12-12）

- `qcom_scm_assign_mem` 赋给 CDSP(0x1e)、CP_BITSTREAM/CP_APP/CP_TOUCH/CP_CAMERA/ADSP_HEAP 都被 TZ 拒（-22，dmesg `Assign memory protection call failed -22`）；**只有 CP_PIXEL(0xa) 接受任意 HLOS DDR 页**，已改为默认。赋给 Gunyah VM 的 VMID 走 `gh_rm_needs_scm_assign()`=false 分支，是空操作，不会真的拿掉页。
- 跳转后 AuxOS 卡在 2.98 s 的 `apps-smmu` 探测，40 s 后看门狗咬回。原因：直接用 `kexec-run.sh` 漏了 `tmp/ab.sh` 平时带的 `arm_smmu.handoff=1`（和 `gunyah_wdt.disable=1`）。s2probe 在设备探测全部结束后的 PROBE_INIT 才跑，所以没跑到。**下次要带上这两个参数。**
- 日志看 `/data/vendor/diag/last_kmsg`（`scripts/auxlog.sh`），**不是** `/sys/fs/pstore`：厂商服务开机就把 ramoops 转存走了，pstore 为空不代表冷复位。

## 为什么走这条路

AuxOS 自己发任何真正改动 HLOS stage-2 的 SCM 赋权都会冻结整机（见
[stage2-assign-hang.md](stage2-assign-hang.md)）。所以赋权放在**上一系统**（kexec-lkm 仍跑在
活着的 Android 下，rendezvous 能正常完成）做，AuxOS 只负责读。AuxOS 是同一个 HLOS VM
（VMID 3），继承 Android 的 stage-2，所以被拿掉的页在 AuxOS 里仍然是拿掉的。

## 机制

1. **kexec-lkm（Android 侧）** 新增 `KEXEC_LKM_IOC_PROBE_PREP`：
   - 分配两页，各写入 64 位 magic，`dc civac` 刷进 DRAM（AuxOS 非缓存读）。
   - **control 页**：不赋权，HLOS 保有，magic 留在 DRAM。
   - **gone 页**：`qcom_scm_assign_mem(phys, 4K, src=BIT(HLOS), newvm={{CDSP,RW}}, 1)`，
     HLOS 不在 newvm 里 → 从 HLOS stage-2 拿掉。
   - 两页都**故意泄漏**（gone 页已离开 HLOS，control 页复用会覆盖 magic）。
   - 返回两个 PFN + assign 返回值；用户态 `kexec-lkm probe-prep` 把它们打成
     `s2probe.ctrl=.. s2probe.gone=.. s2probe.magic=..` 一行输出。
   - 这两页在默认 sandbox-only 模式下天然不在 `/memory`（在 chunk 之外）。exec 里加了断言：
     gone PFN 设过时拒绝 `FULL_MEM`、拒绝落进 sandbox，防止 AuxOS 把 gone 页当空闲内存清零
     （那会触发**无 fixup** 的致命 abort）。

2. **AuxiliaryOS 侧**（`kernel/arch/arm64/cpu/s2probe.c`，`REGISTER_PROBE_INIT`）：
   命令行带 `s2probe.gone=`/`s2probe.ctrl=` 才跑，否则完全不动。对每页：
   `vmap_phys(phys, 4K, MEM_MMIO, RW)` 建非缓存别名 → `arm64_probe_read64()` → 记
   `aborted / ESR / FAR / 读到的值`，每行 `log_flush_sync()`，探测后再打一行「仍然活着」的心跳
   （心跳能出现就证明 fixup 恢复了）。gone 页探两次，验证 fixup 可重入。

探测原语和 fixup（上一轮已保留，未提交）：
`kernel/arch/arm64/cpu/probe-access.S`、`include/arch/arm64/probe-access.h`、
`kernel/arch/arm64/cpu/exception.c` 的 `arm64_probe_fixup()`。

## 判定标准

- `ctrl: PASS read the magic back` —— 映射 + DRAM + 非缓存读路径正确。
- `gone: PASS recoverable stage-2 abort`（`aborted=1 esr=0x96000010 far=探测地址`）+ 后面的
  `gone: resumed, kernel alive` —— **探测机制成立**。`gone-again` 同样通过 = fixup 可重入。
- 若 gone 没 abort（读到了值）或整机卡在 `gone: begin` 不再前进 → 反编译判断有误，记录现场。

## 上机步骤（**需用户确认 + 关掉 DroidVM**，会结束 Android）

```bash
# 1. 三件产物（已就绪）
bash scripts/build-module.sh      # dist/android15-6.6/kexec_lkm.ko
bash scripts/build-user.sh        # dist/kexec-lkm
bash scripts/build-auxos.sh       # src/AuxiliaryOS/build-warsaw/kernel.kern

# 2. 先只 load（P1，不跳转）验证 probe-prep 的 assign 成功、PFN 已拼进 bootargs
S2PROBE=1 WDT_BITE_MS=20000 bash scripts/kexec-run.sh auxos
#   看 phone 上 "s2probe: s2probe.ctrl=.. s2probe.gone=.. s2probe.magic=.." 一行，
#   以及 dmesg 里 kexec_lkm "s2probe: ctrl pfn .. gone pfn .. handed to VMID 0x1e"。
#   assign 失败会直接报错、不 load。

# 3. 确认无误后再跳转（结束 Android）
S2PROBE=1 bash scripts/kexec-run.sh auxos --exec
#   看门狗（gunyah_wdt.bite_ms / MODARGS wdt_bite_ms）会在超时后把手机咬回 Android。

# 4. 回到 Android 后收日志
bash scripts/kexec-run.sh pstore   # ramoops 控制台里找 "s2probe:" 各行
```

可调：`S2MAGIC=0x..`、`S2VMID=0x1e`（默认 CDSP）。

## 最坏情况

反编译判断错、gone 页其实走的是让 hyp panic 的总线错误/SError → 整机复位回 Android，
`last_hyplog` 留 `Unhandled abort`/`Abort:`，日志停在 `gone: begin`。代价一次重启，不写分区。

## 代码状态（验证完已删除，未提交；见 mem-mixed-pages.md「提交前整理」）

- kexec-lkm：`kexec_lkm_uapi.h`（+`kexec_lkm_probe`/ioctl 13）、`kexec_lkm_main.c`
  （`probe_prep()`、exec 断言、可选解析 `qcom_scm_assign_mem`）、`user/kexec-lkm.c`
  （`probe-prep` 子命令）、`scripts/kexec-run.sh`（`S2PROBE=1`）。
- AuxiliaryOS：`kernel/arch/arm64/cpu/s2probe.c`（+ Makefile 一行）。

## 上机验证通过（2026-12-12 03:01，[auxlog-1212-030125](file:///home/qiuqiu/kexec/tmp/auxlog-1212-030125/aux.log)）

上一次（auxlog-1212-020357）没有输出，是因为命令行漏了 `gunyah_wdt.disable=1 arm_smmu.handoff=1`，AuxOS 在 2.98 s 卡住，没跑到 PROBE_INIT。补上后（sandbox-only，`S2PROBE=1`，gone 页交给 CP_PIXEL 0xa）：

- ctrl 0xb2048b：`aborted=0`，读回 magic → PASS
- gone 0xb208f4：`aborted=1 esr=0x96000010`，fixup 恢复、内核继续跑 → PASS
- gone-again：同上，可重入 → PASS
- last_hyplog 无 Unhandled abort。

结论：HLOS stage-2 里被拿掉的页（hyp-assign 给别的 VM），AuxOS 读到时触发**可恢复的**同步异常，可以用"带 fixup 的探测读"来识别。限制：只验证了 hyp stage-2 这一类；xPU/TZ 保护的区域按逆向会走 SError，不可恢复；另外探测只能识别"借出去的页"，识别不了"没借出但跳转后仍有设备在写的页"。

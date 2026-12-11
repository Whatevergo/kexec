# 扩内存：/memory 按页精度交接（方案 1）+ 跳转前清页池（方案 2）

日期：2026-12-12。状态：页精度交接 + 证明类 + SMMU 排除 + 一次性回收（fmreclaim）已上机，AuxOS 14.27 GiB。已提交（见文末「提交前整理」）。

## 做法

kexec-lkm（FULL_MEM）不再按 2 MiB 块判断"整块能不能交"，而是逐页判断（规则不变：buddy/LRU/slab/页表可交，pinned/other 不交），把**每段连续的安全页**直接写进 `/memory`。短于 `full_mem_min_pages`（模块参数，默认 64 页 = 256 KiB）的碎段不交，用来控制段数。上限 3000 段（超出时保留含 sandbox 的段和最大的段）。

坏页从来不出现在 AuxOS 的内存表里：早期分配器、页描述符、线性映射都只看 `/memory`，所以 AuxOS 不需要任何特殊处理，开机就把这些页当普通内存。

（曾实现过"2 MiB `/memory` + `/chosen` 位图 + AuxOS 热插拔只上线好页"的版本，上机加进了 1880 MiB，但漏建线性映射后 panic；页精度方案更干净，已替换，代码已撤回。）

## AuxOS 侧改动（通用）

- `MEM_MAP_MAX` 1024 → 4096，启动 section 上限 `MM_HOTPLUG_MAX_RANGES` 1024 → 4096。bss +1.2 MiB。
- `sweep_locked()`（内存表规范化，内存表建好后每次注册都跑）原来对每个事件点扫全部条目，O(n²)；改为只看当前打开的条目，几千条时也是线性。
- `pfn_to_page` 原来线性扫所有 section；启动 section 按地址有序，改为二分查找（热插拔 section 仍线性）。

## 段数与收益（memscan dry-run）

刚开机、清缓存后：

| 只保留 ≥ N 页的段 | 段数 | 能交 |
|---|---|---|
| ≥512 | 376 | 11878 MiB |
| **≥64（默认）** | **1563** | **12688 MiB** |
| ≥16 | 3895 | 12968 MiB |
| 全部 | 17463 | 13157 MiB |

对比原 2 MiB 方案：11368 MiB / 310 段。手机开机较久、应用在跑时更碎（同阈值 1834 段 / 11723 MiB）。

## other 的构成（dry-run，开机一段时间）

reserved 365 MiB（memmap、内核镜像、memblock 保留，**可能含 TZ 静态区，不能一概当安全**）、非 LRU 复合页 1287 MiB（dma-buf 堆、GPU）、普通内核分配 1314 MiB（vmalloc、页池、驱动分配；真正借出去的页也在这里）。当时活跃的借出 dma-buf 只有 `qcom,qseecom` 2 MiB。这部分要靠探测（方案 3，见 [s2probe-borrowed-page.md](s2probe-borrowed-page.md)）收，Reserved 不探。

## 方案 2

`tmp/ab.sh` 跳转前无条件 `drop_caches=3` + `compact_memory`。

## 上机

`WDT_BITE_MS=40000 bash tmp/ab.sh ""`。看 kexec-lkm 的 `full-mem /memory:` 一行（段数、字节数）和 AuxOS 的 `total available memory size`，以及有没有 `physical memory map is full`。

## 上机结果（2026-12-12 02:26，[auxlog-1212-022643](file:///home/qiuqiu/kexec/tmp/auxlog-1212-022643/aux.log)）

- kexec-lkm 写出 1552 段 / 11649 MiB（跳转前状态：buddy 4964、LRU 5946，other 3053 MiB，比刚开机时碎）。
- AuxOS 正常启动，无 PANIC，无 SMMU/stage-2 fault：`total available memory size 11.30 GiB`。同一天的 2 MiB 方案各次是 10.37–11.04 GiB。
- **新现象**：`DPU pipe 0 frame timeout, frames 0/1`（从 8.25 s 起持续）→ lvgl Present 超时 → window-manager/desktop-session 反复重启，屏幕不出桌面。之前 2 MiB 方案的几次（如 auxlog-1212-003129）都是 0 次。
  - 已排除：`pfn_to_page` 二分查找、sweep 改动与原逻辑等价（逐条核对）；dense 模式下退回线性查找。
  - 未定：是随机的已知显示问题（见 issues.md，KEEPDISPLAY 下曾出现同样的 frame timeout），还是页精度交接把某个仍被设备 DMA 的页交给了 AuxOS。需要再跑一次看能否复现；能复现的话用 `full_mem_min_pages=512` 对照（段数接近旧方案，只多一点内存）。

### 第二次（02:38，[auxlog-1212-023809](file:///home/qiuqiu/kexec/tmp/auxlog-1212-023809/aux.log)）

- 跳转前 buddy 9706、LRU 2355；1802 段 / 12610 MiB；AuxOS `total available` **12.23 GiB**，无 PANIC。
- frame timeout 原样复现（wm 超时 12、Present 3、frame 7，与第一次计数完全相同）。
- **但 2 MiB 旧方案的 [auxlog-1211-225112](file:///home/qiuqiu/kexec/tmp/auxlog-1211-225112/aux.log)（10.95 GiB）也是同一组计数**，命令行相同。所以这是 bootlogo 交给桌面（lvgl Present）时的既有显示问题，不是页精度交接引入的。其余旧运行没撞上，是因为它们的日志在桌面起来前就结束了（s2probe 等测试）或桌面没打日志。显示问题另查，见 issues.md。

## 第二步：细分 other，交出"可证明只被 CPU 用"的三类（02:47 / 02:54）

kexec-lkm 在 `fm_scan` 开头（exec 时是 machine_shutdown 之后、单 CPU）建三张 PFN 位图，`fm_classify` 判 other 前查位图（模块参数 `full_mem_proven`，位掩码 1 vmalloc / 2 memmap / 4 内核镜像，默认 7）：

- **vmalloc**：遍历 `vmap_area_list`（kallsyms，持 `vmap_area_lock`），只取 `VM_ALLOC` 且不带 `VM_IOREMAP|VM_MAP|VM_DMA_COHERENT|VM_UNINITIALIZED|VM_MAP_PUT_PAGES` 的区：VMAP 内核栈、模块、percpu 分块（无 pages 数组，用 `vmalloc_to_page`）、vmalloc 缓冲。vmap/dma_alloc_coherent/ioremap 不是 VM_ALLOC，可能是设备或别的 VM 的页，不交。
- **memmap**：struct page 数组的 VA 逐页 `AT S1E1R` 翻译（vmemmap 是块映射）。
- **内核镜像**：`[_stext, __init_begin)`，即 text+rodata；不碰 data/bss（可能有设备还在写的静态缓冲）。

跳转后仍活着的只有 sandbox、stub 页和 stub 页表（都是 `alloc_page`，不在这三类）；没关的设备（显示、DSP）只往分给它们的 dma-buf / dma_alloc_coherent / carveout 里 DMA，也都不在这三类。

| | 关闭 | 开启 |
|---|---|---|
| dry-run 可交 | 12637 MiB / 1870 段 | 13367 MiB / 2065 段 |
| 证明类 | — | vmalloc 329 + memmap 241 + 内核镜像 28 MiB |
| other 剩余 | 2289 MiB | 1692 MiB（compound 629、kernel 945、reserved 95） |

上机：[auxlog-1212-024725](file:///home/qiuqiu/kexec/tmp/auxlog-1212-024725/aux.log) 交 13294 MiB / 2134 段，AuxOS **12.89 GiB**；[auxlog-1212-025456](file:///home/qiuqiu/kexec/tmp/auxlog-1212-025456/aux.log) 交 13338 MiB，AuxOS **12.93 GiB**。

### 全内存写读校验（AuxOS `fmtouch=<秒>`，`kernel/mm/page_alloc/fmtouch.c`）

PROBE_INIT 时把空闲页拿到只剩 96 MiB，每个 8 字节写地址相关图样，等 N 秒，再全部校验；每 512 MiB 打一行带物理地址的进度（被借出的页一写就 stage-2 abort，能定位）。`fmtouch=5`：**12474 MiB / 4644 块全写全读，0 坏字，无 abort，last_hyplog 干净 → PASS**。说明交出的页里既没有借给别的 VM 的，也没有被跳转后仍在跑的设备 DMA 写坏。

顺带：这次桌面正常（frame/Present/wm 超时全 0）。fmtouch 让桌面晚起约 7 s，说明那个 DPU frame timeout 可能和桌面起得太早（显示接管还没稳定）有关，可作为显示问题的线索。

### 剩下的 other（约 1.7 GiB）

- compound 629 MiB：dma-buf 堆 / GPU 等非 LRU 复合页。里面有借给 VM 的（secure 堆）、也有显示还在扫的帧缓冲（KEEPDISPLAY），不能凭页状态交。
- kernel 945 MiB：普通内核分配（alloc_pages 直接拿的），含驱动页池、dma_alloc_coherent、可能借出的页。
- reserved 95 MiB：memblock 保留里除 memmap/内核镜像以外的部分（可能含 TZ 静态区）。
这部分再细分要逐个识别来源（dma-buf 遍历 + mem_buf 独占判断等），或走 s2probe 探测（方案 3）。

## 第三步：批量探测剩余页 + 延时校验（03:11，[auxlog-1212-031120](file:///home/qiuqiu/kexec/tmp/auxlog-1212-031120/aux.log)）

kexec-lkm `probe_list=1`：exec 时把 other/pinned 页按"连续 + 同类"合并成 `struct fm_probe_ent {u64 addr; u32 pages; u32 kind}`（uapi，kind=KEXEC_LKM_PROBE_*），写进自己 `alloc_pages` 的连续缓冲（最多 2 MiB / 131072 条），`/chosen` 放 `kexec-lkm,probe-list`(u64 物理地址) 和 `kexec-lkm,probe-count`(u32)。缓冲本身、stub 页、stub 页表剔除；`probe_classes` 默认不含 reserved/invalid（reserved 里可能有 xPU 区，碰了是 SError）。跳转前对缓冲 dc civac。

AuxOS `fmprobe=<秒>`（`kernel/arch/arm64/cpu/fmprobe.c`，PROBE_INIT）：和自己内存表重叠的段跳过；每页经 Device 映射探测读 + 原值写回（fixup 兜底）；能访问的连续页用 Normal-NC 映射（只覆盖能访问的页）写地址图样；等 N 秒后校验；按类别统计并打出借出段/被写段（各最多 32 行）。只诊断，不加进分配器。

结果（列表 28343 条 / 1920 MiB，等 5 s）：

| 类别 | 总计 | 跳过 | 借出(stage-2 abort) | 只读 | 被设备写 | 干净 |
|---|---|---|---|---|---|---|
| ref0 | 22 | 0 | 0 | 0 | 0 | 21 |
| compound | 672 | 11 | 14 | 0 | 0 | 647 |
| file | 240 | 0 | 0 | 0 | 0 | 240 |
| kernel | 950 | 83 | 138 | 0 | 0 | 729 |
| pinned | 33 | 0 | 0 | 0 | 0 | 33 |
| **合计** | **1920** | **95** | **152** | **0** | **0** | **1672 MiB** |

- 152 MiB 借出页全部是可恢复 abort，探测期间内核一直活着（1920 MiB 1.9 s 探完）。借出段多为 2 MiB/512 KiB 对齐的整块（0x84800000、0x89e00000、0xb3c00000… 以及 0x89e8c0000 一带大量 2 页的小段）。
- 跳过的 95 MiB 是和 AuxOS 内存表重叠的（多半是 DT 里的 CMA/保留区，Android 从里面分配过）。
- 5 s 内没有任何页被设备写过。**注意窗口只有 5 s**：低频写的设备（modem 网络事件、音频）可能没被抓到，正式回收前应拉长窗口或多次校验。
- 跑完后 AuxOS 出帧时 hyp `QHEEBSP FATAL`（`VMMap_NoCommit failed 11` → `ACSmmuMapAndUpdateListExt failed 7` → TZ 安全看门狗）复位。同样的 FATAL 在没跑 fmprobe 的 030125(s2probe)、025456(fmtouch) 也出现，都是紧跟 `native cold INTF_1 frame complete`；一直 frame timeout 的几次没有。是显示接管走 hyp SMMU 映射的既有问题，与探测无关（见 issues.md）。

结论：剩下 1.9 GiB 里约 **1.67 GiB 能访问且 5 s 内无设备写入**，若都收回，AuxOS 可到 ~14.5 GiB。回收要 AuxOS 在探测后把干净页加进分配器（hotplug 注册 + 线性映射 + online，即之前漏建映射的那条路）。

## 回收前的风险复核（网络检索 + 本地日志，2026-12-12）

- Linux 社区共识：kexec 时没停的 DMA 会写坏新内核内存，是公认的现实问题。Graf 的 CMA kexec 补丁就是专门用"旧内核眼里已分配、保证没人乱写"的内存放新内核（patchew 20250521152934）。arm-smmu 关机时切 bypass 还是 abort 的争论也是为此（lore: "Why is the ARM SMMU v1/v2 put into bypass mode on kexec?"）。
- GIC LPI pending 表：kexec 后被 GIC 继续写、坏掉新内核的先例有好几起（Amazon 2025-06 vLPI；Marc Zyngier 的 LPI 表 memreserve 方案）。warsaw 的 GIC 是 "LPI capable"，AuxOS 有 `gic_v3_preserve_boot_tables`，要确认它保留的区域在探测前已经进了内存表（会被跳过）。
- Gunyah 有三种转移：lend（原主失去访问，探测能识别）、share（**原主保留访问**，对方 VM 也能写，探测识别不了）、donate。`gunyah_rm_mem_share` 在 ACL 只有一项时走 LEND。所以 share 给 TUI/OEM VM 的页会被判"干净"，靠延时窗口才可能抓到。
- **本地关键事实**：AuxOS 带 `arm_smmu.handoff=1` 时，apps-smmu 会"preserving 96 firmware SMMU stream mappings and context configuration"，kgsl-smmu 保留 4 个。也就是 Android 时期的上下文和页表**跳转后仍然有效**，DSP/IPA 等设备经它们做的 DMA 不会被拦住。由此带来两个探测看不到的风险：
  1. 这些上下文的 **SMMU 页表页**本身在 HLOS 内存里（"kernel" 类）。回收后一旦被覆写，SMMU 就按垃圾翻译，设备 DMA 可能写到任意物理地址，包括 AuxOS 自己的内存。fmprobe 已经往这类页写过图样，5 s 窗口看不出来，因为页表只被 SMMU 读。
  2. 这些页表**映射着的 DMA 目标页**：可能是 kernel/compound 类，也可能是 slab 类。slab 类已经按"安全"在 FULL_MEM 里交出去了。
- 结论：一次性回收之前，必须先把"保留下来的 SMMU 上下文能访问到的页"（页表页 + 所有叶子输出页）排除。做法：kexec-lkm 在 exec 时读 apps-smmu/kgsl-smmu 各上下文的 TTBR，按 LPAE 格式遍历页表，把表页和输出页标成排除，同时作用于 `/memory` 和探测列表。

## 第 1 步：排除 SMMU 能访问到的页（已实现并上机，03:31，[auxlog-1212-033104](file:///home/qiuqiu/kexec/tmp/auxlog-1212-033104/aux.log)）

kexec-lkm `full_mem_smmu`（默认 1）：`fm_pv_alloc` 时 ioremap 所有 `qcom,qsmmu-v500` 节点里名字不含 kgsl 的（即 apps-smmu 0x15000000），扫描时按 SMMUv2 布局（IDR1 PAGESIZE/NUMPAGENDXB/NUMCB）找 context bank：`SCTLR.M=1` 的读 TCR/CBA2R，按 TG0/TG1、T0SZ/T1SZ、EPD0/EPD1 遍历 TTBR0/TTBR1 的 LPAE 4K 页表（AArch32 LPAE 也支持），表页和叶子输出页（block 整段）都记进 `sc->smmu` 位图。这个位图**优先于所有类别**：buddy/LRU/slab/证明类一概不交，也不进探测列表；sandbox 里命中的只计数报警。还查 SMR/S2CR 有没有 bypass 流。`page_is_ram` 在 GKI 没导出给模块，改走 kallsyms。kgsl-smmu 不读：GPU 断电后读它的寄存器可能挂总线，而且 GPU 已经停了。

| | dry-run（Android 活着） | exec（device_shutdown 之后） |
|---|---|---|
| 活着的上下文 | 49 | 49 |
| 页表页 | 2671 | 2674 |
| 读不了的表 / bypass 流 | 0 / 0 | 0 / 0 |
| 能访问 / 被排除 | 438 / 437 MiB | 453 / 451 MiB |
| sandbox 内命中 | 0 | 0 |

开关对比（同一时刻 dry-run）：交出的 slab 526→508、buddy 4800→4798、可交总量约 -32 MiB；探测列表 1845→1428 MiB（**-417 MiB**）。也就是：
- 原方案确实把约 20 MiB 设备还能 DMA 到的页交了出去，现在堵上了；
- 之前"1.67 GiB 干净页"里约 400 MiB 是 SMMU 仍映射着的 DMA 缓冲。修正后能回收的上限约 1.4 GiB 减去借出部分，大约 1.2 GiB。

AuxOS 12.92 GiB，正常运行。

## 第 2 步：GIC（不需要改）

Android 启用了 ITS 和 LPI（device 表 0x81b00000 indirect、collection 0xe375a000、property 0xe3770000、per-CPU pending 0x81980000 起各 64K）。会被 GIC 主动写的只有 pending/property 表，AuxOS `gic_v3_preserve_boot_tables` 在 `mm_init` 前已登记成 MEM_RESERVED。AuxOS 的 ITS 驱动探测时先关 ITS 等静止，再用自己新分配的表和命令队列，不沿用 Android 的；ITS 只在执行命令时写表，跳转后到重配前没人下命令。ITT 被覆写最多导致 LPI 号错乱，pending 位仍落在已保留的表里。

## 第 3 步：一次性回收（03:40，[auxlog-1212-034049](file:///home/qiuqiu/kexec/tmp/auxlog-1212-034049/aux.log)）

kexec-lkm：被 `full_mem_min_pages` 丢掉的短安全段也放进探测列表（kind `KEXEC_LKM_PROBE_SAFE`=9），让它们在 AuxOS 里一起并进内存表；`probe_classes` 默认 0x3ff 去掉 reserved/invalid。

AuxOS `fmreclaim=1`（当时在 `kernel/arch/arm64/cpu/fmprobe.c`，和诊断模式 `fmprobe=` 共用探测/写图样代码；提交时改名 `fmreclaim.c`，只留回收模式）：
1. `mm_fmreclaim_early()`，挂在 `mm_phy_init()` 末尾，此时所有保留区（GIC LPI 表、ramoops、设备、DT 保留区）都已进表。早期没有 vmalloc，用 vmalloc 区顶端两个 64 MiB 的临时窗口（按 LIFO 使用：探测用 Device 映射，写图样用 Normal-NC），unmap 后刷 TLB。跟内存表冲突的段跳过；借出/只读页丢弃；能访问的段写图样后以 `"memory"/MEM_AVAILABLE/RWX` 加进内存表，和 `/memory` 段合并。列表和段数组是早期分配，不释放。
2. `mm_fmreclaim_hold()`，挂在 `mm_init()` 里 `mm_mem_init()` 之后：对每段 `mm_page_range_alloc(EXACT)` 占住。占不到的是被开机元数据先用掉的，不校验，只计数。
3. PROBE_INIT（开机过程本身就是观察窗口，约 7 s）：通过线性映射 `cache_inv_data` 后逐页比对图样。整段干净就 `mm_page_range_unref` 放回 buddy；有页被改的整段永久占着，并打出地址。

结果：

| | |
|---|---|
| 探测列表 | 17142 条 / 1602 MiB（SMMU 已排除 451 MiB） |
| 早期探测耗时 | 约 3.3 s（0.08 → 3.38 s） |
| 跳过（与内存表冲突） / 借出 / 只读 | 104 / 129 / 0 MiB |
| 加进内存表 | 1369 MiB（17032 段，合并后内存表约 3000 条） |
| 占住待校验 / 被元数据先用 | 1345 / 23 MiB |
| 校验后释放 / 被改留下 | 1345 MiB / 14 页 |
| **AuxOS total available** | **14.27 GiB**（上一版 12.92） |

被改的两段：`0xe375a000` 1 页，正是 Android 的 ITS collection 表（开机日志 "Interrupt Collections @e375a000"）。AuxOS 关闭、重配 ITS 时 ITS 把缓存的表项写回了内存，推翻了"ITS 只在执行命令时写"的判断，被校验抓到。`0xaf6d93000` 13 页 kernel 类，来源未知。没有 PANIC 和 hyp FATAL，跑到 28.6 s。

遗留：
- 被开机元数据先用掉的 23 MiB 没校验过。
- 窗口之后才开始写的（share 给其他 VM 的内存等）抓不到。
- ITS 的 device/collection 表可以在 kexec-lkm 里读 GITS_BASER 直接排除，不必靠校验去碰运气。
- 内存表约 3000 条，打印一遍要约 0.7 s。

## ITS 表排除（03:48，[auxlog-1212-034844](file:///home/qiuqiu/kexec/tmp/auxlog-1212-034844/aux.log)）

kexec-lkm 在 `fm_smmu_map` 时一起 ioremap 所有 `arm,gic-v3-its` 节点（warsaw 只有 `msi-controller@0x16040000`）；扫描时读 `GITS_CBASER`（命令队列）和 `GITS_BASER0..7`：有效（bit63）且 Type 非 0 的表按 `(Size+1)*PageSize` 整段排除；indirect（bit62）的读一级表，有效项（bit63）指向的二级页也排除。全部并进"设备可达"位图（就是 SMMU 用的那张），优先于所有类别。ITT 的指针在实现定义格式的 device 表项里，找不到，照旧靠校验兜底。

dry-run 和 exec：2 张表 + 命令队列 + 二级页，共 1100 KiB。上机：列表 1598 MiB，加进内存表 1373 MiB，占住 1352 MiB，**0 页被改**，全部放回分配器；AuxOS 14.27 GiB；hyp 日志只有我们设的看门狗正常咬回，没有 FATAL。

## 移除 sandbox-only 模式（2026-12-12）

全内存交接现在是 kexec-lkm 唯一的模式：exec 一律扫描并改写 `/memory`，`KEXEC_LKM_F_FULL_MEM` 定义已删，bit 2 留空忽略（老脚本传 `--flags 4` 仍可用）。加载器 load 时仍先把 `/memory` 写成 sandbox，作为跳转后改写失败时的兜底（那时已过不可回头点）。s2probe 的 gone/ctrl 页原来要求 sandbox-only，现在改为加进排除表、不进探测列表（它们是 `alloc_page` 的 kernel 类，本来就不进 `/memory`）。`tmp/ab.sh` 去掉了 `EXECFLAGS=4`/`--flags 4`。

### sandbox-only 残留清理（2026-12-12 04:00，[auxlog-1212-035948](file:///home/qiuqiu/kexec/tmp/auxlog-1212-035948/aux.log)）

- 注释/参数说明：uapi 文件头、模块里"/memory 交接"一节（删掉"sandbox-only 浪费内存""粒度 2 MiB"的旧说法，2 MiB 现在只用于整块落在 sandbox 时跳过逐页检查）、各模块参数的 `FULL_MEM:` 前缀、probe_prep 的默认 VMID 说明（CDSP→CP_PIXEL 0xa）、一句重复注释。`full_mem_*` 参数名保留，免得打断现有脚本。
- **sandbox 大小**：原来 AuxOS 默认 `--mem 512`，是 sandbox 就是全部内存那会儿定的。加载器的 `--mem` 现在默认自动：内核（含 text_offset）按 2 MiB 取整 + 2 MiB 余量 + initrd + 一个 2 MiB 的 DTB 槽位（AuxOS 约 44 MiB）。分配后先按实际放置顺序试放一遍，碎片导致放不下就翻倍重试（上限 512 MiB）；显式给了 `--mem` 就不重试。`kexec-run.sh` 只在设了 `MEM` 时才传 `--mem`。
- 上机：44 MiB 被拆成 3 块放不下 → 自动重试 88 MiB（40+48）→ AuxOS 正常，14.27 GiB，回收 1362 MiB。
- 保留：load 阶段仍把 `/memory` 先写成 sandbox，作为 exec 改写 DTB 失败时的兜底（那时已过不可回头点）；对应的 "sandbox only" 报错提示也保留。

## 提交前整理（2026-12-12）

删掉验证用的测试和调试代码，只留功能本身：

- AuxiliaryOS：删 `s2probe.c`（借页探测验证）、`fmtouch.c`（全内存写读校验）、`gunyah_wdt.bite_ms`（一次性咬回调试）；`fmprobe.c` 改名 `fmreclaim.c`，去掉诊断模式 `fmprobe=<秒>`（vmalloc 路径、等待后校验），只剩 `fmreclaim=1`。上文提到的 `fmtouch=`、`fmprobe=` 命令行已不存在。
- kexec-lkm：删 `PROBE_PREP`（ioctl 13，及 `qcom_scm_assign_mem` 解析、exec 里 s2probe 页的排除槽）、`HOTPLUG_TEST`（8）、写测试面包屑的 `CRUMB`（10）；用户态删 `probe-prep`、`hotplug`，`crumb` 只读。保留 IMEM 面包屑、`imem`、`reason`、`exec_reason`、`wdt_bite_ms`：没有串口时判断跳转死在哪一步、以及让手机自己咬回 Android，都靠它们。
- `scripts/kexec-run.sh`：删 `S2PROBE=1`；新增 `RECLAIM`，默认 1，即模块 `probe_list=1` + AuxOS `fmreclaim=1`；`RECLAIM=0` 只用页精度 `/memory`。
- 提交：AuxiliaryOS 三个提交（内存表/hotplug 扩容与线性化、arm64 可恢复探测访问、fmreclaim）；`~/kexec` 代码与脚本一个提交、文档单独一个提交。


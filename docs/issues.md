# 問題與修復

Redmi K80 Pro（`warsaw` / SM8750）`kexec-lkm` → AuxiliaryOS 移植中遇到的問題與修復彙總（按時間順序）。

## 1. 跳轉後隨機卡死（6–90 ms）
- **現象**：AuxOS 啟動不久整機掛死，看門狗咬死回 Android。
- **根因**：AuxOS 把 `apps-smmu` 的所有 S2CR 設成 `FAULT`，Android 仍在運行的 DMA 主設備（GPI 等）被攔死導致 SoC 掛死。
- **修復**：[arm-smmu/platform.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/soc/iommu/arm-smmu/platform.c) 新增 `arm_smmu.handoff=1`（Gunyah 中介模式下保留韌體映射，AuxOS 複用原有上下文號並換頁表）。

## 2. 記憶體只有沙盒大小
- **修復**：`EXECFLAGS=4`（`KEXEC_LKM_F_FULL_MEM`），exec 時掃描僅交出屬於 HLOS 的 2 MiB 塊並原地改寫 DTB `/memory`（最多 600 段）；AuxOS `MEM_MAP_MAX` 改為 1024。（2026-12-12：已改為頁精度、且是唯一模式，舊的 sandbox-only 模式與該旗標已移除，見 mem-mixed-pages.md。）
- **結果**：實測約 10.74–11.4 GiB，無 SEA。

## 3. DSI 首條面板命令報 EIO（`DLN0_PHY_ERR=0x1000`）
- **現象**：命令觸發約 0.1 ms 後回 `EIO`，`DLN0_PHY_ERR=0x1000`。
- **修復**：[qcom-dsi/transfer.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/qcom/qcom-dsi/transfer.c) `dsi_command_view()` 將殘留的 DLN0 PHY 爭用降為警告（對齊主線 `dsi_err_worker()`），命令成敗改看 DMA 完成、ACK 與逾時。
- **結果**：開屏命令完成，`/dev/fb0` 為 1280x2772。（註：熄屏/關顯示下的 8 次 `DLN0` 爭用根因見第 5 節。）

## 4. 整屏花屏（10 bpc DSC 配置缺失）
- **現象**：面板點亮但整屏塊狀噪點；`INTF_1` 正常完成幀。
- **根因**：面板為 10 bpc DSC 屏，SDE v12 + widebus 需三處同時設定：
  1. [qcom-dsi/hardware.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/qcom/qcom-dsi/hardware.c)：依 `qcom,mdss-dsi-bpp` 設 `CMD_CFG0` DST_FORMAT = `9`（RGB101010）。
  2. [dpu/core.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/qcom/dpu/core.c) `dpu_dsc_enable()`：`bpc > 8` 時 `ENC_DF_CTRL` 置 bit 12。
  3. 同上：`DSC_CFG` 不置 bit 17，改將 `DSC_4HS_MERGE_CFG/EN` 寫 0。
- **結果**：在 `KEEPDISPLAY=1` 亮屏下整屏清晰（[auxlog-1211-015027](file:///home/qiuqiu/kexec/tmp/auxlog-1211-015027/aux.log)）；對照移除此三處後每幀逾時（[auxlog-1211-020007](file:///home/qiuqiu/kexec/tmp/auxlog-1211-020007/aux.log)）。

## 5. 熄屏或 `KEEPDISPLAY=0` 後 kexec 花屏（每幀僅寫 ~150–200 行、`DLN0 0x1000`）
- **現象**：`KEEPDISPLAY=1` 等螢幕完全熄滅（[auxlog-1211-022219](file:///home/qiuqiu/kexec/tmp/auxlog-1211-022219/aux.log)）或 `KEEPDISPLAY=0`（經 `msm_pdev_shutdown()`）跳轉時，TE 無脈衝、每輪 8 次 `DLN0 0x1000`、僅頂部 ~150–200 行寫入；亮屏或 AOD 尚未關閉時跳轉（[auxlog-1211-022027](file:///home/qiuqiu/kexec/tmp/auxlog-1211-022027/aux.log)）則全屏正常。
- **根因**：`warsaw` 在 DSI0 與 OLED 面板間串接 Novatek VIS 顯示協處理器（`spi@888000/nvt`，`novatek,vis-display`）。Android `msm_drm.ko` 會在 AOD 結束或 `msm_pdev_shutdown()` 時執行 `vis_gpio_power_off()` 切斷其供電，導致 Analog Bypass 通路失效。詳見專文與完整排除紀錄：[vis-display-bypass.md](file:///home/qiuqiu/kexec/docs/vis-display-bypass.md)。
- **臨時與正式修復**：
  - 保留基礎顯示修復：MDSS GDSC/core clock(cesta)、`MDSS_MIN_MDP_BW`、DSI downstream 時鐘拓撲、`display_no_firmware_fb`、`MEM_MAP_MAX` 1024、`gunyah_wdt.disable`/`bite_ms`。已清理的早期二分 patch 見 [auxos-wip-full-20261211.patch](file:///home/qiuqiu/kexec/tmp/auxos-wip-full-20261211.patch)。
  - 上機以 `dbg.poke` 拉高 `vsel`(GPIO95) + `always08`(GPIO2) → `always18`(GPIO14) 後，熄屏（[auxlog-1211-004843](file:///home/qiuqiu/kexec/tmp/auxlog-1211-004843/aux.log)）與 `KEEPDISPLAY=0`（[auxlog-1211-005040](file:///home/qiuqiu/kexec/tmp/auxlog-1211-005040/aux.log)）均 0 次 `DLN0` 且整屏清晰。
  - **正式驅動**：實裝狀態感知版 [novatek-vis.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/bridge/novatek-vis.c) 並移除 `dbg.*` 臨時開關（無 `dbg.poke`）：
    - 亮屏 `KEEPDISPLAY=1`（[auxlog-1211-182054](file:///home/qiuqiu/kexec/tmp/auxlog-1211-182054/aux.log)）：偵測 Bypass 已就緒且不重設腳位，`0` 次 `DLN0`、完整出幀（`5949 ms`，`DMA 0x10da000`）。
    - 熄屏 `KEEPDISPLAY=1`（[auxlog-1211-182921](file:///home/qiuqiu/kexec/tmp/auxlog-1211-182921/aux.log)；初版 [auxlog-1211-010814](file:///home/qiuqiu/kexec/tmp/auxlog-1211-010814/aux.log)）：`0` 次 `DLN0`、完整出幀（`6027 ms`，`DMA 0x199000`）。
    - 熄屏 `KEEPDISPLAY=0`（[auxlog-1211-181130](file:///home/qiuqiu/kexec/tmp/auxlog-1211-181130/aux.log)）：經 `msm_pdev_shutdown()` 後仍 `0` 次 `DLN0`、完整出幀（`5945 ms`，`DMA 0x10c3000`）。
    - 亮屏喚醒後 `KEEPDISPLAY=0`（[auxlog-1211-182225](file:///home/qiuqiu/kexec/tmp/auxlog-1211-182225/aux.log) 等）：`novatek-vis` 已正常拉起 Bypass（`0` 次 `DLN0`、開屏命令與 `TE` 正常），但活躍顯示狀態下跑 `msm_pdev_shutdown()` 另撞獨立的 `DPU pipe 0 frame timeout (frames 0/1)`。

## 6. Android 第一屏卡很久（已修）
- **根因與修復**：`/data` 的 `security.sehash` xattr 與 file_contexts 不符導致每次開機耗時 77–79 s 重標；透過 `/data/local/tmp/seh3.sh` 修復後降至 3.9 s。系統更新後若 file_contexts 變更需重跑。

## 注意
- **禁止**在 Android 下啟用 `sde_dbg` `dump_mode=1` 再寫 `dump`（會直接重啟）；讀 DPU 暫存器用 `<blk>_off` + `sde_reg` 並保持畫面更新。
- **禁止**在 Android 下 `cat /sys/kernel/debug/regmap/af00000.clock-controller/registers`（熄屏電源域關閉會同步外部中止 panic）；單時鐘改讀 `clk/<name>/clk_print_regs`。
- **kexec 抓日誌**：`warsaw` 正常重啟會清空 pstore，務必搭配 `MODARGS="wdt_bite_ms=20000"` （2026-12-12 起全內存交接是唯一模式，不再需要 `EXECFLAGS=4`）；若 `memscan` 長期低於 `9500 MiB`，先重啟手機再測。

## 待辦
- GPI 收不到完成中斷（目前靠輪詢兜底）。
- 定位亮屏喚醒狀態下 `KEEPDISPLAY=0`（經 `msm_pdev_shutdown()`）出現的 `DPU pipe 0 frame timeout, frames 0/1`（已證實與 VIS `DLN0` 花屏無關；待比對 `RDT` 與 REG-DMA `0xaf80000` 復位）。
- 確認 `novatek-vis` 正式驅動穩定消滅 `DLN0` 後，評估是否收緊 `DLN0` 降級策略與移除早期調試痕跡。

- 2026-12-12：AuxOS 开机画面真正出帧（`native cold INTF_1 frame complete`）后不久，hyp `VMMap_NoCommit failed 11` → `ACSmmuMapAndUpdateListExt failed 7` → `QHEEBSP FATAL` → TZ 安全看门狗复位（auxlog-1212-025456 / 030125 / 031120）。一直 `DPU pipe 0 frame timeout` 的运行（023809 / 024725）没有。疑为显示接管时经 hyp-mediated SMMU 建映射失败。查 hyp 日志要 grep `FATAL|Abort:`（大写）。

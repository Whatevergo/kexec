# Redmi K80 Pro（warsaw）熄屏 / 關顯示 kexec 花屏根因與 `novatek,vis-display` Bypass 修復

## 1. 問題現象

在 Redmi K80 Pro（`warsaw` / SM8750）由 Android 透過 `kexec-lkm` 跳轉 AuxiliaryOS 時，只要跳轉時顯示處於「完全關閉」狀態——包含：
- `KEEPDISPLAY=1` 下先按電源鍵熄屏、等待約 15–20 秒進入完全滅屏（[auxlog-1211-022219](file:///home/qiuqiu/kexec/tmp/auxlog-1211-022219/aux.log)），或
- `KEEPDISPLAY=0` 放任 `msm_drm` 執行 `msm_pdev_shutdown()` 關閉顯示（[orig.dts](file:///home/qiuqiu/kexec/tmp/orig.dts) 環境下的早期失敗）

AuxiliaryOS 雖能完成開屏序列並送出幀完成中斷，但實際畫面呈現：
1. 每條 DSI LP 開屏命令皆觸發 `DLN0 PHY error 0x1000`（每輪累計 8 次，LP0 爭用）；
2. 面板 TE 腳（GPIO86）完全無脈衝；
3. 每幀僅寫入頂部約 150–200 行，其餘區域呈現彩色塊狀噪點／花屏。

相對地，若跳轉時仍保留亮屏或尚在 AOD 熄屏顯示中（[auxlog-1211-022027](file:///home/qiuqiu/kexec/tmp/auxlog-1211-022027/aux.log)），AuxiliaryOS 即便走冷啟動（重置面板、重發開屏命令），依然是 **0 次 `DLN0 PHY error`** 且整屏清晰。

## 2. 根本原因：`novatek,vis-display` 協處理器掉電

`warsaw` 在 SM8750 的 DSI0 控制器與 OLED 面板之間串接了一顆 **Novatek VIS 顯示協處理器**（獨顯／MEMC 晶片），掛在 DT 的 [orig.dts](file:///home/qiuqiu/kexec/tmp/orig.dts#L25423-L25461) `spi@888000/nvt` 節點：

- `compatible = "novatek,vis-display"; status = "ok";`
- Android 核心模組 [msm_drm.ko](file:///home/qiuqiu/kexec/tmp/re/msm_drm.ko) 中的 `is_mi_dev_support_nova()` 對 `warsaw`（且 `country_version=0`）回傳 `1`。
- 當螢幕進入 AOD 約 15 秒後完全熄滅時，Android 會執行 `vis_gpio_power_off()`（kernel log 印出 `[VIS_INFO]...ASIC Power Off Done`）；在 `KEEPDISPLAY=0` 走 `msm_pdev_shutdown()` 時亦會關閉這組供電。
- 該協處理器掉電後，無法維持從 SoC DSI0 直通面板的 **Analog Bypass** 通路（LP/HS 電平與終端阻抗異常），因此 SoC 與面板間每條 LP 命令都會回報 `DLN0 PHY error 0x1000`（LP0 爭用），TE 與整幀寫入隨之異常。
- 先前將焦點放在 DPU/DSI/PHY/CESTA/CRM，是因為 `vis_gpio_power_off()` 的觸發時機正好與 AOD 結束後 CESTA 關閉同時發生。

## 3. 硬體與 DT 資源明細

### 3.1 `spi@888000/nvt` 腳位與時鐘

整理自 [orig.dts](file:///home/qiuqiu/kexec/tmp/orig.dts#L25423-L25461)、[pinctrl](file:///home/qiuqiu/kexec/tmp/orig.dts#L7004-L7028) 與 [qcom,sun-tlmm](file:///home/qiuqiu/kexec/tmp/orig.dts#L1244-L1252)（GPIO 基址 `0x0f100000 + N * 0x1000`）：

| DT 屬性 | Phandle / Cell | TLMM GPIO | IN_OUT 實體位址 (`+0x04`) | 說明 / Bypass 狀態 |
|---|---|---:|---|---|
| `nvt,always08` | `<0x27 0x02 0x00>` | GPIO 2 | `0x0f102004` | 0.8V 供電致能（Bypass 需拉高） |
| `nvt,always18` | `<0x27 0x0e 0x00>` | GPIO 14 | `0x0f10e004` | 1.8V I/O 供電致能（Bypass 需延時後拉高） |
| `nvt,ready` | `<0x27 0x0f 0x00>` | GPIO 15 | `0x0f10f004` | 協處理器 Ready 狀態輸入 |
| `nvt,xtalEN` | `<0x27 0x3c 0x00>` | GPIO 60 | `0x0f13c004` | 外部晶振致能；`pinctrl-0` (`0x77b`) 預設 `output-high`，Bypass 模式應保持低電平 |
| `nvt,abnormal` | `<0x27 0x45 0x00>` | GPIO 69 | `0x0f145004` | 異常旗標輸入 |
| `nvt,resetN` | `<0x27 0x53 0x00>` | GPIO 83 | `0x0f153004` | 協處理器復位（Bypass 模式保持低電平） |
| `nvt,vsel` | `<0x27 0x5f 0x00>` | GPIO 95 | `0x0f15f004` | 電壓／Bypass 模式選擇（Bypass 需先拉高） |
| `clocks` (`mclk`) | `<0x36 0x11>` | — | — | `RPMH_DIV_CLK1`（可選；AuxOS `profile_sm8750` 尚未登錄） |

> [!WARNING]
> **SM8750 TLMM 偏移陷阱**：DT 中 `qcom,sun-tlmm` 的 `reg = <0x0f000000 0x202000>` 實際控制區段起始偏移 `.reg_base = 0x100000`，真實 GPIO 暫存器在 **`0x0f100000 + N * 0x1000`**。早期直接探測 `0x0f03c000` 曾觸發匯流排掛死直至看門狗重啟（[auxlog-1211-003922](file:///home/qiuqiu/kexec/tmp/auxlog-1211-003922/aux.log)）。

> [!NOTE]
> **kexec 日誌採集條件**：裸執行 [kexec-run.sh](file:///home/qiuqiu/kexec/scripts/kexec-run.sh) 若未傳入 `wdt_bite_ms=20000`（2026-12-12 前還須 `--flags 4`，現已是預設且唯一模式），`warsaw` 在一般重啟下會清空 pstore（例如 [auxlog-1211-004502](file:///home/qiuqiu/kexec/tmp/auxlog-1211-004502) 拉到舊日誌），且沙盒記憶體不足。驗證時必須同時確認 `MODARGS="wdt_bite_ms=20000"` 與 `memscan >= 9500 MiB`。

## 4. 已排除的假說與無效實驗彙總

在定位到 `novatek,vis-display` 之前，已透過 `fastboot boot`、Android debugfs 對照與臨時二分開關排除了所有 SoC 端與面板端假說（已清理的早期二分 patch 備份於 [auxos-wip-full-20261211.patch](file:///home/qiuqiu/kexec/tmp/auxos-wip-full-20261211.patch)）：

1. **DPU / DSI / PHY 暫存器與時脈**：對齊 `HS_TIMER_CTRL`（`0x49c3c`）、`panel-clockrate`（1.384 Gbps / byte 173 MHz / pixel 184.5 MHz）、SM8750 `dsc_latency`（initial_lines `2 -> 3`）、`PPB`（`0x280`）、`CTL_INTF_MASTER`、PHY HS 強度（`0x88`）後與 Android 現場暫存器完全一致，仍僅寫入頂部 ~200 行。
2. **電源模式、DMA 一致性與面板時序**：`dma.noncoherent=1`（惡化為全屏噪點）、`dsi.forcehpm=1`/`dsiphy.forcehpm=1`、HS 發送開屏命令、`lp11-init`、`vdda-0p9`/`1p2` 顯式設壓（0.88V/1.2V）均無改變；亮屏下 `dbg.panelcycle=20000`（[auxlog-1211-025327](file:///home/qiuqiu/kexec/tmp/auxlog-1211-025327/aux.log)）證實面板長斷電再冷啟動完全正常。
3. **CESTA / CRM 二分（`dbg.poke` / `dbg.mdpbw` / `dbg.noreg`）**：
   - 在壞狀態手動恢復 `scc_2=0x110`、`disp_cc=0x220`（[auxlog-1211-022908](file:///home/qiuqiu/kexec/tmp/auxlog-1211-022908/aux.log)）、`SW DRV2 AOSS=4`（[auxlog-1211-023206](file:///home/qiuqiu/kexec/tmp/auxlog-1211-023206/aux.log)）、組合恢復 `t5` 值（[auxlog-1211-030154](file:///home/qiuqiu/kexec/tmp/auxlog-1211-030154/aux.log)、[auxlog-1211-030357](file:///home/qiuqiu/kexec/tmp/auxlog-1211-030357/aux.log)）以及提升 `MDP` 帶寬下限至 `4 GB/s`（[auxlog-1211-024124](file:///home/qiuqiu/kexec/tmp/auxlog-1211-024124/aux.log)）全部仍然壞。
   - 反過來在亮屏好狀態把 `AOSS=0`、`disp_cc=0x10` 關掉（[auxlog-1211-023748](file:///home/qiuqiu/kexec/tmp/auxlog-1211-023748/aux.log)）依然全屏正常；而 `dbg.noreg=1 dbg.nophyreg=1`（[auxlog-1211-024918](file:///home/qiuqiu/kexec/tmp/auxlog-1211-024918/aux.log)）與清零 `HW DRV2 BW`（[auxlog-1211-025630](file:///home/qiuqiu/kexec/tmp/auxlog-1211-025630/aux.log)）只會造成每幀逾時，**不會**產生 `DLN0 PHY error 0x1000`。

## 5. 上機驗證結果

### 5.1 階段一：`dbg.poke` 直接恢復 TLMM GPIO（臨時驗證）

在 `qcom_mdss` 完成 GDSC/core clock 初始化之後、任何 DSI 初始化之前，以 `dbg.poke` 讀回 VIS 相關 GPIO 並依順序寫高 `vsel` (95) + `always08` (2) → `always18` (14)（保持 `xtalEN` 與 `resetN` 為低）：

| 測試場景 | 日誌目錄 | 跳轉前 VIS GPIO 狀態 | 關鍵結果 | 目視效果 |
|---|---|---|---|---|
| **熄屏後跳轉**（`KEEPDISPLAY=1`，已過 AOD / `ASIC Power Off Done`） | [auxlog-1211-004843](file:///home/qiuqiu/kexec/tmp/auxlog-1211-004843/aux.log) | GPIO 2/14/60/83/95 全為 `0` | `vsel`(95)/`always08`(2)/`always18`(14) 讀回 `0x3`；`DLN0 PHY error` = **0**；`6165 ms` 完成啟動；`INTF_1 frame complete: DMA 0x1b4000` | 整屏清晰 |
| **關顯示跳轉**（`KEEPDISPLAY=0`，`msm_pdev_shutdown()` 後） | [auxlog-1211-005040](file:///home/qiuqiu/kexec/tmp/auxlog-1211-005040/aux.log) | GPIO 2/14/60/83/95 全為 `0` | `vsel`(95)/`always08`(2)/`always18`(14) 讀回 `0x3`；`DLN0 PHY error` = **0**；`6219 ms` 完成啟動；`INTF_1 frame complete: DMA 0x119a000` | 整屏清晰 |

### 5.2 階段二：正式 `novatek-vis` 驅動驗證（無 `dbg.poke`）

已實裝具備初始腳位狀態感知與完整斷電重啟時序的正式驅動（[novatek-vis.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/bridge/novatek-vis.c)），並移除全部 `dbg.*` 臨時開關後上機驗證結果如下：

| 測試場景 | 日誌目錄 | `novatek-vis` 行為 | 關鍵結果 |
|---|---|---|---|
| **亮屏預設路徑**（`KEEPDISPLAY=1`，`Display State=ON`） | [auxlog-1211-182054](file:///home/qiuqiu/kexec/tmp/auxlog-1211-182054/aux.log) | `3.031309s` `analog bypass already active (vsel=1 0p8=1 1p8=1 rst=0 xtal=0)`（不重設既有 Bypass） | `DLN0` = **0**；`5949 ms` 完成啟動；`INTF_1 frame complete: DMA 0x10da000`；無逾時（通過） |
| **熄屏後跳轉**（`KEEPDISPLAY=1`，`ASIC Power Off Done` 後） | [auxlog-1211-182921](file:///home/qiuqiu/kexec/tmp/auxlog-1211-182921/aux.log)（初版 [auxlog-1211-010814](file:///home/qiuqiu/kexec/tmp/auxlog-1211-010814/aux.log) 同樣通過） | `3.166122s` `enabled analog bypass rails (init vsel=0 0p8=0 1p8=0 rst=0 xtal=0)` | `DLN0` = **0**；`6027 ms` 完成啟動；`INTF_1 frame complete: DMA 0x199000`；無逾時（通過） |
| **熄屏後關顯示**（`KEEPDISPLAY=0`，`Display State=OFF` + `msm_pdev_shutdown()`） | [auxlog-1211-181130](file:///home/qiuqiu/kexec/tmp/auxlog-1211-181130/aux.log) | `3.045589s` `enabled analog bypass rails` | `DLN0` = **0**；`5945 ms` 完成啟動；`INTF_1 frame complete: DMA 0x10c3000`；無逾時（通過） |
| **亮屏喚醒關顯示**（`KEEPDISPLAY=0`，`KEYCODE_WAKEUP; sleep 2` 後 `msm_pdev_shutdown()`） | [auxlog-1211-182225](file:///home/qiuqiu/kexec/tmp/auxlog-1211-182225/aux.log)（初版 [auxlog-1211-010941](file:///home/qiuqiu/kexec/tmp/auxlog-1211-010941/aux.log) / [auxlog-1211-011300](file:///home/qiuqiu/kexec/tmp/auxlog-1211-011300/aux.log) 現象一致） | `3.026464s` `enabled analog bypass rails (init vsel=0 0p8=0 1p8=0 rst=0 xtal=0)` | `DLN0` = **0**、`panel on commands complete`、`TE 0x4 sync 0x1` 正常（VIS Bypass 通過），但亮屏下直接 `msm_pdev_shutdown()` 另觸發獨立的 `DPU pipe 0 frame timeout (frames 0/1)` |

> [!NOTE]
> 早先初版驅動（[auxlog-1211-181357](file:///home/qiuqiu/kexec/tmp/auxlog-1211-181357/aux.log)）曾在亮屏 `KEEPDISPLAY=1` 無條件執行 `"sleep"` pinctrl 與拉低 `resetN`/`xtalEN` 而引發 `DPU pipe 0 frame timeout`；改為先讀取初始 GPIO 電平並跳過已就緒 Bypass 後，亮屏 `KEEPDISPLAY=1`（[auxlog-1211-182054](file:///home/qiuqiu/kexec/tmp/auxlog-1211-182054/aux.log)）已完全恢復正常。

## 6. 正式 AuxiliaryOS 驅動設計

1. **新增橋接驅動**：[novatek-vis.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/bridge/novatek-vis.c) 與標頭檔 [novatek-vis.h](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/bridge/novatek-vis.h)（`CONFIG_DISPLAY_BRIDGE_NOVATEK_VIS`）。
2. **SPI 總線綁定與初始狀態感知**：
   - `spi@888000` 啟用時，`qcom-geni-spi` 會列舉子節點 `"novatek,vis-display"` 並匹配 `spi_driver`。
   - Probe 時向 DT 節點取得可選的 `mclk` 時鐘（若尚未登錄則略過，僅作為未來相容保留）與 5 個供電／模式／控制 GPIO（`nvt,vsel`、`nvt,always08`、`nvt,always18`、`nvt,resetN`、`nvt,xtalEN`）；若 TLMM 尚未就緒則回傳 `EPROBE_DEFER`。
   - 先在不更動 pinctrl／方向的前提下讀取 5 根腳位初始電平：
     - **已處於 Analog Bypass**（`vsel=1`、`always08=1`、`always18=1` 且 `resetN<=0`、`xtalEN<=0`）：不重設或擾動任何腳位／pinctrl，直接標記就緒。
     - **部分或活動模式供電中**（任一腳為高）：依下游 `vis_gpio_power_off()` 順序先完整下電（拉低 `resetN` → 10 ms → 套用 `"sleep"` pinctrl 並拉低 `xtalEN` 與 `always18` → 10 ms → 拉低 `vsel` 與 `always08` → 10 ms），再走冷啟動上電。
     - **完全斷電狀態**（全為低）：套用 `"sleep"` pinctrl 並確保 `resetN`、`xtalEN` 為低電平，接著拉高 `vsel` 與 `always08`，等待 5 ms 後拉高 `always18`，再等待 11 ms 讓 Analog Bypass 穩定。
3. **與 DSI 控制器的就緒同步**：
   - [qcom-dsi/registration.c](file:///home/qiuqiu/kexec/src/AuxiliaryOS/kernel/drivers/interaction/display/qcom/qcom-dsi/registration.c) 在 `dsi_downstream_resolve()` 前呼叫 `novatek_vis_display_ready(fdt)`。
   - 若當前設備樹不存在啟用中的 `"novatek,vis-display"` 節點則立即放行；若存在且尚未完成初始化，則 `qcom-dsi` 回傳 `EPROBE_DEFER`，確保 DSI 控制器的所有 LP 命令皆在 Analog Bypass 上電完成後送出。

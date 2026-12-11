# HLOS stage-2 賦權在 AuxOS 內凍結全機

記錄：為擴內存做「探測被借出頁」實驗時，發現 AuxOS 自己發起任何改動 HLOS stage-2 的 SCM 賦權（`qcom_scm_assign_mem`）都會凍結整機。這也是 kexec 後重啟 ADSP 卡死的同一類根因。暫時擱置，本文存檔。

日期：2026-12-12。設備：warsaw / SM8750，Gunyah（QHEE）hypervisor，`TZ.XF.5.29-00450-PAKALA`。

## 現象

- 在 AuxOS 內對自己的一頁內存調 `qcom_scm_assign_mem`（HLOS 只讀 + CDSP 讀寫）時，SMC 不返回，且**整個 AuxOS 凍結**：另起的診斷線程連一拍 1 秒心跳都打不出，aux.log 停在發起賦權那一行。
- hyplog：guest（VMID 3 = HLOS）停止被調度（`last_pat` 不再前進），約 40 秒後 kexec-lkm 診斷用的看門狗咬死回 Android。hyp 本身沒有 panic，沒有 `Unhandled abort`。
- 失敗的賦權（如 CDSP 的 `global_sync` 返回 EINVAL）能很快返回；只有**成功路徑**（真正改動 HLOS stage-2）會凍結。
- CDSP 修復時走的是「保留 Android 已有賦權、不實際改動」的分支，所以不受影響；ADSP 重啟卡死發生在 authenticate/reset（同樣要把固件區從 HLOS stage-2 拿走）的 SMC 內部，是同一類問題。

## 機制（固件只讀逆向，hyp_a.img = GKPG 包，內含 QHEE 本體 + RM）

- 賦權走 `qhee_hyp_assign_add_memory`（hyp 本體 `sub_44C10`）。對普通內存只是打包發給 RM；動到 **HLOS 自己的 stage-2** 時：
  - `sub_2DDD0` 把請求寫進 hyp↔RM 消息隊列並敲門鈴（`sub_60AD0`）。
  - `sub_2A790` 把當前 vCPU 線程在 hyp 調度器裡阻塞（字串 `Scheduler block` / `Arm PV time block`，操作 `TPIDR_EL2+16` 當前線程的阻塞位圖）。
- 這是**睡眠式 SMC**：hyp 掛起發起的 HLOS vCPU，等 RM 處理完再喚醒。喚醒本應通過 SCM wait-queue 的 SPI 中斷（`qcom_scm_waitq_irq` → `complete()`）。
- AuxOS 開機時 `GET_VMID` 的 RM RPC 成功，證明 RM 通道本身是通的。

## 兩個推測，實驗把簡單那個否決了

1. ~~只是 waitq SPI 沒送達、單個睡眠線程醒不來~~ —— **否決**。若只是一個線程睡死，其餘 CPU 照常，診斷線程應能打出心跳。實測連心跳都沒有 → **全機凍結**，不是單線程。
2. hyp 改 HLOS 自己正在運行的 stage-2 時，需要讓**所有 HLOS vCPU 參與/靜默**（典型是暫停整個 HLOS VM 或跨核 rendezvous）。AuxOS 沒有實現響應 hyp 這個請求所需的機制，於是所有核一起卡住。當前證據傾向此解，但未逆到發出暫停/rendezvous 的確切 hyp 代碼與 AuxOS 缺失的響應端。

## 還沒證實/待逆的點

- hyp 在賦權成功路徑上到底怎麼讓其他 HLOS vCPU 靜默：是暫停整個 VM，還是給每個 vCPU 發 IPI/doorbell 等 ack。入口候選：`sub_98A80`（`HYP VMMap Permissions assign`）、`sub_B004C` / `sub_AFF18`（`ACCheckAndLockHLOSRegion` / `FillHLOSRegionMapInfo`，真正翻 HLOS stage-2 權限）。
- AuxOS 側需要補的響應端是什麼（哪個中斷/doorbell/vCPU 陷入）。
- Android 開機時是否向 hyp 做過某種註冊握手（字串 `qhee_hyp_client_register`），AuxOS 沒做。

## 影響與結論

- **AuxOS 側任何真正改動 HLOS stage-2 的 SCM 賦權都會凍結全機**，包括：想收回 modem/ADSP 保留區（擴內存方案 4）、kexec 後在 AuxOS 內重啟 ADSP。
- 不受影響的：位圖式內存交接（擴內存方案 1/2）不需要 AuxOS 賦權；探測機制本身也不需要 AuxOS 賦權——可改由 **kexec-lkm 在 Android 側**（那裡賦權能正常完成）賦權或直接找出已借出的頁，把物理地址傳給 AuxOS，AuxOS 只用異常修復去探。這是後續選定的路線。

## 相關文件（已保留的探測機制，未提交）

- `kernel/arch/arm64/cpu/probe-access.S` / `include/arch/arm64/probe-access.h`：單指令探測讀寫原語 `arm64_probe_read64` / `arm64_probe_write64`。
- `kernel/arch/arm64/cpu/exception.c`：`arm64_probe_fixup()`，EL1 同步數據異常落在探測指令上時，記下 ESR/FAR 並跳到恢復返回而非致命。
- 自賦權測試 `s2probe.c` 及其接線已清理（本實驗走不通）。

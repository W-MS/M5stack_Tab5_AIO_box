# M5Stack Tab5 AIO Box

[English](README.md) | [简体中文](README_zh-CN.md) | **繁體中文**

> 基於 ESP32-P4 + M5Stack Tab5 硬體平台的便攜式 SSH 終端、檔案管理器、媒體檢視器和 OTA 維護工具。

## 快速使用

如果只想快速上手，請從這裡開始：

**[繁體中文快速使用手冊](QUICK_START_GUIDE_zh-TW.md)**  
[English Quick Start Guide](QUICK_START_GUIDE.md) | [简体中文快速使用手册](QUICK_START_GUIDE_zh-CN.md)

不同語言版本對應不同快速手冊。繁體中文手冊會包含中文拼音輸入法、實體鍵盤和軟鍵盤的詳細操作說明。

---

## 系統語言

首次進入系統時，如果 TF 卡 `/sdcard/backup/tab5_nvs_config.json` 是未加密備份，會先自動恢復，再詢問語言。備份裡已經保存語言時直接進入主頁。加密備份仍需在設定裡輸入密碼匯入。之後可以在 **系統設定 > 系統** 中更改語言。

目前支援：

- English
- 简体中文
- 繁體中文

![語言選擇](images/tab5.jpg)

---

## 注意事項

1、當設備開啟WIFI使用線上檔案管理功能上傳檔案時耗電巨大，接近11W功耗，USB刷入韌體之後請使用滿足5V 2A的電源適配器供電。
2、由於ESP32-P4 + C6 的架構性已知缺陷（入站TCP資料（上傳方向）的 SDIO flow control 缺陷）線上檔案管理上傳多個大檔案極不穩定，暫時等待社群那邊新的解決方案。

## 產品預覽

![實物照片](images/tab5_1.jpg)

設備可配合 Tab5 觸控螢幕、可選實體鍵盤、TF 卡儲存、WiFi 網路和內建 SSH 終端介面使用。

---

## 核心亮點

### SSH 終端客戶端

- 支援保存多個 SSH 伺服器，短按伺服器卡片快速連接
- 長按伺服器卡片可編輯或刪除
- 支援 IPv4/IPv6 網路狀態顯示
- 全螢幕終端顯示，觸控熱區呼出狀態列、控制列和軟鍵盤
- 支援可選實體鍵盤，覆蓋常用終端按鍵

![SSH 終端](images/cn_tab5_2.jpg)

### 中文輸入與鍵盤

- 中文系統預設支援拼音輸入
- 拼音模式可透過觸控候選字或數字鍵選字
- 英文模式直接發送字符到遠端終端
- 實體鍵盤自動適配，偵測到鍵盤後可隱藏軟鍵盤

![終端連接](images/cn_tab5_4.jpg)

### TF 卡檔案管理器

- 本地瀏覽、複製、剪切、貼上、重新命名、刪除 TF 卡檔案
- 支援全選、複製、剪切、刪除等批量操作
- 支援圖像查看、文字查看、EXIF 資訊顯示、MP3/FLAC 音樂播放
- WiFi 環境下可開啟線上檔案管理器，透過瀏覽器存取設備檔案
- 瀏覽器入口增加設定管理，可編輯 WireGuard、已儲存的 Wi-Fi 和 SSH 伺服器。WireGuard 位址可寫網段，例如 `10.0.0.1/24`。SSH 認證可在密碼、金鑰和加密金鑰之間切換，金鑰從 TF 卡或 U 盤選擇
- 可保存 8 條 WireGuard（wg0 到 wg7），同一時間只連接一條。伺服器隧道為無或 wg0 到 wg7。主頁增加 AI 對話，接口、金鑰和模型寫入系統備份；模型預設 `deepseek-flash`，可以修改

![檔案管理器](images/cn_tab5_3.jpg)
![圖像瀏覽](images/cn_tab5_7.jpg)
### 音樂播放器

- 從 TF 卡播放 MP3/FLAC 音樂
- 支援後台音樂條
- 支援收藏夾
- 支援讀取歌曲內嵌封面並顯示

![音樂播放器](images/cn_tab5_8.jpg)

### OTA 韌體升級

- 在設定頁偵測主程式和 UPLOAD 韌體更新
- 下載韌體包到 TF 卡
- 安裝前進行版本和檔案校驗

![韌體升級](images/cn_tab5_6.jpg)

### 刷機與 Launcher 支援

- `flash_at_0x0/tab5_full_flash.bin` 是合併後的完整韌體，請從 `0x0` 位址刷入。
- `flash_at_0x0/261130_wireguard.bin` 是帶 WireGuard 的完整韌體，應用版本號為 `261130_wireguard`，同樣從 `0x0` 位址刷入。主程式在 `0x20000`，factory 分區仍是原來的 updater。
- `flash_at_0x0/261130_wireguard2.bin` 是上一份完整韌體，應用版本號為 `261130_wireguard2`，從 `0x0` 位址刷入。在上一份基礎上增加預共享金鑰、系統備份中的 WireGuard、單獨匯入匯出，以及伺服器可選 WG 隧道。主程式在 `0x20000`，factory 分區仍是原來的 updater。
- `flash_at_0x0/261130_webcfg.bin` 是上一份完整韌體，應用版本號為 `261130_webcfg`，從 `0x0` 位址刷入。增加網頁設定管理、WireGuard 網段位址，以及 SSH 密碼、金鑰和加密金鑰。主程式在 `0x20000`，factory 分區仍是原來的 updater。
- `flash_at_0x0/261130_wgai.bin` 是上一份完整韌體，應用版本號為 `261130_wgai`，從 `0x0` 位址刷入。增加 8 條 WireGuard、伺服器隧道下拉選單，以及可修改模型的 AI 對話。主程式在 `0x20000`，factory 分區仍是原來的 updater。
- `flash_at_0x0/261130_ime.bin` 是目前完整韌體，應用版本號為 `261130_ime`，從 `0x0` 位址刷入。修正右下角 IPv4、IPv6 和 wg 狀態文字被裁切的問題，AI 對話復用拼音輸入法和 Ctrl+Space 切換，點擊輸入框會彈出拼音候選欄，系統備份包含 AI 位址、模型和 API Key，鍵盤指示燈預設 3%，並在首次開機詢問語言前自動恢復卡中的未加密備份。主程式在 `0x20000`，factory 分區仍是原來的 updater。
- `Partition_images/` 提供單獨分區鏡像和詳細的 esptool 刷機命令。
- 目前分區布局相容 [bmorcelli/Launcher](https://github.com/bmorcelli/Launcher)：`main_app` 是第一個 app 分區，位址為 `0x20000`，Launcher 這類整包提取機制會選中 SSH 客戶端主程式。
- 如果目前 app 由 Launcher 引導啟動，韌體升級頁仍可偵測更新資訊，但不會顯示「立即更新」按鈕，也不能在 app 內直接安裝 OTA；這種模式下請透過 Launcher 更新。

### 系統工具

- WiFi 管理和已保存網路列表
- 電池、USB-C、充電狀態顯示
- 三指滑動截圖，保存到 TF 卡 `/ScreenShots`
- 支援加密備份和非加密備份
- 支援語言、時區、頂部後台音樂條、顯示等設定
- 支援設定待機屏保，顯示屏保時長按可移動組件

![系統設定](images/cn_tab5_1.jpg)
![待機屏保](images/tab5_2.jpg)
---

## 硬體平台

- **晶片**：ESP32-P4
- **設備**：M5Stack Tab5
- **儲存**：16 MB Flash + 32 MB PSRAM
- **介面**：TF 卡、USB-C、可選實體鍵盤
- **螢幕**：720 x 1280 MIPI DSI 觸控螢幕

---

## 目錄結構

```text
├── flash_at_0x0/              # 合併後的完整韌體，使用 esptool 從 0x0 位址刷入
├── Partition_images/          # 單獨分區鏡像和分區刷機說明
├── images/                    # 產品照片和截圖
├── test_images_with_EXIF/     # 含 EXIF 資訊的測試圖片
├── QUICK_START_GUIDE.md       # 英文快速使用手冊
├── QUICK_START_GUIDE_zh-CN.md # 简体中文快速使用手册
├── QUICK_START_GUIDE_zh-TW.md # 繁體中文快速使用手冊
├── README.md                  # GitHub 預設英文專案說明
├── README_en.md               # 英文專案說明鏡像
├── README_zh-CN.md            # 简体中文项目说明
└── README_zh-TW.md            # 繁體中文專案說明
```

---

## 隱私說明

SSH 伺服器憑據使用 AES-256-GCM 加密儲存。設定備份可根據遷移場景選擇加密備份或非加密備份。

除 OTA 所需的必要請求外，韌體不會向外部服務發送 SSH、WiFi 或檔案隱私資料。

## 授權

本專案使用 libssh 庫（LGPL v2.1）。

# ESP32-S3 圓形螢幕播放器

把影片做成圓形的動畫，放進 SD 卡，在 **Waveshare ESP32-S3-Touch-LCD-1.85**（1.85 吋、360×360 圓形觸控螢幕）上播放。

這個專案有兩個部分：

| 資料夾 | 內容 | 說明 |
|---|---|---|
| [`ESP32_S3_MediaPlayer/`](ESP32_S3_MediaPlayer/) | 板子上的韌體（PlatformIO 專案） | [韌體說明](ESP32_S3_MediaPlayer/README.md) |
| [`影片轉GIF/`](影片轉GIF/) | 電腦上的轉檔工具：把影片拖上去，轉成板子能播的圓形 GIF 或影片 | [轉檔工具說明](影片轉GIF/README.md) |

![一般、全景、魚眼三種取景的差別](docs/取景對照.png)

## 功能

**板子上**

- 播放 SD 卡裡的 GIF 動畫與 MJPEG 影片（影片有聲音，長度不限）
- 畫面會跟著重力方向自動轉正（內建陀螺儀），也可以鎖定方向
- 在畫面右側沿著圓弧上下滑動調整音量
- 三種播放模式：依序播放、單一重複、隨機播放
- USB 隨身碟模式：不用拔卡，接上電腦就能把檔案複製進 SD 卡
- 韌體可以用 SD 卡更新，不用接電腦

**電腦上**

- 把影片拖到批次檔上就能轉檔，照畫面提示回答幾個問題即可
- 自動裁成圓形、縮到 360×360
- 全景模式：把 16:9 影片兩側原本會被裁掉的畫面也擠進圓裡
- 魚眼效果

## 需要準備

- Waveshare ESP32-S3-Touch-LCD-1.85 開發板（[官方文件](https://docs.waveshare.net/ESP32-S3-Touch-LCD-1.85/)）
- Micro SD 卡，格式化成 FAT32
- 可以傳資料的 USB Type-C 線
- Windows 電腦，裝好 Python 3（轉檔工具與燒錄工具都要用）

## 快速開始

### 第一步：把韌體燒進板子

1. 下載這個專案（綠色的 **Code** 按鈕 → **Download ZIP**，解壓縮）。
2. 在電腦上執行 `pip install esptool`（裝過 PlatformIO 的電腦可以跳過）。
3. 用 USB 線接上板子，按兩下 `ESP32_S3_MediaPlayer/燒錄包/一鍵燒錄.bat`，照畫面指示按 Enter。

大約 20 秒燒完，板子會自己重新開機。詳細步驟與疑難排解見 [韌體說明](ESP32_S3_MediaPlayer/README.md#安裝韌體)。

### 第二步：把影片轉成板子能播的格式

1. 在電腦上執行 `pip install imageio-ffmpeg`（只要做一次）。
2. 打開 `影片轉GIF` 資料夾，把影片檔拖到批次檔上：
   - `拖曳影片到這裡（MJPEG影片）.bat`：有聲音的影片，長度不限。**一般用這個。**
   - `拖曳影片到這裡.bat`：沒有聲音的 GIF 動畫，適合 10 秒以內的短片。
3. 畫面會問五個問題，不知道怎麼選就全部按 Enter。
4. 轉好的檔案在原影片旁邊，檔名相同，副檔名是 `.avi` 或 `.gif`。

每個問題的意思與範例見 [轉檔工具說明](影片轉GIF/README.md)。

### 第三步：放進板子

把轉好的 `.avi` / `.gif` 複製到 SD 卡的**最外層**（不要放在資料夾裡），插卡開機就會開始播放。

不想拔卡的話：長按 BOOT 鍵 3 秒進入 USB 隨身碟模式，電腦上會出現一個磁碟機，把檔案複製進去，再在電腦上「退出」磁碟機即可。

## 操作方式

| 動作 | 效果 |
|---|---|
| 短按 BOOT 鍵 | 下一個檔案 |
| 長按 BOOT 鍵 3 秒 | 進入 / 離開 USB 隨身碟模式 |
| 短按模式鍵（PWR 鍵） | 切換播放模式：依序播放 → 單一重複 → 隨機播放 |
| 長按模式鍵 | 開 / 關「畫面自動轉正」（關掉時鎖在目前的方向） |
| 模式鍵 + BOOT 鍵一起長按 | 畫面回到面板原本的方向並鎖定 |
| 在畫面右側沿圓弧往上 / 往下滑 | 音量變大 / 變小 |

切換時畫面下方會出現提示：

![切換播放模式與旋轉方向時的畫面提示](docs/畫面提示.png)

## 資料夾內容

```
ESP32_S3_MediaPlayer/     韌體（PlatformIO 專案）
├── src/                  原始碼
├── lib/AnimatedGIF/      GIF 解碼函式庫（本專案修改過的版本）
├── tools/                產生畫面提示點陣、整理燒錄包的小工具
└── 燒錄包/               編譯好的韌體與一鍵燒錄工具
影片轉GIF/                轉檔工具（Python + ffmpeg）
docs/                     說明文件用的圖片
```

## 授權

本專案的程式採用 [MIT 授權](LICENSE)。

用到的第三方元件：

| 元件 | 授權 | 位置 |
|---|---|---|
| [AnimatedGIF](https://github.com/bitbank2/AnimatedGIF) 2.2.1（Larry Bank），本專案有修改 | Apache 2.0 | `ESP32_S3_MediaPlayer/lib/AnimatedGIF/`，修改內容見[這裡](ESP32_S3_MediaPlayer/lib/AnimatedGIF/本專案的修改.md) |
| [JPEGDEC](https://github.com/bitbank2/JPEGDEC) 1.8.5（Larry Bank） | Apache 2.0 | 編譯時由 PlatformIO 下載 |
| [Arduino-ESP32](https://github.com/espressif/arduino-esp32) 2.0.17 / ESP-IDF 4.4 | LGPL 2.1 / Apache 2.0 | 編譯時由 PlatformIO 下載 |

`燒錄包/` 裡的 `.bin` 是用上面這些元件編譯出來的。

本專案與 Waveshare 沒有關係，只是剛好用了這塊板子。

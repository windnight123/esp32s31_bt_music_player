# esp32s31_bt_music_player

WeAct ESP32-S31-A 本地 microSD **MP3 / FLAC / WAV** 播放器 → 经典蓝牙 A2DP Source → 蓝牙耳机。电脑运行 Python 控制服务，经 COM8 提供中文网页控制台；支持 **SBC / AAC‑LC / LHDC 5.0** 切换、**进度条拖动定位（WAV/FLAC/MP3）**、**播放/暂停单按钮**、**microSD 热插拔**与**板载 WS2812 状态灯**（已在本机 YUANDAO OriG in 耳机及实体卡上验收）。

- **USB OTG 上电 U 盘模式**：把可传数据的 USB-C 线接到板子的 **USB@HS（OTG）** 口再上电/复位；若上位机在启动约 2 秒内枚举到设备，固件只把 microSD 作为 USB Mass Storage 交给上位机读写（设备名 `ESP32-S31 Music Player`，仅上位机可修改卡上文件），**不运行音乐/蓝牙/串口协议/LED/按键任何业务**，直到下一次复位/断电。若 2 秒内无上位机枚举，自动完整卸载 USB/SDMMC 并进入正常播放器（只接 USB@FS 时即如此）。详见 [说明.md](说明.md) 第 4.2 节。
- **IO43 KEY 按键**：正常模式下短按板载 SW3（丝印 KEY），每次消抖后的按下切换播放/暂停（播放中→暂停，暂停中→继续，停止/错误→播放当前或第一首）；U 盘模式不响应按键。

## 立即使用

```powershell
cd '工程\esp32s31_bt_music_player'
.\start_web.ps1 -Port COM8 -HttpPort 8098
# 浏览器打开 http://127.0.0.1:8098/
```

- **播放/暂停**：网页播放面板只有一个主按钮——播放中显示“暂停”，暂停后显示“继续”，停止/错误时显示“播放”；独立的暂停与停止按钮已移除（后端 `stop` 命令保留）。
- **进度**：主条已从缓冲区改为播放进度条，显示 `已播放 / 总时长`；在播放或暂停时拖动，松手发送 `seek {position_ms}`，短暂重新缓冲后从新位置播放（已验证 WAV、FLAC、MP3）。
- **SD 热插拔**：通电时拔卡约 1–2 秒内自动停播、清空曲库并变红；插回卡约 1–3 秒内自动恢复曲库（不会自动续播，需点播放）。无需重启板子，也无需手动点重新扫描。
- **状态灯**：板载单颗 WS2812（GPIO42）。颜色：SD 已挂载=绿、未挂载/挂载失败=红。闪烁：蓝牙未连接=5 Hz 快闪、已连接但未播放（含暂停/停止）=1 Hz 慢闪、播放中=常亮；颜色与闪烁独立组合。
- **切换编码**：在蓝牙面板“蓝牙编码”下拉框选择 SBC / AAC / LHDC 5.0 →“应用编码”。切换会停止播放、断开并用新编码自动重连耳机（约数秒~十几秒），然后点曲目播放。编码选择会持久化（NVS）；重启后保持所选编码（无保存值默认 LHDC）。
- **实体 KEY 按键**：正常模式启动完成后，短按板载 KEY（IO43）可在播放/暂停/继续间切换，与网页/串口控制共用播放器状态机。

## 文档

- 当前状态、功能、使用、构建、验收与限制：[说明.md](说明.md)
- 四轮决策、踩坑与完整构建/实测历史：[过程记录.md](过程记录.md)
- 当前实机界面截图（进度条+播放/暂停单按钮+编码选择+WAV 徽标）：[docs/ui-playing.png](docs/ui-playing.png) / [docs/ui-library.png](docs/ui-library.png)

## 构建

真实源码在纯 ASCII 路径 `D:\esp-projects\esp32s31_bt_music_player`（本文件夹是指向它的目录链接），**必须使用隔离的 IDF 副本** `D:\esp\v6.1-vendor\esp-idf` 和独立构建目录 `build-vendor`；原版 `D:\esp\v6.1\esp-idf` 缺少 A2DP 厂商编码 passthrough API，不能构建这个版本。完整命令、依赖（`esp_audio_codec 2.6.2`、vendored `lhdcv5_enc`、vendored `minimp3_ex`）和隔离 IDF 来源说明见 [说明.md](说明.md) 第 2.1、4.2 节。烧录前先停止正在占用 COM8 的控制服务。

- 快速探测：`tests/hil_probe.py probe --port COM8 --expect-sd`（先停止控制服务释放串口）
- 固定资源：16 MB Flash / 16 MB PSRAM；已改为 `partitions.csv` 自定义分区表（factory 4 MB，NVS/PHY 偏移不变），当前固件 **2,022,000** 字节（`0x1EDA70`），app 分区余量约 **52%**。
- 2026-12-16 新增依赖 `espressif/esp_tinyusb 3.0.1`（内置 TinyUSB MSC 原始 SDMMC 后端）；最终固件已烧录 COM8 并实机验收：接 **USB@HS（OTG）** 上电后枚举为可移动 FAT32 U 盘（本机 F:），新建/原地修改/重命名/删除文件均由上位机完成且读回一致、原 55 首曲库哈希与清单不变，U 盘模式期间 COM8 串口与控制服务不存在；正常模式下实体短按 **IO43 KEY** 已实测播放→暂停（位置冻结 52172 ms）→继续（进度恢复增长）→停止。详见 [说明.md](说明.md) 第 4.2、7.7 节。
# music-v2.6 · 音乐功能说明（点歌 + 歌词 + 可配置后端地址）

本分支在**官方 xiaozhi-esp32 v2.6.0 主干**（基线 `aef367f`）上移植了音乐点歌子系统，
让设备能通过语音「你好小智，播放 XXX」搜索并播放音乐，OLED 滚动显示歌词。

> ⚠️ **必须搭配自建后端** `dotama/xiaozhi-music-server`（https://github.com/dotama/xiaozhi-music-server）
> 一起使用。本固件**只刷不配后端地址是不会出声的**（见下）。

## 一、编译与烧录

- **工具链：必须 ESP-IDF 6.1.1**（v2.6 主干，与旧 fork 的 IDF5.4 互不兼容）。
- 板型：`bread-compact-wifi`（ESP32-S3 N16R8 + 0.91 寸 SSD1306 128×32 OLED）。
- 构建：
  ```
  idf.py set-target esp32s3
  idf.py build
  idf.py -p COM3 flash
  ```
- 关键依赖：`idf_component.yml` 已加 `chmorgan/esp-libhelix-mp3`（MP3 解码）；
  `esp32_music.cc` / `application.cc` 单独加了编译选项 `-fexceptions;-Wframe-larger-than=8192;-Wno-unused-function`
  （歌词 `std::stoi` 需异常、下载函数栈帧较大）。

## 二、后端服务器地址（源码不含 IP，运行时用 NVS 配置）

固件里点歌请求的地址来自 `esp32_music.cc`，读取优先级：

```
NVS(namespace="music", key="base_url")  >  内置默认占位符 "http://YOUR_SERVER_IP:8000"
```

**内置默认是占位符，不是真实地址**，所以新设备/擦除 NVS 后必须先设置一次，否则点歌会失败。

### 首次设置（一次性，之后换地址也无需重刷）

任选一种：

1. **语音**：对设备说 —— 「你好小智，把音乐服务器设置成 `http://你的服务器IP:8000`」，
   大模型会调用 MCP 工具 `self.music.set_server` 写入 NVS，即时生效。
2. **客户端 / MCP 控制台**：直接调用工具 `self.music.set_server`，参数 `url` 填完整地址
   （必须以 `http://` 或 `https://` 开头）。

查询当前地址：调用 `self.music.get_server`。

写入 NVS 后**重启、OTA 升级都保留**；以后要换后端，重复上面任一步即可，**永不再刷固件**。

## 三、设备端 MCP 工具清单（音乐相关）

| 工具 | 作用 |
| --- | --- |
| `self.music.play_song(song_name, artist_name)` | 搜索并流式播放歌曲 |
| `self.music.set_display_mode(mode)` | 切换显示：`spectrum` 频谱 / `lyrics` 歌词 |
| `self.music.set_server(url)` | 设置/更换后端服务器地址（存 NVS） |
| `self.music.get_server()` | 查询当前后端服务器地址 |

## 四、与后端的接口契约

设备请求 `GET {base_url}/stream_pcm?song=&artist=`，后端须返回 200 且 JSON 含：

```json
{ "song_name": "...", "url": "http://.../proxy/audio?u=...", "lyric_url": "http://.../lyric?..." }
```

- `url`：mp3 绝对地址，固件带 `Range: bytes=0-` 直接拉流解码（只支持 MP3）。
- `lyric_url`：非空时固件才启动歌词线程；标准 LRC 文本。
- 后端会收到 `X-MAC-Address` / `X-Chip-ID` / `X-Timestamp` / `X-Dynamic-Key` 头，可忽略。

## 五、常见问题

- **点歌没声音 / 提示获取失败**：多半是没设后端地址或地址不可达。先 `self.music.get_server` 看是不是还是 `YOUR_SERVER_IP`；用 `set_server` 设成真实地址；确认设备能访问该地址、`PUBLIC_BASE` 与之一致。
- **能出声但不显示歌词**：后端 `/stream_pcm` 的 `lyric_url` 为空，或对应音源没歌词 / Cookie 失效。
- **联网后被刷回官方版**：本 fork 已禁用官方云 OTA 自动覆盖（`ota.h::HasNewVersion()` 恒返回 `false`），请勿改回。

## 六、回退

- 设备侧：重刷任意历史版本后，**都必须先调用 `self.music.set_server` 写入后端地址**（历史已改写，
  所有版本的内置默认均为占位符，不含真实地址）。
- 代码侧：如需移除本次地址配置化改动，`git revert` 对应 commit 后重编重烧即可。

## 七、安全说明

本分支的**工作区源码与全部提交历史均不含真实服务器 IP / 密钥**：早期硬编码地址的历史提交已用
`git filter-branch` 改写、并 `--force` 重新推送，旧提交已从分支历史中移除。运行时地址、网易云 Cookie、
管理口令等只存在于后端服务器或设备 NVS，不进入本仓库。

> 注：GitHub 对已变孤立的旧 commit 可能按直达 SHA 短暂时保留（未触发 GC 前仍可被知道旧 SHA 者访问）。
> 若需绝对清除，可联系 GitHub 支持请求 GC，或将该仓库设为 private / 重建。日常使用无需担心。

**首次使用务必**先调用 `self.music.set_server` 配置后端地址，否则点歌失败（详见第二节）。

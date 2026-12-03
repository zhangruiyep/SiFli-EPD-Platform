# MusicOL（musicol）在线音乐应用：移植评估与实施方案

| 项目 | 内容 |
| --- | --- |
| 状态 | 已实施（本文件为早期评估与方案记录，实际进度见 `musicol-development-plan.md`） |
| 源工程 | `E:\work\Github\mp3online`（SF32LB52x 手表，蓝牙 PAN 联网） |
| 目标工程 | `SiFli-EPD-Platform`（SF32LB57 + EPD，WLAN/PAN 联网） |
| 应用标识 | `id = musicol`，显示名 `在线音乐`（en: `Online Music`） |
| 应用形态 | 独立动态应用 `modules/musicol/` |
| 播放通路 | 固件启用 MP3 ringbuffer，边下边播 |

## 1. 背景与目标

把 mp3online 的主要功能迁移为 EPD 平台上的独立应用：

- 在线歌单浏览（网易云歌单 → 歌曲列表）
- 在线流式播放（上一首/下一首/播放/暂停/音量）
- LRC 歌词获取与展示
- 专辑封面获取与展示

不做：实时频谱、拖动 seek、蓝牙 PAN 连接逻辑、本地音乐扫描（平台已有 music 应用）。

## 2. 结论摘要

- **整体可行**。平台已具备 60% 的基础设施（HTTPS/TLS、JSON、JPEG 解码、存储、后台服务、媒体会话、音量、NTP、网络选路、音频引擎）。
- **约 25% 逻辑可移植**：weapi 参数构造、歌单/歌曲/歌词解析、封面缓存、切歌重试策略。
- **约 15% 必须重写**：网络会话层（webclient → epd_http）、全部 UI（桌面 LVGL 动画 → EPD 页面）、实时频谱。
- **需要 2 处固件改动**：启用 `CONFIG_AUDIO_MP3_RINGBUFF_SUPPORT`、导出 `mp3ctrl_open_ringbuffer`。改动为增量能力，不影响现有音频与 music 应用。
- **主要风险不在技术**：网易云为非官方接口（改版/风控/版权），EPD 无法承载频谱动画与拖动 seek。

## 3. 源工程功能盘点

| 源文件 | 职责 | 迁移结论 |
| --- | --- | --- |
| `src/mp3online/mp3_network.c` | HTTP 会话、DNS、Cookie、NTP、串行化请求 | 重写（epd_http / epd_http_stream） |
| `src/mp3online/mp3_ne_sec.c` | weapi 加密与参数拼装（AES/RSA/base64） | 移植（应用内实现加密原语） |
| `src/mp3online/mp3_ne_url.c` | Cookie 获取、外链地址获取 | 移植（网络层替换） |
| `src/mp3online/mp3_playlist.c` | 歌单详情请求与解析 | 移植（网络层替换） |
| `src/mp3online/mp3_song.c` | 歌曲详情请求与解析 | 移植（网络层替换） |
| `src/mp3online/mp3_lyric.c` | 歌词获取、LRC 解析、按时间取行 | 移植（解析基本原样，展示需重适配） |
| `src/mp3online/mp3_jpg.c` | 封面下载、缓存、解码 | 移植（解码换平台 tjpgd 管线） |
| `src/mp3online/mp3_ringbuffer.c` | 16 KB `rt_ringbuffer` 封装 | 直接移植 |
| `src/mp3online/mp3_dl.c` | 流式下载、切歌、重试、恢复 | 参考逻辑，按 epd_http_stream 回调模型重写 |
| `src/mp3online/mp3_mem.c` | 2 MB PSRAM 堆 | 替换为平台 PSRAM 分配器 |
| `src/bt_pan/bt_pan_mp3.c` | PAN 连接、NTP、demo 入口、PCM 频谱 | 删除（平台托管联网/对时；频谱不做） |
| `src/lv_demos/music/*` | LVGL 桌面 UI（网格、动画、滑块、频谱） | 全部重写为 EPD 页面 |
| `src/local_music/*` | 本地音乐扫描与播放 | 丢弃，复用平台 music 应用 |

## 4. 平台能力对照

### 4.1 直接复用

| 能力 | 平台入口 | 说明 |
| --- | --- | --- |
| HTTPS 请求 | `modules/common/http/epd_http.h` | 严格证书校验、gzip、统一超时；weather 应用已在用 |
| 流式 HTTPS | `modules/common/http/epd_http_stream.h` | 分块回调 + 空闲/总超时 + 可取消；仅接受 200，不支持 redirect |
| JSON | SDK `cJSON-1.7.17` | 按 weather 方式在应用内编译，使用应用私有分配器 |
| JPEG/PNG 解码 | `modules/common/image/` | tjpgd 管线，相册与音乐封面已在用 |
| 本地音乐播放 | `modules/music/` | MP3/WAV/FLAC、ID3、封面、收藏、歌单、后台播放 |
| 网络路由 | `src/services/net/network.h` | WLAN 优先、PAN 兜底，提供 `generation` 变化通知 |
| 对时 | 平台时间同步服务 | 替代源工程 NTP 逻辑 |
| 媒体会话 | `epd_media_publish/read/send/poll` | 锁屏与控制中心（上一首/播放/暂停/下一首） |
| 音量 | `epd_sound_set_volume(EPD_SOUND_MEDIA)` | 音乐类共享音量 |
| 后台服务 | `epd_app_background` + `epd_service_*` | `.network = true` 接收网络事件；`epd_service_sleep_acquire()` 防止休眠断流 |
| 线程 | `epd_thread_create_psram()`（已导出） | PSRAM 栈线程，规避托管服务 2–32 KiB 栈限制 |
| 存储 | `epd_storage.h` | `/flash/data/musicol/`、`/flash/cache/musicol/`，TF 卡 `/sdcard/.epd/musicol/` |

### 4.2 需要移植

| 内容 | 移植方式 |
| --- | --- |
| 16 KB ringbuffer 封装 | 原样搬运，内存改用 PSRAM 分配 |
| weapi 加密 | 应用内实现 AES-128-CBC（两层）、base64、RSA-1024 公钥运算；用固定向量做一致性测试 |
| 歌单/歌曲/歌词/封面接口 | 保留参数与字段解析，网络层替换为 epd_http |
| LRC 解析与按时间取行 | 解析原样搬运；展示层按 EPD 刷新策略降频 |
| 封面下载与缓存 | 保留缓存命名策略，解码换平台图像管线 |
| 切歌/重试判定 | 作为状态机规则参考，代码重写 |

### 4.3 需要重新适配

| 差异点 | 源工程 | EPD 平台 | 适配方案 |
| --- | --- | --- | --- |
| 外链地址 | `http://music.163.com/song/media/outer/url?id=...`，webclient 自动跟随 302 | 仅 HTTPS、不跟随重定向、host 只接受裸域名 | 先 GET 读 `Location` → 改写 https → `epd_http_stream`；解析失败视为不可播放 |
| URL 解析 | webclient 代劳 | 无 URL 解析 API | 应用内实现 scheme/host/port/path 解析 |
| Cookie | webclient 会话 | 无会话对象 | `epd_http` on_header 读取 `Set-Cookie`，应用内维护并透传 |
| 流式解码 | `mp3ctrl_open_ringbuffer`（源工程已开宏） | 宏未启用且未导出 | 固件改动（见第 5 节） |
| 播放器归属 | 独占播放器 | 共享 `audio_server` + 唯一媒体会话 | 与 music 应用互斥，P4 验证 |
| UI | LVGL 桌面 demo（动画/频谱/滑块） | EPD 页面框架，同页更新走全刷周期 | 重新设计（见第 7 节） |
| 内存 | 独立 2 MB PSRAM 堆 | 平台 PSRAM 分配，无 SRAM 回退 | 统一预算：TLS + ringbuffer + 封面 + JSON |
| 存储 | 本地 FS 直接读写 | 应用沙箱 + 内 Flash 仅 4.75 MiB | 歌词/封面按上限存内 Flash，整曲缓存只落 TF 卡 |

### 4.4 不做（建议砍掉）

- 实时 PCM 频谱：源工程通过 `audio_set_pcm_callback` 做 30 fps 动画；平台未向应用导出 PCM tap，EPD 也无法高频刷新。
- 拖动进度 seek：ringbuffer 通路不支持 seek；只显示进度，提供上一首/下一首。
- BT PAN 连接/服务发现、NTP 客户端：平台托管。
- 本地音乐扫描：复用 music 应用。
- 硬编码歌单 ID：改为设置项/自建歌单。

## 5. 固件前置改动

| 序号 | 文件 | 改动 | 影响 | 回滚 |
| --- | --- | --- | --- | --- |
| 1 | `project/sf32lb57-epd-gyd7n6_hcpu/proj.conf` | 新增 `CONFIG_AUDIO_MP3_RINGBUFF_SUPPORT=y`（与 `CONFIG_AUDIO_LOCAL_MUSIC=y` 相邻） | 仅新增 ringbuffer 解码能力；固件体积略增；现有音频路径不变 | 删除该行并重新编译烧录 |
| 2 | `src/platform/epd_audio.c` | 在 `AUDIO_MP3_RINGBUFF_SUPPORT` 保护内新增 `RTM_EXPORT(mp3ctrl_open_ringbuffer);` | 仅多一个导出符号，供 .sap 导入校验通过 | 删除该行并重新编译烧录 |

补充：

- Kconfig 选项已在 `SiFli-SDK/middleware/audio/Kconfig` 中定义，无需改 SDK。
- 证书无需处理：`CONFIG_PKG_USING_MBEDTLS_USE_ALL_CERTS=y` 已覆盖 `music.163.com` 与 CDN。
- 加密原语**不**通过固件导出解决（避免扩大导出面），改为应用内实现。

## 6. 目标架构

### 6.1 应用结构

```
modules/musicol/
├── app.json
├── SConstruct
├── SConscript              # 复用 ../common/http、../common/image、cJSON
├── exports.map
├── app_main.c              # 生命周期、页面注册、后台服务、媒体会话
├── src/
│   ├── musicol.h
│   ├── musicol_ui.c        # 歌单页 / 歌曲页 / 播放页 / 歌词页
│   ├── musicol_state.c     # 播放状态机与切歌策略
│   ├── musicol_net.c       # epd_http 封装、302 解析、Cookie、URL 解析
│   ├── musicol_ne.c        # weapi 参数拼装与响应解析
│   ├── musicol_crypto.c    # AES-128-CBC / base64 / RSA-1024 公钥运算
│   ├── musicol_stream.c    # epd_http_stream → ringbuffer → mp3ctrl
│   ├── musicol_lyric.c     # LRC 解析与当前行选择
│   └── musicol_cache.c     # 歌词/封面/可选曲目缓存
├── i18n/strings.json
└── assets/icon.svg / icon.png
```

`app.json` 示例：

```json
{
  "abi": 1,
  "id": "musicol",
  "version": 1,
  "data_version": 1,
  "name": "在线音乐",
  "default_locale": "zh_cn",
  "localized_names": {"zh_cn": "在线音乐", "en_us": "Online Music"},
  "background": true,
  "settings": true,
  "lockscreen": false
}
```

构建：`scons -C modules APPS=musicol`，产出 `.sap` 后安装到设备。

### 6.2 线程与数据流

```
UI 线程 ──命令──▶ 后台服务（epd_app_background）
                     │ 生命周期 / 停止协议 / UI 事件 / 休眠锁
                     ▼
              流线程（epd_thread_create_psram，24–32 KiB 栈）
                epd_http_stream(HTTPS) ──on_body──▶ rt_ringbuffer(32 KiB, PSRAM)
                                                        │ user_read 回调
                                                  mp3ctrl_open_ringbuffer
                                                        ▼
                                             audio_server ──▶ 喇叭 / 蓝牙
```

- 元数据（歌单/歌曲/歌词/封面）走 `epd_http` 全量请求，在流线程或独立低优先级任务中串行执行，避免与拉流争用 TLS。
- 缓冲区写满时生产者等待，解码回调取走数据后唤醒；起播阈值建议 ≥ 2 s 或 ≥ 32 KiB（P0 实测调整）。
- 应用退出/停止：先取消 `epd_http_stream`，再 `mp3ctrl_close`，最后释放 ringbuffer 与休眠锁。

### 6.3 播放状态机

```
IDLE
 └─▶ RESOLVE    请求歌曲详情/外链地址
      └─▶ CONNECT   建立 TLS 流
           └─▶ BUFFER    达到起播阈值
                └─▶ PLAYING
                     ├─▶ DRAIN  数据结束 → NEXT
                     ├─▶ UNAVAILABLE（403/VIP/无地址）→ 跳过并标记
                     ├─▶ TIMEOUT → 重试 1 次 → 跳过
                     └─▶ NET_CHANGED（generation 变化）→ RESOLVE
```

规则：

- 不可播放曲目按歌单顺序逐首跳过，不做“连续 N 首”提前放弃；整张歌单都试过一遍仍无可播曲目时回到列表提示。
- 切歌/重试均在后台服务内串行执行，UI 只接收状态快照。
- 暂停：`mp3ctrl_pause`，保留连接与缓冲；长时间暂停（> 空闲超时）主动断开并在恢复时重连。

### 6.4 网络与加密适配

- 外链：GET `https://music.163.com/song/media/outer/url?id=<id>`，读 `Location`；若为 `http://` 则改写为 `https://` 后再流式请求。
- 302/403/空 Location 统一归类为“不可播放”，进入跳过逻辑。
- weapi 请求：`POST https://music.163.com/weapi/<path>`，`Content-Type: application/x-www-form-urlencoded`，参数 `params`/`encSecKey` 由应用内加密生成；Cookie 从 `https://music.163.com/` 的 `Set-Cookie` 获取并维护。
- 加密实现需与源工程输出逐字节一致（用固定输入做对照测试）。

### 6.5 缓存与存储

| 内容 | 位置 | 上限策略 |
| --- | --- | --- |
| 歌词 | `/flash/data/musicol/lyric/<songid>.lrc` | 小文件，按 LRU 限制条数 |
| 封面 | `/flash/cache/musicol/cover/<songid>.jpg` | 建议 32–64 张或按字节上限 |
| 歌单/歌曲列表 | `/flash/data/musicol/playlist.json` | 单文件覆盖写 |
| 整曲缓存（可选，不在首版） | `/sdcard/.epd/musicol/song/` | 仅在存在 TF 卡时启用 |

内 Flash 仅 4.75 MiB，禁止把整曲写入 `/flash`。

### 6.6 媒体会话、音量与休眠

- 播放中发布媒体会话（标题、歌手、时长、状态），控制中心与锁屏可播放/暂停/上一首/下一首。
- 音量使用 `EPD_SOUND_MEDIA`，与 music 应用共享。
- 播放期间持有 `epd_service_sleep_acquire()`；暂停超过阈值或退出时释放。
- 与 music 应用的互斥在 P4 验证：若 `audio_server` 出现混播/抢占，再评估是否需要在平台侧增加媒体互斥策略（需另行确认）。

## 7. EPD UI 与刷新策略

约束：页面切换与**同页正文更新**均走全刷周期，只有已登记状态栏是局刷。

| 页面 | 内容 | 刷新策略 |
| --- | --- | --- |
| 歌单页 | 歌单名 + 7 行摘要 | 进入页面刷新一次 |
| 歌曲页 | 7 行/页，含序号、标题、歌手、是否可播 | 翻页/选择时刷新 |
| 播放页 | 封面（灰度+抖动）、标题、歌手、曲目序号、进度文本、大按钮（播放/暂停、上一首、下一首、音量、歌词） | 仅进入页面、切歌、暂停/恢复时刷新；**不做秒级进度** |
| 歌词页 | 6–8 行 | 默认静态；手动上一句/下一句翻页；可选"自动推进（≥15 s）"，默认关闭 |

- 去掉频谱与滑块，改为静态"播放中"图标 + 进度文本。
- 空态/错误态/离线态各一页，文案走 `i18n/strings.json`。
- 设置页：歌单 ID/自建歌单、缓存上限、歌词自动推进开关、音质（首版固定标准）。

## 8. 分阶段计划与验收标准

| 阶段 | 内容 | 验收标准 |
| --- | --- | --- |
| P0 链路验证 | 固件两处改动 + 临时最小 demo：固定 https MP3 直链 → 流 → ringbuffer → 播放/停止 | 连续播放 60 s 无卡顿；UI 可交互；记录 PSRAM/SRAM/CPU/WiFi 功耗；确认 TLS 在 PSRAM 线程栈可用 |
| P1 数据层 | 加密实现与向量测试、歌单/歌曲/歌词/封面接口、302 处理、Cookie、缓存 | 能拉取并缓存歌词/封面/列表；错误可分类（403/302 空/网络/TLS/JSON） |
| P2 播放层 | 状态机、缓冲起播、上下首、自动续播、断流重连、网络 generation 响应 | 连续切歌 20 次无泄漏；断网/切网 30 s 内恢复或明确报错 |
| P3 UI | 四页面 + 空/错/离线态 + i18n + 设置项 | 全交互走通；无秒级刷新；切页无残影 |
| P4 集成 | 媒体会话/锁屏、音量、后台播放、休眠锁、与 music 应用互斥验证 | 锁屏可控；退出页面不断播；与本地音乐同时使用无异常（或明确互斥） |
| P5 打磨 | 长播稳定性（≥1 h）、功耗、日志、异常曲目兜底、合规提示 | 长播无内存增长；崩溃/断网后可自恢复 |

## 9. 风险、影响与回滚

| 风险 | 影响 | 对策 |
| --- | --- | --- |
| 网易云非官方接口改版/风控 | 功能随时失效 | 接口层集中在 `musicol_ne.c`；错误可观测；上线前完成合规确认 |
| 仅部分曲目可播（VIP/下架） | 体验落差 | 自动跳过并在列表标记，不阻塞播放流 |
| 302 / 仅 HTTPS 限制 | 播放失败 | 二次解析 Location + https 改写；P1 完整错误分类 |
| 双播放器冲突 | 混播/抢占 | P4 专项验证；必要时平台增加媒体互斥（需确认） |
| TLS + 解码并发实时性 | 卡顿/丢帧 | 独立 PSRAM 线程（24–32 KiB 栈）、缓冲深度可调、优先级 22–24 |
| 内 Flash 容量小 | 缓存写满 | 缓存默认落 TF 卡；Flash 仅小文件并设上限 |
| 整机固件需重烧 | 升级成本 | 仅 P0 一次性改动；应用后续升级只装 `.sap` |
| 合规与版权 | 产品风险 | 首版定位内部验证；对外发布前由产品/法务确认 |

回滚方式：

- 固件：删除 2 处改动 → 重新编译烧录（或 `git checkout` 相关文件）。
- 应用：删除 `modules/musicol/` 或从设备卸载，不影响其他应用。

## 10. 决策记录与待确认事项

已确认：

1. 独立应用，不复用 music 应用的播放队列。
2. 播放通路采用固件 ringbuffer 流式。
3. 首版包含歌单、播放、歌词、封面。
4. `id = musicol`，显示名 `在线音乐`。
5. 逐节点确认推进；N3 首版数据入口为固定歌单 ID；N0 使用公开测试音频。
6. 允许修改平台音频代码并导出接口：板级 `proj.conf` 开 `CONFIG_AUDIO_MP3_RINGBUFF_SUPPORT=y`，`src/platform/epd_audio.c` 导出 `mp3ctrl_open_ringbuffer`。

待确认：

1. 网易云接口的合规与可用性由谁拍板（上线前必须确认）。
2. P4 若需平台侧媒体互斥策略，是否允许修改平台代码。
3. 真机与烧录条件（串口/烧录工具）是否可用。
4. 首版是否需要“整曲缓存到 TF 卡”（建议不做）。

## 11. 参考索引

平台侧：

- `project/sf32lb57-epd-gyd7n6_hcpu/proj.conf`、`src/platform/epd_audio.c`
- `modules/common/http/epd_http.h`、`modules/common/http/epd_http_stream.h`
- `modules/common/image/`
- `modules/music/`（本地音乐能力参考）
- `modules/weather/SConscript`（应用内 cJSON 编译范例）
- `modules/ai_demo/src/demo.c`（后台服务、休眠锁、停止协议范例）
- `src/services/net/network.h`、`src/platform/epd_memory.h`、`src/ui/platform/epd_system.h`
- `SiFli-SDK/middleware/audio/include/audio_mp3ctrl.h`
- `docs/content/reference/app-manifest.md`、`docs/content/development/application-development.md`
- `docs/content/development/http-client.md`、`docs/content/architecture/display-input.md`

源工程：

- `src/mp3online/`（网络、加密、接口、歌词、封面、缓冲、流状态机）
- `src/lv_demos/music/`（原 UI，仅作交互参考）
- `src/bt_pan/bt_pan_mp3.c`（联网与频谱，仅作删除参照）

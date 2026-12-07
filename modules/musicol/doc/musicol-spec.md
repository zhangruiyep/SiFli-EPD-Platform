# musicol（在线音乐）设计说明

- 状态：R0–R9 已实现，其中 R6/R7 已按当前状态收尾（2026-12-03 起不再单独验收）；音量弹层、状态栏、进入页面预取、完整歌单分页与 ID 输入已真机确认。ABI 2 / 应用版本 10，`background: true`
- 目标板：`sf32lb57-epd-gyd7n6_hcpu`（684 × 1216）
- 代码：`modules/musicol/`；平台支撑：`modules/common/http/`、`src/platform/mp3_ringbuffer.*`、`src/platform/epd_audio.c`
- 开发过程与排查记录：同目录 `musicol-development-plan.md`、`musicol-online-music-plan.md`

## 1. 目标与范围

在墨水屏设备上打通「HTTP 流式下载 → MP3 ringbuffer → 边下边播」，用一首固定公网音频验证全链路。

- 音频源：`music.163.com` 外链，设备侧解析 302 得到 CDN 地址，再用明文 HTTP（80）流式取流。
- 只支持带 `Content-Length` 的音频：起播前必须以长度初始化解码器。
- 断流后按 `Range: bytes=<received>-` 续传，不从头重播。
- 进入播放页即预取歌曲详情、LRC 歌词、封面与歌单（`MUSICOL_CMD_PREPARE`），起播与切歌不再依赖首次请求；播放中不再发 HTTP。
- 音量直接调节系统设置中的媒体音量（`EPD_SOUND_MEDIA`），与设置页共享。
- 非目标：歌单搜索/账号、本地文件、TLS 优先。

## 2. 页面与交互

页面由 `musicol_ui.c` 构建，布局参照 music 应用的正在播放页：顶部 64px 为系统状态栏（时间/电量/Wi-Fi/蓝牙，由 `epd_app_header()` 声明，页面不绘制该区域），其下是标题与返回按钮；顶部约 1/4 是封面框与曲目信息（歌名、歌手、专辑），中间为歌词区，底部为时间、进度与五个控制按钮。

| 区域 | 内容 |
| --- | --- |
| 顶部 | 系统状态栏 + 页面标题（返回按钮在左上）；居中方形封面（按显示像素请求七牛 `imageView&thumbnail=WxH&type=jpg`，硬件 JPEGD 解码后以 L8 显示）+ 歌名（TITLE）+ 歌手/专辑（SMALL），均居中；曲目未取到时显示三态占位（正在获取 / 正在加载 / 暂无歌曲，空闲时点播放重试）；缺元数据时显示「未知歌曲/未知歌手/未知专辑」，封面回退 `MUSIC_LARGE` 图标；状态行默认隐藏，仅 `ERROR` 时在专辑下方显示原因 |
| 中间 | 5 行滚动歌词：当前句固定第 3 行、黑色 48px（`EPD_FONT_HEADLINE`，不加粗），上下各两行灰色 36px；超长句自动折行、行高实测，放不下的最外侧行隐藏；无歌词时第 3 行显示「暂无歌词」 |
| 底部 | 当前时间 / 总时长（来自歌曲详情的 `duration`）、只读进度槽（灰底、值恒为 0）、播放列表 / 上一曲 / 播放暂停 / 下一曲 / 音量五个图标按钮 |

| 操作 | 行为 |
| --- | --- |
| 播放 | 空闲时 `musicol_command(MUSICOL_CMD_PLAY)` 入队，立即发布 `CONNECTING`；服务已在连接/播放中则忽略；主按钮图标随状态在播放/暂停间切换 |
| 暂停/继续 | 播放中点击置 `s_pause` 并由服务在块边界断连；暂停后再点清标志并按 `Range` 续传 |
| 音量 | 点击最右按钮弹出垂直音量条（卡片 96×440，锚定按钮正上方，圆角矩形边框，10px 细轨道 + 18px 圆点，底部显示百分比），拖动实时 `epd_sound_set_volume(EPD_SOUND_MEDIA, v)`；点击卡片外或再次点按钮关闭；弹出后 5 秒无操作自动关闭，按压/拖动/点击卡片都会重新计时 |
| 进入页面 | `ONSTART` 发 `MUSICOL_CMD_PREPARE` 预取当前曲目与歌单并刷新界面，不自动播放 |
| 播放列表 | 打开歌单子页，按内容区高度分页展示完整歌单（上限 500 首）；播放页保留原快照，返回后按当前曲目刷新 |
| 上一曲/下一曲 | 按当前下标 ±1 切歌，首尾循环；切歌失败保持当前曲目并报错，网络类错误不自动连跳 |
| 自动跳过 | 从未出声且服务端以 3xx/4xx 拒绝的曲目按歌单顺序逐首换下一首，不做“连续 N 首”提前放弃；整张歌单都试过一遍后回到列表页。网络超时/302 解析失败不跳歌 |
| 锁屏 | 播放/连接中每秒刷新 LVGL 活跃时间（`lv_display_trigger_activity`），锁屏超时不触发；暂停、停止、出错时停止刷新，按设置正常锁屏 |
| 物理按键 | 播放页：KEY2/KEY3 短按音量 +/−5% 并弹出音量条（与按钮共用弹层，5 秒无操作关闭），长按上一曲/下一曲；歌单页：KEY2/KEY3 短按与长按均为上一页/下一页，歌单选择或自定义歌单弹窗打开时不响应 |
| 歌单列表子页 | 顶部歌单 ID 输入框（数字键盘，确认后保存并重载；取消恢复当前 ID），中间每页最多 10 行（按内容高度自适应），当前曲加粗并带播放图标，行点击选中播放并返回；底部 WiFi 风格翻页条 `< 1 / N >`；加载中/加载失败（点击重试）/空歌单/歌单 ID 无效各有提示；翻页只换展示内容，不打断播放与自动续播 |
| 离开页面 | `ONSTOP` 先关闭音量弹层（含定时器），再发 `MUSICOL_CMD_STOP` 停止播放并注销监听 |

图标为 musicol 私有图集：`assets/controls/*.svg`（MingCute 3.0.2）+ `assets/generate_controls.cjs` 生成 `src/musicol_icons.c/.h`，按 `epd_ui_scale_percent()` 的 90/95/100/110/120 五档预生成 I4 位图，由 `musicol_icon(id, scale)` 取用；不复用 music 模块的私有符号，也不改平台图标清单。

状态：`IDLE` / `CONNECTING` / `PLAYING` / `PAUSED` / `ERROR`；错误细分 `NETWORK`、`HTTP`、`NO_LENGTH`、`MEMORY`、`AUDIO`。正常状态不显示状态行，只有 `ERROR` 才显示对应原因。中英文键表见 `i18n/strings.json`。

物理键通过 `epd_app_input_listen()` 注册、`ONSTOP` 时注销；平台只向应用派发 KEY2/KEY3（KEY1 为电源键，归系统）。

事件监听：只订阅 `EPD_SERVICE_UI_SETTINGS`。`localize()` 先比较 `epd_locale_revision()`，语言未变时只补状态文本，绝不重排——`layout()` 里的 `lv_obj_set_style_*` 在 LVGL v9 不比较值、会无条件 invalidate 整屏，叠加 `EPD_SERVICE_UI_DISPLAY` 的帧完成回调会形成自持重绘并占满 EPIC（详见平台编码规则技能）。

## 3. 线程模型与文件分工

| 文件 | 职责 |
| --- | --- |
| `musicol.c` | `EPD_APP_DEFINE("musicol")`、`app_main` 注册页面消息 |
| `musicol_service.c` | 后台服务：命令队列、状态快照、网络等待、播放主循环、重试/续传 |
| `musicol_stream.c` | 取流回调：响应头校验、取消、ring 写入与 pacing |
| `musicol_http.c` | 请求构造：302 探测回调、音频流请求（含 Range） |
| `musicol_meta.c` | 歌曲详情 / LRC 歌词 / 歌单元信息与分页请求解析（cJSON 节点用 PSRAM 分配器），分页 worker |
| `musicol_cover.c` | 封面缩略图下载、硬件 JPEGD 解码、EPIC 4 级抖动并展开为 L8 |
| `musicol_player.c` | 解码器：结束回调、`mp3ctrl_open_ringbuffer` + `mp3ctrl_play` |
| `musicol_util.c` | 时钟、URL 解析、大小写不敏感比较、重定向解析 |
| `musicol_ui.c` | 页面、布局、本地化、状态刷新、按钮事件 |
| `musicol_list.c` | 歌单列表子页：ID 输入与键盘、按页请求/渲染、翻页条、当前曲标记、选曲、加载/重试/无效提示 |

线程：

- UI 线程（main/LVGL，prio 19）：只读快照、发命令，不碰播放状态。
- 服务线程：`epd_app_background.run`，prio 20（`MUSICOL_PRIO_NET`，app_service 允许的最高档），栈 24 KB（`MUSICOL_STACK`）。
- HTTP 的 work/EPIC 与解码线程由平台/SDK 提供，应用不直接调度。

数据流：

1. UI 发 PLAY → 服务线程从 mq 取出 → `play_track()` 等待 `network_ready()`（上限 10 s）。
2. `resolve_redirect()`：GET 外链只读响应头拿 `Location`，解析出 CDN host/port/path。
3. `fetch_head()`：GET CDN，带 `Range: bytes=0-24575`。`on_header` 从 206 的 `Content-Range`（斜杠后）或 200 的 `Content-Length` 取整曲总长；`on_body` 把开头最多 `MUSICOL_HEAD_BYTES`（24 KiB）写入 ring，够了或 ring 满就 COMPLETE 断连。
4. 服务主循环在 HTTP 回调之外调 `start_playback()`（open + play）——此时 ring 里已有 ID3/首帧数据可供 open 探测。
5. `stream_url()`：GET CDN，带 `Range: bytes=<received>-`，`on_header` 校验 206，`on_body` 继续写 ring 并按高/低水位 pacing；暂停时在块边界返回 COMPLETE 断连。
6. 收满 `Content-Length` → `mp3_ring_buffer_set_eof(1)` → 最多等 30 s 让解码器放完 → `mp3ctrl_close()`。
7. 发布 `IDLE` 或 `ERROR`，`s_busy = false`。

## 4. 状态快照

- `musicol_snapshot_t { revision, state, error, position_s, lyric_line, track, playlist, song_index }`，服务线程写、UI 线程读，`musicol_snapshot_get()` 在关中断区内整块复制。歌单加载成功后指针常驻（PSRAM），列表页与播放页共享同一份只读数据。
- `publish()` 在 state/error 或歌词行变化时 `revision + 1` 并 `epd_service_ui_request()`；曲目/歌单切换（`playlist/song_index`）与歌单就绪用 `publish_now()` 强制发布。解码回调每秒上报已播秒数，行号不变不发布，因此不会每秒刷新。
- UI 侧 `shown_revision` 相同则跳过刷新；曲目指针变化才重设封面/曲目信息，歌词只在该行变化时重写五行文本。

## 5. 不变量与关键参数

| 项 | 值 / 规则 | 原因 |
| --- | --- | --- |
| 解码器启动位置 | 只能在 HTTP 回调之外 | `on_body` 运行在 `perform` 的内存作用域内，SDK 建线程/申请内存会静默失败 |
| 首段 | 24 KiB（`MUSICOL_HEAD_BYTES`），`Range: bytes=0-24575` | 一次连接同时拿到总长与 ring 开头数据，供解码器 open 读 ID3/首帧；8 KiB 时扣掉约 5.9 KB ID3 只剩 2.2 KB，1 s 内就欠载 |
| 高/低水位 | 20 KB / 10 KB | 起播后生产者只在环内保留一层浅数据，避免对端把长静默识别为空闲链路 |
| 未起播重试 | 最多 3 次（`MUSICOL_ATTEMPTS`） | 外链偶发只接 TCP 不响应；重试前 `eof + close` 旧解码器、`reset` 环、清空状态 |
| 续传 | 最多 30 次（`MUSICOL_RESUMES`），要求 206 | 手机热点息屏会断开数据面，需跨断流/暂停续播 |
| CDN URL 缓存 | 解析一次，403/404/无响应即作废 | 每次续传重新 302 会多 0.2–1.4 s 静默 |
| 超时 | connect 10 s / first-data 15 s / idle 60 s / total 900 s | idle 放宽以跨过对端息屏静默；302 探测请求全部 6–8 s |
| 尾部等待 | 30 s（`MUSICOL_TAIL_WAIT_MS`） | 等解码器把环内余量放完再 close |
| ring 内存 | 32 760 B，首次播放按需分配（PSRAM） | background 应用开机即被拉起，避免常驻 32 KB；`rt_ringbuffer` 长度字段是 int16，不能超 32 767 |
| 暂停 | `s_pause` 由 UI 置位，取流回调在块边界（`offset==0`）返回 COMPLETE 断连 | HTTP 引擎无法挂起 socket：CONTINUE 会继续 recv 写 ring，自旋等待又撞 idle-timeout；恢复按 `received` 发 Range，位置不丢 |
| 取消 | `s_stop` / `s_busy` / `s_play_end` / `s_pause` 为 volatile 标志 | 跨线程只通过这些标志与 mq 交互 |

## 6. 日志判据

前缀统一为 `[musicol]`，正常链路应依次出现：

```
service start → network ready=1 → head start(range=bytes=0-24575) → redirect target →
head done ok=1 status=206 body=24576 len=... → playback open buffered=... → playback play ret=0 →
resume 1/30 at=24576 → http done ok=1 (body 收满) → tail done → play done state=0
```

暂停/继续（`17-52-06` 实测）：

```
pause ring=10774 at=51845 ms=... → resume at=51845 ring=10774 ms=... → resume 2/30 at=51845
```

```
track "..." lyric=N cover=220 → cover ready 220x220 -> 220 → playlist "..." tracks=N
```

- `get ...`：预取的四个请求（歌单、详情、歌词、封面）各一行；封面只有 `bytes=8xxx` 量级才说明七牛转码生效（`?param=` 回 PNG 时约 75 KB）。
- `cover ready 220x220` 与其后的 `track ... cover=220` 表示 JPEGD 解码成功；失败会打 `cover ... failed` 并降级为图标。

- `playback open buffered` 是 open 吃掉 ID3 后的余量（24 KiB 首段约 18.6 KB），过低说明首段或 ID3 需要复查。
- `header reject`：状态非 200/206，或续传拿到 200（会重发全量）。
- `cdn url stale`：CDN 令牌失效，下一轮重新 302。
- `playback open h=(nil)`：SDK 侧失败，配合 `owner=` 判断是否在错误内存作用域启动。
- `network ready=0 wait=10000ms`：等待网络超时；先看 `ip` 是否已分配，再排查是否有高优先级线程把服务线程饿死。

## 7. 平台依赖

| 能力 | 位置 | 说明 |
| --- | --- | --- |
| HTTP 流式请求 | `modules/common/http/epd_http_stream.h`、`epd_http_core.c` | 头/体回调、取消、首包/空闲/总超时；端口 80 = 明文，0/其他 = TLS |
| MP3 ring 池 | `src/platform/mp3_ringbuffer.c/h` | PSRAM 共享池，生产者 `put`、解码器 `get`，`set_eof` 通知结束 |
| 音频导出 | `src/platform/epd_audio.c` | `RTM_EXPORT` `mp3ctrl_open_ringbuffer` 与 ring 接口，供动态应用链接 |
| 内核配置 | `project/sf32lb57-epd-gyd7n6_hcpu/proj.conf` | `CONFIG_AUDIO_MP3_RINGBUFF_SUPPORT=y` |
| 默认休眠 | `src/ui/ui_settings.c` | 系统休眠默认 5 分钟 |

应用侧只导出 `app_main`、`epd_app_info`、`epd_app_background`、`module_init/cleanup`（见 `exports.map`）。

## 8. 构建与验证

```powershell
. .\SiFli-SDK\export.ps1
scons -C project --board=sf32lb57-epd-gyd7n6_hcpu --board_search_path=../boards PREINSTALL=musicol STORAGE_IMAGE=1 -j8
```

烧录按平台文档走 `uart_download.bat`（本机调试口为 COM17）。验证判据：点播放后 1 s 内出现 `head start(port=80 range=bytes=0-24575)`，随后 `head done ok=1`、`playback open`、`playback start`，有声；`http done` 的 `underruns` 保持 0。

## 9. 已知限制与后续

- 起播欠载（R3 已处理）：首段由 8 KiB 提到 24 KiB，`11-27-15` 中 `playback open buffered=24576`、`playback start buffered=18656`、34 s 连续播放 `underruns=0`。
- 暂停（R3 已实现）：暂停即在块边界断连，长时间暂停不会占着连接；恢复按 `received` 续传，实测位置一致。HTTP 引擎没有挂起 socket 的能力，这是唯一可行做法。
- 错误码分层：`-RT_ENOMEM` → `MEMORY`，非零 `status` → `HTTP`，其余 → `NETWORK`；实现已就位，真机尚未触发失败场景。
- `STREAM_WORK_SRAM` 不能为 0：lwip `netconn_gethostbyname()` 在流式作用域内 `rt_malloc`，额度 0 会直接 `ERR_MEM`。
- 首段 24 KiB 与 ID3：已解决。`mp3_ring_buffer` 提供探测会话与只读 `peek`，`mp3ctrl_open_ringbuffer` 期间的 ID3/首帧探测不再消费 ring，解码线程从 ring 起点连续读并由 `find_sync` 跳过 ID3；ID3 大小不再影响起播，`open` 后 `buffered` 保持 24576。
- R4 已完成：进入页面预取详情/歌词/封面/歌单，封面走七牛 JPEG 缩略图 + 硬件解码，歌词 5 行滚动；播放中零 HTTP。
- R6 已实现并收尾（R8 起改为完整歌单分页）：默认歌单前 20 首（`n=20&s=0` 服务端限额 + gzip）、歌单列表子页选曲、上一首/下一首（首尾循环）、自然结束自动下一首、按曲目动态生成播放 URL；歌单加载失败回退固定曲 `33894312`。起播链路与列表切歌已真机确认（`buffered=24576`、`underruns=0`、无断言），自动续播含首尾回绕由 `08-37-12` 日志验证；连续切歌 20 次与内存占用未做专项测试（2026-12-03 用户确认不再单独验收，后续发现问题再修）。
- R7 已实现并收尾：默认歌单改为 `2819914042`（mp3online 同款，原热歌榜 `3778678` 以注释保留，已由用户确认）；未出声且服务端 3xx/4xx 的曲目按歌单顺序逐首跳过，整张试完才回列表（网络/解析失败不跳，成功起播即清零计数；跳过逻辑按当前状态收尾，不再单独验收）；播放/连接中每秒 `lv_display_trigger_activity()` 禁止锁屏，暂停/停止/出错恢复锁屏（已确认）；歌词字号 `BODY`(28px)→`TITLE`(36px)、行距 10→8px（R9 起当前句 48px）。
- R9 已完成（真机确认）：歌词 `LV_LABEL_LONG_WRAP` 自动折行 + `lv_text_get_size` 实测行高，当前句 48px 不加粗，超长句无省略号。
- R8 已完成（真机确认）：实测 `/api/v6/playlist/detail` 的 `s` 偏移与 `limit/offset` 均无效、`tracks` 固定为前 `n` 条（R6 的“20 首限额”作废），改为第 0 页取 `tracks`、其余页按 `trackIds` 切片批量 `/api/song/detail?ids`；`trackIds` 存为播放队列（上限 500），翻页只换展示、不打断播放与自动续播；底部 WiFi 风格翻页条 `< 1 / N >`；歌单 ID 输入框（键盘弹出时清空预填、取消恢复当前 ID）确认后写 `/flash/data/musicol/config.bin` 并重载；歌单不存在（HTTP 200 + `code 404`）提示「歌单 ID 无效」且不自动重试，空歌单显示「空歌单」。
- 进入页面预取已完成：`ONSTART` 发 `MUSICOL_CMD_PREPARE`，曲目信息区按快照显示三态占位（正在获取 / 正在加载 / 暂无歌曲点击播放重试），不再等到点击播放才有内容。
- 音量弹层已完成（真机确认）：控制栏最右按钮由停止改为音量，弹层调 `EPD_SOUND_MEDIA`，5 秒无操作自动关闭；实现注意点见 `musicol-development-plan.md` 8.9（垂直 slider 圆点直径等于控件宽度、`epd_ui_touch()` 有 56px 下限、`pad_all` 未导出到 RTM）。
- 状态栏已完成：播放页此前未声明页面模式，`ui_shell` 将未注册屏幕一律按沉浸式处理而隐藏状态栏；补 `epd_app_header(screen)` 后与设置等页面一致。
- R5：连续播放 60 s 验收，见 `musicol-development-plan.md`。

# musicol 开发计划

> 2026-11-30 精简重写：只保留现状、已确认结论与下一步。已完成阶段的交付细节、试错过程与历史日志已删除。
> 2026-12-02 更新：R6/R7 已实现并推送 `origin/dev`（最新 `db41be9`），均待真机验收。
> 2026-12-03 更新：完成进入页面预取与三态占位、停止按钮改音量弹层（5 秒无操作关闭）、播放页状态栏恢复、调试打印精简、版权声明；已推送 `origin/dev`（最新 `f872719`）。同日确认 R6/R7 按当前状态收尾，不再单独验收。
> 2026-12-05 更新：架构评审完成，优化清单见第 11 节；本轮修复 A3（配置异步落盘）、A1（分页请求队列）、A2（等待期泵媒体命令）、B5（拆出输出适配层）、B4（公共头按层拆分）、B6（拆出歌单配置层）、C7（封面像素由 UI 传入）与 C8（HTTP 请求构造去重）。
> 2026-12-07 更新：新增物理按键支持（播放页音量/切歌，歌单页翻页），修复按键调音量时百分比与系统音量不同步的问题；已真机验证并推送。
> 节点状态标记：`待确认` → `已确认` → `开发中` → `待验收` → `完成`。

## 0. 当前状态（新会话先读本节）

### 0.1 仓库

- 工作分支 `dev`，已与 `origin/dev` 同步（最新 `eb959f1 feat(musicol): 桌面媒体小工具与后台播放`）。
- 已推送的关键提交：
  - `bb5a8ae` 平台支撑：`epd_http*` 明文流式、`src/platform/mp3_ringbuffer.{c,h}`、`epd_audio.c` 导出、`proj.conf`、`ui_settings.c`（休眠默认 5 分钟）
  - `58f260a` `modules/musicol/` 应用 + `doc/musicol-spec.md`
  - `6101b35` R4：预取详情/歌词/封面/歌单、5 行歌词、相对布局
  - `45fc6a7` R6：歌单前 20 首播放、列表/切歌；ring 只读 peek 修复起播死机
  - `db41be9` R7：整单自动跳过、播放期禁锁屏、默认歌单 `2819914042`、歌词字号 TITLE
  - `9b3919a` 进入播放页预取（`MUSICOL_CMD_PREPARE`）与三态占位文案
  - `0a478cd` 精简调试打印，仅保留异常关键日志
  - `5860eae` 停止按钮改音量按钮 + 垂直音量条（媒体音量、5 秒无操作自动关闭）
  - `438f34f` 版权与免责声明（`doc/musicol-legal-notice.md`）
  - `f872719` 播放页补 `epd_app_header()`，恢复系统状态栏
- 子模块 `SiFli-SDK` 有构建自动改写的 `mbedtls_228/ports/src/tls_certificate.c`（CA 列表），不纳入仓库提交，保持子模块 dirty 即可。
- 构建（默认预装 musicol + books）：
  `. .\SiFli-SDK\export.ps1 | Out-Null` 后执行
  `scons -C project --board=sf32lb57-epd-gyd7n6_hcpu --board_search_path=../boards PREINSTALL=musicol,books STORAGE_IMAGE=1 -j8`；
  需要预装镜像时必须先删除 build 目录 `fs_root.bin`（必须作为 SCons 参数，设成环境变量会生成 0 字节镜像），见第 10 节。
- 烧录只用 COM17，地址以 build 目录 `uart_download.bat` 为准；连不通先与用户确认，**禁止试探其它端口**。

### 0.2 当前任务

P1、R2、R3、R4 均已完成并真机验证；R6（歌单前 20 首播放）已实现并提交 `45fc6a7`，起播链路已真机验证（见 0.5），其余交互项按当前状态收尾；R7（整单自动跳过/播放期禁锁屏/默认歌单/歌词字号）已实现、编译、全量重刷烧录并推送（`db41be9`），默认歌单/禁锁屏/字号已由用户确认，逐首跳过按当前状态收尾；R5（连续播放验收）已通过（`08-37-12` 日志：14 首连续播放全部完整结束）；R6 自动续播与首尾回绕已在同一日志验证；R9（歌词完整显示，方案 A）已由用户真机确认符合预期（见 8.8）；2026-12-03 完成并真机确认：进入播放页预取与三态占位、音量弹层（5 秒无操作关闭）、播放页状态栏恢复；调试打印已精简，版权声明已补（见 8.9）；同日用户确认 R6/R7 不再单独验收，按当前状态收尾，后续发现问题再修。R8（完整歌单分页、歌单 ID 输入与持久化、WiFi 风格翻页条）已实现、真机确认并推送（`e6e6f4c`，见 8.7）。

- R4（歌词/封面/歌单）：进入页面一次性预取（`MUSICOL_CMD_PREPARE`）——
  默认歌单 `2819914042`（R7 起，原热歌榜 `3778678` 注释保留；R4 阶段只预取，R6 开放前 20 首选曲）、歌曲 `33894312` 详情与 LRC 歌词、封面。
  封面按 UI 实际显示像素 220 请求七牛 `imageView&thumbnail=220x220&type=jpg`（约 8 KB JPEG；
  网易云 `?param=WxH` 会回 75 KB PNG，硬件 JPEGD 解不了），硬件解码后用 EPIC 抖动成 4 级灰并展开为 L8。
  播放页歌词改为 5 行滚动，当前句固定第 3 行、黑色放大（R9 起 48px 不加粗），上下灰色；解码回调每秒上报已播秒数，
  仅歌词行号变化才发布 revision。播放中日志无新增 HTTP 请求。封面/歌词/时间已真机确认正常。
- 页面进入即预取：`ONSTART` 发 `MUSICOL_CMD_PREPARE`，服务取歌单/曲目/歌词/封面并刷新快照；曲目区按状态显示「正在获取 / 正在加载 / 暂无歌曲点击播放重试」三态占位，不再等点击播放才有内容。
- 音量弹层（2026-12-03）：控制栏最右按钮由停止改为音量，点击弹出垂直音量条直接调 `EPD_SOUND_MEDIA`；卡片锚定按钮正上方、无标题、底部百分比，5 秒无操作自动关闭（按压/拖动/点击卡片会重置计时），点外部或再点按钮关闭，离开页面一并清理。实现细节与平台坑见 8.9。
- 状态栏（2026-12-03）：播放页此前漏调 `epd_app_header()`，`ui_shell` 将未注册屏幕默认按沉浸式处理，导致时间/电量/Wi-Fi/蓝牙整条隐藏；补声明后与设置等页面一致（见 8.9）。
- 布局整理：所有控件创建时不再写死坐标/尺寸，统一由 `epd_ui_content_area()` 与
  `epd_ui_px/epd_ui_touch` 计算，适配分辨率与缩放。
- 占位文案：i18n「测试音频…」改为「未知歌曲 / Unknown song」，与「未知歌手/未知专辑」一致。
- 历史记录（R2/R3）：播放因果重排与流控恢复已分别由 `17-37-00`、`17-52-06` 验证；
  错误码分层（ENOMEM/HTTP/NETWORK）已实现，尚未在真机触发失败场景。
- 注意（R2 结论）：`STREAM_WORK_SRAM=0` **不可行**，该 8 KB 是 lwip `netconn_gethostbyname()`
  在调用线程 `rt_malloc(dns_api_msg)` 的唯一额度来源，置 0 后每次请求 `[http] dns-end v=-1`，已恢复 8192。

### 0.3 根因（已确认）

1. `epd_refresh.c` 每完成一帧面板刷新就 `app_service_ui_signal(EPD_SERVICE_UI_DISPLAY)`；
2. musicol 的 `changed()` → `localize()` **无条件** `layout()`；
3. `layout()` 里的 `lv_obj_set_style_text_font` 等会走 LVGL `lv_obj_refresh_style()`，它**不比较新旧值**，无条件 `lv_obj_invalidate()`；
4. 整屏重绘 → 出下一帧 → 回到步骤 1，形成自持闭环；
5. `EPIC`（prio 15）被占满，prio ≥ 15 的 `pan_work`(20，DHCP)/网络/musicol(20) 全部饿死 → 首次请求 60 s 拿不到 IP 与收包；超时重试时锁屏或闭环已断开，IP 立刻到手，于是「重试就成功」。

修复：

- `musicol_ui.c` 只订阅 `EPD_SERVICE_UI_SETTINGS`，不再订阅 `EPD_SERVICE_UI_DISPLAY`；
- `localize()` 增加 locale revision 早退（与 `modules/hello/hello.c` 一致），locale 未变时只补状态文本，不再重排。

教训：照抄平台示例的监听行却漏了 `localize()` 的 revision 早退；LVGL v9 的 `lv_obj_set_style_*` 不做值比较，重复调样式必然多刷一帧。

### 0.4 起播死机根因（已确认并修复，`11-27-15` 真机验证）

- 现象：点播放后 `Assertion failed at function:rt_ringbuffer32_init, line number:42 ,(size > 0)`，随后 `fatal error on thread: mp3`。
- 链路：`mp3ctrl_open_real` 的 ID3 探测（读 10 B）+ `get_frame_info`（`CACHE_BUF_SIZE = 3*MAINBUF_SIZE+100 = 5920 B`）共从 ring 消费 5930 B；`buf_seek` 只改 `fd`，对 ring 无效，于是解码线程从该偏移继续读，撞到假同步头 `ffeda2f6`，被 `UnpackFrameHeader` 当作 MPEG1 Layer II → `layer != 3` 把 `samprate` 清 0 → `audio_client_init` 的 `tx_ring_size` 计算得 +inf → 分配溢出后 `rt_ringbuffer32_init(-1)` 断言。
- 修复：`src/platform/mp3_ringbuffer.{c,h}` 增加探测会话 `mp3_ring_buffer_probe_begin/end` 与只读原语 `mp3_ring_buffer_peek(offset, dst, len)`；会话期间 `mp3_ring_buffer_get()` 只 peek 不消费，`mp3ctrl_open_ringbuffer` 返回后关闭，解码线程仍从 ring 起点开始，由 `find_sync` 跳过 ID3。`musicol_stream.c` 里临时双写前 5930 B 的方案已删除。
- 验证：`playback open ... buffered=24576`（修复前 18646）；`playback start ... buffered=18656`（差额 5920 为解码线程起播自身读取，字节流连续）；34 s 连续播放 `underruns=0`、无 `no more data`、无断言；之后空闲至日志结束（9 分钟）进程存活。
- 分层归属：peek 原语属 ringbuffer 能力，探测语义属 MP3 适配层，代码整体归 `mp3_ringbuffer`（本功能新增文件，非平台代码）。

### 0.5 下一步

1. R5：N0 验收，连续播放无卡顿、无导致中断或重开的 `no more data`（**已完成**，`08-37-12` 日志：14 首连续播放全部完整结束）。
   判据：`underruns=0`、`http done ok=1`、`play done state=0 error=0`、`recv==len`；播放中不出现新增 `[musicol] get/cover/playlist`。
   瞬时欠载告警（如 `W/audio mp3: N < M, no more data`）若未引发重连/重开且歌曲正常播完，不计失败，只作观察项。
2. R6：歌单播放（前 20 首）——列表页、选曲、上一首/下一首、自然结束自动下一首；已实现并提交 `45fc6a7`。
   起播链路已于 `11-27-15` 真机验证（`playback open buffered=24576`、34 s 连续播放 `underruns=0`、无断言）；
   列表页切歌已由用户真机确认；`08-37-12` 日志进一步验证自动续播与首尾回绕：14 首连续 `advance=1 skip=0`、index 9→0 正常回绕。
   用户已确认按当前状态收尾，不再单独验收（2026-12-03）；连续切歌 20 次与内存占用不做专项测试，后续发现问题再修。
3. R7：整单自动跳过、播放期禁锁屏、默认歌单、歌词字号；已实现、全量重刷烧录并推送 `db41be9`，按 8.6 验收。
   默认歌单/禁锁屏/字号已由用户确认；用户确认按当前状态收尾，不再单独验收（2026-12-03），后续发现问题再修。
4. 文档与提交：spec/plan 已随 R9 与 2026-12-03 UI 项一同提交；本轮仅回填文档与 legal-notice 措辞。
5. R8：完整歌单分页展示、歌单 ID 输入与持久化、WiFi 风格翻页条，已实现并真机验证，见 8.7。
6. R9：歌词完整显示（方案 A：自动换行 + 实测行高 + 当前句 48px 不加粗），已实现并通过真机验收，见 8.8。

## 1. 阶段进度

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| R0 | 把 `musicol.c` 拆成 7 个模块（行为等价） | ✅ 已完成 |
| R1 | 单 service worker + `rt_mq` + 快照/revision + `ui_process` | ✅ 已完成 |
| R2 | 修正播放因果、去掉冗余请求 | ✅ 已完成（`17-37-00` 验证） |
| R3 | 流控与恢复（背压、暂停断连 + Range、错误码） | ✅ 已完成（`17-52-06` 验证） |
| UI | 播放页重排 + 私有图标集 + 占位控件 | ✅ 已完成（`13-44-01` 验证） |
| R4 | 播放前预取歌词/封面/歌单，播放中零 HTTP | ✅ 已完成（真机验证：封面/五行歌词/占位） |
| R5 | N0 验收：连续播放无卡顿、无导致中断/重开的 `no more data` | ✅ 已完成（`08-37-12`：14 首连续播放，全部 `state=0 error=0 underruns=0`） |
| R6 | 歌单前 20 首：列表页、选曲、上一首/下一首、自动续播 | ✅ 已收尾（列表切歌已确认；14 首自动续播含首尾回绕已验证；2026-12-03 用户确认不再单独验收） |
| R7 | 不可播放逐首跳过、播放期禁锁屏、默认歌单、歌词字号 | ✅ 已收尾（默认歌单/禁锁屏/字号已确认；跳过逻辑按当前状态收尾，不再单独验收） |
| R9 | 歌词完整显示：自动换行、实测行高、当前句 48px 不加粗 | ✅ 已完成（用户真机确认符合预期） |
| UI-2 | 进入播放页预取 + 三态占位文案（正在获取/正在加载/暂无歌曲重试） | ✅ 已完成（`9b3919a`，真机确认） |
| UI-3 | 停止按钮改音量按钮 + 垂直音量弹层（媒体音量、5 秒无操作关闭） | ✅ 已完成（`5860eae`，真机确认） |
| UI-4 | 播放页恢复系统状态栏（`epd_app_header`） | ✅ 已完成（`f872719`，真机确认） |
| R8 | 完整歌单分页展示、歌单选择/新增与持久化、WiFi 风格翻页条 | ✅ 已完成（真机确认分页与非法 ID 提示；预置歌单 4 个含 VOCALOID榜 `3001890046`，自定义上限 3 个，下拉框已加边框） |
| R10 | 桌面媒体小工具（`media_large` 模板，2x1/4x1）+ 后台播放 + 默认桌面 4x1 | ✅ 已完成（`eb959f1`，用户真机确认：三按钮控制、暂停图标切换、HOME 后继续播放、默认桌面显示 4x1），见 8.10 |

R2 已完成：删除 musicol 自己的冗余 DNS 解析；去掉 warm-up 请求；CDN URL 整曲复用且失效时回退重走 302；
起播改为「302 → 首段 `Range: bytes=0-24575`（拿总长 + 填 ring 开头）→ 开解码器 → `Range: bytes=24576-` 续传」，
不再靠「半环预缓冲后主动 COMPLETE」触发起播。`STREAM_WORK_SRAM=0` 经真机证明会打断 DNS，已回滚。
R3 把首段从 8 KiB 提到 24 KiB，并实现暂停即断连 + Range 续传与错误码分层。
R4 在起播前一次性取歌曲详情、LRC 歌词、封面与歌单：曲目固定 `33894312`，歌单预取热歌榜 `3778678`（只预取不开放切歌；R6 改为前 20 首选曲；R7 起默认歌单改为 `2819914042`，原 ID 注释保留）。
封面按 UI 实际显示像素（220）要七牛 `imageView&thumbnail=220x220&type=jpg` 缩略图——网易云 `?param=WxH`
会按原图格式返回（PNG 原图仍回 PNG），硬件 JPEGD 解不了；`type=jpg` 强制转码后约 8 KB。解码结果由 EPIC
抖动成 4 级灰再展开为 L8，直接作为 LVGL 图像源。歌词 5 行滚动，当前句固定第 3 行、黑色放大（R9 起 48px 不加粗），上下灰色。
播放中仅解码回调每秒上报秒数，行号变化才发布 revision。

## 2. 已确认事实

### 2.1 P1 证据链（已收口）

- `16-44-29`（修复前）：`EPIC p=15/4 st=S rem≈18/20 hit≈203~218`、`musicol p=20/20 st=R hit=0~1`、`pan_work p=20 st=S hit=0`、`network ready=0 iters=4 wait=60118ms src=0 ip=0x00000000`；失败后 0.3 s 内 `pan 1/1/1 ip=0x732ca8c0`。
- `16-56-48`（修复后）：`EPIC ... hit=0`、`network ready=1 iters=0 wait=0ms src=1`、`rx status=200 ms=229`，起播正常。
- 说明占用者是 `EPIC`(15) 而非 prio 20 忙线程；battery(14) 因此一直准时，`tcpip`(10) 反而收不到包（IP 尚未配好）。

### 2.2 播放期欠载与内存告警（历史证据，欠载已由 R3 处理）

- `[http] rx mon fd=3 gap=1681ms d=36880 calls=1341 want=57 err=11 avail=6164`、`gap=1135ms ... calls=53`，伴随 `W/audio mp3: 1057 < 2089, no more data`。
- `14:40:16` 起 `lv_draw_buf_create_ex: No memory: 95x135 ... 12825Byte` 与 `tiny_ttf: out of memory`（heap 约剩 13 KB）。与 P1 无关，但会导致 UI 异常，单独跟进。

## 3. 关键决策（已定）

| 主题 | 决策 |
| --- | --- |
| 并发骨架 | 单 service worker（`app_service`）+ `rt_mq`（深度 8）+ 快照/revision + `epd_service_ui_request` + `ui_process` |
| 播放形态 | 边下边播，不落整曲盘；ring 32 KiB，HIGH 20 KiB / LOW 10 KiB，首段 24 KiB |
| 流式语义 | 仅在首段够量/ring 满或暂停时于块边界 COMPLETE 断连；断流与暂停都用 `Range: bytes=<已收>-` 续传（`MUSICOL_RESUMES=30`） |
| 重试 | 新连接最多 3 次；退避 2/4/8/16 s；额度类失败单独错误码 |
| 切歌 | 立即静音 → cancel 旧流 → 等 perform 返回 → close 解码器/清 ring → 新流；R6 由列表选曲、上一首/下一首或自动续播触发 |
| 暂停 | 在块边界立即 COMPLETE 断连（HTTP 引擎无法挂起 socket），恢复按 `received` 发 Range 续传 |
| UI 刷新 | 按歌词句刷新，不逐字、不做 300 ms 轮询、不主动 `lv_refresh`；歌词区 5 行，只有行变化时重写 |
| 预取 | 歌词/封面/歌单在播放前取完，播放中零 HTTP；歌单只取元信息与第 0 页，其余页按展示需要分页请求 |
| 歌单 | 预置 4 个：`2819914042` 一周日语上新（默认）、`3778678` 热歌榜、`19723756` 飙升榜、`3001890046` VOCALOID榜；用户最多新增 3 个自定义歌单（ID + 标题，掉电保存）；`trackIds` 为完整播放队列（上限 500）；第 0 页取 `tracks`，其余页按 id 批量 `/api/song/detail`；不做搜索/账号/整曲缓存 |
| 封面 | 按显示像素请求 `imageView&thumbnail=WxH&type=jpg`（强制 JPEG），硬件 JPEGD → EPIC 4 级抖动 → L8 |
| 布局 | 控件位置/尺寸全部由 `epd_ui_content_area()` + `epd_ui_px/epd_ui_touch` 计算，不写死屏幕坐标 |
| 额度 | HTTP 侧保持明文 64 KiB / TLS 256 KiB + 8 KiB SRAM（`STREAM_WORK_SRAM` 是 DNS 的唯一额度来源） |
| 后续顺序 | R6/R7 已按当前状态收尾（2026-12-03 起不再单独验收）；R8 已完成，后续只按真机反馈修问题 |

## 4. 架构与模块

| 文件 | 职责 |
| --- | --- |
| `musicol.c` | `EPD_APP_DEFINE`、`MODULE_INIT/CLEANUP`、`app_main` |
| `musicol_service.c` | 服务、mq、状态机、快照、网络等待、播放主循环、选曲/切歌/自动续播 |
| `musicol_output.c` | 桌面小工具快照/封面、控制中心媒体会话、媒体按钮泵 |
| `musicol_http.c` | `epd_http_perform` 封装：302 解析、歌单/歌词等小响应 |
| `musicol_stream.c` | `epd_http_stream_perform` → ring；水位背压、Range 续传、起播判定 |
| `musicol_player.c` | ring 生命周期与 `mp3ctrl_open_ringbuffer/play/close` |
| `musicol_api.h` / `musicol_meta.h` / `musicol_ui.h` / `musicol_internal.h` | 分层头：跨线程契约与快照、元数据/歌单、UI 页面、流式内部声明（B4） |
| `musicol_meta.c` | 歌曲详情/LRC 歌词/封面地址预取，歌单元信息、分页请求与解析（cJSON 走 PSRAM 分配器） |
| `musicol_playlist_config.c` | 选中歌单、预置/自定义歌单列表、配置加载与异步落盘 |
| `musicol_cover.c` | 封面缩略图下载、硬件 JPEGD 解码、EPIC 抖动成 L8 |
| `musicol_ui.c` | 播放页：只读快照、发命令、单步刷新、垂直音量弹层 |
| `musicol_list.c` | 歌单列表子页：歌单标题下拉选择 + 「+」新增 ID 弹窗、按页请求/渲染、WiFi 风格翻页条、当前曲标记、选曲命令（R6 新增，R8 扩展） |

worker：`app_service_start`，栈 24576（PSRAM），`MUSICOL_PRIO_NET=20`（app_service 只接受 ≥20，main=19 无法取更高），网络任务。

当前播放时序（实现现状）：

```
UI play → mq → worker
  resolve 302（epd_http_perform）
  fetch_head: epd_http_stream_perform(CDN, Range: bytes=0-24575)
    head_header 取总长（206 的 Content-Range / 200 的 Content-Length）
    head_body 把开头 24 KiB 写入 ring，够了就 COMPLETE 断连
  worker 在回调外 mp3ctrl_open_ringbuffer + play
  stream_url: epd_http_stream_perform(CDN, Range: bytes=24576-, on_body=ring put)
  收满 content_length → set_eof → 排空 → close
  断流 → Range 续传；URL 失效 → 清 cdn 缓存，重走 302
```

## 5. 平台事实（写代码前必读）

- `app_service` worker 优先级只接受 ≥20；栈从 PSRAM 分配。
- `epd_http_perform`：小响应整段缓存，内部开/关 256 KiB 作用域，不跟随 302。
- `epd_http_stream_perform`：`on_body` 在调用线程同步回调；COMPLETE 即提前断连；不跟随重定向；当前每次请求开 64 KiB（明文）/256 KiB（TLS）+ 8 KiB SRAM。
- 音频：`mp3ctrl_open_ringbuffer` 内部开 256 KiB + 8 KiB SRAM，准入期限 **500 ms**，超时直接返回 NULL；解码线程 `HIGH+1`。
- ring：`src/platform/mp3_ringbuffer.{h,c}`，32 KiB；空时 5 ms 轮询，必须由 `set_eof(1)` 兜底，否则永久空转。
- 额度观测唯一入口：`epd_memory_owner_budget`；无「作用域是否已退役」查询 API。
- 回调内不得申请新额度（会与 HTTP 作用域叠加）。

## 6. 硬约束

1. 平台代码保持与 HEAD 一致；`epd_http*` 已定稿，未经允许不改；改动限制在 `modules/musicol/**` 等应用侧。
2. 提交 / 推送需用户批准；当前已获批准，提交并推送 `origin/dev`（最新 `f872719`）。
3. 必须可编译、可烧录、可观测；每一步给出日志判据。
4. msh 不可用，取证只能靠代码探针（探针完成后必须删除）。
5. 新建作用域前确认同 backend 无未退役竞争方；准入失败不得在 500 ms 内连发重试。

## 7. 遗留小问题（本轮不改，仅记录）

| 项 | 说明 |
| --- | --- |
| `STREAM_WORK_SRAM` | 不能降到 0：DNS 在该作用域内 `rt_malloc(dns_api_msg)`，置 0 即 `dns-end v=-1` |
| 首段 24 KiB 与 ID3 | 已解决：open 的 ID3/首帧探测改为只读 peek（`mp3_ring_buffer_probe_begin/end`），不再消费 ring，`buffered` 保持 24576；ID3 大小不再影响起播，见 0.4 |
| 暂停与 socket | HTTP 引擎没有挂起 socket 的能力：回调返回 CONTINUE 会继续 recv 把数据写进 ring，自旋等待又撞 idle-timeout。因此暂停只能在块边界 COMPLETE 断连，恢复按 `received` 续传；`received` 与 ring 写入进度一致，已验证位置不丢 |
| 错误码分层 | `detail == -RT_ENOMEM` → MEMORY，`status != 0` → HTTP，否则 NETWORK；实现已就位，真机尚未触发失败场景 |
| `cdn_url_stale` | `status==0` 且无字节时也会清 CDN 缓存，可能多一次 302，需复核 |
| 明文请求日志 | 已修复：明文（80 端口）阶段名标记为 `plain-init`，不再打印 `tls-init` 误导为 TLS 异常 |
| 常驻占用 | `background:true` 使模块约 31 KB + 栈 24 KB 开机常驻 |
| 播放欠载 | 起播期 `gap=1681ms / err=11 / avail=6164` 已由 24 KiB 首段消除（`underruns=0`）；残余 `rx mon` 间隔仍可在长时间播放时观察 |
| LVGL 内存 | `lv_draw_buf` / `tiny_ttf` 申请失败（14:40 日志），需单独排查 |
| 后台播放 | `background:true` 且 `ONSTOP` 不再停播：离开播放页/切到其它应用后音乐继续；播放期禁锁屏定时器随页面销毁，后台播放时按系统设置正常锁屏，锁屏后是否持续播放未做长时验证 |
| 桌面快照残留 | 控制中心发 STOP 或服务被回收后，桌面 widget 仍保留上次曲目封面与标题，点卡片按设计打开应用；若需清空，应在 IDLE 时补 `epd_widget_clear` |
| widget 圆角绘制 | `clip_corner` 在 v9.4 会为上下圆角带各建一个 ARGB8888 图层，刷新时多一次内存峰值，与“LVGL 内存”一条一起观察 |
| 媒体会话 | `media_sync` 仅在 CONNECTING/PLAYING/PAUSED 发布；服务未启动、空闲或已回收时桌面按钮走“无会话则打开应用”兜底，属预期行为 |
| 调试设置 | `ui_settings.c` 休眠默认 5 分钟：用户确认保留，不改 |

## 8. R6 歌单播放（前 20 首，已实现并收尾）

目标：把固定单曲播放扩成「歌单前 20 首 → 列表页选曲 → 上一首/下一首 → 自然结束自动下一首」，控制数据量与内存。参考 `E:\work\Github\mp3online`：`mp3_playlist.c` 取列表、`mp3_song.c` 补歌曲信息、`lv_demo_music_main.c` 的 `_lv_demo_music_album_next()` / `_lv_demo_music_play()` 切歌流程；网络层仍用 `epd_http*`，不引入 weapi 加密。

### 8.1 数据与额度

> 2026-12-03 更新：接口行为已变，匿名请求下 `playlist.tracks` 固定只回前 `n` 条、`s/limit/offset` 全部失效，`trackIds` 仍为全量；完整获取改为“第 0 页取 `tracks`、其余页按 `trackIds` 批量 `/api/song/detail`”，见 8.7（原 weapi 方案已作废）。下面“n=20 返回 20 条”的描述作废，保留作历史。

- 歌单默认 `2819914042`（R7 起；原 `3778678` 注释保留），请求 `/api/v6/playlist/detail?id=2819914042&n=20&s=0`；`n=20&s=0` 是服务端限额，实测返回 `playlist.tracks` 正好 20 条（不是拉全量再截断），不做分页、搜索、账号，不做“加载更多”。
- 该响应仍带完整 `playlist.trackIds`（实测 200 个 id，明文约 80 KB）；只解析 `tracks`，忽略 `trackIds`。
- JSON 请求加 `Accept-Encoding: gzip`（`epd_http` 已支持 gzip 解压），实测同一歌单请求从 80 KB 降到 11.5 KB；解压后约 80 KB，仍在 128 KiB `body_limit` 内。
- 每条只保留 `id / name / 第一歌手名`；v6 的 `tracks` 已带这些字段，不需要像 mp3online 那样再发 `v3/song/detail` 批量补信息。丢弃 `picUrl`、歌词等大字段，封面/歌词仍由当前曲的 `musicol_track_load()` 取。
- `id` 在 JSON 里是 number，可能超过 32 位（mp3online 的 `mp3_playlist_get_song_id()` 用 `%.0f` 格式化），必须转成十进制字符串保存，不能存 `int`。
- 整份列表一块 PSRAM 分配（20 条约 5 KB），成功加载后在本次会话内复用；重试只发生在尚未加载时，已加载的指针不再替换，避免 UI 读到被释放的数组。
- 播放地址改为按当前曲目拼 `/song/media/outer/url?id=<id>.mp3`，替换现在写死 `33894312` 的 `MUSICOL_PRIMARY_PATH`；固定曲 `33894312` 只保留为列表加载失败时的 R5 回归兜底。

### 8.2 服务与状态

- 新增命令 `MUSICOL_CMD_PLAY_INDEX`（带 0..19 下标）、`MUSICOL_CMD_PREV`、`MUSICOL_CMD_NEXT`；`MUSICOL_CMD_PLAY` 改为播放当前选中下标（默认 0）。
- 快照增加：`songs` 指针、`song_count`、`song_revision`、`song_index`。列表只在加载完成时发布一次 revision；当前下标变化随现有 revision 一起发布。
- 切歌沿用既定顺序：立即静音 → 置取消位让旧流在块边界退出 → 等 `epd_http_stream_perform` 返回 → `mp3ctrl_close` + `mp3_ring_buffer_reset` → 取新曲详情/歌词/封面 → 重新 302/首段/续传。切歌期间不发布 `IDLE`，避免 UI 闪回空闲。
- 上一首/下一首在 `0..count-1` 内循环（`19→0`、`0→19`）；同一首再次点击从 0 开始重播。
- 自然结束（`play done state=0`）后自动下一首；列表未加载或只有一首时不自动跳。
- 切歌失败保持当前曲目并报错；R7 起区分“不可播放”：从未出声且服务端 3xx/4xx 的曲目按歌单顺序逐首跳过，不做“连续 N 首”提前放弃，累计整张歌单都试过一遍后才回列表；网络超时/302 解析失败不跳。
- 列表与当前下标只由服务线程写，UI 只读快照，不在 UI 线程发 HTTP。

### 8.3 UI

- 播放页：恢复“播放列表 / 上一曲 / 下一曲”三个按钮的点击；列表按钮用 `gui_app_create_page_for_app_ext("musicol", "list", ...)` 打开子页面；父页收到 `ONPAUSE` 不影响播放，子页返回用 `gui_app_goback()`。
- 列表页：标题显示歌单名；每行“序号 + 歌名 / 歌手”，当前曲目加粗并前置播放图标；行数按 `epd_ui_content_area()` 高度计算（目标每页 10 行、共 2 页），底部“上一页/下一页”，不写死像素。
- 点击某行下发 `PLAY_INDEX` 并返回播放页；翻页与返回只按需重绘，不订阅 `EPD_SERVICE_UI_DISPLAY`。
- 列表页只随 `song_revision`、`song_index`、locale 变化重绘；加载失败显示错误与重试，播放页状态行同步显示。
- 新增 i18n 键：播放列表、上一页、下一页、加载中、加载失败/重试、空列表。

### 8.4 验收

- 列表稳定显示 20 首；服务端返回的 `playlist.tracks` 只有 20 条（抓包/日志确认没有拉取全量 200 首）；成功加载后整个会话只有一次 `playlist/detail` 请求。
- 点击任意行：封面/歌名/歌手/时长/歌词与所选曲一致；上一首/下一首在 20 首内循环。
- 连续切歌 20 次：无 `no more data`、`underruns` 不增长、无未退役 HTTP 作用域、无 ring 泄漏；`epd_memory_owner_budget` 前后无持续增长。
- 自然播放结束自动下一首，第 20 首后回到第 1 首。
- 播放中不出现新增 `[musicol] get/cover/playlist`（歌单只在加载时取一次，详情/歌词/封面只在切歌时各取一次）。
- 列表获取失败：列表页显示错误与重试，播放页可用固定测试曲完成 R5 回归；不崩溃、不误报成功。

### 8.5 改动面

| 文件 | 改动 |
| --- | --- |
| `musicol_internal.h` | 歌单条目/快照结构、命令枚举、列表 API |
| `musicol_meta.c` | 歌单元信息与分页请求（第 0 页 `tracks`、其余页 `song/detail` 批量）+ gzip，解析到 PSRAM 双槽；分页 worker |
| `musicol_service.c` | 处理选曲/上一首/下一首、动态拼歌单 URL、自然结束自动续播 |
| `musicol_list.c` | 新增列表子页：歌单 ID 输入与键盘、按页请求与渲染、WiFi 风格翻页条、选中态 |
| `musicol_ui.c` | 放开三个占位按钮，列表入口与返回后刷新 |
| `i18n/strings.json` | 列表页与翻页文案 |
| `musicol-spec.md` | 从非目标中移除“歌单切换/多曲切换”，补列表页描述（R6 开始时同步） |

### 8.6 R7 体验与稳定性补充（已实现并收尾）

- 自动跳过：`play_track()` 增加“不可播放”判定——未出声且服务端以 3xx/4xx 拒绝（`fetch_head` 失败或 CDN 令牌失效且 `response.status` 在 300–499）时按歌单顺序换下一首；不采用“连续 3 首失败停止”，累计跳过数达到 `playlist_count()` 才判定整单耗尽，发布 `IDLE` 并通过 `musicol_playlist_exhausted_take()` 让 UI 回到列表页。网络超时/302 解析失败按网络错误处理，不跳歌；任一首成功起播即清零计数。日志新增 `skip=%d tried=%d` 与 `playlist exhausted count=%d`。
- 播放期禁锁屏：平台锁屏只看 `lv_display_get_inactive_time()`，没有 inhibit 接口，模块也读不到锁屏超时；播放页 `ONSTART` 建 1 s 定时器，仅在 `PLAYING/CONNECTING` 时调 `lv_display_trigger_activity(NULL)`，`ONSTOP` 删除。暂停/停止/出错不刷新，按设置正常锁屏。
- 默认歌单：`MUSICOL_PLAYLIST_ID` 改为 `2819914042`（mp3online 同款），原 `3778678` 以注释保留。
- 歌词字号：五行歌词由 `EPD_FONT_BODY`（28px）改为 `EPD_FONT_TITLE`（36px），行距 10px→8px，页创建与 `lyric_apply()` 同步；五行总高仍小于歌词区，保持垂直居中。（R9 起当前句改为 `EPD_FONT_HEADLINE` 48px 且不加粗，各行高度改为实测，见 8.8。）
- 验收：真机确认不可播放曲目逐首跳过、整单不可播时回列表；播放中不锁屏、暂停后按设置锁屏；歌词字号可读。

### 8.7 R8 完整歌单分页与 ID 输入（已实现并真机验证）

背景：2026-12-03 实测 `/api/v6/playlist/detail` 对匿名请求把 `playlist.tracks` 固定截断为前 `n` 条，`s` 偏移与 `limit/offset` 均被忽略，`trackIds` 始终为全量（8.1 的“n=20 返回 20 条”作废）。原计划的 weapi + 自实现 crypto 方案作废，改为“detail 取第 0 页 + song/detail 批量取其余页”。

方案（已实施）：

1. 数据源：第 0 页用 `GET /api/v6/playlist/detail?id=<id>&n=<每页条数>&s=0` 的 `tracks`；其余页按 `trackIds` 切片请求 `GET /api/song/detail?ids=[...]`，返回顺序与请求一致。注意 song/detail 的歌手字段是 `artists`，playlist detail 是 `ar`，解析时两者都兼容。
2. 播放队列：解析全量 `trackIds` 存 PSRAM 双槽，上限 `MUSICOL_QUEUE_MAX=500`；播放/上一首/下一首/自动续播都按队列下标，与展示页解耦，翻页不打断播放。
3. 分页 worker：`app_service_start_auxiliary()` 独立线程（16 KB 栈、priority 22、`network=true`）完成 HTTP + 解析 + 原子发布。UI 侧只读 `musicol_page_get()` 与 `musicol_page_revision()`；请求按 offset/count/id 去重（在途/已发布）。
4. 取消判据：分页请求只看 worker 自己的 `epd_service_cancelled()`，换歌单时播放线程的 `s_stop` 不会把分页请求取消（否则页面显示“加载失败”）。
5. 展示页双槽：UI 持有的页在下一次加载时不被覆盖；每页记录 `playlist_id/offset/total/request_count`，列表页据此判断是否需要重发请求；只有拿到当前歌单的有效 `total` 时才钳制页码。
6. 每页条数按内容区高度计算（上限 `MUSICOL_LIST_ROWS_MAX=10`），底部为 WiFi 风格翻页条（72x44 圆角按钮 + 中间页码 `< 1 / N >`）。
7. 歌单选择：顶部为「歌单」标签 + 下拉选择器，选项显示歌单标题而非 ID，内置 3 个预置歌单（`2819914042` 一周日语上新、`3778678` 热歌榜、`19723756` 飙升榜）；右侧「+」弹出输入歌单 ID 对话框，确认后先预加载第 0 页，成功后写入 `/flash/data/musicol/config.bin`（magic `MSC1`，version 2，选中 ID + 最多 3 个自定义 ID/标题），失败提示「歌单 ID 无效」并回退原歌单；自定义已满 3 个时提示「最多添加 3 个歌单」。旧版 version 1 配置不兼容，直接忽略并默认 `2819914042`。
8. 异常区分：歌单不存在时接口仍返回 HTTP 200 + `{"code":404}`，正文没有 `playlist` 对象，按 `MUSICOL_PLAYLIST_INVALID` 提示「歌单 ID 无效」且不自动重试；网络失败仍显示「加载失败，点击重试」；`trackCount=0` 的空歌单正常发布空页并显示「空歌单」。
9. body_limit 取 128 KiB：500 首的 `trackIds` 约 30 KB，一页 9 首详情约 31 KB。

验收：真机确认下拉显示歌单标题、切换歌单刷新列表、合法 ID 新增后刷新并选中、非法 ID 提示后回退、重复 ID 去重、第 4 个自定义提示上限、重启后配置持久化、翻页内容与页码一致、跨页续播正常；回归播放页三态占位、音量弹层、状态栏与歌词滚动。

### 8.8 R9 歌词完整显示（方案 A，已实现并通过真机验收）

背景：旧实现用 `LV_LABEL_LONG_DOT`，超宽歌词被截断成“…”，无法完整阅读。目标：所有歌词完整显示、无省略号，当前句明显突出。

已确认接口：`lv_text_get_size`、`lv_label_set_long_mode`、`LV_TEXT_FLAG_NONE` 均在固件 `main.map` 中以 `__rtmsym_*` 导出，应用可直接调用，无需改平台。

方案（已实施）：

1. 歌词标签长模式改为 `LV_LABEL_LONG_WRAP`，按 `page->lyric_width` 自动折行。
2. 当前句 `EPD_FONT_HEADLINE`（48px）、**不加粗**、黑色；上下文 `EPD_FONT_TITLE`（36px）、灰色 `0x666666`；行距 `epd_ui_px(8)`。
3. `lyric_apply()` 对每行用 `lv_text_get_size(&size, text, font, 0, 0, width, LV_TEXT_FLAG_NONE)` 实测折行高度，替代固定行高。
4. 当前句在歌词区垂直居中 `(lyric_height - heights[middle]) / 2`；上下文先向上、再向下依次铺开，越界或高度为 0 的行设 `LV_OBJ_FLAG_HIDDEN` 并清空文本，保证当前句始终完整。
5. `layout()` 只记录 `lyric_width / lyric_height / lyric_gap`，并把 `shown_lyric` 置 `-2` 强制下次刷新重新测量（缩放或宽度变化后行高随之更新）。

改动文件：`musicol_ui.c`（`lyric_apply()`、`layout()`、`page_create()`）、`musicol_internal.h`（`musicol_page_t` 增加 `lyric_width / lyric_height / lyric_gap`）。未改平台/SDK。

验收：

- 超长中文、英文、中英混排行均完整显示，无 “…”，不压住上下文与底部时间栏；
- 当前句字号明显大于上下文，且笔画不加粗；
- 切歌、无歌词态、90%/120% 缩放均正常；放不下的最外侧上下文行隐藏而非被裁切。

风险与回滚：`lv_text_get_size` 与标签实际渲染共用同一套字体度量，测量与显示一致；回退时恢复 `lyric_apply()` 的固定行高实现、标签改回 `LV_LABEL_LONG_DOT` 即可，无数据与存储变更。

验收结果（2026-12-03，用户真机确认）：歌词显示效果符合预期——超长句完整换行无省略号，当前句放大且不加粗。

### 8.9 音量弹层与状态栏（已实现，真机确认）

音量弹层（`5860eae`）：

- 控制栏最右按钮由停止改为音量（图标 `volume.svg`，`MUSICOL_ICON_VOLUME`）；点击弹出垂直音量条，直接调用 `epd_sound_set_volume(EPD_SOUND_MEDIA, v)`，与设置页媒体音量同一份状态。
- 布局：透明全屏遮罩（`LV_OPA_TRANSP`，接收外部点击关闭）挂在 `lv_layer_top`；其子卡片 96×440（`epd_ui_px`），水平中心对齐音量按钮，底边距按钮顶部 24px 并 clamp 在内容区内；白底、浅灰 `0xCCCCCC` 2px 圆角矩形边框（22px 圆角）、无标题，底部 `SMALL` 字体百分比。
- 轨道：slider 视觉宽 10、高 310、顶部 34；轨道 `0xE3E3E3` 圆角 5，指示器黑色（从底部填充到圆点），圆点 18×18 白底 + 2px 黑边圆形；`lv_obj_set_ext_click_area(20)` 扩大触摸命中区。
- 超时：打开时 `lv_timer_create(volume_timeout_tick, 5000ms)`；滑块按压/值变化、点击卡片均 `lv_timer_reset`；关闭时先 `lv_timer_delete` 再删遮罩并清空指针，`ONSTOP` 同样先关闭弹层。回调经全局 `s_page` 关闭，不依赖 `lv_timer_get_user_data`。
- 平台坑（均已验证）：
  1. `epd_ui_touch()` 有 56px 下限，只能用于触摸尺寸；视觉尺寸一律用 `epd_ui_px()`，否则细轨道会被撑到 56px 宽。
  2. LVGL V9 垂直 slider 的圆点直径等于 **slider 对象宽度**，`LV_PART_KNOB` 的 width/height 样式无效；用四个方向 padding（各 4px）把圆点撑到 18px。
  3. 去掉主题默认样式后 indicator/main/knob 的 `bg_opa` 默认透明，必须显式 `LV_OPA_COVER`，否则指示条不显示、圆点只剩边框。
  4. `lv_obj_set_style_pad_all` 未导出到 RTM，用 `pad_left/right/top/bottom` 分别设置。

状态栏（`f872719`）：

- 现象：进入在线音乐后时间/电量/Wi-Fi/蓝牙整条消失，设置等应用正常。
- 根因：`ui_shell` 的 `immersive()` 在页面列表中找不到当前屏幕时**默认返回 true**，按沉浸式隐藏状态栏；播放页创建屏幕时漏了 `epd_app_header(screen)`，歌单子页则已声明。
- 修复：`screen_prepare()` 在设置字体后补 `epd_app_header(screen)`；内容区从 y=174px 开始，与 64px 高状态栏、标题/返回按钮均不重叠。

改动文件：`musicol_ui.c`（布局、slider、定时器、`epd_app_header`）、`musicol_internal.h`（`volume_popup / volume_slider / volume_value / volume_timer / volume_anim`）、`musicol_icons.c/.h`、`assets/controls/{volume.svg,manifest.json,generate_controls.cjs}`（删除 `stop.svg`）、`i18n/strings.json`（`musicol_stop` → `musicol_volume`）。

验收结果（2026-12-03，用户真机确认）：弹层位置/宽度/圆角边框/细轨道/圆点/百分比均符合预览；拖动实时改变媒体音量；5 秒无操作自动消失；状态栏恢复正常。

### 8.10 R10 桌面媒体小工具与后台播放（`eb959f1`，已烧录）

平台侧：

- `epd_widget.h` 新增独立模板 `EPD_WIDGET_TPL_MEDIA_LARGE`，`app_package.c` 识别 `"media_large"`，不复用 MUSIC 的 `media`/`player`。
- `home_widget_canvas()`：v9.4 的 `clip_corner` 只对“有子对象”的容器生成圆角遮罩，`lv_image` 自身无子节点、圆角裁不到像素，因此改为「透明圆角容器（`clip_corner`）+ 图片子对象 + 顶层 1px 描边」；musicol 封面半径用 `BLOOM_RADIUS_CTRL`（16），books 封面共用该路径。
- `home_media_large_click()`：先 `lv_event_stop_bubbling()` 阻止冒泡到卡片（否则同一次点击会打开应用），再校验 `epd_media_read()` 的 `app_id == "musicol"` 后 `epd_media_send()`；无会话才回退 `home_launch_app("musicol")`。

musicol 侧：

- `app.json` 声明 `player` widget（`media_large`，`2x1` / `4x1`）。2x1 显示 88 封面 + 上一首/播放暂停/下一首；4x1 显示 112 封面 + 歌名/歌手 + 三按钮；无播放状态文字，状态体现在播放/暂停图标。canvas 96×96（L8），封面请求按 96 采样后最近邻缩放。
- `musicol_service.c`：`widget_cover_publish()` 发布封面画布，`widget_snapshot_sync()` 发布标题/歌手/播放标志，`media_sync()` 发布/撤销媒体会话（能力含 PLAY/PAUSE/STOP，队列 >1 时含 PREV/NEXT）；三者在状态或曲目变化后经 `sync_outputs()` 统一刷新。
- 命令泵：`media_pump()` 在服务主循环、HTTP `stream_cancelled()` 与 `stream_body()` 的 pacing/欠载自旋中执行，因此整曲取流阻塞时暂停/切歌也能生效；`epd_media_poll` 成功即持有 sleep hold，处理完立即 `epd_service_sleep_release`。
- 后台播放：`musicol_ui.c` 的 `ONSTOP` 不再发 `MUSICOL_CMD_STOP`，仅关闭音量弹层并解除 UI 监听；应用声明 `background: true`，离开页面后服务线程继续播放并保持媒体会话，停止只由服务回收或用户主动停止触发。
- 默认桌面：`ui_home_model.c` 预置布局在时钟、books 之后加入 musicol 4x1（第 2 行，`player`）；`HOME_LAYOUT_VERSION` 2→3，已有设备升级后布局重建一次。

验收结果（2026-12-05，用户真机确认）：桌面 4x1 widget 默认出现；三按钮控制、暂停图标切换、HOME 手势回桌面后继续播放均正常；书籍与 MUSIC 原 widget 未受影响。

### 8.11 物理按键支持（2026-12-07，已真机验证）

| 页面 | KEY2 | KEY3 |
| --- | --- | --- |
| 播放页 · 短按 | 音量 +5%，弹出音量条 | 音量 -5%，弹出音量条 |
| 播放页 · 长按 | 上一曲 | 下一曲 |
| 歌单页 · 短按/长按 | 上一页 | 下一页 |

- 两页均在 `ONSTART` 调用 `epd_app_input_listen()`、`ONSTOP` 注销；平台只派发 KEY2/KEY3，KEY1 为电源键归系统。
- 翻页与触摸按钮共用 `page_previous()` / `page_next()`；音量弹层创建抽成 `volume_popup_open()`，触摸与按键共用。
- `lv_slider_set_value()` 在 LVGL v8 不触发 `LV_EVENT_VALUE_CHANGED`，按键路径经 `volume_apply()` 直接同步滑块、百分比与 `epd_sound_set_volume()`。
- 歌单选择/自定义歌单弹窗打开时按键不响应。

## 9. 节点与里程碑（简）

- N0 通路：固定直链真机播放（已完成）；R5 连续播放已通过，R6 自动续播/首尾回绕已验证；R6/R7 已按当前状态收尾（2026-12-03 起不再单独验收）；R8 已完成并真机验证。
- 2026-12-03 已完成的 UI 项：进入页面预取与三态占位、音量弹层（5 秒超时）、播放页状态栏恢复；均不影响 N1–N10 的节点划分，R6/R8 的列表交互已按最终实现回填。
- 2026-12-04/05 R10：桌面 `media_large` 小工具（2x1/4x1）+ 后台播放 + 默认桌面 4x1，落在 N8（桌面/媒体互斥）与 N9（可交付）范围；已通过真机验收。
- R6 歌单播放：落在 N1（歌单页面/数据入口）与 N4–N6（切歌/续播）范围内，完成后回填各节点状态。
- N1–N10：页面/歌词/歌单/音质/缓存/媒体互斥等确认项，进入对应里程碑前逐项确认。
- M1 通路成立（N0、N1）→ M2 数据可用（N2、N3）→ M3 播放可用（N4–N6）→ M4 交互完整（N7、N8）→ M5 可交付（N9、N10）。

## 10. 常用命令

编译（仓库根）：

```powershell
. .\SiFli-SDK\export.ps1 | Out-Null
# 默认整包（预装 musicol + books）：生成预装镜像前先删除 build 目录下的 fs_root.bin
scons -C project --board=sf32lb57-epd-gyd7n6_hcpu --board_search_path=../boards PREINSTALL=musicol,books STORAGE_IMAGE=1 -j8
```

> `PREINSTALL` / `STORAGE_IMAGE` 是 SCons 参数，不能设成环境变量；删除 `fs_root.bin` 后重新构建，日志出现 `Files Total: 186.64 KB` 才表示镜像有效（0.00 KB 无效，烧录会丢应用）。

烧录（`project\build_sf32lb57-epd-gyd7n6_hcpu`，仅 COM17）：

```powershell
. E:\work\Github\SiFli-EPD-Platform\SiFli-SDK\export.ps1 | Out-Null
sftool -p COM17 -c SF32LB57 -m nor write_flash "bootloader\bootloader.bin@0x12010000" "main.bin\ER_IROM1.bin@0x12020000" "main.bin\ER_IROM2.bin@0x123C0000" "acpu\acpu.bin@0x12A26000" "dfu\dfu.bin@0x12FC0000" "ftab\ftab.bin@0x12000000" "fs_root.bin@0x12B60000" "..\..\src\boards\epd_e0470a03_57x\waveform\epd_waveform.bin@0x12B20000"
```

> 地址随固件体积变化，以 build 目录 `sftool_param.json` / `uart_download.bat` 为准；上面是 2026-12-02 验证过的值。

日志：`D:\Program Files\Sifli_Trace_v2.3.2\log\窗口2_COM17_<时间>_ui.log`（时间戳形如 `11-30 14:39:09:699`，用 `Where-Object -match` 过滤）。

## 11. 架构评审与优化清单（2026-12-05）

### 11.1 模块与接口（现状）

| 层 | 文件（约行数） | 职责 | 对外接口 |
| --- | --- | --- | --- |
| 头 | `musicol_api.h` / `musicol_meta.h` / `musicol_ui.h` / `musicol_internal.h` | 跨线程契约与快照、元数据/歌单、UI 页面、流式内部声明 | 各层只包含自己需要的头 |
| 入口 | `musicol.c` (14) | 应用定义、页面消息注册 | `app_main` |
| UI | `musicol_ui.c` (723) | 播放页、歌词、播放控制、音量弹层 | 只发命令 + 读快照 |
| UI | `musicol_list.c` (786) | 歌单页、翻页条、歌单选择/新增弹窗 | 页接口 + 歌单配置接口 + 命令 |
| 服务 | `musicol_service.c` (832) | 单 worker、状态机、快照、跳过策略、命令队列 | `musicol_command*`、`musicol_snapshot_get`、`musicol_cancelled/paused/media_poll/error_set` |
| 适配 | `musicol_output.c` (165) | 桌面小工具快照/封面、控制中心媒体会话、媒体按钮泵 | `musicol_output_bind/sync/track_changed/media_pump`、`musicol_media_poll` |
| 数据 | `musicol_stream.c` (118) | 流式回调、水位背压、Range 续传 | `resolve_redirect/fetch_head/stream_url/start_playback` |
| 数据 | `musicol_player.c` (47) | ring 与解码器生命周期 | `media_start_playback/media_finish_playback` |
| 数据 | `musicol_meta.c` (736) | 预取、JSON、分页 worker、播放队列 | `musicol_page_*`、`musicol_track_load/free` |
| 数据 | `musicol_playlist_config.c` (225) | 选中歌单、预置/自定义列表、配置读写 | `musicol_playlist_*`、`musicol_config_load/flush` |
| 数据 | `musicol_cover.c` (185) | 封面下载 → JPEGD → EPIC 抖动 → L8 | `musicol_cover_load` |
| 适配 | `musicol_http.c` (201) | 302 解析、首段/续传请求构造 | `musicol_https_get` |
| 适配 | `musicol_util.c` | URL/UTF-8/时间/文本过滤 | 纯函数 |
| 资源 | `musicol_icons.c` (4492) | 图标常量数组（8 图标 × 5 档，约 101 KB） | — |

依赖方向单向：UI → 服务 → 数据 → 平台，UI 不直接访问 HTTP/解码器；跨线程共享数据用双槽 + revision 或关中断保护。

### 11.2 本轮已修复

| 编号 | 问题 | 处理 |
| --- | --- | --- |
| A1 | 分页请求只有一个槽：列表页翻页与服务起播（第 0 页）互相覆盖，起播侧最多空等 8 s 后退回固定测试曲 | `musicol_page_request()` 改为深度 4 的 FIFO（`s_requests`/`s_request_head`/`s_request_used`），入队前按 active/published/队列去重；换歌单时 `page_invalidate()` 清空队列 |
| A2 | `musicol_playlist_wait()` 用 `mdelay(50)` 死等，期间不泵媒体命令，桌面 widget 按钮最长 8 s 无响应 | 等待逻辑移入服务线程 `playlist_wait()`，每 20 ms 调一次 `musicol_output_media_pump()`；删除 `musicol_playlist_wait()` 的声明与实现（唯一调用方就是服务线程） |
| A3 | `musicol_playlist_select/sync` 在 UI 线程同步 `config_save()`（`storage_record_save`），点击可能卡顿 | UI 线程只在关中断区内写 `s_save_record` 快照并置 `s_save_pending`，再发 `MUSICOL_CMD_SAVE_CONFIG` 唤醒服务线程；由 `musicol_config_flush()` 落盘，服务退出时补一次；命令未送达时回退同步写。`preview` 仍不写盘 |
| B5 | `musicol_service.c` 混合状态机、快照、媒体会话与 widget 输出 | 新增 `musicol_output.c`：`widget_*`/`media_*`/`copy_text` 全部迁出，服务线程通过 `musicol_output_bind/sync/track_changed` 调用；service.c 由 938 行降到 832 行 |
| B4 | `musicol_internal.h` 是全量公共头，结构体/常量/函数对全部 .c 可见 | 拆成 `musicol_api.h`（状态/命令/快照/输出适配等跨线程契约）、`musicol_meta.h`（歌曲/页面类型、歌单/分页/配置）、`musicol_ui.h`（页面结构与 UI 入口）；`musicol_internal.h` 只保留取流常量、URL/stream/probe 与播放器声明。各 .c 改为按需包含，`musicol.c` 只依赖 `musicol_ui.h`，元数据实现只依赖 `musicol_meta.h` |
| B6 | `musicol_meta.c` 兼做网络、JSON、分页 worker、队列与歌单配置持久化（15+ 文件级静态变量） | 新增 `musicol_playlist_config.c`：配置结构、预置表、`config_*` 与 choice/contains/preview/select/sync 全部迁出；分页缓存通过 `musicol_meta_internal.h` 暴露 `musicol_page_invalidate()`，meta.c 通过 `musicol_config_load()` 初始化选中 ID。meta.c 951 → 736 行 |
| C9 | 注释漂移：`internal.h` 写“预置 3 个”（实际 4 个）；`musicol.c` 模块清单缺 meta/list/cover/icons | 已同步 |
| C7 | 服务线程调 `epd_ui_px()` 决定封面像素，数据层反向依赖 UI 缩放 | 命令队列负载改为 `{command, value}`；新增 `musicol_command_play/prepare(cover_px)`，UI 在布局时记录 `page->cover_px` 并随 PLAY/PREPARE 传入；服务缓存最近值，桌面按钮直接播放时沿用。服务线程不再调用 `epd_ui_px()` |
| C8 | `fetch_head`/`stream_url` 各写一份 Range/Header 与公共请求字段 | `musicol_http.c` 新增 `request_headers()`（Accept/UA + 可选 Range）与 `request_init()`（响应绑定、URL/方法/头/取消回调）；两处调用只补各自的超时与头/正文回调 |

### 11.3 评估结论（C10）

| 编号 | 问题 | 结论 |
| --- | --- | --- |
| C10 | `musicol_icons.c` 4492 行常量常驻 `.rodata` | 已评估，暂不实施。位图数据约 101 KB（`musicol_icons.o` 全部段 121 KB），占 `fs_root` 4.6 MB 不到 3%，`musicol.so` 合计约 168 KB。改为资源文件按需解码需额外 RAM 缓冲与首帧解码延迟，收益不足；若后续 flash 紧张，优先裁掉 95%/110% 两档（约省 40 KB） |

不建议改动：双槽 + revision、关中断保护、ring 按需初始化、平台 HTTP 源码随 dlmodule 各编译一份——这些是当前稳定性的来源，重构收益小于风险。

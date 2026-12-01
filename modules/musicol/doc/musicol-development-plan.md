# musicol 开发计划

> 2026-11-30 精简重写：只保留现状、已确认结论与下一步。已完成阶段的交付细节、试错过程与历史日志已删除。
> 节点状态标记：`待确认` → `已确认` → `开发中` → `待验收` → `完成`。

## 0. 当前状态（新会话先读本节）

### 0.1 仓库

- 工作分支 `dev`，已与 `origin/dev` 同步（最新 `6101b35 feat(musicol): prefetch metadata, cover and lyrics`）。
- 已推送的关键提交：
  - `bb5a8ae` 平台支撑：`epd_http*` 明文流式、`src/platform/mp3_ringbuffer.{c,h}`、`epd_audio.c` 导出、`proj.conf`、`ui_settings.c`（休眠默认 5 分钟）
  - `58f260a` `modules/musicol/` 应用 + `doc/musicol-spec.md`
  - `6101b35` R4：预取详情/歌词/封面/歌单、5 行歌词、相对布局
- 子模块 `SiFli-SDK` 干净（构建会自动改 `mbedtls_228/ports/src/tls_certificate.c`，提交前已还原）。
- 构建：先 dot-source `%LOCALAPPDATA%\Temp\sifli-sdk-export\sdk-env-*.ps1`，再
  `python -m SCons -C project --board=sf32lb57-epd-gyd7n6_hcpu --board_search_path=E:/work/Github/SiFli-EPD-Platform/boards PREINSTALL=musicol STORAGE_IMAGE=1 -j8`。
- 烧录只用 COM17，地址以 build 目录 `uart_download.bat` 为准；连不通先与用户确认，**禁止试探其它端口**。

### 0.2 当前任务

P1、R2、R3、R4 均已完成并真机验证，下一步是 R5（连续播放 60 s 验收）。

- R4（歌词/封面/歌单）：起播前一次性预取——
  热歌榜 `3778678`（只预取不开放切歌）、歌曲 `33894312` 详情与 LRC 歌词、封面。
  封面按 UI 实际显示像素 220 请求七牛 `imageView&thumbnail=220x220&type=jpg`（约 8 KB JPEG；
  网易云 `?param=WxH` 会回 75 KB PNG，硬件 JPEGD 解不了），硬件解码后用 EPIC 抖动成 4 级灰并展开为 L8。
  播放页歌词改为 5 行滚动，当前句固定第 3 行、黑色加粗，上下灰色；解码回调每秒上报已播秒数，
  仅歌词行号变化才发布 revision。播放中日志无新增 HTTP 请求。封面/歌词/时间已真机确认正常。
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

### 0.4 下一步

1. R5：N0 验收，连续播放 60 s 无卡顿、无 `no more data`。
   判据：`underruns=0`、`http done ok=1`、`play done state=0 error=0`；播放中不出现新增 `[musicol] get/cover/playlist`。
2. R4 收尾已做：plan/spec 同步、代码提交并推送 `origin/dev`。

## 1. 阶段进度

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| R0 | 把 `musicol.c` 拆成 7 个模块（行为等价） | ✅ 已完成 |
| R1 | 单 service worker + `rt_mq` + 快照/revision + `ui_process` | ✅ 已完成 |
| R2 | 修正播放因果、去掉冗余请求 | ✅ 已完成（`17-37-00` 验证） |
| R3 | 流控与恢复（背压、暂停断连 + Range、错误码） | ✅ 已完成（`17-52-06` 验证） |
| UI | 播放页重排 + 私有图标集 + 占位控件 | ✅ 已完成（`13-44-01` 验证） |
| R4 | 播放前预取歌词/封面/歌单，播放中零 HTTP | ✅ 已完成（真机验证：封面/五行歌词/占位） |
| R5 | N0 验收：连续播放 60 s 无卡顿、无 `no more data` | ⏳ 未开始 |

R2 已完成：删除 musicol 自己的冗余 DNS 解析；去掉 warm-up 请求；CDN URL 整曲复用且失效时回退重走 302；
起播改为「302 → 首段 `Range: bytes=0-24575`（拿总长 + 填 ring 开头）→ 开解码器 → `Range: bytes=24576-` 续传」，
不再靠「半环预缓冲后主动 COMPLETE」触发起播。`STREAM_WORK_SRAM=0` 经真机证明会打断 DNS，已回滚。
R3 把首段从 8 KiB 提到 24 KiB，并实现暂停即断连 + Range 续传与错误码分层。
R4 在起播前一次性取歌曲详情、LRC 歌词、封面与歌单：曲目固定 `33894312`，歌单预取热歌榜 `3778678`（只预取不开放切歌）。
封面按 UI 实际显示像素（220）要七牛 `imageView&thumbnail=220x220&type=jpg` 缩略图——网易云 `?param=WxH`
会按原图格式返回（PNG 原图仍回 PNG），硬件 JPEGD 解不了；`type=jpg` 强制转码后约 8 KB。解码结果由 EPIC
抖动成 4 级灰再展开为 L8，直接作为 LVGL 图像源。歌词 5 行滚动，当前句固定第 3 行、黑色加粗，上下灰色。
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
| 切歌 | 立即静音 → cancel 旧流 → 等 perform 返回 → close 解码器/清 ring → 新流 |
| 暂停 | 在块边界立即 COMPLETE 断连（HTTP 引擎无法挂起 socket），恢复按 `received` 发 Range 续传 |
| UI 刷新 | 按歌词句刷新，不逐字、不做 300 ms 轮询、不主动 `lv_refresh`；歌词区 5 行，只有行变化时重写 |
| 预取 | 歌词/封面/歌单在播放前取完，播放中零 HTTP；曲目固定、歌单只预取不切歌 |
| 封面 | 按显示像素请求 `imageView&thumbnail=WxH&type=jpg`（强制 JPEG），硬件 JPEGD → EPIC 4 级抖动 → L8 |
| 布局 | 控件位置/尺寸全部由 `epd_ui_content_area()` + `epd_ui_px/epd_ui_touch` 计算，不写死屏幕坐标 |
| 额度 | HTTP 侧保持明文 64 KiB / TLS 256 KiB + 8 KiB SRAM（`STREAM_WORK_SRAM` 是 DNS 的唯一额度来源） |
| 后续顺序 | P1、R2、R3、R4 已完成；下一步 R5 |

## 4. 架构与模块

| 文件 | 职责 |
| --- | --- |
| `musicol.c` | `EPD_APP_DEFINE`、`MODULE_INIT/CLEANUP`、`app_main` |
| `musicol_service.c` | 服务、mq、状态机、快照、网络等待、播放主循环 |
| `musicol_http.c` | `epd_http_perform` 封装：302 解析、歌单/歌词等小响应 |
| `musicol_stream.c` | `epd_http_stream_perform` → ring；水位背压、Range 续传、起播判定 |
| `musicol_player.c` | ring 生命周期与 `mp3ctrl_open_ringbuffer/play/close` |
| `musicol_cache.c` / `musicol_ne.c` | 歌词/封面/歌单缓存与网易云协议解析（纯函数） |
| `musicol_meta.c` | 歌曲详情/LRC 歌词/歌单预取与解析（cJSON 走 PSRAM 分配器） |
| `musicol_cover.c` | 封面缩略图下载、硬件 JPEGD 解码、EPIC 抖动成 L8 |
| `musicol_ui.c` | 只读快照、发命令、单步刷新 |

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
2. 提交 / 推送需用户批准；当前已批准并完成两个本地提交，推送待网络恢复。
3. 必须可编译、可烧录、可观测；每一步给出日志判据。
4. msh 不可用，取证只能靠代码探针（探针完成后必须删除）。
5. 新建作用域前确认同 backend 无未退役竞争方；准入失败不得在 500 ms 内连发重试。

## 7. 遗留小问题（本轮不改，仅记录）

| 项 | 说明 |
| --- | --- |
| `STREAM_WORK_SRAM` | 不能降到 0：DNS 在该作用域内 `rt_malloc(dns_api_msg)`，置 0 即 `dns-end v=-1` |
| 首段 24 KiB 与 ID3 | `mp3ctrl_open_ringbuffer` 会消耗 ID3 标签；`17-52-06` 中 24576 → 剩余 18646，起播余量足够。若某曲 ID3（含封面）超过 24 KiB，open 仍可能在 ring 上阻塞，届时先探测 ID3 长度再定首段 |
| 暂停与 socket | HTTP 引擎没有挂起 socket 的能力：回调返回 CONTINUE 会继续 recv 把数据写进 ring，自旋等待又撞 idle-timeout。因此暂停只能在块边界 COMPLETE 断连，恢复按 `received` 续传；`received` 与 ring 写入进度一致，已验证位置不丢 |
| 错误码分层 | `detail == -RT_ENOMEM` → MEMORY，`status != 0` → HTTP，否则 NETWORK；实现已就位，真机尚未触发失败场景 |
| `cdn_url_stale` | `status==0` 且无字节时也会清 CDN 缓存，可能多一次 302，需复核 |
| 明文请求日志 | 仍打印 `[http] tls-init`，容易误判 |
| 常驻占用 | `background:true` 使模块约 31 KB + 栈 24 KB 开机常驻 |
| 播放欠载 | 起播期 `gap=1681ms / err=11 / avail=6164` 已由 24 KiB 首段消除（`underruns=0`）；残余 `rx mon` 间隔仍可在长时间播放时观察 |
| LVGL 内存 | `lv_draw_buf` / `tiny_ttf` 申请失败（14:40 日志），需单独排查 |
| 调试设置 | `ui_settings.c` 休眠默认 5 分钟：用户确认保留，不改 |

## 8. 节点与里程碑（简）

- N0 通路：固定直链真机播放（当前阶段）。
- N1–N10：页面/歌词/歌单/音质/缓存/媒体互斥等确认项，进入对应里程碑前逐项确认。
- M1 通路成立（N0、N1）→ M2 数据可用（N2、N3）→ M3 播放可用（N4–N6）→ M4 交互完整（N7、N8）→ M5 可交付（N9、N10）。

## 9. 常用命令

编译（仓库根）：

```powershell
. .\SiFli-SDK\export.ps1 | Out-Null
scons -C project --board=sf32lb57-epd-gyd7n6_hcpu --board_search_path=../boards PREINSTALL=musicol STORAGE_IMAGE=1 -j8
```

烧录（`project\build_sf32lb57-epd-gyd7n6_hcpu`，仅 COM17）：

```powershell
. E:\work\Github\SiFli-EPD-Platform\SiFli-SDK\export.ps1 | Out-Null
sftool -p COM17 -c SF32LB57 -m nor write_flash "bootloader\bootloader.bin@0x12010000" "main.bin\ER_IROM1.bin@0x12020000" "main.bin\ER_IROM2.bin@0x12398000" "acpu\acpu.bin@0x129FE000" "dfu\dfu.bin@0x12FC0000" "ftab\ftab.bin@0x12000000" "fs_root.bin@0x12B20000" "..\..\src\boards\epd_e0470a03_57x\waveform\epd_waveform.bin@0x12AE0000"
```

日志：`D:\Program Files\Sifli_Trace_v2.3.2\log\窗口2_COM17_<时间>_ui.log`（时间戳形如 `11-30 14:39:09:699`，用 `Where-Object -match` 过滤）。

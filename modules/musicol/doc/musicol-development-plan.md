# musicol 开发计划

> 2026-11-30 精简重写：只保留现状、已确认结论与下一步。已完成阶段的交付细节、试错过程与历史日志已删除。
> 节点状态标记：`待确认` → `已确认` → `开发中` → `待验收` → `完成`。

## 0. 当前状态（新会话先读本节）

### 0.1 仓库

- 工作分支 `dev`；`main` 与 `dev` 均已快进到 `125c87b`（上游 11-27 的 16 个提交）。
- 未提交内容（全部保留在工作树，**禁止 commit / push**）：
  - 新模块 `modules/musicol/`、`src/platform/mp3_ringbuffer.{c,h}`
  - `modules/common/http/epd_http_core.c|epd_http_internal.h|epd_http_stream.h`（**已定稿，未经允许不改**）
  - `src/platform/epd_audio.c`（导出 ringbuffer 符号）、`project/.../proj.conf`
  - `src/ui/ui_settings.c`（系统休眠默认改为 5 分钟，调试用）
  - 子模块 `SiFli-SDK` 有本地改动
- 烧录只用 COM17；连不通先与用户确认，**禁止试探其它端口**。

### 0.2 当前任务

P1「**亮屏点播放，首个流式请求发出后约 60 s 无响应**」（锁屏后不出现）已定位、已修复，本轮验证通过：

- `16-56-48` 日志：`EPIC p=15/4 st=S hit=0`、`[musicol] network ready=1 iters=0 wait=0ms`、`[http] rx status=200 ... ms=229`、`playback open/play/start`、`play done state=0 error=0`。
- 探针与临时诊断已全部删除；已重新编译并烧录 COM17（本版含 `localize()` 的 revision 早退），待用户按判据复测。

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

1. 用户复测：亮屏点播放，判据为 1 s 内出现 `[http] rx status=200`，`playback start` 后有声，无 60 s 等待。
2. 通过后做 R2 剩余：`STREAM_WORK_SRAM=0`、302 → 长度探测 → 先开解码器 → 再发流式请求的因果重排。
3. 之后 R3（起播欠载 `gap=1000~1647ms`、暂停 30 s 断连）→ R4 → R5。

## 1. 阶段进度

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| R0 | 把 `musicol.c` 拆成 7 个模块（行为等价） | ✅ 已完成 |
| R1 | 单 service worker + `rt_mq` + 快照/revision + `ui_process` | ✅ 已完成 |
| R2 | 修正播放因果、去掉冗余请求 | 🚧 部分完成（P1 已解除阻塞） |
| R3 | 流控与恢复（背压、暂停断连 + Range、错误码） | 🚧 Range 续传已有；暂停 30 s 断连未做 |
| R4 | 播放前预取歌词/封面/歌单，播放中零 HTTP | ⏳ 未开始 |
| R5 | N0 验收：连续播放 60 s 无卡顿、无 `no more data` | ⏳ 未开始 |

R2 已完成：删除 musicol 自己的冗余 DNS 解析（HTTP 核心连接前会解析）、去掉 warm-up 请求、CDN URL 整曲复用且失效时回退重走 302。
R2 未完成：`STREAM_WORK_SRAM=0`、302 → 长度探测 → 先开解码器 → 再发流式请求的因果重排（当前仍是边下边播、边收边开）。

## 2. 已确认事实

### 2.1 P1 证据链（已收口）

- `16-44-29`（修复前）：`EPIC p=15/4 st=S rem≈18/20 hit≈203~218`、`musicol p=20/20 st=R hit=0~1`、`pan_work p=20 st=S hit=0`、`network ready=0 iters=4 wait=60118ms src=0 ip=0x00000000`；失败后 0.3 s 内 `pan 1/1/1 ip=0x732ca8c0`。
- `16-56-48`（修复后）：`EPIC ... hit=0`、`network ready=1 iters=0 wait=0ms src=1`、`rx status=200 ms=229`，起播正常。
- 说明占用者是 `EPIC`(15) 而非 prio 20 忙线程；battery(14) 因此一直准时，`tcpip`(10) 反而收不到包（IP 尚未配好）。

### 2.2 播放期欠载与内存告警（R3/UI 范围）

- `[http] rx mon fd=3 gap=1681ms d=36880 calls=1341 want=57 err=11 avail=6164`、`gap=1135ms ... calls=53`，伴随 `W/audio mp3: 1057 < 2089, no more data`。
- `14:40:16` 起 `lv_draw_buf_create_ex: No memory: 95x135 ... 12825Byte` 与 `tiny_ttf: out of memory`（heap 约剩 13 KB）。与 P1 无关，但会导致 UI 异常，单独跟进。

## 3. 关键决策（已定）

| 主题 | 决策 |
| --- | --- |
| 并发骨架 | 单 service worker（`app_service`）+ `rt_mq`（深度 8）+ 快照/revision + `epd_service_ui_request` + `ui_process` |
| 播放形态 | 边下边播，不落整曲盘；ring 32 KiB，HIGH 20 KiB / LOW 10 KiB，预缓冲 16 KiB |
| 流式语义 | `on_body` 永不提前返回 COMPLETE；断流用 `Range: bytes=<已收>-` 续传（`MUSICOL_RESUMES=30`） |
| 重试 | 新连接最多 3 次；退避 2/4/8/16 s；额度类失败单独错误码 |
| 切歌 | 立即静音 → cancel 旧流 → 等 perform 返回 → close 解码器/清 ring → 新流 |
| 暂停 | 暂停且 ring 满持续 30 s 主动断连，恢复用 Range 续传 |
| UI 刷新 | 按歌词句刷新，不逐字、不做 300 ms 轮询、不主动 `lv_refresh` |
| 预取 | 歌词/封面/歌单在播放前取完，播放中零 HTTP |
| 额度 | HTTP 侧 `STREAM_WORK_SRAM=0` 未实施；当前明文 64 KiB / TLS 256 KiB + 8 KiB SRAM |
| 后续顺序 | P1 已完成；下一步补 R2 剩余，然后 R3 → R4 → R5 |

## 4. 架构与模块

| 文件 | 职责 |
| --- | --- |
| `musicol.c` | `EPD_APP_DEFINE`、`MODULE_INIT/CLEANUP`、`app_main` |
| `musicol_service.c` | 服务、mq、状态机、快照、网络等待、播放主循环 |
| `musicol_http.c` | `epd_http_perform` 封装：302 解析、歌单/歌词等小响应 |
| `musicol_stream.c` | `epd_http_stream_perform` → ring；水位背压、Range 续传、起播判定 |
| `musicol_player.c` | ring 生命周期与 `mp3ctrl_open_ringbuffer/play/close` |
| `musicol_cache.c` / `musicol_ne.c` | 歌词/封面/歌单缓存与网易云协议解析（纯函数） |
| `musicol_ui.c` | 只读快照、发命令、单步刷新 |

worker：`app_service_start`，栈 24576（PSRAM），`MUSICOL_PRIO_NET=20`（app_service 只接受 ≥20，main=19 无法取更高），网络任务。

当前播放时序（实现现状）：

```
UI play → mq → worker
  resolve 302（epd_http_perform）
  epd_http_stream_perform(CDN 明文 URL, on_body=ring put)
    on_body 收到 ≥ 预缓冲 → want_start
  worker 在回调外 mp3ctrl_open_ringbuffer + play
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
2. 未获批准不 commit / push。
3. 必须可编译、可烧录、可观测；每一步给出日志判据。
4. msh 不可用，取证只能靠代码探针（探针完成后必须删除）。
5. 新建作用域前确认同 backend 无未退役竞争方；准入失败不得在 500 ms 内连发重试。

## 7. 遗留小问题（本轮不改，仅记录）

| 项 | 说明 |
| --- | --- |
| `cdn_url_stale` | `status==0` 且无字节时也会清 CDN 缓存，可能多一次 302，需复核 |
| 明文请求日志 | 仍打印 `[http] tls-init`，容易误判 |
| 常驻占用 | `background:true` 使模块约 31 KB + 栈 24 KB 开机常驻 |
| 播放欠载 | `gap=1681ms / err=11 / avail=6164`，R3 背压与暂停策略处理 |
| LVGL 内存 | `lv_draw_buf` / `tiny_ttf` 申请失败（14:40 日志），需单独排查 |
| 调试设置 | `ui_settings.c` 休眠默认 5 分钟，收尾时确认是否恢复 |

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

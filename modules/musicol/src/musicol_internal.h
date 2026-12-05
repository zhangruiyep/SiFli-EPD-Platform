/* SPDX-License-Identifier: Apache-2.0 */
/* musicol 模块内部共享声明。
 * 服务线程是播放状态的唯一所有者：其他文件只通过命令、快照与访问函数
 * 与它交互，不再直接引用服务内部的变量。 */
#ifndef MUSICOL_INTERNAL_H
#define MUSICOL_INTERNAL_H

#include <rtthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <audio_mp3ctrl.h>
#include <audio_server.h>

#include "platform/epd_app.h"
#include "platform/epd_i18n.h"
#include "platform/epd_lock.h"
#include "platform/epd_locale.h"
#include "platform/mp3_ringbuffer.h"
#include "app_service.h"
#include "network.h"

#include "epd_http_stream.h"

unsigned long since_ms(rt_tick_t from);
unsigned long musicol_ms(void);

/* Replace characters the label font cannot render with a space. LVGL would
 * otherwise paint a placeholder box for them. The result is never longer than
 * the source, so text may be filtered in place when capacity covers it. Call
 * on the UI thread with the font the label actually uses. */
void musicol_text_filter(char *text, size_t capacity, const char *source,
                         const lv_font_t *font);

/* N0 uses one fixed public MP3 so the streaming path can be verified without
 * playlist/backend work. The NetEase outer link answers 302 with a short-lived
 * CDN URL, so it is resolved on the device before streaming. Plain HTTP is
 * used on purpose: the CDN serves the same bytes without TLS, which removes
 * the handshake stall seen on this link. */
#define MUSICOL_PRIMARY_HOST "music.163.com"
/* 播放地址按当前曲目拼出；固定曲只作歌单加载失败时的兜底。 */
#define MUSICOL_OUTER_PATH_FMT "/song/media/outer/url?id=%s.mp3"
/* The HTTP transport selects plaintext from the port alone. */
#define MUSICOL_PLAIN_PORT 80u
#define MUSICOL_TLS_PORT 0u
/* The outer link sometimes accepts the TCP connection and then never answers.
 * A fresh connection usually gets through, so the whole resolve + stream
 * sequence is retried a few times. */
#define MUSICOL_ATTEMPTS 3u
/* Once the decoder runs, a dropped body must not restart the song. Instead the
 * request is repeated with "Range: bytes=<received>-" so the ring keeps its
 * order and playback continues across a stalled or closed socket. The peer
 * (phone tethering) suspends its data path when its screen turns off, which
 * closes the stream every few minutes, so this budget is generous. */
#define MUSICOL_RESUMES 30u
#define MUSICOL_HOST_MAX 96
#define MUSICOL_PATH_MAX 640
#define MUSICOL_STACK 24576
/* 服务线程负责 HTTP 取流与解码启动。app_service 的 worker_config
 * 只接受 priority >= 20（小于 20 直接 -RT_EINVAL），所以这里取允许范围内的
 * 最高值，与 wlan_app(20) 同级；main 为 19，无法再高。 */
#define MUSICOL_PRIO_NET 20
/* 首段请求：先向 CDN 要开头 MUSICOL_HEAD_BYTES 字节，响应头里带着总长度，
 * 正文则让解码器 open 时的 ID3/首帧探测有数据可读。取 24 KB 而不是最早的一
 * 个环水位：open 会先吃掉整段 ID3（实测约 5.9 KB），8 KB 首段起播时只剩
 * 2.2 KB，1 s 内就欠载去等对端 1~1.8 s 的发包间隙（17-37-00 日志）。24 KB
 * 扣掉 ID3 仍有约 4.5 s 余量，够跨过这个间隙，又不必把 32 KB 环写满。 */
#define MUSICOL_HEAD_BYTES (24u * 1024u)
/* Consumption-driven pacing. Before playback starts the ring is filled to the
 * prebuffer mark, but once the decoder runs the producer may only keep a
 * shallow slice in flight: it parks at the high mark and resumes after the
 * decoder has drained the ring to the low mark. A full 32K ring means the
 * socket stays unread for ~2 s at a time, which a tethering peer sees as an
 * idle link; staying between 10K and 20K keeps the transfers small and even
 * while still leaving room for the decoder's 2K read and ring wrap-around. */
#define MUSICOL_HIGH_WATER (20 * 1024)
#define MUSICOL_LOW_WATER (10 * 1024)
#define MUSICOL_WAIT_NETWORK_MS 10000
#define MUSICOL_TAIL_WAIT_MS 30000

/* R6：歌单默认取 mp3online 项目使用的 2819914042（Jp New Weekly）。歌单按页
 * 向服务端请求（n=每页条数&s=起始下标），完整播放队列取自 trackIds。
 * 封面按实际显示尺寸向网易云要缩略图（?param=WxH），避免下载原图再在本地缩小。
 * 原默认歌单保留备查： */
/* #define MUSICOL_PLAYLIST_ID 3778678u */
#define MUSICOL_SONG_ID "33894312"
#define MUSICOL_PLAYLIST_ID 2819914042u
#define MUSICOL_SONG_ID_MAX 24
#define MUSICOL_COVER_DESIGN_PX 220u
#define MUSICOL_TEXT_MAX 96
#define MUSICOL_LYRIC_MAX 96
#define MUSICOL_LYRIC_TEXT_MAX 96
/* 播放页歌词区显示的行数：当前句固定在第 3 行，其余为上下文。 */
#define MUSICOL_LYRIC_ROWS 5
/* 列表页单页最多行数；实际行数按内容区高度计算。 */
#define MUSICOL_LIST_ROWS_MAX 10
/* 播放队列上限：trackIds 超过此长度的部分既不展示也不播放。 */
#define MUSICOL_QUEUE_MAX 500
/* 展示页双槽：UI 持有的那一页在下一次加载时不会被覆盖。 */
#define MUSICOL_PAGE_SLOTS 2
/* 歌单 ID 配置文件的记录头，magic "MSC1"；v2 起保存选中歌单与自定义歌单。 */
#define MUSICOL_CONFIG_MAGIC 0x4d534331u
#define MUSICOL_CONFIG_VERSION 2u
/* 预置歌单数量与用户最多可新增的歌单数量。 */
#define MUSICOL_PLAYLIST_PRESET_COUNT 4
#define MUSICOL_PLAYLIST_CUSTOM_MAX 3
#define MUSICOL_PLAYLIST_CHOICE_MAX (MUSICOL_PLAYLIST_PRESET_COUNT + MUSICOL_PLAYLIST_CUSTOM_MAX)
/* 单页 JSON 上限。实测 9 首曲目 + 50 个 trackIds 约 31 KB；500 首的歌单
 * 仅 trackIds 就有约 30 KB，因此不能按一页曲目数估算。 */
#define MUSICOL_PAGE_BODY_LIMIT 131072

typedef struct
{
    char host[MUSICOL_HOST_MAX];
    char path[MUSICOL_PATH_MAX];
    uint16_t port; /* MUSICOL_TLS_PORT = 443/TLS, MUSICOL_PLAIN_PORT = plaintext */
} musicol_url_t;

void url_set(musicol_url_t *url, const char *host, const char *path, uint16_t port);
/* Accept the forms a redirect Location may use and keep its scheme: http goes
 * to port 80 (plaintext), https to 443 (TLS). Anything else is unsupported. */
bool url_from_location(musicol_url_t *url, const musicol_url_t *base,
                       const char *location);
bool ci_equal(const char *a, const char *b);

enum
{
    MUSICOL_IDLE = 0,
    MUSICOL_CONNECTING,
    MUSICOL_PLAYING,
    MUSICOL_PAUSED,
    MUSICOL_ERROR,
};

enum
{
    MUSICOL_ERR_NONE = 0,
    MUSICOL_ERR_NETWORK,
    MUSICOL_ERR_HTTP,
    MUSICOL_ERR_NO_LENGTH,
    MUSICOL_ERR_MEMORY,
    MUSICOL_ERR_AUDIO,
};

enum
{
    MUSICOL_CMD_PLAY = 1,
    MUSICOL_CMD_STOP,
    MUSICOL_CMD_PAUSE,
    MUSICOL_CMD_RESUME,
    /* 列表页打开时补一次歌单加载；已加载时服务直接复用。 */
    MUSICOL_CMD_LOAD_PLAYLIST,
    /* 进入播放页时预取歌单、曲目、歌词与封面并发布快照，但不启动取流。 */
    MUSICOL_CMD_PREPARE,
    /* UI 线程已写好配置快照，请服务线程落盘；仅用于唤醒，不做其它状态变更。 */
    MUSICOL_CMD_SAVE_CONFIG,
};

/* 歌单加载状态；UI 只读，服务线程写。INVALID 表示服务端明确返回歌单
 * 不存在（HTTP 成功但正文 code!=200），与网络失败区分。 */
enum
{
    MUSICOL_PLAYLIST_IDLE = 0,
    MUSICOL_PLAYLIST_LOADING,
    MUSICOL_PLAYLIST_READY,
    MUSICOL_PLAYLIST_FAILED,
    MUSICOL_PLAYLIST_INVALID,
};

typedef struct
{
    uint32_t ms;
    char text[MUSICOL_LYRIC_TEXT_MAX];
} musicol_lyric_line_t;

/* 歌单条目只保留列表与播放需要的字段。id 在 JSON 里是 number，不能直接当
 * 字符串用，所以转成十进制字符串保存（歌曲 id 均小于 2^32）。 */
typedef struct
{
    char id[MUSICOL_SONG_ID_MAX];
    char title[MUSICOL_TEXT_MAX];
    char artist[MUSICOL_TEXT_MAX];
} musicol_song_t;

/* 一页歌单：分页 worker 整页写完后原子替换槽指针，UI 只读。
 * total 是完整歌单条数（已按 MUSICOL_QUEUE_MAX 截断），offset 是本页第一条
 * 在完整歌单中的下标；两者用于计算页码与行的全局下标。 */
typedef struct
{
    char name[MUSICOL_TEXT_MAX];
    uint32_t playlist_id;
    int total;
    int offset;
    int count;
    /* 本次请求的条数（末页可能不足），列表页据此判断展示页是否匹配。 */
    int request_count;
    musicol_song_t songs[MUSICOL_LIST_ROWS_MAX];
} musicol_page_data_t;

/* 一首歌的全部可显示数据，整块分配在 PSRAM：封面像素紧跟结构体之后并按
 * 64 字节对齐。track 只由服务线程创建，发布后只读。 */
typedef struct musicol_track
{
    char title[MUSICOL_TEXT_MAX];
    char artist[MUSICOL_TEXT_MAX];
    char album[MUSICOL_TEXT_MAX];
    uint32_t duration_ms;
    uint16_t lyric_count;
    uint16_t cover_px;
    uint8_t *cover_data;
    musicol_lyric_line_t lyric[MUSICOL_LYRIC_MAX];
    lv_image_dsc_t cover;
    void *block; /* epd_app_free 的分配基址 */
} musicol_track_t;

/* 服务发布的只读状态。revision 每次变化 +1，UI 只在它变化时重绘。 */
typedef struct
{
    uint32_t revision;
    int state;
    int error;
    /* R4：已播秒数、当前歌词行（-1 表示未到第一句）与曲目数据。 */
    uint32_t position_s;
    int lyric_line;
    const musicol_track_t *track;
    /* R6：当前曲在完整播放队列（trackIds）中的全局下标。 */
    int song_index;
} musicol_snapshot_t;

void musicol_snapshot_get(musicol_snapshot_t *out);
/* 服务线程内记录错误/状态；会发布快照并请求 UI 刷新。 */
void musicol_state_set(int state);
void musicol_error_set(int error);
/* 取流被取消：页面离开、用户停止或服务终止。HTTP 回调在服务线程上调用。 */
bool musicol_cancelled(void);
/* 暂停：解码器停住，取流回调不再读 socket 并立即断连（HTTP 引擎没有挂起
 * socket 的能力，返回 CONTINUE 会把数据读进 ring；自旋等待又会撞上
 * idle-timeout）。恢复时按 received 发 Range 续传，ring 里未播的部分先放完。 */

void musicol_abort(void);
void musicol_play_end_set(void);
/* UI 线程置位；服务线程与 HTTP 回调只读。 */
bool musicol_paused(void);
/* UI 线程投递命令；返回 false 表示命令没有送达（服务未运行）。
 * STOP/PAUSE/RESUME 只改标志，PLAY 与 LOAD_PLAYLIST 进入命令队列。 */
bool musicol_command(int command);
/* 切歌不排队：UI 只更新目标并取消当前流，服务在本次取流退出后处理，
 * 连续点击只保留最后一次。 */
bool musicol_command_play_index(int index);
bool musicol_command_prev(void);
bool musicol_command_next(void);
/* 桌面/控制中心按钮命令泵。取流阻塞在 HTTP 引擎里时由 stream_cancelled 反复
 * 调用，保证播放中也能响应暂停/切歌。只在服务线程调用。 */
void musicol_media_poll(void);

/* ---- 输出适配（musicol_output.c）：桌面小工具与媒体会话 ---- */
/* 绑定/解绑服务线程；未绑定时输出接口直接返回。 */
void musicol_output_bind(epd_service_t *service, rt_thread_t thread);
/* 发布状态与曲目变化到桌面快照和媒体会话；只允许服务线程调用。 */
void musicol_output_sync(const musicol_snapshot_t *snapshot);
/* 换曲：推进媒体会话实例号并重建桌面封面。 */
void musicol_output_track_changed(const musicol_track_t *track);
/* 泵桌面/控制中心按钮；返回是否处理过命令。 */
bool musicol_output_media_pump(void);
/* 打开歌单列表子页（UI 线程）。 */
void musicol_list_open(void);
/* 一轮自动跳过已把整张歌单都试过一遍；UI 线程取走（一次性）后返回列表页。 */
bool musicol_playlist_exhausted_take(void);

/* ---- R4：播放前一次性预取元数据/歌词/封面/歌单，播放中不再发 HTTP ---- */
/* 预取用的 HTTPS GET：成功返回 PSRAM 中 NUL 结尾的正文，调用方用
 * epd_app_free 释放；失败返回 NULL。 */
char *musicol_https_get(const char *host, const char *path, int body_limit, long *size,
                        epd_service_t *cancel_service);
/* 按 song_id 取歌曲详情、歌词与封面；cover_px 为实际显示像素（会取偶）。
 * 返回的 track 由服务线程持有，失败时仍返回可显示的空壳。 */
musicol_track_t *musicol_track_load(const char *song_id, unsigned cover_px);
void musicol_track_free(musicol_track_t *track);
/* 下载 url（网易云 picUrl）的缩略图，硬件解码 + 4 级抖动后存成 L8 灰度。 */
void musicol_cover_load(musicol_track_t *track, const char *url);
/* 歌单分页：展示页与服务端 trackIds 播放队列解耦，翻页不打断播放。 */

/* UI 线程：懒加载配置里的歌单 ID，并确保分页 worker 已启动（幂等）。 */
void musicol_playlist_open(void);
/* 当前生效的歌单 ID。 */
uint32_t musicol_playlist_id(void);
/* 可选歌单：预置 4 个加用户新增（最多 3 个），index 从 0 开始。
 * name 指向配置内部存储，下次配置变化前有效。 */
int musicol_playlist_choice_count(void);
bool musicol_playlist_choice(int index, uint32_t *id, const char **name);
/* id 是否已在可选列表中（预置或已新增）。 */
bool musicol_playlist_contains(uint32_t id);
/* 用户新增的歌单数量。 */
int musicol_playlist_custom_count(void);
/* 只切换内存中的歌单并作废展示页，不写配置；用于新增前预加载，
 * 加载失败时可用 preview(previous) 回退，不影响已保存的配置。 */
void musicol_playlist_preview(uint32_t id);
/* 选中已有歌单并异步保存（服务线程落盘）。 */
bool musicol_playlist_select(uint32_t id);
/* 新增或更新一个自定义歌单并异步保存；列表已满返回 false（内存中也不切换）。 */
bool musicol_playlist_sync(uint32_t id, const char *name);
/* 服务线程：把待写快照写入存储；没有待写内容时直接返回 true。 */
bool musicol_config_flush(void);

/* 请求一页；与已发布页或在途请求的 offset/count/id 相同则返回 false（去重）。
 * 任意线程可调用，内部只改请求槽并唤醒 worker。 */
bool musicol_page_request(int offset, int count);
/* 最近一次成功发布的页（双槽中较新的那个）；status 输出
 * MUSICOL_PLAYLIST_IDLE/LOADING/READY/FAILED/INVALID。UI 线程调用。 */
const musicol_page_data_t *musicol_page_get(int *status);
/* 状态/页每变化一次 +1，列表页据此决定是否重绘。 */
uint32_t musicol_page_revision(void);

/* 完整播放队列（trackIds）只读访问。song_id 返回的指针只在下次换歌单前
 * 有效，调用方需立即拷贝。 */
int musicol_playlist_count(void);
const char *musicol_playlist_song_id(int index);
/* 服务线程启动后可用，供 UI 线程启动分页 worker。 */
epd_service_t *musicol_service_handle(void);
/* 歌单 ID 已切换：服务线程停播并把播放下标归零。 */
void musicol_command_playlist_changed(void);
/* 解码回调每秒上报已播秒数；只有歌词行变化时才发布快照。 */
void musicol_position_update(uint32_t seconds);

typedef struct
{
    const epd_http_stream_response_t *response;
    mp3ctrl_handle ctrl;
    uint32_t content_length;
    uint32_t received;
    uint32_t underruns;
    rt_tick_t first_tick;
    bool started;
    bool waiting;
    /* Set while the producer is parked at the high watermark waiting for the
     * decoder to drain the ring down to the low watermark. */
    bool pacing;
    /* Set while requesting the remainder of a body already playing. */
    bool resuming;
    /* 已对解码器执行过 pause；恢复时据此决定是否 resume。 */
    bool paused;
} musicol_stream_t;

bool stream_header(void *user, const char *name, const char *value);
bool stream_cancelled(void *user);
epd_http_stream_action_t stream_body(void *user, const unsigned char *data,
                                     size_t size, bool *valid_data);

typedef struct
{
    const epd_http_stream_response_t *response;
    char location[MUSICOL_HOST_MAX + MUSICOL_PATH_MAX];
    bool found;
} musicol_probe_t;

/* The transport delivers 3xx response headers to on_header, so a redirect can
 * be read without any change to the shared HTTP core. */
bool probe_header(void *user, const char *name, const char *value);
epd_http_stream_action_t probe_body(void *user, const unsigned char *data, size_t size,
                                    bool *valid_data);
/* Resolve the redirect of a source URL into its final HTTPS target. */
bool resolve_redirect(const musicol_url_t *source, musicol_url_t *target);
/* 取首段：从响应头得到总长度，并把开头若干字节写进 ring，供随后启动的解码器
 * 解析 ID3/首帧。成功后 stream->content_length 与 stream->received 都已就绪。 */
bool fetch_head(const musicol_url_t *url, musicol_stream_t *stream,
                epd_http_stream_response_t *response);
bool stream_url(const musicol_url_t *url, musicol_stream_t *stream,
                epd_http_stream_response_t *response);

int decoder_event(audio_server_callback_cmt_t command, void *userdata, uint32_t reserved);
/* 解码器启动必须在 HTTP 回调之外调用（见服务主循环里的说明）。 */
bool start_playback(musicol_stream_t *stream);

/* UI 线程回调：按快照刷新页面；retire 在页面销毁前断开服务引用。 */
void musicol_ui_update(void);
void musicol_ui_retire(void);

typedef struct
{
    lv_obj_t *screen, *back, *title;
    /* 顶部：封面与曲目信息。 */
    lv_obj_t *cover, *cover_icon, *track, *artist, *album, *status;
    /* 中间：歌词区，MUSICOL_LYRIC_ROWS 行，当前句放大并垂直居中。
     * 行高按文本实测高度动态排布，三个字段由 layout() 写入。 */
    lv_obj_t *lyrics, *lyric_lines[MUSICOL_LYRIC_ROWS];
    int lyric_width, lyric_height, lyric_gap;
    /* 底部：只读进度、时间与五个控制按钮。 */
    lv_obj_t *elapsed, *duration, *progress;
    lv_obj_t *queue_button, *previous_button, *play_button, *play_icon;
    lv_obj_t *next_button, *volume_button;
    /* 音量弹层：遮罩、垂直滑块与百分比文本，关闭时按遮罩一并删除。 */
    lv_obj_t *volume_popup, *volume_slider, *volume_value;
    lv_timer_t *volume_timer;
    bool volume_anim;
    /* 播放期间周期性刷新 LVGL 活跃时间，阻止锁屏超时。 */
    lv_timer_t *awake;
    int playing;
    uint32_t locale_revision, scale_revision;
    uint32_t shown_revision;
    /* R4：已经画到界面上的曲目与歌词行，避免快照每变一次就全量重设。 */
    const musicol_track_t *shown_track;
    int shown_lyric;
    /* 进入页面后已发出预取请求，等待服务发布结果：期间显示“正在获取”占位。 */
    bool prepare_pending;
} musicol_page_t;

void root_message(gui_app_msg_type_t message, void *parameter);

#endif

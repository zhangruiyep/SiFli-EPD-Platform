/* SPDX-License-Identifier: Apache-2.0 */
/* musicol 跨线程契约：状态/命令/快照与输出适配。
 * 服务线程是播放状态的唯一所有者：其他文件只通过命令、快照与访问函数
 * 与它交互，不再直接引用服务内部的变量。 */
#ifndef MUSICOL_API_H
#define MUSICOL_API_H

#include <rtthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "platform/epd_app.h"
#include "app_service.h"

unsigned long since_ms(rt_tick_t from);
unsigned long musicol_ms(void);

/* Replace characters the label font cannot render with a space. LVGL would
 * otherwise paint a placeholder box for them. The result is never longer than
 * the source, so text may be filtered in place when capacity covers it. Call
 * on the UI thread with the font the label actually uses. */
void musicol_text_filter(char *text, size_t capacity, const char *source,
                         const lv_font_t *font);

#define MUSICOL_TEXT_MAX 96
#define MUSICOL_LYRIC_MAX 96
#define MUSICOL_LYRIC_TEXT_MAX 96
/* 播放页歌词区显示的行数：当前句固定在第 3 行，其余为上下文。 */
#define MUSICOL_LYRIC_ROWS 5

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

typedef struct
{
    uint32_t ms;
    char text[MUSICOL_LYRIC_TEXT_MAX];
} musicol_lyric_line_t;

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
/* 带封面像素的命令：0 表示沿用上一次（或设计值）。UI 传入页面实际显示
 * 尺寸，服务线程据此请求封面，避免数据层反向依赖 UI 缩放。 */
bool musicol_command_play(int cover_px);
bool musicol_command_prepare(int cover_px);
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
/* 一轮自动跳过已把整张歌单都试过一遍；UI 线程取走（一次性）后返回列表页。 */
bool musicol_playlist_exhausted_take(void);
/* 服务线程启动后可用，供 UI 线程启动分页 worker。 */
epd_service_t *musicol_service_handle(void);
/* 歌单 ID 已切换：服务线程停播并把播放下标归零。 */
void musicol_command_playlist_changed(void);
/* 解码回调每秒上报已播秒数；只有歌词行变化时才发布快照。 */
void musicol_position_update(uint32_t seconds);
/* 服务线程：把待写快照写入存储；没有待写内容时直接返回 true。 */
bool musicol_config_flush(void);

#endif

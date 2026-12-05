/* SPDX-License-Identifier: Apache-2.0 */
/* 输出适配：桌面小工具（快照/封面）与桌面、控制中心共用的媒体会话。
 * 只由绑定后的服务线程调用，显示内容取自服务发布的快照。 */
#include "musicol_api.h"
#include "musicol_meta.h"

#include <audio_server.h>

#include "platform/epd_system.h"

/* 桌面小工具封面边长：桌面按 88/112 显示，发布 96 留一点采样余量。 */
#define MUSICOL_WIDGET_COVER 96u
/* 桌面小工具在 app.json 里声明的 widget id。 */
#define MUSICOL_WIDGET_ID "player"

static epd_service_t *s_out_service;
static rt_thread_t s_out_thread;
/* 最近一次发布的状态，用于媒体按钮区分 PLAY 与 RESUME。 */
static int s_out_state = MUSICOL_IDLE;
/* 本曲 96x96 封面是否已成功发布；换曲时重算。 */
static bool s_cover_ready;
/* 当前播放实例编号，换曲时 +1，供媒体会话区分同一应用的多次播放。 */
static uint64_t s_media_item;
static bool s_media_published;

/* 绑定/解绑服务线程：run() 启动时绑定，退出时解绑，其它线程调用输出接口
 * 会被直接忽略。 */
void musicol_output_bind(epd_service_t *service, rt_thread_t thread)
{
    s_out_service = service;
    s_out_thread = thread;
}

static bool output_ready(void)
{
    return s_out_service && rt_thread_self() == s_out_thread;
}

static void copy_text(char *dst, size_t capacity, const char *src)
{
    if (!capacity) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= capacity) n = capacity - 1u;
    if (n) memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 把曲目封面最近邻缩成 96x96 的 L8 画布交给桌面。曲目封面是连续 stride=cover_px
 * 的灰度数据，桌面按自己的显示尺寸再缩放一次。 */
static bool widget_cover_publish(const musicol_track_t *track)
{
    if (!track || !track->cover_data || track->cover_px < 2u) return false;
    size_t bytes = (size_t)MUSICOL_WIDGET_COVER * MUSICOL_WIDGET_COVER;
    uint8_t *buf = epd_app_alloc(bytes, EPD_APP_PSRAM);
    if (!buf) return false;
    unsigned src = track->cover_px;
    for (unsigned y = 0; y < MUSICOL_WIDGET_COVER; ++y)
    {
        const uint8_t *row = track->cover_data + (size_t)(y * src / MUSICOL_WIDGET_COVER) * src;
        uint8_t *dst = buf + (size_t)y * MUSICOL_WIDGET_COVER;
        for (unsigned x = 0; x < MUSICOL_WIDGET_COVER; ++x)
            dst[x] = row[x * src / MUSICOL_WIDGET_COVER];
    }
    bool ok = epd_widget_publish_canvas("musicol", MUSICOL_WIDGET_ID, buf,
                                        MUSICOL_WIDGET_COVER, MUSICOL_WIDGET_COVER);
    epd_app_free(buf);
    return ok;
}

/* 发布桌面小工具快照。2x1 只用画布，4x1 另取标题/歌手；播放状态由媒体会话
 * 决定按钮图标，这里不写状态文字。 */
static void widget_snapshot_sync(const musicol_snapshot_t *snapshot)
{
    epd_widget_snapshot_t ws;
    memset(&ws, 0, sizeof(ws));
    ws.tpl = EPD_WIDGET_TPL_MEDIA_LARGE;
    const musicol_track_t *track = snapshot->track;
    if (track)
    {
        copy_text(ws.title, sizeof(ws.title), track->title);
        copy_text(ws.secondary, sizeof(ws.secondary), track->artist);
    }
    if (s_cover_ready && track && track->cover_px) ws.flags |= EPD_WIDGET_FLAG_HAS_THUMB;
    if (snapshot->state == MUSICOL_PLAYING || snapshot->state == MUSICOL_CONNECTING)
        ws.flags |= EPD_WIDGET_FLAG_PLAYING;
    epd_widget_publish("musicol", MUSICOL_WIDGET_ID, &ws);
}

/* 发布/撤销控制中心与桌面共用的媒体会话。空闲与出错时撤销，避免长期占用
 * 其它音乐应用的会话所有权。 */
static void media_sync(const musicol_snapshot_t *snapshot)
{
    const musicol_track_t *track = snapshot->track;
    int state = snapshot->state;
    bool active = track && (state == MUSICOL_CONNECTING || state == MUSICOL_PLAYING ||
                            state == MUSICOL_PAUSED);
    if (!active)
    {
        if (s_media_published)
        {
            epd_media_publish(s_out_service, NULL);
            s_media_published = false;
        }
        return;
    }
    epd_media_t media;
    memset(&media, 0, sizeof(media));
    copy_text(media.title, sizeof(media.title), track->title);
    copy_text(media.artist, sizeof(media.artist), track->artist);
    media.audio_type = AUDIO_TYPE_LOCAL_MUSIC;
    media.playing = state == MUSICOL_PLAYING || state == MUSICOL_CONNECTING;
    media.capabilities = EPD_MEDIA_CAN_PLAY | EPD_MEDIA_CAN_PAUSE | EPD_MEDIA_CAN_STOP |
                         (musicol_playlist_count() > 1 ?
                          (EPD_MEDIA_CAN_PREVIOUS | EPD_MEDIA_CAN_NEXT) : 0);
    if (epd_media_publish_state(s_out_service, &media, s_media_item, state == MUSICOL_PAUSED))
        s_media_published = true;
}

/* 状态/曲目变化后统一刷新桌面快照与媒体会话；只允许服务线程执行。 */
void musicol_output_sync(const musicol_snapshot_t *snapshot)
{
    if (!output_ready()) return;
    s_out_state = snapshot->state;
    widget_snapshot_sync(snapshot);
    media_sync(snapshot);
}

/* 换曲：推进媒体会话实例号，并先清掉上一首的快照与画布，避免封面还没取到
 * 时显示旧图。 */
void musicol_output_track_changed(const musicol_track_t *track)
{
    if (!output_ready()) return;
    s_media_item++;
    epd_widget_clear("musicol", MUSICOL_WIDGET_ID);
    s_cover_ready = widget_cover_publish(track);
}

/* 桌面/控制中心按钮：poll 成功即拿到服务的 sleep hold，命令交给既有命令通道后
 * 立刻归还（播放本身不持有该 hold）。 */
bool musicol_output_media_pump(void)
{
    epd_media_command_t command;
    bool any = false;
    while (s_out_service && epd_media_poll(s_out_service, &command))
    {
        any = true;
        switch (command)
        {
        case EPD_MEDIA_PREVIOUS: musicol_command_prev(); break;
        case EPD_MEDIA_NEXT: musicol_command_next(); break;
        case EPD_MEDIA_PAUSE: musicol_command(MUSICOL_CMD_PAUSE); break;
        case EPD_MEDIA_PLAY:
            musicol_command(s_out_state == MUSICOL_PAUSED ? MUSICOL_CMD_RESUME :
                                                             MUSICOL_CMD_PLAY);
            break;
        case EPD_MEDIA_STOP: musicol_command(MUSICOL_CMD_STOP); break;
        default: break;
        }
        epd_service_sleep_release(s_out_service);
    }
    return any;
}

/* 供 HTTP 取流回调调用：播放阻塞在引擎里时仍能接收桌面按钮命令。 */
void musicol_media_poll(void)
{
    (void)musicol_output_media_pump();
}

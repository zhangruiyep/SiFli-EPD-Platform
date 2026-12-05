/* SPDX-License-Identifier: Apache-2.0 */
/* musicol UI：播放页、歌单列表页与页面间跳转。只在 UI 线程调用。 */
#ifndef MUSICOL_UI_H
#define MUSICOL_UI_H

#include "musicol_api.h"

#include "platform/epd_i18n.h"
#include "platform/epd_locale.h"

/* 打开歌单列表子页（UI 线程）。 */
void musicol_list_open(void);

/* UI 线程回调：按快照刷新页面；retire 在页面销毁前断开服务引用。 */
void musicol_ui_update(void);
void musicol_ui_retire(void);

typedef struct
{
    lv_obj_t *screen, *back, *title;
    /* 顶部：封面与曲目信息。 */
    lv_obj_t *cover, *cover_icon, *track, *artist, *album, *status;
    /* 布局算出的封面实际像素，随 PLAY/PREPARE 传给服务请求对应尺寸。 */
    int cover_px;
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

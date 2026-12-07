/* SPDX-License-Identifier: Apache-2.0 */
/* 页面：正在播放布局、本地化、状态刷新与按钮事件。
 * 布局参照 music 应用的正在播放页：顶部封面与曲目信息，中间歌词，
 * 底部进度与控制。数据来自服务预取的快照：曲目/封面/歌词按快照更新，
 * 歌词只在行变化时刷新；列表按钮打开歌单子页，上一曲/下一曲按当前下标切歌。 */
#include "musicol_ui.h"
#include "musicol_meta.h"
#include "musicol_icons.h"
#include "platform/epd_sound.h"

/* 播放期间刷新 LVGL 活跃时间的周期（毫秒）。 */
#define MUSICOL_AWAKE_TIMER_MS 1000
/* 音量弹层无操作自动关闭的超时时间。 */
#define MUSICOL_VOLUME_TIMEOUT_MS 5000
/* 物理键单次调音量的步进（百分比）。 */
#define MUSICOL_VOLUME_STEP 5

static musicol_page_t *s_page;

static const char *status_text(const musicol_snapshot_t *snapshot)
{
    switch (snapshot->state)
    {
    case MUSICOL_CONNECTING: return epd_get_str(musicol_connecting);
    case MUSICOL_PLAYING: return epd_get_str(musicol_playing);
    case MUSICOL_PAUSED: return epd_get_str(musicol_paused_state);
    case MUSICOL_ERROR:
        switch (snapshot->error)
        {
        case MUSICOL_ERR_NETWORK: return epd_get_str(musicol_no_network);
        case MUSICOL_ERR_HTTP: return epd_get_str(musicol_http_error);
        case MUSICOL_ERR_NO_LENGTH: return epd_get_str(musicol_no_length);
        case MUSICOL_ERR_MEMORY: return epd_get_str(musicol_no_memory);
        default: return epd_get_str(musicol_error);
        }
    default: return epd_get_str(musicol_idle);
    }
}

static lv_obj_t *label_create(lv_obj_t *parent, int x, int y, int width, int height,
                              epd_font_role_t role)
{
    lv_obj_t *object = epd_app_label(parent, "", x, y, width, epd_app_font_role(role));
    lv_obj_set_height(object, height);
    lv_label_set_long_mode(object, LV_LABEL_LONG_DOT);
    return object;
}

/* 图标按钮只保留触摸区域：去掉边框、底色与文字，图标居中。 */
static lv_obj_t *icon_button(lv_obj_t *parent, const lv_image_dsc_t *source,
                             lv_event_cb_t callback, void *data, lv_obj_t **icon_out)
{
    lv_obj_t *button = epd_app_button(parent, 0, 0, epd_ui_touch(64), epd_ui_touch(64), "",
                                      callback, data);
    lv_obj_set_style_border_width(button, 0, 0);
    lv_obj_set_style_border_width(button, 0, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_style_outline_width(button, 0, LV_STATE_FOCUSED);
    lv_obj_set_style_shadow_width(button, 0, 0);
    lv_obj_set_style_pad_all(button, 0, 0);
    lv_obj_set_style_anim_duration(button, 0, 0);
    lv_obj_add_flag(lv_obj_get_child(button, 0), LV_OBJ_FLAG_HIDDEN);
    lv_obj_t *icon = epd_app_icon(button, source, 0, 0);
    lv_obj_center(icon);
    if (icon_out) *icon_out = icon;
    return button;
}

static void layout(musicol_page_t *page)
{
    lv_area_t area;
    epd_ui_content_area(page->screen, &area);
    int width = area.x2 - area.x1 + 1, height = area.y2 - area.y1 + 1;
    const lv_font_t *title = epd_app_font_role(EPD_FONT_TITLE);
    int gap = epd_ui_px(16);
    int line = lv_font_get_line_height(epd_app_font_role(EPD_FONT_SMALL));
    int title_line = lv_font_get_line_height(title);
    lv_obj_set_style_text_font(page->screen, epd_app_font_role(EPD_FONT_BODY), 0);
    epd_app_back_button_layout(page->back, epd_ui_px(24),
        epd_ui_px(81) + title->line_height / 2);
    int title_x = area.x1 + epd_ui_touch(60) + epd_ui_px(16);
    lv_obj_set_pos(page->title, title_x, epd_ui_px(81));
    lv_obj_set_size(page->title, area.x2 + 1 - title_x, title_line + gap);
    lv_obj_set_style_text_font(page->title, title, 0);
    lv_label_set_long_mode(page->title, LV_LABEL_LONG_DOT);

    /* 顶部：封面 + 歌名/歌手/专辑/状态。 */
    int cover = LV_MIN(epd_ui_px(220), width / 2);
    page->cover_px = cover;
    lv_obj_set_pos(page->cover, area.x1 + (width - cover) / 2, area.y1);
    lv_obj_set_size(page->cover, cover, cover);
    lv_obj_set_style_radius(page->cover, epd_ui_px(24), 0);
    lv_obj_center(page->cover_icon);
    int y = area.y1 + cover + gap;
    lv_obj_set_pos(page->track, area.x1, y);
    lv_obj_set_size(page->track, width, title_line);
    y += title_line;
    lv_obj_set_pos(page->artist, area.x1, y);
    lv_obj_set_size(page->artist, width, line);
    y += line;
    lv_obj_set_pos(page->album, area.x1, y);
    lv_obj_set_size(page->album, width, line);
    y += line + epd_ui_px(8);
    lv_obj_set_pos(page->status, area.x1, y);
    lv_obj_set_size(page->status, width, line);
    y += line + gap;

    /* 底部：时间、只读进度与五个控制按钮，从下往上排。 */
    int row_height = epd_ui_touch(104);
    int side = epd_ui_touch(80), play = epd_ui_touch(112);
    int row_y = area.y1 + height - row_height;
    int bar_height = epd_ui_px(8);
    int bar_y = row_y - gap - bar_height;
    int times_y = bar_y - epd_ui_px(8) - line;

    /* 中间：歌词区。行高由 lyric_apply() 按实测文本高度动态排布，
     * 这里只记录容器尺寸供其使用。 */
    int lyrics_height = LV_MAX(0, times_y - gap - y);
    lv_obj_set_pos(page->lyrics, area.x1, y);
    lv_obj_set_size(page->lyrics, width, lyrics_height);
    /* 子对象坐标相对歌词容器，不要再叠加 area.y1。 */
    page->lyric_width = width - gap * 2;
    page->lyric_gap = gap;
    page->lyric_height = lyrics_height;
    /* 字号或宽度可能变化，让下一次刷新重新排布歌词。 */
    page->shown_lyric = -2;

    lv_obj_set_pos(page->elapsed, area.x1, times_y);
    lv_obj_set_size(page->elapsed, width / 2, line);
    lv_obj_set_pos(page->duration, area.x1 + width / 2, times_y);
    lv_obj_set_size(page->duration, width / 2, line);

    lv_obj_set_pos(page->progress, area.x1, bar_y);
    lv_obj_set_size(page->progress, width, bar_height);

    int spacing = (width - side * 4 - play) / 4;
    if (spacing < 0) spacing = 0;
    int x = area.x1;
    lv_obj_set_pos(page->queue_button, x, row_y + (row_height - side) / 2);
    lv_obj_set_size(page->queue_button, side, side);
    x += side + spacing;
    lv_obj_set_pos(page->previous_button, x, row_y + (row_height - side) / 2);
    lv_obj_set_size(page->previous_button, side, side);
    x += side + spacing;
    lv_obj_set_pos(page->play_button, x, row_y + (row_height - play) / 2);
    lv_obj_set_size(page->play_button, play, play);
    lv_obj_set_style_radius(page->play_button, play / 2, 0);
    x += play + spacing;
    lv_obj_set_pos(page->next_button, x, row_y + (row_height - side) / 2);
    lv_obj_set_size(page->next_button, side, side);
    x += side + spacing;
    lv_obj_set_pos(page->volume_button, x, row_y + (row_height - side) / 2);
    lv_obj_set_size(page->volume_button, side, side);
    page->scale_revision = epd_ui_scale_revision();
}

/* 主按钮随状态切换：播放/连接中显示暂停，其余显示播放。 */
static void play_icon_update(musicol_page_t *page, const musicol_snapshot_t *snapshot)
{
    int playing = snapshot->state == MUSICOL_PLAYING || snapshot->state == MUSICOL_CONNECTING;
    if (page->playing == playing) return;
    page->playing = playing;
    lv_image_set_src(page->play_icon, musicol_icon(playing ? MUSICOL_ICON_PAUSE_LARGE :
                                                    MUSICOL_ICON_PLAY_LARGE,
                                                    epd_ui_scale_percent()));
    lv_obj_center(page->play_icon);
}

/* 状态行只在异常（错误）时出现；空闲、连接中、播放、暂停都是正常状态，
 * 文案会让出位置保持空白。 */
static void status_apply(musicol_page_t *page, const musicol_snapshot_t *snapshot)
{
    if (snapshot->state != MUSICOL_ERROR)
    {
        lv_obj_add_flag(page->status, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    epd_app_text(page->status, status_text(snapshot));
    lv_obj_remove_flag(page->status, LV_OBJ_FLAG_HIDDEN);
}

/* 曲目、封面、歌词、时间都只在对应数据变化时写入控件，避免整屏 invalidate。 */
static void format_time(char *text, size_t capacity, uint32_t seconds)
{
    if (seconds > 99u * 60u + 59u) seconds = 99u * 60u + 59u;
    rt_snprintf(text, capacity, "%02u:%02u", (unsigned)(seconds / 60u),
                (unsigned)(seconds % 60u));
}

static void elapsed_apply(musicol_page_t *page, uint32_t seconds)
{
    char text[8];
    format_time(text, sizeof(text), seconds);
    epd_app_text(page->elapsed, text);
}

static void track_apply(musicol_page_t *page, const musicol_track_t *track)
{
    char text[MUSICOL_TEXT_MAX];
    const lv_font_t *title_font = epd_app_font_role(EPD_FONT_TITLE);
    const lv_font_t *small_font = epd_app_font_role(EPD_FONT_SMALL);

    /* Song titles may carry symbols the UI font lacks; show spaces instead of
     * the placeholder boxes LVGL would draw. */
    musicol_text_filter(text, sizeof(text),
                        track->title[0] ? track->title : epd_get_str(musicol_track), title_font);
    epd_app_text(page->track, text);
    musicol_text_filter(text, sizeof(text),
                        track->artist[0] ? track->artist : epd_get_str(musicol_artist_unknown),
                        small_font);
    epd_app_text(page->artist, text);
    musicol_text_filter(text, sizeof(text),
                        track->album[0] ? track->album : epd_get_str(musicol_album_unknown),
                        small_font);
    epd_app_text(page->album, text);
    if (track->duration_ms)
    {
        char text[8];
        format_time(text, sizeof(text), (track->duration_ms + 500u) / 1000u);
        epd_app_text(page->duration, text);
    }
    else
    {
        epd_app_text(page->duration, "--:--");
    }
}

/* 曲目还没取到时的占位：空闲（预取结束仍无数据）提示点击播放重试，连接/播放
 * 中仍显示加载提示。文本写入自带去重，可随每次刷新调用。 */
static void track_pending_apply(musicol_page_t *page, const musicol_snapshot_t *snapshot)
{
    bool idle = snapshot->state == MUSICOL_IDLE || snapshot->state == MUSICOL_ERROR;
    bool loading = page->prepare_pending || !idle;
    /* epd_get_str() 的参数必须是字面 key，不能传表达式。 */
    epd_app_text(page->track,
                 loading ? epd_get_str(musicol_loading_track)
                         : epd_get_str(musicol_no_track_retry));
    epd_app_text(page->artist, "");
    epd_app_text(page->album, "");
    epd_app_text(page->duration, "--:--");
}

/* 有封面就换成解码好的 L8 图；没有就保留音乐图标占位。 */
static void cover_apply(musicol_page_t *page, const musicol_track_t *track)
{
    if (track && track->cover_px)
    {
        lv_image_set_src(page->cover_icon, &track->cover);
        lv_obj_set_size(page->cover_icon, track->cover_px, track->cover_px);
    }
    else
    {
        const lv_image_dsc_t *icon =
            musicol_icon(MUSICOL_ICON_MUSIC_LARGE, epd_ui_scale_percent());
        lv_image_set_src(page->cover_icon, icon);
        lv_obj_set_size(page->cover_icon, icon->header.w, icon->header.h);
    }
    lv_obj_center(page->cover_icon);
}

/* 滚动歌词：当前句固定在中间行，用 HEADLINE 放大显示；上下文用 TITLE 灰色。
 * 超长句按宽度自动折行，行高取实测文本高度；当前句在歌词区垂直居中，
 * 上下文按剩余空间上下铺开，放不下的外侧行隐藏，保证当前句始终完整。
 * 只在行变化时写入，五行文本一次换完，不会逐秒刷新。 */
static void lyric_apply(musicol_page_t *page, const musicol_snapshot_t *snapshot)
{
    const musicol_track_t *track = snapshot->track;
    int center = -1;
    if (track && track->lyric_count)
        center = snapshot->lyric_line < 0 ? 0 : snapshot->lyric_line;

    const lv_font_t *normal = epd_app_font_role(EPD_FONT_TITLE);
    const lv_font_t *current_font = epd_app_font_role(EPD_FONT_HEADLINE);
    const int middle = MUSICOL_LYRIC_ROWS / 2;
    const int width = page->lyric_width;
    const int gap = epd_ui_px(8);

    const char *texts[MUSICOL_LYRIC_ROWS] = {0};
    char filtered[MUSICOL_LYRIC_ROWS][MUSICOL_LYRIC_TEXT_MAX];
    int heights[MUSICOL_LYRIC_ROWS] = {0};
    for (int i = 0; i < MUSICOL_LYRIC_ROWS; ++i)
    {
        const char *text = "";
        if (center < 0)
        {
            if (i == middle)
            {
                /* 曲目未取到：预取中或连接/播放中提示正在加载，预取结束仍无数据
                 * （空闲）直接显示暂无歌词；曲目已有但确实没歌词也显示暂无歌词。 */
                bool idle = snapshot->state == MUSICOL_IDLE || snapshot->state == MUSICOL_ERROR;
                bool loading = page->prepare_pending || !idle;
                text = (track || !loading) ? epd_get_str(musicol_no_lyrics)
                                           : epd_get_str(musicol_loading_lyrics);            }
        }
        else
        {
            int index = center + i - middle;
            if (index >= 0 && index < track->lyric_count) text = track->lyric[index].text;
        }
        const lv_font_t *font = i == middle ? current_font : normal;
        musicol_text_filter(filtered[i], sizeof(filtered[i]), text, font);
        texts[i] = filtered[i];
        if (texts[i][0] && width > 0)
        {
            lv_point_t size;
            lv_text_get_size(&size, texts[i], font, 0, 0, width, LV_TEXT_FLAG_NONE);
            heights[i] = size.y;
        }
    }

    /* 当前句垂直居中；先向上铺上下文，再向下铺，超出歌词区的行隐藏。 */
    int positions[MUSICOL_LYRIC_ROWS] = {0};
    bool visible[MUSICOL_LYRIC_ROWS] = {false};
    int cursor = (page->lyric_height - heights[middle]) / 2;
    if (cursor < 0) cursor = 0;
    positions[middle] = cursor;
    visible[middle] = heights[middle] > 0;
    cursor -= gap;
    for (int i = middle - 1; i >= 0; --i)
    {
        int top = cursor - heights[i];
        if (heights[i] > 0 && top >= 0)
        {
            positions[i] = top;
            visible[i] = true;
            cursor = top - gap;
        }
    }
    cursor = positions[middle] + heights[middle] + gap;
    for (int i = middle + 1; i < MUSICOL_LYRIC_ROWS; ++i)
    {
        if (heights[i] > 0 && cursor + heights[i] <= page->lyric_height)
        {
            positions[i] = cursor;
            visible[i] = true;
            cursor += heights[i] + gap;
        }
    }

    for (int i = 0; i < MUSICOL_LYRIC_ROWS; ++i)
    {
        lv_obj_t *label = page->lyric_lines[i];
        if (!visible[i])
        {
            epd_app_text(label, "");
            lv_obj_add_flag(label, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_obj_remove_flag(label, LV_OBJ_FLAG_HIDDEN);
        epd_app_text(label, texts[i]);
        lv_obj_set_style_text_font(label, i == middle ? current_font : normal, 0);
        lv_obj_set_style_text_color(label,
                                    i == middle ? lv_color_black() : lv_color_hex(0x666666), 0);
        lv_obj_set_pos(label, page->lyric_gap, positions[i]);
        lv_obj_set_size(label, width, heights[i]);
    }
}

static void content_apply(musicol_page_t *page, const musicol_snapshot_t *snapshot, bool force)
{
    const musicol_track_t *track = snapshot->track;
    if (force || track != page->shown_track)
    {
        page->shown_track = track;
        if (track) track_apply(page, track);
        cover_apply(page, track);
        page->shown_lyric = -2; /* 让下面的歌词分支必定执行一次 */
    }
    /* 无曲目时按状态切换“正在获取/暂无歌曲”，状态变化也要更新。 */
    if (!track) track_pending_apply(page, snapshot);
    if (page->shown_lyric != snapshot->lyric_line)
    {
        page->shown_lyric = snapshot->lyric_line;
        lyric_apply(page, snapshot);
        elapsed_apply(page, snapshot->position_s);
    }
}

static void status_update(musicol_page_t *page, const musicol_snapshot_t *snapshot)
{
    if (page->shown_revision == snapshot->revision) return;
    /* 服务已发布新快照：无论预取成功与否，“正在获取”占位都该落到结果。 */
    page->prepare_pending = false;
    status_apply(page, snapshot);
    play_icon_update(page, snapshot);
    content_apply(page, snapshot, false);
    page->shown_revision = snapshot->revision;
}

static void localize(musicol_page_t *page)
{
    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    uint32_t revision = epd_locale_revision();

    /* 语言没变时只补状态文本：layout() 里的 lv_obj_set_style_* 在 LVGL v9 不
     * 比较新旧值，会无条件 invalidate 整屏，重排一次就多刷一帧；再叠加
     * EPD_SERVICE_UI_DISPLAY 的帧完成回调就会自持重绘并占满 EPIC。 */
    if (page->locale_revision == revision)
    {
        if (page->scale_revision != epd_ui_scale_revision()) layout(page);
        status_update(page, &snapshot);
        return;
    }
    bool updated = epd_app_text(page->title, epd_get_str(musicol_title));
    /* 先按“正在获取”占位；预取结果到达后由 content_apply() 覆盖为真实信息或
     * “暂无歌曲，点击播放重试”。 */
    updated &= epd_app_text(page->track, epd_get_str(musicol_loading_track));
    updated &= epd_app_text(page->artist, "");
    updated &= epd_app_text(page->album, "");
    updated &= epd_app_text(page->lyric_lines[MUSICOL_LYRIC_ROWS / 2],
                            epd_get_str(musicol_loading_lyrics));
    updated &= epd_app_text(page->elapsed, "00:00");
    updated &= epd_app_text(page->duration, "--:--");
    status_apply(page, &snapshot);
    layout(page);
    if (updated) page->locale_revision = revision;
    play_icon_update(page, &snapshot);
    content_apply(page, &snapshot, true);
    page->shown_revision = snapshot.revision;
}

static void changed(uint32_t events, void *context)
{
    (void)events;
    localize(context);
}

static void play_clicked(lv_event_t *event)
{
    musicol_page_t *page = lv_event_get_user_data(event);
    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    if (snapshot.state == MUSICOL_PAUSED) musicol_command(MUSICOL_CMD_RESUME);
    else if (snapshot.state == MUSICOL_PLAYING || snapshot.state == MUSICOL_CONNECTING)
        musicol_command(MUSICOL_CMD_PAUSE);
    else musicol_command_play(page->cover_px > 0 ? page->cover_px
                                                 : epd_ui_px(MUSICOL_COVER_DESIGN_PX));
    musicol_snapshot_get(&snapshot);
    status_update(page, &snapshot);
}

/* 音量弹层：控制栏最右按钮打开垂直音量条，直接写系统设置的媒体音量；
 * 再次点按钮或点遮罩关闭。 */
static void volume_popup_close(musicol_page_t *page)
{
    if (page->volume_timer)
    {
        lv_timer_delete(page->volume_timer);
        page->volume_timer = NULL;
    }
    if (page->volume_anim)
    {
        epd_app_animation_end(page->screen);
        page->volume_anim = false;
    }
    if (page->volume_popup)
    {
        lv_obj_delete(page->volume_popup);
        page->volume_popup = NULL;
    }
    page->volume_slider = NULL;
    page->volume_value = NULL;
}

static void volume_timeout_tick(lv_timer_t *timer)
{
    (void)timer;
    if (s_page) volume_popup_close(s_page);
}

/* 弹层内的任何操作都重置自动关闭计时。 */
static void volume_touch_reset(musicol_page_t *page)
{
    if (page->volume_timer) lv_timer_reset(page->volume_timer);
}

static void volume_shield_clicked(lv_event_t *event)
{
    volume_popup_close(lv_event_get_user_data(event));
}

/* 卡片与滑块上的点击不回传到遮罩，避免操作时误关闭。 */
static void volume_card_clicked(lv_event_t *event)
{
    lv_event_stop_bubbling(event);
    volume_touch_reset(lv_event_get_user_data(event));
}

static void volume_slider_pressed(lv_event_t *event)
{
    musicol_page_t *page = lv_event_get_user_data(event);
    volume_touch_reset(page);
    if (!page->volume_anim) page->volume_anim = epd_app_animation_begin(page->screen);
}

static void volume_slider_released(lv_event_t *event)
{
    musicol_page_t *page = lv_event_get_user_data(event);
    if (!page->volume_anim) return;
    epd_app_animation_end(page->screen);
    page->volume_anim = false;
}

/* 统一应用音量：同步滑块、百分比与系统媒体音量。
 * lv_slider_set_value() 不会发 VALUE_CHANGED，按键路径必须直接调用这里。 */
static void volume_apply(musicol_page_t *page, int value)
{
    char text[8];
    lv_slider_set_value(page->volume_slider, value, LV_ANIM_OFF);
    rt_snprintf(text, sizeof(text), "%d%%", value);
    epd_app_text(page->volume_value, text);
    epd_sound_set_volume(EPD_SOUND_MEDIA, (unsigned)value);
    volume_touch_reset(page);
}

static void volume_slider_changed(lv_event_t *event)
{
    musicol_page_t *page = lv_event_get_user_data(event);
    volume_apply(page, lv_slider_get_value(page->volume_slider));
}

/* 打开音量弹层：遮罩 + 卡片 + 垂直滑块，初值取系统媒体音量。 */
static void volume_popup_open(musicol_page_t *page)
{
    lv_area_t area;
    epd_ui_content_area(page->screen, &area);
    int width = area.x2 - area.x1 + 1, height = area.y2 - area.y1 + 1;
    /* 窄卡片：水平中心与音量按钮对齐，底边距按钮顶部 24px。
     * 这里全部用 epd_ui_px()：epd_ui_touch() 有 56px 下限，
     * 会把细轨道和圆点撑成又宽又粗的方块。 */
    int card_width = epd_ui_px(96);
    int card_height = epd_ui_px(440);
    int card_x = lv_obj_get_x(page->volume_button) + lv_obj_get_width(page->volume_button) / 2
                 - card_width / 2;
    int card_y = lv_obj_get_y(page->volume_button) - epd_ui_px(24) - card_height;
    if (card_x < area.x1) card_x = area.x1;
    if (card_x + card_width > area.x2) card_x = area.x2 - card_width;
    if (card_y < area.y1) card_y = area.y1;

    /* 透明遮罩接收弹层外的点击；卡片是遮罩的子对象，点击时停止冒泡。 */
    lv_obj_t *shield = epd_app_panel(page->screen, area.x1, area.y1, width, height);
    lv_obj_set_style_bg_opa(shield, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(shield, 0, 0);
    lv_obj_add_event_cb(shield, volume_shield_clicked, LV_EVENT_CLICKED, page);

    lv_obj_t *card = epd_app_panel(shield, card_x - area.x1, card_y - area.y1,
                                   card_width, card_height);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, volume_card_clicked, LV_EVENT_CLICKED, page);
    lv_obj_set_style_radius(card, epd_ui_px(22), 0);
    lv_obj_set_style_border_width(card, epd_ui_px(2), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0xCCCCCC), 0);

    /* 细轨道 + 圆点滑块：视觉宽 10px，点击区域向两侧扩展，便于触摸。
     * 先去掉主题默认样式，再逐部件设置；指示条和圆点必须显式给
     * bg_opa，否则默认透明，指示条不显示、圆点只剩一圈边框。 */
    int slider_width = epd_ui_px(10);
    int slider_height = epd_ui_px(310);
    lv_obj_t *slider = lv_slider_create(card);
    lv_obj_remove_style_all(slider);
    lv_obj_set_size(slider, slider_width, slider_height);
    lv_obj_set_pos(slider, (card_width - slider_width) / 2, epd_ui_px(34));
    lv_obj_set_ext_click_area(slider, epd_ui_px(20));
    lv_slider_set_range(slider, 0, 100);
    /* 轨道（未播放部分）。 */
    lv_obj_set_style_bg_color(slider, lv_color_hex(0xE3E3E3), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(slider, epd_ui_px(5), LV_PART_MAIN);
    /* 已播放部分：从底部到圆点。 */
    lv_obj_set_style_bg_color(slider, lv_color_black(), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(slider, epd_ui_px(5), LV_PART_INDICATOR);
    /* 圆点：垂直滑块的圆点直径取对象宽度，再用 knob 四周 padding
     * 撑到 18px（10 + 4×2）；width/height 样式对圆点无效。
     * pad_all 未导出到 RTM，这里按四个方向分别设置。 */
    lv_obj_set_style_pad_left(slider, epd_ui_px(4), LV_PART_KNOB);
    lv_obj_set_style_pad_right(slider, epd_ui_px(4), LV_PART_KNOB);
    lv_obj_set_style_pad_top(slider, epd_ui_px(4), LV_PART_KNOB);
    lv_obj_set_style_pad_bottom(slider, epd_ui_px(4), LV_PART_KNOB);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_width(slider, epd_ui_px(2), LV_PART_KNOB);
    lv_obj_set_style_border_color(slider, lv_color_black(), LV_PART_KNOB);

    unsigned volume = 100;
    epd_sound_snapshot_t sound;
    if (epd_sound_read(&sound)) volume = sound.volume[EPD_SOUND_MEDIA];
    lv_slider_set_value(slider, (int32_t)volume, LV_ANIM_OFF);

    char text[8];
    rt_snprintf(text, sizeof(text), "%u%%", volume);
    lv_obj_t *value = epd_app_label(card, text, 0, card_height - epd_ui_px(58),
                                    card_width, epd_app_font_role(EPD_FONT_SMALL));
    lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_add_event_cb(slider, volume_slider_changed, LV_EVENT_VALUE_CHANGED, page);
    lv_obj_add_event_cb(slider, volume_slider_pressed, LV_EVENT_PRESSED, page);
    lv_obj_add_event_cb(slider, volume_slider_released, LV_EVENT_RELEASED, page);
    lv_obj_add_event_cb(slider, volume_slider_released, LV_EVENT_PRESS_LOST, page);

    page->volume_popup = shield;
    page->volume_slider = slider;
    page->volume_value = value;
    page->volume_timer = lv_timer_create(volume_timeout_tick, MUSICOL_VOLUME_TIMEOUT_MS, NULL);
}

/* 物理键调音量：弹层未打开时先打开，再把音量限制在 0-100 后直接应用。 */
static void volume_step(musicol_page_t *page, int delta)
{
    if (!page->volume_popup) volume_popup_open(page);
    if (!page->volume_popup) return;
    int value = lv_slider_get_value(page->volume_slider) + delta * MUSICOL_VOLUME_STEP;
    if (value < 0) value = 0;
    if (value > 100) value = 100;
    volume_apply(page, value);
}

static void volume_clicked(lv_event_t *event)
{
    musicol_page_t *page = lv_event_get_user_data(event);
    if (page->volume_popup) volume_popup_close(page);
    else volume_popup_open(page);
}

static void queue_clicked(lv_event_t *event)
{
    (void)event;
    musicol_list_open();
}

static void previous_clicked(lv_event_t *event)
{
    (void)event;
    musicol_command_prev();
}

static void next_clicked(lv_event_t *event)
{
    (void)event;
    musicol_command_next();
}

/* 物理键：短按 KEY2/KEY3 增/减音量并弹出音量条，长按切上一曲/下一曲。 */
static void key_event(epd_app_key_t key, epd_app_key_event_t event, void *data)
{
    musicol_page_t *page = data;
    if (!page) return;
    if (event == EPD_APP_KEY_CLICKED)
    {
        volume_step(page, key == EPD_APP_KEY2 ? 1 : -1);
    }
    else if (event == EPD_APP_KEY_LONG_PRESSED)
    {
        if (key == EPD_APP_KEY2) musicol_command_prev();
        else musicol_command_next();
    }
}

static lv_obj_t *screen_prepare(musicol_page_t *page)
{
    gui_app_close_anim();
    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_style_all(screen);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, lv_color_black(), 0);
    lv_obj_set_style_text_font(screen, epd_app_font(), 0);
    /* 声明为普通页面，否则 shell 视为沉浸式页面并隐藏系统状态栏。 */
    epd_app_header(screen);
    page->screen = screen;
    page->back = epd_app_back_button(screen);
    page->title = epd_app_label(screen, "", 0, 0, 0, epd_app_font_role(EPD_FONT_TITLE));
    return screen;
}

static void page_create(musicol_page_t *page)
{
    lv_obj_t *screen = screen_prepare(page);

    page->cover = epd_app_panel(screen, 0, 0, epd_ui_px(220), epd_ui_px(220));
    lv_obj_set_style_border_width(page->cover, 1, 0);
    lv_obj_set_style_border_color(page->cover, lv_color_hex(0x666666), 0);
    lv_obj_set_style_clip_corner(page->cover, true, 0);
    page->cover_icon = epd_app_icon(page->cover, musicol_icon(MUSICOL_ICON_MUSIC_LARGE,
                                                             epd_ui_scale_percent()), 0, 0);

    int line = lv_font_get_line_height(epd_app_font_role(EPD_FONT_SMALL));
    /* 尺寸与位置统一由 layout() 按内容区计算，创建时只给 0。 */
    page->track = label_create(screen, 0, 0, 0, 0, EPD_FONT_TITLE);
    lv_obj_set_style_text_align(page->track, LV_TEXT_ALIGN_CENTER, 0);
    page->artist = label_create(screen, 0, 0, 0, line, EPD_FONT_SMALL);
    lv_obj_set_style_text_align(page->artist, LV_TEXT_ALIGN_CENTER, 0);
    page->album = label_create(screen, 0, 0, 0, line, EPD_FONT_SMALL);
    lv_obj_set_style_text_align(page->album, LV_TEXT_ALIGN_CENTER, 0);
    page->status = label_create(screen, 0, 0, 0, line, EPD_FONT_SMALL);
    lv_obj_set_style_text_align(page->status, LV_TEXT_ALIGN_CENTER, 0);

    /* 歌词区：透明容器，五行文本由 lyric_apply() 动态定位，当前句放大显示。 */
    page->lyrics = epd_app_panel(screen, 0, 0, 0, 0);
    lv_obj_set_style_bg_opa(page->lyrics, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(page->lyrics, 0, 0);
    for (int i = 0; i < MUSICOL_LYRIC_ROWS; ++i)
    {
        lv_obj_t *lyric = epd_app_label(page->lyrics, "", 0, 0, 0,
                                        epd_app_font_role(EPD_FONT_TITLE));
        lv_label_set_long_mode(lyric, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(lyric, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(lyric, lv_color_hex(0x666666), 0);
        page->lyric_lines[i] = lyric;
    }

    page->elapsed = label_create(screen, 0, 0, 0, line, EPD_FONT_SMALL);
    page->duration = label_create(screen, 0, 0, 0, line, EPD_FONT_SMALL);
    lv_obj_set_style_text_align(page->duration, LV_TEXT_ALIGN_RIGHT, 0);

    /* 进度条只有底槽：快照里没有播放位置，接入前保持 0 进度。动态模块不能
     * 引用未导出的 lv_bar_*，所以用平台导出的 panel 画一条圆角灰槽。 */
    page->progress = epd_app_panel(screen, 0, 0, 0, 0);
    lv_obj_set_style_border_width(page->progress, 0, 0);
    lv_obj_set_style_bg_color(page->progress, lv_color_hex(0x666666), 0);
    lv_obj_set_style_radius(page->progress, LV_RADIUS_CIRCLE, 0);

    unsigned scale = epd_ui_scale_percent();
    /* R6：列表打开歌单子页，上一曲/下一曲按当前下标切歌（首尾循环）。 */
    page->queue_button = icon_button(screen, musicol_icon(MUSICOL_ICON_QUEUE, scale),
                                     queue_clicked, page, NULL);
    page->previous_button = icon_button(screen, musicol_icon(MUSICOL_ICON_PREVIOUS, scale),
                                        previous_clicked, page, NULL);
    page->play_button = icon_button(screen, musicol_icon(MUSICOL_ICON_PLAY_LARGE, scale),
                                    play_clicked, page, &page->play_icon);
    lv_obj_set_style_border_width(page->play_button, epd_ui_px(2), 0);
    lv_obj_set_style_border_color(page->play_button, lv_color_black(), 0);
    page->next_button = icon_button(screen, musicol_icon(MUSICOL_ICON_NEXT, scale),
                                    next_clicked, page, NULL);
    page->volume_button = icon_button(screen, musicol_icon(MUSICOL_ICON_VOLUME, scale),
                                      volume_clicked, page, NULL);
}

/* 播放/连接期间每秒刷新一次 LVGL 活跃时间：平台的锁屏超时依据
 * lv_display_get_inactive_time() 判定，刷新它即可在放歌时禁止锁屏。暂停、
 * 停止与出错时不刷新，锁屏按设置正常触发。 */
static void awake_tick(lv_timer_t *timer)
{
    (void)timer;
    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    if (snapshot.state == MUSICOL_PLAYING || snapshot.state == MUSICOL_CONNECTING)
        lv_display_trigger_activity(NULL);
}

static void page_message(gui_app_msg_type_t message)
{
    musicol_page_t *page = gui_app_this_page_memory();
    if (message == GUI_APP_MSG_ONSTART)
    {
        page_create(page);
        epd_app_input_listen(page->screen, key_event, page);
        page->playing = -1;
        page->locale_revision = epd_locale_revision() - 1u;
        page->shown_revision = 0;
        page->shown_track = NULL;
        page->shown_lyric = -2;
        page->prepare_pending = true;
        page->awake = lv_timer_create(awake_tick, MUSICOL_AWAKE_TIMER_MS, NULL);
        localize(page);
        s_page = page;
        musicol_playlist_open();
        /* 进入页面先让服务预取歌单、曲目、歌词与封面并刷新界面，但不自动播放：
         * 用户点播放时曲目信息已在本地，直接进入取流。 */
        musicol_command_prepare(page->cover_px > 0 ? page->cover_px
                                                   : epd_ui_px(MUSICOL_COVER_DESIGN_PX));
        /* 只订阅设置变化。EPD_SERVICE_UI_DISPLAY 在每帧面板刷新后发出，而本页
         * 内容由快照驱动，订阅它只会带来无意义的回调。 */
        epd_app_ui_listen(page->screen, EPD_SERVICE_UI_SETTINGS, changed, page);
    }
    else if (message == GUI_APP_MSG_ONRESUME)
    {
        localize(page);
    }
    else if (message == GUI_APP_MSG_ONSTOP)
    {
        volume_popup_close(page);
        /* 离开页面（如 HOME 手势）不停播：应用声明了 background，服务线程继续
         * 取流/播放，桌面与控制中心才有可控制的媒体会话。真正的停止由服务
         * 被回收（app_service 停止）或用户点停止触发。 */
        epd_app_ui_listen(page->screen, 0, NULL, NULL);
        epd_app_input_unlisten(page->screen);
        if (page->awake)
        {
            lv_timer_delete(page->awake);
            page->awake = NULL;
        }
        if (s_page == page) s_page = NULL;
    }
}

void musicol_ui_update(void)
{
    musicol_page_t *page = s_page;
    /* 整张歌单都不可播放：服务已发布空闲态，这里回到列表页让用户重选。 */
    if (musicol_playlist_exhausted_take())
    {
        if (page) musicol_list_open();
        return;
    }
    if (!page) return;
    if (page->locale_revision != epd_locale_revision())
    {
        localize(page);
        return;
    }
    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    status_update(page, &snapshot);
}

void musicol_ui_retire(void)
{
    s_page = NULL;
}

void root_message(gui_app_msg_type_t message, void *parameter)
{
    (void)parameter;
    page_message(message);
}

/* SPDX-License-Identifier: Apache-2.0 */
/* 页面：布局、本地化、状态显示与按钮事件。状态刷新由服务快照驱动。 */
#include "musicol_internal.h"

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

static void layout(musicol_page_t *page)
{
    lv_area_t area;
    epd_ui_content_area(page->screen, &area);
    int gap = epd_ui_px(24), width = area.x2 - area.x1 + 1;
    const lv_font_t *body = epd_app_font_role(EPD_FONT_BODY);
    const lv_font_t *title = epd_app_font_role(EPD_FONT_TITLE);
    lv_obj_set_style_text_font(page->screen, body, 0);
    epd_app_back_button_layout(page->back, epd_ui_px(24), epd_ui_px(81) + title->line_height / 2);
    int title_x = area.x1 + epd_ui_touch(60) + epd_ui_px(16);
    lv_obj_set_pos(page->title, title_x, epd_ui_px(81));
    lv_obj_set_size(page->title, area.x2 + 1 - title_x, lv_font_get_line_height(title) + gap);
    lv_obj_set_style_text_font(page->title, title, 0);
    lv_label_set_long_mode(page->title, LV_LABEL_LONG_DOT);

    int line = lv_font_get_line_height(body);
    int y = area.y1 + gap;
    lv_obj_set_style_text_font(page->track, body, 0);
    lv_obj_set_pos(page->track, area.x1, y);
    lv_obj_set_size(page->track, width, line);
    lv_label_set_long_mode(page->track, LV_LABEL_LONG_DOT);
    y += line + gap;

    lv_obj_set_style_text_font(page->status, body, 0);
    lv_obj_set_pos(page->status, area.x1, y);
    lv_obj_set_size(page->status, width, line * 2);
    lv_label_set_long_mode(page->status, LV_LABEL_LONG_WRAP);
    y += line * 2 + gap;

    lv_obj_t *buttons[] = {page->play_button, page->stop_button};
    for (unsigned i = 0; i < 2; ++i)
    {
        lv_obj_t *text = lv_obj_get_child(buttons[i], 0);
        int height = LV_MAX(epd_ui_touch(100), line + gap);
        lv_obj_set_pos(buttons[i], area.x1, y);
        lv_obj_set_size(buttons[i], width, height);
        lv_obj_set_style_text_font(text, body, 0);
        lv_obj_set_width(text, width - gap);
        lv_obj_center(text);
        y += height + gap;
    }
}

/* 主按钮随状态切换：空闲时「播放」，播放/连接中「暂停」，暂停后「继续」。 */
static const char *play_label(const musicol_snapshot_t *snapshot)
{
    switch (snapshot->state)
    {
    case MUSICOL_CONNECTING:
    case MUSICOL_PLAYING: return epd_get_str(musicol_pause);
    case MUSICOL_PAUSED: return epd_get_str(musicol_resume);
    default: return epd_get_str(musicol_play);
    }
}

static void status_update(musicol_page_t *page, const musicol_snapshot_t *snapshot)
{
    if (page->shown_revision == snapshot->revision) return;
    epd_app_text(page->status, status_text(snapshot));
    epd_app_text(lv_obj_get_child(page->play_button, 0), play_label(snapshot));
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
        status_update(page, &snapshot);
        return;
    }
    bool updated = epd_app_text(page->title, epd_get_str(musicol_title));
    updated &= epd_app_text(page->track, epd_get_str(musicol_track));
    updated &= epd_app_text(lv_obj_get_child(page->play_button, 0), play_label(&snapshot));
    updated &= epd_app_text(lv_obj_get_child(page->stop_button, 0), epd_get_str(musicol_stop));
    updated &= epd_app_text(page->status, status_text(&snapshot));
    layout(page);
    if (updated) page->locale_revision = revision;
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
    else musicol_command(MUSICOL_CMD_PLAY);
    musicol_snapshot_get(&snapshot);
    status_update(page, &snapshot);
}

static void stop_clicked(lv_event_t *event)
{
    (void)event;
    musicol_command(MUSICOL_CMD_STOP);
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
    page->screen = screen;
    page->back = epd_app_back_button(screen);
    page->title = epd_app_label(screen, "", 104, 81, 540, epd_app_font_role(EPD_FONT_TITLE));
    return screen;
}

static lv_obj_t *button_create(lv_obj_t *screen, int y, lv_event_cb_t callback, musicol_page_t *page)
{
    lv_obj_t *button = epd_app_button(screen, 80, y, 524, 100, "", callback, page);
    lv_obj_set_style_radius(button, 0, 0);
    lv_obj_set_style_border_width(button, 2, 0);
    return button;
}

static void page_message(gui_app_msg_type_t message)
{
    musicol_page_t *page = gui_app_this_page_memory();
    if (message == GUI_APP_MSG_ONSTART)
    {
        lv_obj_t *screen = screen_prepare(page);
        page->track = epd_app_label(screen, "", 80, 200, 524, epd_app_font());
        page->status = epd_app_label(screen, "", 80, 280, 524, epd_app_font());
        page->play_button = button_create(screen, 430, play_clicked, page);
        page->stop_button = button_create(screen, 560, stop_clicked, page);
        page->locale_revision = epd_locale_revision() - 1u;
        page->shown_revision = 0;
        localize(page);
        s_page = page;
        /* 只订阅设置变化。EPD_SERVICE_UI_DISPLAY 在每帧面板刷新后发出，而本页
         * 内容由快照驱动，订阅它只会带来无意义的回调。 */
        epd_app_ui_listen(screen, EPD_SERVICE_UI_SETTINGS, changed, page);
    }
    else if (message == GUI_APP_MSG_ONRESUME)
    {
        localize(page);
    }
    else if (message == GUI_APP_MSG_ONSTOP)
    {
        musicol_command(MUSICOL_CMD_STOP);
        epd_app_ui_listen(page->screen, 0, NULL, NULL);
        if (s_page == page) s_page = NULL;
    }
}

void musicol_ui_update(void)
{
    musicol_page_t *page = s_page;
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

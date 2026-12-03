/* SPDX-License-Identifier: Apache-2.0 */
/* 歌单列表子页：顶部输入歌单 ID，中间按页展示曲目，底部翻页。
 * 每页条数按内容区高度计算，分页请求由独立 worker 完成；本页只读展示页，
 * 翻页不影响正在播放的歌曲。歌单 ID 确认后保存并立即重载第 0 页。 */
#include "musicol_internal.h"
#include "musicol_icons.h"

#include "platform/epd_keyboard.h"

#define MUSICOL_LIST_TIMER_MS 300
#define MUSICOL_NOTICE_MS 3000
/* 歌单 ID 为 uint32 十进制，最多 10 位。 */
#define MUSICOL_ID_MAX_DIGITS 10
/* 翻页条沿用系统 WiFi 列表样式：72x44 圆角按钮 + 中间页码。 */
#define MUSICOL_PAGER_BTN_W 72
#define MUSICOL_PAGER_BTN_H 44
#define MUSICOL_PAGER_MID_W 120
#define MUSICOL_PAGER_GAP 12
#define MUSICOL_ID_LABEL_W 120

typedef struct
{
    lv_obj_t *screen, *back, *title;
    lv_obj_t *id_label, *input, *keyboard;
    lv_obj_t *rows[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *markers[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *titles[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *artists[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *status, *previous, *next, *pager, *notice;
    lv_timer_t *timer, *notice_timer;
    int rows_max;
    int page;
    int shown_page;
    uint32_t shown_revision;
    uint32_t shown_playlist_id;
    int shown_index;
    uint32_t locale_revision, scale_revision;
} musicol_list_page_t;

static void refresh(musicol_list_page_t *page);
static void keyboard_event(lv_event_t *event);

static void keyboard_box(musicol_list_page_t *page)
{
    if (!page->keyboard) return;
    lv_area_t area;
    epd_ui_content_area(page->screen, &area);
    int width = area.x2 - area.x1 + 1, height = area.y2 - area.y1 + 1;
    int keyboard_height = LV_MIN(epd_keyboard_preferred_height(page->keyboard), height);
    lv_obj_set_pos(page->keyboard, area.x1, area.y2 + 1 - keyboard_height);
    lv_obj_set_size(page->keyboard, width, keyboard_height);
}

/* 输入框关闭时显示当前生效的歌单 ID；打开键盘时清空，否则 10 位上限会让
 * 新输入被键盘静默丢弃，用户也看不到自己输入的数字。 */
static void input_sync(musicol_list_page_t *page)
{
    char text[MUSICOL_ID_MAX_DIGITS + 1];
    rt_snprintf(text, sizeof(text), "%u", (unsigned)musicol_playlist_id());
    lv_textarea_set_text(page->input, text);
}

static void keyboard_show(musicol_list_page_t *page)
{
    bool hidden = !page->keyboard || lv_obj_has_flag(page->keyboard, LV_OBJ_FLAG_HIDDEN);
    if (!page->keyboard)
    {
        const epd_keyboard_config_t config = {
            .mode = EPD_KEYBOARD_NUMBER, .chinese = false, .voice = false
        };
        page->keyboard = epd_keyboard_create(page->screen, page->input, &config);
        if (!page->keyboard) return;
        lv_obj_add_event_cb(page->keyboard, keyboard_event, LV_EVENT_READY, page);
        lv_obj_add_event_cb(page->keyboard, keyboard_event, LV_EVENT_CANCEL, page);
    }
    /* 只在键盘刚弹出时清空；键盘已打开时再点输入框只是移动光标。 */
    if (hidden) lv_textarea_set_text(page->input, "");
    keyboard_box(page);
    lv_obj_remove_flag(page->keyboard, LV_OBJ_FLAG_HIDDEN);
}

static void keyboard_hide(musicol_list_page_t *page)
{
    if (page->keyboard) lv_obj_add_flag(page->keyboard, LV_OBJ_FLAG_HIDDEN);
}

static void layout(musicol_list_page_t *page)
{
    lv_area_t area;
    epd_ui_content_area(page->screen, &area);
    int width = area.x2 - area.x1 + 1, height = area.y2 - area.y1 + 1;
    const lv_font_t *title_font = epd_app_font_role(EPD_FONT_TITLE);
    int gap = epd_ui_px(16);
    int body_line = lv_font_get_line_height(epd_app_font_role(EPD_FONT_BODY));
    int small_line = lv_font_get_line_height(epd_app_font_role(EPD_FONT_SMALL));
    lv_obj_set_style_text_font(page->screen, epd_app_font_role(EPD_FONT_BODY), 0);

    epd_app_back_button_layout(page->back, epd_ui_px(24),
        epd_ui_px(81) + title_font->line_height / 2);
    int title_x = area.x1 + epd_ui_touch(60) + epd_ui_px(16);
    lv_obj_set_pos(page->title, title_x, epd_ui_px(81));
    lv_obj_set_size(page->title, area.x2 + 1 - title_x,
                    lv_font_get_line_height(title_font) + gap);

    /* 顶部歌单 ID 输入行：标签 + 数字输入框。 */
    int input_h = epd_ui_touch(56);
    int label_w = epd_ui_px(MUSICOL_ID_LABEL_W);
    int input_x = area.x1 + label_w + epd_ui_px(8);
    lv_obj_set_pos(page->id_label, area.x1, area.y1 + (input_h - body_line) / 2);
    lv_obj_set_size(page->id_label, label_w, body_line);
    lv_obj_set_pos(page->input, input_x, area.y1);
    lv_obj_set_size(page->input, area.x2 + 1 - input_x, input_h);
    lv_obj_set_style_pad_top(page->input, LV_MAX(0, (input_h - body_line) / 2), 0);

    /* 底部翻页条固定，剩余高度按行高均分；行数上限按物理行数截断。 */
    int pager_h = epd_ui_touch(76);
    int rows_top = area.y1 + input_h + gap;
    int pager_y = area.y1 + height - pager_h;
    int rows_height = LV_MAX(0, pager_y - gap - rows_top);
    int row_height = body_line + small_line + epd_ui_px(14);
    int rows = row_height > 0 ? rows_height / row_height : 1;
    if (rows < 1) rows = 1;
    if (rows > MUSICOL_LIST_ROWS_MAX) rows = MUSICOL_LIST_ROWS_MAX;
    page->rows_max = rows;

    const lv_image_dsc_t *marker = musicol_icon(MUSICOL_ICON_PLAY, epd_ui_scale_percent());
    int marker_w = marker->header.w;
    int text_x = epd_ui_px(8) + marker_w + epd_ui_px(8);
    int text_w = LV_MAX(0, width - text_x - epd_ui_px(8));
    for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
    {
        lv_obj_t *row = page->rows[i];
        lv_obj_set_pos(row, area.x1, rows_top + i * row_height);
        lv_obj_set_size(row, width, row_height);
        lv_obj_set_pos(page->markers[i], epd_ui_px(8), (row_height - marker->header.h) / 2);
        lv_image_set_src(page->markers[i], marker);
        lv_obj_set_size(page->markers[i], marker_w, marker->header.h);
        lv_obj_set_pos(page->titles[i], text_x, epd_ui_px(4));
        lv_obj_set_size(page->titles[i], text_w, body_line);
        lv_obj_set_pos(page->artists[i], text_x, epd_ui_px(4) + body_line);
        lv_obj_set_size(page->artists[i], text_w, small_line);
        if (i >= rows) lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }

    int status_w = LV_MIN(width - gap * 2, epd_ui_px(360));
    lv_obj_set_pos(page->status, area.x1 + (width - status_w) / 2,
                   rows_top + rows_height / 2 - pager_h / 2);
    lv_obj_set_size(page->status, status_w, pager_h);
    lv_obj_set_pos(page->notice, area.x1, rows_top + rows_height / 2 - body_line);
    lv_obj_set_size(page->notice, width, body_line);

    /* 翻页条：居中的 [<] 页码 [>]，与系统列表页底部一致。 */
    int btn_w = epd_ui_px(MUSICOL_PAGER_BTN_W);
    int btn_h = epd_ui_px(MUSICOL_PAGER_BTN_H);
    int mid_w = epd_ui_px(MUSICOL_PAGER_MID_W);
    int pager_gap = epd_ui_px(MUSICOL_PAGER_GAP);
    int total_w = 2 * btn_w + mid_w + 2 * pager_gap;
    int x0 = area.x1 + (width - total_w) / 2;
    int y0 = pager_y + (pager_h - btn_h) / 2;
    lv_obj_set_pos(page->previous, x0, y0);
    lv_obj_set_size(page->previous, btn_w, btn_h);
    lv_obj_set_pos(page->next, x0 + btn_w + mid_w + 2 * pager_gap, y0);
    lv_obj_set_size(page->next, btn_w, btn_h);
    lv_obj_set_pos(page->pager, x0 + btn_w + pager_gap,
                   pager_y + (pager_h - small_line) / 2);
    lv_obj_set_size(page->pager, mid_w, small_line);

    keyboard_box(page);
    page->scale_revision = epd_ui_scale_revision();
}

static void row_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    lv_obj_t *target = lv_event_get_target_obj(event);
    if (!page) return;
    int status = MUSICOL_PLAYLIST_IDLE;
    const musicol_page_data_t *data = musicol_page_get(&status);
    if (!data || status != MUSICOL_PLAYLIST_READY) return;
    for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
    {
        if (page->rows[i] != target) continue;
        int index = data->offset + i;
        if (i >= data->count || index >= musicol_playlist_count()) return;
        musicol_command_play_index(index);
        gui_app_goback();
        return;
    }
}

static void previous_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page || page->page <= 0) return;
    page->page--;
    musicol_page_request(page->page * page->rows_max, page->rows_max);
    refresh(page);
}

static void next_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page) return;
    page->page++;
    musicol_page_request(page->page * page->rows_max, page->rows_max);
    refresh(page);
}

static void status_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page) return;
    musicol_page_request(page->page * page->rows_max, page->rows_max);
    refresh(page);
}

/* 只接受纯数字且不为 0；超长或溢出按无效处理。 */
static bool parse_id(const char *text, uint32_t *id)
{
    if (!text || !text[0]) return false;
    uint32_t value = 0;
    for (const char *p = text; *p; ++p)
    {
        if (*p < '0' || *p > '9') return false;
        uint32_t digit = (uint32_t)(*p - '0');
        if (value > (UINT32_MAX - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    if (value == 0) return false;
    *id = value;
    return true;
}

static void notice_timeout(lv_timer_t *timer)
{
    musicol_list_page_t *page = lv_timer_get_user_data(timer);
    if (!page) return;
    lv_obj_add_flag(page->notice, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(timer);
}

static void notice_show(musicol_list_page_t *page)
{
    epd_app_text(page->notice, epd_get_str(musicol_id_invalid));
    lv_obj_remove_flag(page->notice, LV_OBJ_FLAG_HIDDEN);
    if (page->notice_timer)
    {
        lv_timer_reset(page->notice_timer);
        lv_timer_resume(page->notice_timer);
    }
}

/* 确认输入：合法则保存并重新加载第 0 页；非法只提示，不改动当前歌单。 */
static void id_commit(musicol_list_page_t *page)
{
    uint32_t id = 0;
    if (!parse_id(lv_textarea_get_text(page->input), &id))
    {
        notice_show(page);
        return;
    }
    keyboard_hide(page);
    musicol_playlist_id_set(id);
    input_sync(page);
    musicol_command_playlist_changed();
    page->page = 0;
    musicol_page_request(0, page->rows_max);
    refresh(page);
}

static void input_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (page) keyboard_show(page);
}

static void keyboard_event(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page) return;
    if (lv_event_get_code(event) == LV_EVENT_READY)
    {
        id_commit(page);
    }
    else
    {
        keyboard_hide(page);
        input_sync(page);
    }
}

/* 行按钮只留触摸区域：透明、无边框，文字与图标作为子对象。 */
static lv_obj_t *row_create(lv_obj_t *screen, void *data)
{
    lv_obj_t *row = epd_app_button(screen, 0, 0, 0, 0, "", row_clicked, data);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_border_width(row, 0, LV_STATE_PRESSED);
    lv_obj_set_style_outline_width(row, 0, LV_STATE_FOCUSED);
    lv_obj_set_style_shadow_width(row, 0, 0);
    lv_obj_set_style_radius(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_anim_duration(row, 0, 0);
    lv_obj_add_flag(lv_obj_get_child(row, 0), LV_OBJ_FLAG_HIDDEN);
    return row;
}

/* 翻页按钮套用系统列表页样式：白底、1px 灰边、圆形、按下变灰。 */
static lv_obj_t *pager_create(lv_obj_t *screen, const char *text, lv_event_cb_t callback,
                              void *data)
{
    lv_obj_t *button = epd_app_button(screen, 0, 0, 0, 0, text, callback, data);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0xDDDDDD), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(button, 1, 0);
    lv_obj_set_style_border_color(button, lv_color_hex(0x666666), 0);
    lv_obj_set_style_text_color(button, lv_color_black(), 0);
    lv_obj_set_style_text_font(button, epd_app_font_role(EPD_FONT_SMALL), 0);
    return button;
}

static void page_create(musicol_list_page_t *page)
{
    gui_app_close_anim();
    lv_obj_t *screen = lv_screen_active();
    epd_app_object_init(screen);
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, lv_color_black(), 0);
    lv_obj_set_style_text_font(screen, epd_app_font(), 0);
    epd_app_input_group(screen);
    epd_app_header(screen);
    page->screen = screen;
    page->back = epd_app_back_button(screen);
    page->title = epd_app_label(screen, "", 0, 0, 0, epd_app_font_role(EPD_FONT_TITLE));
    lv_label_set_long_mode(page->title, LV_LABEL_LONG_DOT);

    /* 歌单 ID 输入框：数字键盘、单行、最多 10 位。 */
    page->id_label = epd_app_label(screen, epd_get_str(musicol_playlist_id), 0, 0, 0,
                                   epd_app_font_role(EPD_FONT_BODY));
    page->input = lv_textarea_create(screen);
    epd_app_object_init(page->input);
    lv_obj_set_style_bg_color(page->input, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(page->input, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(page->input, 1, 0);
    lv_obj_set_style_border_color(page->input, lv_color_hex(0x666666), 0);
    lv_obj_set_style_text_color(page->input, lv_color_black(), 0);
    lv_obj_set_style_text_font(page->input, epd_app_font_role(EPD_FONT_BODY), 0);
    lv_obj_set_style_pad_left(page->input, epd_ui_px(12), 0);
    lv_obj_set_style_anim_duration(page->input, 0, 0);
    lv_obj_set_style_anim_duration(page->input, 0, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(page->input, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_obj_set_style_border_width(page->input, 0, LV_PART_CURSOR);
    lv_obj_set_style_shadow_width(page->input, 0, LV_PART_CURSOR);
    lv_textarea_set_one_line(page->input, true);
    lv_textarea_set_max_length(page->input, MUSICOL_ID_MAX_DIGITS);
    lv_textarea_set_accepted_chars(page->input, "0123456789");
    lv_textarea_set_placeholder_text(page->input,
        epd_get_str(musicol_playlist_id_hint));
    char text[MUSICOL_ID_MAX_DIGITS + 1];
    rt_snprintf(text, sizeof(text), "%u", (unsigned)musicol_playlist_id());
    lv_textarea_set_text(page->input, text);
    lv_obj_add_event_cb(page->input, input_clicked, LV_EVENT_CLICKED, page);

    const lv_font_t *small = epd_app_font_role(EPD_FONT_SMALL);
    for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
    {
        lv_obj_t *row = row_create(screen, page);
        page->rows[i] = row;
        page->markers[i] = epd_app_icon(row,
            musicol_icon(MUSICOL_ICON_PLAY, epd_ui_scale_percent()), 0, 0);
        lv_obj_add_flag(page->markers[i], LV_OBJ_FLAG_HIDDEN);
        page->titles[i] = epd_app_label(row, "", 0, 0, 0, epd_app_font_role(EPD_FONT_BODY));
        lv_label_set_long_mode(page->titles[i], LV_LABEL_LONG_DOT);
        page->artists[i] = epd_app_label(row, "", 0, 0, 0, small);
        lv_label_set_long_mode(page->artists[i], LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(page->artists[i], lv_color_hex(0x666666), 0);
    }

    page->status = epd_app_button(screen, 0, 0, 0, 0, epd_get_str(musicol_loading),
                                  status_clicked, page);
    page->previous = pager_create(screen, "<", previous_clicked, page);
    page->next = pager_create(screen, ">", next_clicked, page);
    lv_obj_set_style_text_font(lv_obj_get_child(page->previous, 0), small, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(page->next, 0), small, 0);
    page->pager = epd_app_label(screen, "", 0, 0, 0, small);
    lv_obj_set_style_text_align(page->pager, LV_TEXT_ALIGN_CENTER, 0);
    page->notice = epd_app_label(screen, "", 0, 0, 0, epd_app_font_role(EPD_FONT_BODY));
    lv_obj_set_style_text_align(page->notice, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(page->notice, LV_OBJ_FLAG_HIDDEN);

    page->keyboard = NULL;
    page->notice_timer = NULL;
    page->notice_timer = lv_timer_create(notice_timeout, MUSICOL_NOTICE_MS, page);
    if (page->notice_timer) lv_timer_pause(page->notice_timer);
}

/* 当前展示页是否覆盖所需区间：预取可能一次取回多首，只要条数够本页
 * 展示即可复用，不必再等一轮网络请求。 */
static bool page_current(const musicol_page_data_t *data, int status, int offset, int rows)
{
    if (!data || status != MUSICOL_PLAYLIST_READY || data->playlist_id != musicol_playlist_id()
        || data->offset != offset)
        return false;
    /* 空歌单只有第 0 页，视为已加载，由 UI 显示「空歌单」。 */
    if (data->total == 0) return offset == 0;
    int need = data->total - offset;
    if (need > rows) need = rows;
    if (need <= 0) return false;
    /* 空页（空歌单或末页不足一行）也视为已加载，避免反复请求。 */
    if (data->count >= need) return true;
    return data->count == 0 && (data->offset == 0 || data->offset + rows >= data->total);
}

static void refresh(musicol_list_page_t *page)
{
    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    int status = MUSICOL_PLAYLIST_IDLE;
    const musicol_page_data_t *data = musicol_page_get(&status);
    uint32_t revision = musicol_page_revision();
    uint32_t playlist_id = musicol_playlist_id();
    bool relayout = page->scale_revision != epd_ui_scale_revision();
    bool relocalize = page->locale_revision != epd_locale_revision();
    if (!relayout && !relocalize && revision == page->shown_revision
        && page->page == page->shown_page && snapshot.song_index == page->shown_index
        && playlist_id == page->shown_playlist_id)
        return;

    if (relayout) layout(page);
    if (page->rows_max <= 0) return;

    int offset = page->page * page->rows_max;
    bool fresh = page_current(data, status, offset, page->rows_max);
    /* 只有拿到当前歌单的有效总数时才纠正页码；翻页加载中总数未知，
     * 不能把页码打回第 1 页。 */
    bool known = data && data->playlist_id == playlist_id && data->total > 0;
    int total = known ? data->total : 0;
    int pages = total > 0 ? (total + page->rows_max - 1) / page->rows_max : 1;
    if (known && page->page >= pages) page->page = pages - 1;
    if (page->page < 0) page->page = 0;
    offset = page->page * page->rows_max;
    fresh = page_current(data, status, offset, page->rows_max);

    char name[MUSICOL_TEXT_MAX];
    musicol_text_filter(name, sizeof(name),
                        fresh && data->name[0] ? data->name : epd_get_str(musicol_playlist),
                        epd_app_font_role(EPD_FONT_TITLE));
    epd_app_text(page->title, name);
    epd_app_text(lv_obj_get_child(page->previous, 0), "<");
    epd_app_text(lv_obj_get_child(page->next, 0), ">");
    epd_app_text(page->id_label, epd_get_str(musicol_playlist_id));

    char pager[32];
    if (total > 0) rt_snprintf(pager, sizeof(pager), "%u / %u", (unsigned)(page->page + 1),
                               (unsigned)pages);
    else pager[0] = '\0';
    epd_app_text(page->pager, pager);

    bool has_previous = total > 0 && page->page > 0;
    bool has_next = total > 0 && page->page + 1 < pages;
    lv_obj_set_style_border_color(page->previous,
        lv_color_hex(has_previous ? 0x666666 : 0xCCCCCC), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(page->previous, 0),
        lv_color_hex(has_previous ? 0x000000 : 0xCCCCCC), 0);
    lv_obj_set_style_border_color(page->next,
        lv_color_hex(has_next ? 0x666666 : 0xCCCCCC), 0);
    lv_obj_set_style_text_color(lv_obj_get_child(page->next, 0),
        lv_color_hex(has_next ? 0x000000 : 0xCCCCCC), 0);
    if (has_previous) lv_obj_add_flag(page->previous, LV_OBJ_FLAG_CLICKABLE);
    else lv_obj_remove_flag(page->previous, LV_OBJ_FLAG_CLICKABLE);
    if (has_next) lv_obj_add_flag(page->next, LV_OBJ_FLAG_CLICKABLE);
    else lv_obj_remove_flag(page->next, LV_OBJ_FLAG_CLICKABLE);

    if (fresh)
    {
        lv_obj_add_flag(page->status, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
        {
            int index = data->offset + i;
            if (i >= page->rows_max || i >= data->count || index >= data->total)
            {
                lv_obj_add_flag(page->rows[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            const musicol_song_t *song = &data->songs[i];
            char title[MUSICOL_TEXT_MAX];
            char artist[MUSICOL_TEXT_MAX];
            lv_obj_remove_flag(page->rows[i], LV_OBJ_FLAG_HIDDEN);
            musicol_text_filter(title, sizeof(title), song->title[0] ? song->title : song->id,
                                epd_app_font_role(EPD_FONT_BODY));
            musicol_text_filter(artist, sizeof(artist),
                                song->artist[0] ? song->artist : epd_get_str(musicol_artist_unknown),
                                epd_app_font_role(EPD_FONT_SMALL));
            epd_app_text(page->titles[i], title);
            epd_app_text(page->artists[i], artist);
            bool current = index == snapshot.song_index;
            lv_obj_set_style_text_font(page->titles[i],
                current ? epd_app_font_style(EPD_FONT_BODY, EPD_FONT_STYLE_BOLD)
                        : epd_app_font_role(EPD_FONT_BODY), 0);
            if (current) lv_obj_remove_flag(page->markers[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(page->markers[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (data->count == 0)
        {
            epd_app_text(lv_obj_get_child(page->status, 0),
                         epd_get_str(musicol_empty_playlist));
            lv_obj_remove_flag(page->status, LV_OBJ_FLAG_HIDDEN);
        }
    }
    else
    {
        for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
            lv_obj_add_flag(page->rows[i], LV_OBJ_FLAG_HIDDEN);
        if (status == MUSICOL_PLAYLIST_INVALID)
        {
            /* 歌单不存在：提示一次「歌单 ID 无效」，不自动重试同一个 ID。 */
            lv_obj_add_flag(page->status, LV_OBJ_FLAG_HIDDEN);
            notice_show(page);
        }
        else
        {
            const char *text = status == MUSICOL_PLAYLIST_FAILED
                ? epd_get_str(musicol_load_failed) : epd_get_str(musicol_loading);
            epd_app_text(lv_obj_get_child(page->status, 0), text);
            lv_obj_remove_flag(page->status, LV_OBJ_FLAG_HIDDEN);
            /* 失败不自动重试，避免离线时每 300ms 发一次请求；点击状态条重试。 */
            if (status != MUSICOL_PLAYLIST_FAILED)
                musicol_page_request(offset, page->rows_max);
        }
    }

    page->shown_revision = revision;
    page->shown_playlist_id = playlist_id;
    page->shown_index = snapshot.song_index;
    page->shown_page = page->page;
    page->locale_revision = epd_locale_revision();
}

static void timer_tick(lv_timer_t *timer)
{
    refresh(lv_timer_get_user_data(timer));
}

static void list_message(gui_app_msg_type_t message, void *parameter)
{
    (void)parameter;
    musicol_list_page_t *page = gui_app_this_page_memory();
    if (message == GUI_APP_MSG_ONSTART)
    {
        page_create(page);
        layout(page);
        musicol_playlist_open();
        /* 打开时先定位到当前曲所在页。 */
        musicol_snapshot_t snapshot;
        musicol_snapshot_get(&snapshot);
        if (page->rows_max > 0) page->page = snapshot.song_index / page->rows_max;
        page->shown_revision = 0;
        page->shown_playlist_id = 0;
        page->shown_index = -1;
        page->shown_page = -1;
        page->locale_revision = epd_locale_revision() - 1u;
        refresh(page);
        page->timer = lv_timer_create(timer_tick, MUSICOL_LIST_TIMER_MS, page);
    }
    else if (message == GUI_APP_MSG_ONRESUME)
    {
        epd_app_header_refresh(page->screen);
        refresh(page);
    }
    else if (message == GUI_APP_MSG_ONSTOP)
    {
        if (page->timer) lv_timer_delete(page->timer);
        page->timer = NULL;
        if (page->notice_timer) lv_timer_delete(page->notice_timer);
        page->notice_timer = NULL;
    }
}

void musicol_list_open(void)
{
    gui_app_create_page_for_app_ext("musicol", "list", list_message, NULL,
                                    sizeof(musicol_list_page_t));
}

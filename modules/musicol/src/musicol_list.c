/* SPDX-License-Identifier: Apache-2.0 */
/* 歌单列表子页：顶部用下拉框选择歌单，中间按页展示曲目，底部翻页。
 * 每页条数按内容区高度计算，分页请求由独立 worker 完成；本页只读展示页，
 * 翻页不影响正在播放的歌曲。翻页时保留旧内容，只在屏幕中央提示加载中，
 * 新页到达后一次性刷新。新增歌单先预加载，成功后才写入配置。 */
#include "musicol_ui.h"
#include "musicol_meta.h"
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
/* 顶部歌单选择行：标签宽、选择器内边距、右侧新增按钮宽。 */
#define MUSICOL_ID_LABEL_W 96
#define MUSICOL_SELECTOR_PAD 12
#define MUSICOL_ADD_BTN_W 56
/* 新增歌单弹窗：卡片内边距与最大宽度。 */
#define MUSICOL_DIALOG_PAD 24
#define MUSICOL_DIALOG_MAX_W 560

typedef struct
{
    lv_obj_t *screen, *back, *title;
    lv_obj_t *id_label, *selector, *selector_text, *selector_arrow, *add_button;
    lv_obj_t *dialog, *dialog_back, *dialog_card, *dialog_title, *dialog_input, *dialog_notice;
    lv_obj_t *keyboard;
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
    /* 翻页冻结：新页到达前保持旧歌单名、曲目列表和页码不动，只在内容区中央
     * 提示加载中。content_shown 表示行区域仍是有效内容，content_page/
     * content_offset 记录该内容对应的页；request_pending 表示翻页请求在途；
     * retry_page 为失败后点击提示要重试的页码，-1 表示不可重试；
     * failed_revision 用于同一次失败只处理一轮。 */
    bool content_shown;
    bool request_pending;
    int content_page;
    int content_offset;
    int retry_page;
    uint32_t failed_revision;
    /* 新增歌单的预加载状态：pending_add_id 为等待确认的 ID，
     * pending_prev_id 用于加载失败时回退到原歌单。 */
    uint32_t pending_add_id;
    uint32_t pending_prev_id;
    uint32_t locale_revision, scale_revision;
} musicol_list_page_t;

static void refresh(musicol_list_page_t *page);
static void notice_show(musicol_list_page_t *page, const char *text);
static void dialog_layout(musicol_list_page_t *page);
static void dialog_close(musicol_list_page_t *page);
static void keyboard_event(lv_event_t *event);
static void page_request(musicol_list_page_t *page);

/* 选择器标题：始终显示歌单标题而不是 ID；预加载新歌单期间显示「加载中」。 */
static void selector_text_sync(musicol_list_page_t *page)
{
    uint32_t current = musicol_playlist_id();
    const char *title = NULL;
    int count = musicol_playlist_choice_count();
    for (int i = 0; i < count; ++i)
    {
        uint32_t id = 0;
        const char *name = NULL;
        if (!musicol_playlist_choice(i, &id, &name)) continue;
        if (id != current) continue;
        title = name;
        break;
    }
    if (!title)
        title = page->pending_add_id == current ? epd_get_str(musicol_loading)
                                                : epd_get_str(musicol_playlist);
    char text[MUSICOL_TEXT_MAX];
    musicol_text_filter(text, sizeof(text), title, epd_app_font_role(EPD_FONT_BODY));
    epd_app_text(page->selector_text, text);
}

/* 选项顺序与 musicol_playlist_choice() 的 index 一致，选中项按当前歌单定位。 */
static void selector_sync(musicol_list_page_t *page)
{
    char options[MUSICOL_PLAYLIST_CHOICE_MAX * (MUSICOL_TEXT_MAX + 1)];
    size_t used = 0;
    int selected = 0;
    uint32_t current = musicol_playlist_id();
    int count = musicol_playlist_choice_count();
    for (int i = 0; i < count; ++i)
    {
        uint32_t id = 0;
        const char *name = NULL;
        if (!musicol_playlist_choice(i, &id, &name)) continue;
        char filtered[MUSICOL_TEXT_MAX];
        musicol_text_filter(filtered, sizeof(filtered), name,
                            epd_app_font_role(EPD_FONT_BODY));
        size_t len = strlen(filtered);
        if (used > 0) options[used++] = '\n';
        if (used + len >= sizeof(options)) len = sizeof(options) - 1 - used;
        memcpy(options + used, filtered, len);
        used += len;
        options[used] = '\0';
        if (id == current) selected = i;
    }
    lv_dropdown_set_options(page->selector,
                            used > 0 ? options : epd_get_str(musicol_playlist));
    lv_dropdown_set_selected(page->selector, (uint16_t)selected);
    selector_text_sync(page);
}

/* 弹出列表在 READY 时包在主屏里，这里统一套用白底灰边、正文大字，
 * 并让选中行以浅灰底高亮。 */
static void selector_ready(lv_event_t *event)
{
    lv_obj_t *dropdown = lv_event_get_target_obj(event);
    lv_obj_t *list = lv_obj_get_child_by_type(lv_obj_get_screen(dropdown), 0,
                                              &lv_dropdownlist_class);
    if (!list) return;
    lv_obj_set_style_bg_color(list, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(list, 1, 0);
    lv_obj_set_style_border_color(list, lv_color_hex(0x666666), 0);
    lv_obj_set_style_radius(list, epd_ui_px(8), 0);
    lv_obj_set_style_shadow_width(list, 0, 0);
    lv_obj_set_style_pad_left(list, epd_ui_px(16), 0);
    lv_obj_set_style_pad_right(list, epd_ui_px(16), 0);
    lv_obj_set_style_pad_top(list, epd_ui_px(8), 0);
    lv_obj_set_style_pad_bottom(list, epd_ui_px(8), 0);
    lv_obj_set_style_text_color(list, lv_color_black(), 0);
    lv_obj_set_style_text_font(list, epd_app_font_role(EPD_FONT_BODY), 0);
    lv_obj_set_style_bg_color(list, lv_color_hex(0xEEEEEE), LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, LV_PART_SELECTED);
    lv_obj_set_style_text_color(list, lv_color_black(), LV_PART_SELECTED);
}

static void selector_changed(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page || page->pending_add_id) return;
    int index = (int)lv_dropdown_get_selected(page->selector);
    uint32_t id = 0;
    const char *name = NULL;
    if (!musicol_playlist_choice(index, &id, &name)) return;
    if (id == musicol_playlist_id())
    {
        selector_text_sync(page);
        return;
    }
    musicol_playlist_select(id);
    musicol_command_playlist_changed();
    page->page = 0;
    page_request(page);
    refresh(page);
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

    /* 顶部歌单选择行：标签 + 下拉选择器 + 新增按钮。 */
    int row_h = epd_ui_touch(56);
    int label_w = epd_ui_px(MUSICOL_ID_LABEL_W);
    int add_w = epd_ui_touch(MUSICOL_ADD_BTN_W);
    int inner_gap = epd_ui_px(8);
    int selector_x = area.x1 + label_w + inner_gap;
    int selector_w = LV_MAX(epd_ui_px(120), area.x2 + 1 - selector_x - add_w - inner_gap);
    lv_obj_set_pos(page->id_label, area.x1, area.y1 + (row_h - body_line) / 2);
    lv_obj_set_size(page->id_label, label_w, body_line);
    lv_obj_set_pos(page->selector, selector_x, area.y1);
    lv_obj_set_size(page->selector, selector_w, row_h);
    /* 可见描边提示此处可点击；圆角与弹出列表保持一致且随缩放更新。 */
    lv_obj_set_style_border_width(page->selector, epd_ui_px(1), 0);
    lv_obj_set_style_border_color(page->selector, lv_color_hex(0x666666), 0);
    lv_obj_set_style_radius(page->selector, epd_ui_px(8), 0);
    lv_obj_set_pos(page->add_button, area.x2 + 1 - add_w, area.y1);
    lv_obj_set_size(page->add_button, add_w, row_h);

    int arrow_w = epd_ui_px(20);
    int text_x = selector_x + epd_ui_px(MUSICOL_SELECTOR_PAD);
    int text_w = LV_MAX(0, selector_w - epd_ui_px(MUSICOL_SELECTOR_PAD) * 2 - arrow_w);
    lv_obj_set_pos(page->selector_text, text_x, area.y1 + (row_h - body_line) / 2);
    lv_obj_set_size(page->selector_text, text_w, body_line);
    int arrow_x = selector_x + selector_w - epd_ui_px(MUSICOL_SELECTOR_PAD) - arrow_w;
    lv_obj_set_pos(page->selector_arrow, arrow_x, area.y1 + (row_h - small_line) / 2);
    lv_obj_set_size(page->selector_arrow, arrow_w, small_line);

    /* 底部翻页条固定，剩余高度按行高均分；行数上限按物理行数截断。 */
    int pager_h = epd_ui_touch(76);
    int rows_top = area.y1 + row_h + gap;
    int pager_y = area.y1 + height - pager_h;
    int rows_height = LV_MAX(0, pager_y - gap - rows_top);
    int row_height = body_line + small_line + epd_ui_px(14);
    int rows = row_height > 0 ? rows_height / row_height : 1;
    if (rows < 1) rows = 1;
    if (rows > MUSICOL_LIST_ROWS_MAX) rows = MUSICOL_LIST_ROWS_MAX;
    page->rows_max = rows;

    const lv_image_dsc_t *marker = musicol_icon(MUSICOL_ICON_PLAY, epd_ui_scale_percent());
    int marker_w = marker->header.w;
    int row_text_x = epd_ui_px(8) + marker_w + epd_ui_px(8);
    int row_text_w = LV_MAX(0, width - row_text_x - epd_ui_px(8));
    for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
    {
        lv_obj_t *row = page->rows[i];
        lv_obj_set_pos(row, area.x1, rows_top + i * row_height);
        lv_obj_set_size(row, width, row_height);
        lv_obj_set_pos(page->markers[i], epd_ui_px(8), (row_height - marker->header.h) / 2);
        lv_image_set_src(page->markers[i], marker);
        lv_obj_set_size(page->markers[i], marker_w, marker->header.h);
        lv_obj_set_pos(page->titles[i], row_text_x, epd_ui_px(4));
        lv_obj_set_size(page->titles[i], row_text_w, body_line);
        lv_obj_set_pos(page->artists[i], row_text_x, epd_ui_px(4) + body_line);
        lv_obj_set_size(page->artists[i], row_text_w, small_line);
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

    dialog_layout(page);
    page->scale_revision = epd_ui_scale_revision();
}

static void row_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    lv_obj_t *target = lv_event_get_target_obj(event);
    if (!page) return;
    int status = MUSICOL_PLAYLIST_IDLE;
    const musicol_page_data_t *data = musicol_page_get(&status);
    bool ready = data && status == MUSICOL_PLAYLIST_READY;
    if (!ready && !page->content_shown) return;
    /* 翻页加载中列表仍显示旧页，点击按旧页的首曲索引换算，避免点了没反应。 */
    int offset = ready ? data->offset : page->content_offset;
    int count = musicol_playlist_count() - offset;
    if (ready && data->count < count) count = data->count;
    for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
    {
        if (page->rows[i] != target) continue;
        if (i >= page->rows_max) return;
        int index = offset + i;
        if (i >= count || index >= musicol_playlist_count()) return;
        musicol_command_play_index(index);
        gui_app_goback();
        return;
    }
}

static void page_previous(musicol_list_page_t *page)
{
    /* 翻页请求在途时忽略连点，避免一次跨多页。 */
    if (!page || page->request_pending || page->page <= 0) return;
    page->page--;
    page_request(page);
    refresh(page);
}

static void page_next(musicol_list_page_t *page)
{
    if (!page || page->request_pending) return;
    page->page++;
    page_request(page);
    refresh(page);
}

static void previous_clicked(lv_event_t *event)
{
    page_previous(lv_event_get_user_data(event));
}

static void next_clicked(lv_event_t *event)
{
    page_next(lv_event_get_user_data(event));
}

/* 物理键：短按与长按都翻页，KEY2 上一页、KEY3 下一页；弹窗期间不响应。 */
static void key_event(epd_app_key_t key, epd_app_key_event_t event, void *data)
{
    musicol_list_page_t *page = data;
    if (!page || page->dialog || page->pending_add_id) return;
    if (event != EPD_APP_KEY_CLICKED && event != EPD_APP_KEY_LONG_PRESSED) return;
    if (key == EPD_APP_KEY2) page_previous(page);
    else page_next(page);
}

static void status_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page) return;
    /* 翻页失败后页码已回退，点卡片先回到失败的那一页再重试。 */
    if (page->retry_page >= 0 && !page->request_pending)
    {
        page->page = page->retry_page;
        page->retry_page = -1;
    }
    page_request(page);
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

static void notice_show(musicol_list_page_t *page, const char *text)
{
    epd_app_text(page->notice, text);
    lv_obj_remove_flag(page->notice, LV_OBJ_FLAG_HIDDEN);
    if (page->notice_timer)
    {
        lv_timer_reset(page->notice_timer);
        lv_timer_resume(page->notice_timer);
    }
}

/* 统一登记翻页请求：refresh 的冻结分支据此区分「请求在途」和「请求已失败」。
 * meta 层对同一 offset 的在途请求会去重，重复调用不会多发请求。 */
static void page_request(musicol_list_page_t *page)
{
    if (!page || page->rows_max <= 0) return;
    page->request_pending = true;
    musicol_page_request(page->page * page->rows_max, page->rows_max);
}

/* 翻页提示复用内容区中央的状态卡片：只更新这张卡片，旧页内容保持可见。
 * 卡片属于本页输入组，不会接管按键，失败时点击卡片即可重试。 */
static void status_show(musicol_list_page_t *page, const char *text)
{
    epd_app_text(lv_obj_get_child(page->status, 0), text);
    lv_obj_remove_flag(page->status, LV_OBJ_FLAG_HIDDEN);
}

/* 关闭新增弹窗：键盘是弹窗的子对象，随弹窗一起删除。 */
static void dialog_close(musicol_list_page_t *page)
{
    page->keyboard = NULL;
    if (page->dialog) lv_obj_delete(page->dialog);
    page->dialog = NULL;
    page->dialog_back = NULL;
    page->dialog_card = NULL;
    page->dialog_title = NULL;
    page->dialog_input = NULL;
    page->dialog_notice = NULL;
}

static void dialog_back_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (page) dialog_close(page);
}

/* 弹窗尺寸与键盘位置随缩放、语言变化重新计算。 */
static void dialog_layout(musicol_list_page_t *page)
{
    if (!page->dialog) return;
    lv_area_t area;
    epd_ui_content_area(page->screen, &area);
    int width = area.x2 - area.x1 + 1, height = area.y2 - area.y1 + 1;
    lv_obj_set_pos(page->dialog, 0, 0);
    lv_obj_set_size(page->dialog, lv_obj_get_width(page->screen),
                    lv_obj_get_height(page->screen));

    int pad = epd_ui_px(MUSICOL_DIALOG_PAD);
    int gap = epd_ui_px(16);
    int body_line = lv_font_get_line_height(epd_app_font_role(EPD_FONT_BODY));
    int small_line = lv_font_get_line_height(epd_app_font_role(EPD_FONT_SMALL));
    int input_h = epd_ui_touch(56);
    int card_w = LV_MIN(width, epd_ui_px(MUSICOL_DIALOG_MAX_W));
    int card_h = pad + body_line + gap + input_h + small_line + pad;
    int card_x = area.x1 + (width - card_w) / 2;
    lv_obj_set_pos(page->dialog_card, card_x, area.y1);
    lv_obj_set_size(page->dialog_card, card_w, card_h);
    lv_obj_set_pos(page->dialog_title, pad, pad);
    lv_obj_set_size(page->dialog_title, card_w - 2 * pad, body_line);
    lv_obj_set_pos(page->dialog_input, pad, pad + body_line + gap);
    lv_obj_set_size(page->dialog_input, card_w - 2 * pad, input_h);
    lv_obj_set_style_pad_top(page->dialog_input, LV_MAX(0, (input_h - body_line) / 2), 0);
    lv_obj_set_pos(page->dialog_notice, pad, pad + body_line + gap + input_h);
    lv_obj_set_size(page->dialog_notice, card_w - 2 * pad, small_line);
    if (page->dialog_back)
        epd_app_back_button_layout(page->dialog_back, epd_ui_px(24),
            epd_ui_px(81) + lv_font_get_line_height(epd_app_font_role(EPD_FONT_TITLE)) / 2);

    if (!page->keyboard) return;
    int keyboard_height = LV_MIN(epd_keyboard_preferred_height(page->keyboard), height);
    lv_obj_set_pos(page->keyboard, area.x1, area.y2 + 1 - keyboard_height);
    lv_obj_set_size(page->keyboard, width, keyboard_height);
}

/* 弹出新增歌单弹窗：标题 + 数字输入框 + 数字键盘。
 * 自定义歌单已满时不弹窗，直接提示上限。 */
static void dialog_open(musicol_list_page_t *page)
{
    if (page->dialog || page->pending_add_id) return;
    if (musicol_playlist_custom_count() >= MUSICOL_PLAYLIST_CUSTOM_MAX)
    {
        notice_show(page, epd_get_str(musicol_playlist_full));
        return;
    }

    lv_obj_t *overlay = epd_app_panel(lv_layer_top(), 0, 0, 0, 0);
    if (!overlay) return;
    page->dialog = overlay;
    lv_obj_set_style_bg_color(overlay, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_radius(overlay, 0, 0);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(overlay, LV_OBJ_FLAG_CLICKABLE);
    epd_app_input_group(overlay);
    page->dialog_back = epd_app_back_button_cb(overlay, dialog_back_clicked, page);

    page->dialog_card = epd_app_panel(overlay, 0, 0, 0, 0);
    lv_obj_remove_flag(page->dialog_card, LV_OBJ_FLAG_SCROLLABLE);
    page->dialog_title = epd_app_label(page->dialog_card, epd_get_str(musicol_playlist_id_hint),
                                       0, 0, 0, epd_app_font_role(EPD_FONT_BODY));
    page->dialog_input = lv_textarea_create(page->dialog_card);
    epd_app_object_init(page->dialog_input);
    lv_obj_set_style_bg_color(page->dialog_input, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(page->dialog_input, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(page->dialog_input, 1, 0);
    lv_obj_set_style_border_color(page->dialog_input, lv_color_hex(0x666666), 0);
    lv_obj_set_style_text_color(page->dialog_input, lv_color_black(), 0);
    lv_obj_set_style_text_font(page->dialog_input, epd_app_font_role(EPD_FONT_BODY), 0);
    lv_obj_set_style_pad_left(page->dialog_input, epd_ui_px(12), 0);
    lv_obj_set_style_anim_duration(page->dialog_input, 0, 0);
    lv_obj_set_style_anim_duration(page->dialog_input, 0, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(page->dialog_input, LV_OPA_TRANSP, LV_PART_CURSOR);
    lv_obj_set_style_border_width(page->dialog_input, 0, LV_PART_CURSOR);
    lv_obj_set_style_shadow_width(page->dialog_input, 0, LV_PART_CURSOR);
    lv_textarea_set_one_line(page->dialog_input, true);
    lv_textarea_set_max_length(page->dialog_input, MUSICOL_ID_MAX_DIGITS);
    lv_textarea_set_accepted_chars(page->dialog_input, "0123456789");
    lv_textarea_set_placeholder_text(page->dialog_input,
        epd_get_str(musicol_playlist_id_hint));

    page->dialog_notice = epd_app_label(page->dialog_card, "", 0, 0, 0,
                                        epd_app_font_role(EPD_FONT_SMALL));
    lv_obj_add_flag(page->dialog_notice, LV_OBJ_FLAG_HIDDEN);

    const epd_keyboard_config_t config = {
        .mode = EPD_KEYBOARD_NUMBER, .chinese = false, .voice = false
    };
    page->keyboard = epd_keyboard_create(overlay, page->dialog_input, &config);
    if (page->keyboard)
    {
        lv_obj_add_event_cb(page->keyboard, keyboard_event, LV_EVENT_READY, page);
        lv_obj_add_event_cb(page->keyboard, keyboard_event, LV_EVENT_CANCEL, page);
    }
    dialog_layout(page);
}

/* 确认新增：已在列表里的直接切换；新 ID 先预加载，确认有效后才写入配置。 */
static void dialog_submit(musicol_list_page_t *page)
{
    uint32_t id = 0;
    if (!parse_id(lv_textarea_get_text(page->dialog_input), &id))
    {
        epd_app_text(page->dialog_notice, epd_get_str(musicol_id_invalid));
        lv_obj_remove_flag(page->dialog_notice, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    uint32_t previous = musicol_playlist_id();
    dialog_close(page);
    if (musicol_playlist_contains(id))
    {
        if (id != previous)
        {
            musicol_playlist_select(id);
            musicol_command_playlist_changed();
            page->page = 0;
            page_request(page);
        }
        refresh(page);
        return;
    }
    if (musicol_playlist_custom_count() >= MUSICOL_PLAYLIST_CUSTOM_MAX)
    {
        notice_show(page, epd_get_str(musicol_playlist_full));
        return;
    }
    page->pending_add_id = id;
    page->pending_prev_id = previous;
    musicol_playlist_preview(id);
    page->page = 0;
    page_request(page);
    refresh(page);
}

static void keyboard_event(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page) return;
    if (lv_event_get_code(event) == LV_EVENT_READY) dialog_submit(page);
    else dialog_close(page);
}

static void add_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (page) dialog_open(page);
}

/* 预加载结果：成功则记入配置并保持选中；无效则回退原歌单。 */
static void pending_check(musicol_list_page_t *page)
{
    int status = MUSICOL_PLAYLIST_IDLE;
    const musicol_page_data_t *data = musicol_page_get(&status);
    if (status == MUSICOL_PLAYLIST_READY && data && data->playlist_id == page->pending_add_id)
    {
        uint32_t id = page->pending_add_id;
        page->pending_add_id = 0;
        page->pending_prev_id = 0;
        if (!musicol_playlist_sync(id, data->name))
        {
            notice_show(page, epd_get_str(musicol_playlist_full));
            return;
        }
        musicol_command_playlist_changed();
        return;
    }
    if (status != MUSICOL_PLAYLIST_INVALID) return;
    uint32_t previous = page->pending_prev_id;
    page->pending_add_id = 0;
    page->pending_prev_id = 0;
    musicol_playlist_preview(previous);
    page->page = 0;
    page_request(page);
    notice_show(page, epd_get_str(musicol_id_invalid));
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

    /* 顶部歌单选择：标签 + 下拉选择器（自绘标题）+ 新增按钮。 */
    page->id_label = epd_app_label(screen, epd_get_str(musicol_playlist), 0, 0, 0,
                                   epd_app_font_role(EPD_FONT_BODY));
    page->selector = lv_dropdown_create(screen);
    epd_app_object_init(page->selector);
    lv_obj_set_style_bg_opa(page->selector, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(page->selector, 0, 0);
    lv_obj_set_style_shadow_width(page->selector, 0, 0);
    lv_obj_set_style_radius(page->selector, 0, 0);
    lv_obj_set_style_pad_all(page->selector, 0, 0);
    lv_obj_set_style_text_color(page->selector, lv_color_white(), 0);
    lv_obj_set_style_text_color(page->selector, lv_color_white(), LV_PART_INDICATOR);
    lv_obj_set_style_outline_width(page->selector, 0, LV_STATE_FOCUSED);
    lv_dropdown_set_options(page->selector, epd_get_str(musicol_playlist));
    lv_obj_add_event_cb(page->selector, selector_ready, LV_EVENT_READY, page);
    lv_obj_add_event_cb(page->selector, selector_changed, LV_EVENT_VALUE_CHANGED, page);
    page->selector_text = epd_app_label(screen, "", 0, 0, 0,
                                        epd_app_font_role(EPD_FONT_BODY));
    lv_label_set_long_mode(page->selector_text, LV_LABEL_LONG_DOT);
    page->selector_arrow = epd_app_label(screen, "v", 0, 0, 0,
                                         epd_app_font_role(EPD_FONT_SMALL));
    lv_obj_set_style_text_align(page->selector_arrow, LV_TEXT_ALIGN_RIGHT, 0);
    page->add_button = epd_app_button(screen, 0, 0, 0, 0, "+", add_clicked, page);
    lv_obj_set_style_text_font(lv_obj_get_child(page->add_button, 0),
                               epd_app_font_role(EPD_FONT_BODY), 0);

    page->dialog = NULL;
    page->dialog_back = NULL;
    page->dialog_card = NULL;
    page->dialog_title = NULL;
    page->dialog_input = NULL;
    page->dialog_notice = NULL;
    page->pending_add_id = 0;
    page->pending_prev_id = 0;
    page->content_shown = false;
    page->request_pending = false;
    page->content_page = 0;
    page->content_offset = 0;
    page->retry_page = -1;
    page->failed_revision = 0;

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

/* 当前曲高亮只取决于曲索引：翻页冻结期间显示旧页时也要跟着播放状态同步。 */
static void row_highlight(musicol_list_page_t *page, int offset, int song_index)
{
    for (int i = 0; i < page->rows_max && i < MUSICOL_LIST_ROWS_MAX; ++i)
    {
        bool current = offset + i == song_index;
        lv_obj_set_style_text_font(page->titles[i],
            current ? epd_app_font_style(EPD_FONT_BODY, EPD_FONT_STYLE_BOLD)
                    : epd_app_font_role(EPD_FONT_BODY), 0);
        if (current) lv_obj_remove_flag(page->markers[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(page->markers[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void refresh(musicol_list_page_t *page)
{
    if (page->pending_add_id) pending_check(page);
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

    /* 只有拿到当前歌单的有效总数时才纠正页码；翻页加载中总数未知，
     * 不能把页码打回第 1 页。 */
    bool known = data && data->playlist_id == playlist_id && data->total > 0;
    int total = known ? data->total : 0;
    int pages = total > 0 ? (total + page->rows_max - 1) / page->rows_max : 1;
    if (known && page->page >= pages) page->page = pages - 1;
    if (page->page < 0) page->page = 0;
    int offset = page->page * page->rows_max;
    bool fresh = page_current(data, status, offset, page->rows_max);
    /* 翻页冻结：同一歌单内的翻页请求在途或失败时，歌单名、曲目列表和页码
     * 都保持旧页内容，只弹居中提示，新页到达后一次性刷新。切换歌单、
     * 歌单无效、改语言或缩放时仍走下面的清空重绘。 */
    bool frozen = !fresh && page->content_shown && !relayout && !relocalize
        && playlist_id == page->shown_playlist_id
        && status != MUSICOL_PLAYLIST_INVALID;
    if (frozen)
    {
        if (status == MUSICOL_PLAYLIST_FAILED)
        {
            /* 同一次失败只回退一轮页码，避免每帧重算。 */
            if (revision != page->failed_revision)
            {
                page->failed_revision = revision;
                page->request_pending = false;
                if (page->page != page->content_page)
                {
                    page->retry_page = page->page;
                    page->page = page->content_page;
                }
            }
            if (page->request_pending)
                status_show(page, epd_get_str(musicol_loading));
            else if (page->retry_page >= 0)
                status_show(page, epd_get_str(musicol_load_failed));
            else
                /* 旧页本身就是当前页内容，没有需要重试的翻页。 */
                lv_obj_add_flag(page->status, LV_OBJ_FLAG_HIDDEN);
        }
        else
        {
            status_show(page, epd_get_str(musicol_loading));
            page_request(page);
        }
        row_highlight(page, page->content_offset, snapshot.song_index);
        page->shown_revision = revision;
        page->shown_playlist_id = playlist_id;
        page->shown_index = snapshot.song_index;
        page->shown_page = page->page;
        page->locale_revision = epd_locale_revision();
        return;
    }

    char name[MUSICOL_TEXT_MAX];
    musicol_text_filter(name, sizeof(name),
                        fresh && data->name[0] ? data->name : epd_get_str(musicol_playlist),
                        epd_app_font_role(EPD_FONT_TITLE));
    epd_app_text(page->title, name);
    epd_app_text(lv_obj_get_child(page->previous, 0), "<");
    epd_app_text(lv_obj_get_child(page->next, 0), ">");
    selector_sync(page);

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
        /* 新页到达：记下内容对应的页，之后的翻页冻结以它为基准。 */
        page->content_shown = data->count > 0;
        page->content_page = page->page;
        page->content_offset = data->offset;
        page->request_pending = false;
        page->retry_page = -1;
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
        }
        row_highlight(page, data->offset, snapshot.song_index);
        if (data->count == 0)
        {
            epd_app_text(lv_obj_get_child(page->status, 0),
                         epd_get_str(musicol_empty_playlist));
            lv_obj_remove_flag(page->status, LV_OBJ_FLAG_HIDDEN);
        }
    }
    else
    {
        page->content_shown = false;
        page->content_page = page->page;
        page->content_offset = offset;
        page->request_pending = false;
        page->retry_page = -1;
        for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
            lv_obj_add_flag(page->rows[i], LV_OBJ_FLAG_HIDDEN);
        if (status == MUSICOL_PLAYLIST_INVALID)
        {
            /* 歌单不存在：提示一次「歌单 ID 无效」，不自动重试同一个 ID。 */
            lv_obj_add_flag(page->status, LV_OBJ_FLAG_HIDDEN);
            notice_show(page, epd_get_str(musicol_id_invalid));
        }
        else
        {
            const char *text = status == MUSICOL_PLAYLIST_FAILED
                ? epd_get_str(musicol_load_failed) : epd_get_str(musicol_loading);
            epd_app_text(lv_obj_get_child(page->status, 0), text);
            lv_obj_remove_flag(page->status, LV_OBJ_FLAG_HIDDEN);
            /* 失败不自动重试，避免离线时每 300ms 发一次请求；点击状态条重试。 */
            if (status != MUSICOL_PLAYLIST_FAILED) page_request(page);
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
        epd_app_input_listen(page->screen, key_event, page);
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
        dialog_close(page);
        epd_app_input_unlisten(page->screen);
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

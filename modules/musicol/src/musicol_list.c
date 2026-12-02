/* SPDX-License-Identifier: Apache-2.0 */
/* 歌单列表子页：分页展示快照里的前 20 首，当前曲加粗并带播放图标。
 * 歌单由服务线程加载，本页只读快照；未加载完成时用定时器等待结果，
 * 失败后由用户点击重试。选曲后直接返回播放页。 */
#include "musicol_internal.h"
#include "musicol_icons.h"

#define MUSICOL_LIST_TIMER_MS 300

typedef struct
{
    lv_obj_t *screen, *back, *title;
    lv_obj_t *rows[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *markers[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *titles[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *artists[MUSICOL_LIST_ROWS_MAX];
    lv_obj_t *status, *previous, *next;
    lv_timer_t *timer;
    int rows_max;
    int page;
    int shown_page;
    const musicol_playlist_t *shown_playlist;
    int shown_index;
    int shown_status;
    uint32_t locale_revision, scale_revision;
} musicol_list_page_t;

static void refresh(musicol_list_page_t *page);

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

    /* 底部翻页行固定，剩余高度按行高均分；行数上限按物理行数截断。 */
    int pager = epd_ui_touch(76);
    int pager_y = area.y1 + height - pager;
    int rows_height = LV_MAX(0, pager_y - gap - area.y1);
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
        lv_obj_set_pos(row, area.x1, area.y1 + i * row_height);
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
                   area.y1 + rows_height / 2 - pager / 2);
    lv_obj_set_size(page->status, status_w, pager);

    int button_w = (width - gap) / 2;
    lv_obj_set_pos(page->previous, area.x1, pager_y);
    lv_obj_set_size(page->previous, button_w, pager);
    lv_obj_set_pos(page->next, area.x1 + button_w + gap, pager_y);
    lv_obj_set_size(page->next, width - button_w - gap, pager);
    page->scale_revision = epd_ui_scale_revision();
}

static void row_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    lv_obj_t *target = lv_event_get_target_obj(event);
    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    if (!page || !snapshot.playlist) return;
    for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
    {
        if (page->rows[i] != target) continue;
        int index = page->page * page->rows_max + i;
        if (index < 0 || index >= snapshot.playlist->count) return;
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
    refresh(page);
}

static void next_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page) return;
    page->page++;
    refresh(page);
}

static void status_clicked(lv_event_t *event)
{
    musicol_list_page_t *page = lv_event_get_user_data(event);
    if (!page || musicol_playlist_status() != MUSICOL_PLAYLIST_FAILED) return;
    musicol_command(MUSICOL_CMD_LOAD_PLAYLIST);
    refresh(page);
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
    page->previous = epd_app_button(screen, 0, 0, 0, 0,
                                    epd_get_str(musicol_previous_page), previous_clicked, page);
    page->next = epd_app_button(screen, 0, 0, 0, 0,
                                epd_get_str(musicol_next_page), next_clicked, page);
}

static void refresh(musicol_list_page_t *page)
{
    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    const musicol_playlist_t *playlist = snapshot.playlist;
    int status = musicol_playlist_status();
    int count = playlist ? playlist->count : 0;
    bool relayout = page->scale_revision != epd_ui_scale_revision();
    bool relocalize = page->locale_revision != epd_locale_revision();
    if (!relayout && !relocalize && playlist == page->shown_playlist &&
        snapshot.song_index == page->shown_index && status == page->shown_status &&
        page->page == page->shown_page)
        return;

    if (relayout) layout(page);
    if (page->rows_max <= 0) return;

    int pages = count > 0 ? (count + page->rows_max - 1) / page->rows_max : 1;
    if (page->page >= pages) page->page = pages - 1;
    if (page->page < 0) page->page = 0;

    epd_app_text(page->title, playlist && playlist->name[0] ? playlist->name
                                                            : epd_get_str(musicol_playlist));
    epd_app_text(lv_obj_get_child(page->previous, 0), epd_get_str(musicol_previous_page));
    epd_app_text(lv_obj_get_child(page->next, 0), epd_get_str(musicol_next_page));
    if (pages > 1 && page->page > 0) lv_obj_remove_flag(page->previous, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(page->previous, LV_OBJ_FLAG_HIDDEN);
    if (pages > 1 && page->page + 1 < pages) lv_obj_remove_flag(page->next, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(page->next, LV_OBJ_FLAG_HIDDEN);

    if (count > 0)
    {
        lv_obj_add_flag(page->status, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
        {
            int index = page->page * page->rows_max + i;
            if (i >= page->rows_max || index >= count)
            {
                lv_obj_add_flag(page->rows[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            const musicol_song_t *song = &playlist->songs[index];
            lv_obj_remove_flag(page->rows[i], LV_OBJ_FLAG_HIDDEN);
            epd_app_text(page->titles[i], song->title[0] ? song->title : song->id);
            epd_app_text(page->artists[i], song->artist[0] ? song->artist
                                                           : epd_get_str(musicol_artist_unknown));
            bool current = index == snapshot.song_index;
            lv_obj_set_style_text_font(page->titles[i],
                current ? epd_app_font_style(EPD_FONT_BODY, EPD_FONT_STYLE_BOLD)
                        : epd_app_font_role(EPD_FONT_BODY), 0);
            if (current) lv_obj_remove_flag(page->markers[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(page->markers[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    else
    {
        for (int i = 0; i < MUSICOL_LIST_ROWS_MAX; ++i)
            lv_obj_add_flag(page->rows[i], LV_OBJ_FLAG_HIDDEN);
        const char *text;
        if (status == MUSICOL_PLAYLIST_FAILED) text = epd_get_str(musicol_load_failed);
        else if (status == MUSICOL_PLAYLIST_READY) text = epd_get_str(musicol_empty_playlist);
        else text = epd_get_str(musicol_loading);
        epd_app_text(lv_obj_get_child(page->status, 0), text);
        lv_obj_remove_flag(page->status, LV_OBJ_FLAG_HIDDEN);
    }

    page->shown_playlist = playlist;
    page->shown_index = snapshot.song_index;
    page->shown_status = status;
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
        /* 打开时先定位到当前曲所在页。 */
        musicol_snapshot_t snapshot;
        musicol_snapshot_get(&snapshot);
        if (snapshot.playlist && page->rows_max > 0)
            page->page = snapshot.song_index / page->rows_max;
        page->shown_playlist = NULL;
        page->shown_index = -1;
        page->shown_status = -1;
        page->shown_page = -1;
        page->locale_revision = epd_locale_revision() - 1u;
        refresh(page);
        page->timer = lv_timer_create(timer_tick, MUSICOL_LIST_TIMER_MS, page);
        int status = musicol_playlist_status();
        if (status == MUSICOL_PLAYLIST_IDLE || status == MUSICOL_PLAYLIST_FAILED)
            musicol_command(MUSICOL_CMD_LOAD_PLAYLIST);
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
    }
}

void musicol_list_open(void)
{
    gui_app_create_page_for_app_ext("musicol", "list", list_message, NULL,
                                    sizeof(musicol_list_page_t));
}

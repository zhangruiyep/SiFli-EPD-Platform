#include "ui_shell_battery.h"
#include "ui_font.h"
#include "icons/ui_icons.h"
#include <stdio.h>
#include <string.h>

static bool batt_area_intersect(lv_area_t *res, const lv_area_t *a, const lv_area_t *b)
{
    res->x1 = LV_MAX(a->x1, b->x1);
    res->y1 = LV_MAX(a->y1, b->y1);
    res->x2 = LV_MIN(a->x2, b->x2);
    res->y2 = LV_MIN(a->y2, b->y2);
    return res->x1 <= res->x2 && res->y1 <= res->y2;
}

static void batt_draw_event(lv_event_t *event)
{
    lv_obj_t *obj = lv_event_get_current_target_obj(event);
    ui_shell_battery_t *st = lv_event_get_user_data(event);
    if (!obj || !st) return;

    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    int32_t w = lv_area_get_width(&coords);
    int32_t h = lv_area_get_height(&coords);
    if (w < 16 || h < 12) return;

    lv_layer_t *layer = lv_event_get_layer(event);
    int32_t border = LV_MAX(2, h / 14);
    int32_t cap_w = LV_MAX(3, h * 12 / 100);
    int32_t cap_gap = LV_MAX(2, h * 6 / 100);
    int32_t cap_h = LV_MAX(10, h * 42 / 100);
    int32_t body_w = w - cap_gap - cap_w;
    if (body_w <= 2 * border + 4) return;
    int32_t radius = LV_MAX(5, h * 26 / 100);

    lv_area_t body = {coords.x1, coords.y1, coords.x1 + body_w - 1, coords.y2};
    lv_area_t inner = {body.x1 + border, body.y1 + border, body.x2 - border, body.y2 - border};
    int32_t inner_w = lv_area_get_width(&inner);
    int32_t inner_h = lv_area_get_height(&inner);
    int32_t inner_r = LV_MAX(3, radius - border);
    lv_color_t ink = lv_color_hex(0x181818);
    lv_color_t paper = lv_color_white();

    /* 1. White rounded battery body */
    lv_draw_rect_dsc_t rect;
    lv_draw_rect_dsc_init(&rect);
    rect.bg_color = paper;
    rect.bg_opa = LV_OPA_COVER;
    rect.radius = radius;
    lv_draw_rect(layer, &rect, &body);

    /* 2. Deep-black proportional progress fill clipped cleanly (zero offscreen layer) */
    int clamped = st->percent < 0 ? 0 : (st->percent > 100 ? 100 : st->percent);
    int32_t fill_w = 0;
    if (st->percent >= 0)
    {
        fill_w = (inner_w * clamped + 50) / 100;
        if (clamped > 0 && fill_w < 3) fill_w = 3;
        if (fill_w > inner_w) fill_w = inner_w;
    }
    int32_t fill_x = inner.x1 + fill_w;
    lv_area_t old_clip = layer->_clip_area;

    if (fill_w > 0)
    {
        lv_area_t fclip = {inner.x1, inner.y1, fill_x - 1, inner.y2};
        if (batt_area_intersect(&layer->_clip_area, &old_clip, &fclip))
        {
            lv_draw_rect_dsc_t fill;
            lv_draw_rect_dsc_init(&fill);
            fill.bg_color = ink;
            fill.bg_opa = LV_OPA_COVER;
            fill.radius = inner_r;
            lv_draw_rect(layer, &fill, &inner);
        }
        layer->_clip_area = old_clip;
    }

    /* 3. Interior overlay:
     *    - Charging: centered solid MingCute bolt ONLY (no digits), auto-inverting across progress fill.
     *    - Unplugged: centered bold percentage digits, auto-inverting across progress fill. */
    if (st->charging)
    {
        const lv_image_dsc_t *bolt_blk = st->large ? &ui_icon_batt_bolt_lg : &ui_icon_batt_bolt_sm;
        const lv_image_dsc_t *bolt_wht = st->large ? &ui_icon_batt_bolt_lg_white : &ui_icon_batt_bolt_sm_white;
        int32_t bw = bolt_blk->header.w;
        int32_t bh = bolt_blk->header.h;
        int32_t bx = inner.x1 + (inner_w - bw) / 2;
        int32_t by = inner.y1 + (inner_h - bh) / 2;
        lv_area_t barea = {bx, by, bx + bw - 1, by + bh - 1};

        lv_draw_image_dsc_t idsc;
        if (fill_x <= inner.x2)
        {
            lv_area_t uclip = {fill_x, inner.y1, inner.x2, inner.y2};
            if (batt_area_intersect(&layer->_clip_area, &old_clip, &uclip))
            {
                lv_draw_image_dsc_init(&idsc);
                idsc.src = bolt_blk;
                lv_draw_image(layer, &idsc, &barea);
            }
            layer->_clip_area = old_clip;
        }
        if (fill_w > 0)
        {
            lv_area_t fclip = {inner.x1, inner.y1, fill_x - 1, inner.y2};
            if (batt_area_intersect(&layer->_clip_area, &old_clip, &fclip))
            {
                lv_draw_image_dsc_init(&idsc);
                idsc.src = bolt_wht;
                lv_draw_image(layer, &idsc, &barea);
            }
            layer->_clip_area = old_clip;
        }
    }
    else
    {
        const lv_font_t *font = st->font ? st->font : ui_font_small();
        const char *txt = st->text[0] ? st->text : "--";
        lv_point_t sz;
        lv_text_get_size(&sz, txt, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);

        lv_font_glyph_dsc_t g;
        int32_t ink_top = 0;
        int32_t ink_h = font->line_height;
        uint32_t sample = (txt[0] == '-') ? '-' : '8';
        if (lv_font_get_glyph_dsc(font, &g, sample, 0) && g.box_h > 0)
        {
            ink_top = (int32_t)font->line_height - (int32_t)font->base_line -
                      (int32_t)g.ofs_y - (int32_t)g.box_h;
            ink_h = (int32_t)g.box_h;
        }
        int32_t tx = inner.x1 + (inner_w - sz.x) / 2;
        int32_t ty = inner.y1 + (inner_h - ink_h) / 2 - ink_top;
        lv_area_t tarea = {tx, ty, tx + sz.x + 2, ty + font->line_height};

        lv_draw_label_dsc_t ldsc;
        if (fill_x <= inner.x2)
        {
            lv_area_t uclip = {fill_x, inner.y1, inner.x2, inner.y2};
            if (batt_area_intersect(&layer->_clip_area, &old_clip, &uclip))
            {
                lv_draw_label_dsc_init(&ldsc);
                ldsc.font = font;
                ldsc.color = ink;
                ldsc.text = txt;
                ldsc.text_local = 1;
                lv_draw_label(layer, &ldsc, &tarea);
            }
            layer->_clip_area = old_clip;
        }
        if (fill_w > 0)
        {
            lv_area_t fclip = {inner.x1, inner.y1, fill_x - 1, inner.y2};
            if (batt_area_intersect(&layer->_clip_area, &old_clip, &fclip))
            {
                lv_draw_label_dsc_init(&ldsc);
                ldsc.font = font;
                ldsc.color = paper;
                ldsc.text = txt;
                ldsc.text_local = 1;
                lv_draw_label(layer, &ldsc, &tarea);
            }
            layer->_clip_area = old_clip;
        }
    }

    /* 4. Crisp outer border over fill */
    lv_draw_rect_dsc_t rim;
    lv_draw_rect_dsc_init(&rim);
    rim.bg_opa = LV_OPA_TRANSP;
    rim.border_color = ink;
    rim.border_width = border;
    rim.radius = radius;
    lv_draw_rect(layer, &rim, &body);

    /* 5. Positive terminal cap nub on the right */
    int32_t cx1 = body.x2 + 1 + cap_gap;
    int32_t cy1 = coords.y1 + (h - cap_h) / 2;
    lv_area_t cap = {cx1, cy1, cx1 + cap_w - 1, cy1 + cap_h - 1};
    lv_draw_rect_dsc_t cap_dsc;
    lv_draw_rect_dsc_init(&cap_dsc);
    cap_dsc.bg_color = ink;
    cap_dsc.bg_opa = LV_OPA_COVER;
    cap_dsc.radius = cap_w;
    lv_draw_rect(layer, &cap_dsc, &cap);
}

void ui_shell_battery_init(lv_obj_t *battery, ui_shell_battery_t *state, bool large)
{
    if (!battery || !state) return;
    memset(state, 0, sizeof(*state));
    state->percent = -2;
    state->large = large;
    state->initialized = true;
    snprintf(state->text, sizeof(state->text), "--");
    lv_obj_set_style_bg_opa(battery, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(battery, 0, 0);
    lv_obj_set_style_radius(battery, 0, 0);
    lv_obj_set_style_pad_all(battery, 0, 0);
    lv_obj_add_event_cb(battery, batt_draw_event, LV_EVENT_DRAW_MAIN, state);
}

void ui_shell_battery_layout(lv_obj_t *battery, ui_shell_battery_t *state,
                             const lv_font_t *font, int32_t width, int32_t height)
{
    if (!battery || !state) return;
    lv_obj_set_size(battery, width, height);
    state->font = font ? ui_font_style(font, UI_FONT_STYLE_BOLD) : NULL;
    lv_obj_invalidate(battery);
}

void ui_shell_battery_update(lv_obj_t *battery, ui_shell_battery_t *state,
                             int percent, bool charging)
{
    if (!battery || !state) return;
    int norm = (percent < 0 || percent > 100) ? -1 : percent;
    if (state->percent == norm && state->charging == charging) return;
    state->percent = norm;
    state->charging = charging;
    if (norm < 0) snprintf(state->text, sizeof(state->text), "--");
    else snprintf(state->text, sizeof(state->text), "%d", norm);
    lv_obj_invalidate(battery);
}

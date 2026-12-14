#ifndef UI_SHELL_BATTERY_H
#define UI_SHELL_BATTERY_H

#include "lvgl.h"
#include <stdbool.h>

typedef struct {
    int percent;
    bool charging;
    bool large;
    bool initialized;
    const lv_font_t *font;
    char text[8];
} ui_shell_battery_t;

void ui_shell_battery_init(lv_obj_t *battery, ui_shell_battery_t *state, bool large);
void ui_shell_battery_layout(lv_obj_t *battery, ui_shell_battery_t *state,
                             const lv_font_t *font, int32_t width, int32_t height);
void ui_shell_battery_update(lv_obj_t *battery, ui_shell_battery_t *state,
                             int percent, bool charging);

#endif

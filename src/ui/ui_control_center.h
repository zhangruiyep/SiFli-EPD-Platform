#ifndef UI_CONTROL_CENTER_H
#define UI_CONTROL_CENTER_H
#include <stdbool.h>
#include <stdint.h>

/* UI thread only. Bottom-edge gestures belong to the system shell. */
/* Prepare both bounded views during shell initialization, before input. */
void ui_control_center_init(void);
void ui_control_center_open(bool notifications);
void ui_control_center_close(void);
bool ui_control_center_visible(void);
bool ui_control_center_hit_slider(int32_t x, int32_t y);
void ui_control_center_process(void);
void ui_control_center_storage_changed(void);

#endif

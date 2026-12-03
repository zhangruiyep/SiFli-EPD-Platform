#ifndef MUSICOL_ICONS_H
#define MUSICOL_ICONS_H
#include "lvgl.h"
typedef enum {
    MUSICOL_ICON_PLAY,
    MUSICOL_ICON_PAUSE_LARGE,
    MUSICOL_ICON_PLAY_LARGE,
    MUSICOL_ICON_PREVIOUS,
    MUSICOL_ICON_NEXT,
    MUSICOL_ICON_VOLUME,
    MUSICOL_ICON_QUEUE,
    MUSICOL_ICON_MUSIC_LARGE,
    MUSICOL_ICON_COUNT
} musicol_icon_id_t;
const lv_image_dsc_t *musicol_icon(musicol_icon_id_t id, unsigned scale);
#endif

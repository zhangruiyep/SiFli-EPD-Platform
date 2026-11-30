/* SPDX-License-Identifier: Apache-2.0 */
/* 模块入口：应用标识与页面消息注册。
 * 具体实现见 musicol_service.c（播放线程）、musicol_stream.c（取流）、
 * musicol_player.c（解码）、musicol_http.c（请求）、musicol_util.c（工具）、
 * musicol_ui.c（页面）。 */
#include "musicol_internal.h"

EPD_APP_DEFINE("musicol");

/* app_fwk calls this entry on its UI thread, not in module_init. */
int app_main(intent_t intent)
{
    (void)intent;
    return gui_app_regist_msg_handler_ext("musicol", root_message, NULL, sizeof(musicol_page_t));
}

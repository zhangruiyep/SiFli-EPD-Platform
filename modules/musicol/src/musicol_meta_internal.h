/* SPDX-License-Identifier: Apache-2.0 */
/* musicol 元数据层内部契约：分页缓存与歌单配置之间的共享入口。
 * 只在 musicol_meta.c 与 musicol_playlist_config.c 之间使用。 */
#ifndef MUSICOL_META_INTERNAL_H
#define MUSICOL_META_INTERNAL_H

#include "musicol_meta.h"

/* UI 线程：首次访问时读取配置文件；已加载则立即返回。 */
void musicol_config_load(void);

/* 切换歌单：作废展示页与在途分页请求；播放队列保留到新页发布。 */
void musicol_page_invalidate(void);

#endif

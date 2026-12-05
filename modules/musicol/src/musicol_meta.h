/* SPDX-License-Identifier: Apache-2.0 */
/* musicol 元数据与歌单：歌曲详情、歌词、封面、歌单分页与配置。
 * 全部在播放开始前完成预取，播放过程中不再发起 HTTP 请求。 */
#ifndef MUSICOL_META_H
#define MUSICOL_META_H

#include "musicol_api.h"

/* R6：歌单默认取 mp3online 项目使用的 2819914042（Jp New Weekly）。歌单按页
 * 向服务端请求（n=每页条数&s=起始下标），完整播放队列取自 trackIds。
 * 封面按实际显示尺寸向网易云要缩略图（?param=WxH），避免下载原图再在本地缩小。
 * 原默认歌单保留备查： */
/* #define MUSICOL_PLAYLIST_ID 3778678u */
#define MUSICOL_SONG_ID "33894312"
#define MUSICOL_PLAYLIST_ID 2819914042u
#define MUSICOL_SONG_ID_MAX 24
#define MUSICOL_COVER_DESIGN_PX 220u
/* 列表页单页最多行数；实际行数按内容区高度计算。 */
#define MUSICOL_LIST_ROWS_MAX 10
/* 播放队列上限：trackIds 超过此长度的部分既不展示也不播放。 */
#define MUSICOL_QUEUE_MAX 500
/* 展示页双槽：UI 持有的那一页在下一次加载时不会被覆盖。 */
#define MUSICOL_PAGE_SLOTS 2
/* 歌单 ID 配置文件的记录头，magic "MSC1"；v2 起保存选中歌单与自定义歌单。 */
#define MUSICOL_CONFIG_MAGIC 0x4d534331u
#define MUSICOL_CONFIG_VERSION 2u
/* 预置歌单数量与用户最多可新增的歌单数量。 */
#define MUSICOL_PLAYLIST_PRESET_COUNT 4
#define MUSICOL_PLAYLIST_CUSTOM_MAX 3
#define MUSICOL_PLAYLIST_CHOICE_MAX (MUSICOL_PLAYLIST_PRESET_COUNT + MUSICOL_PLAYLIST_CUSTOM_MAX)
/* 单页 JSON 上限。实测 9 首曲目 + 50 个 trackIds 约 31 KB；500 首的歌单
 * 仅 trackIds 就有约 30 KB，因此不能按一页曲目数估算。 */
#define MUSICOL_PAGE_BODY_LIMIT 131072

/* 歌单加载状态；UI 只读，服务线程写。INVALID 表示服务端明确返回歌单
 * 不存在（HTTP 成功但正文 code!=200），与网络失败区分。 */
enum
{
    MUSICOL_PLAYLIST_IDLE = 0,
    MUSICOL_PLAYLIST_LOADING,
    MUSICOL_PLAYLIST_READY,
    MUSICOL_PLAYLIST_FAILED,
    MUSICOL_PLAYLIST_INVALID,
};

/* 歌单条目只保留列表与播放需要的字段。id 在 JSON 里是 number，不能直接当
 * 字符串用，所以转成十进制字符串保存（歌曲 id 均小于 2^32）。 */
typedef struct
{
    char id[MUSICOL_SONG_ID_MAX];
    char title[MUSICOL_TEXT_MAX];
    char artist[MUSICOL_TEXT_MAX];
} musicol_song_t;

/* 一页歌单：分页 worker 整页写完后原子替换槽指针，UI 只读。
 * total 是完整歌单条数（已按 MUSICOL_QUEUE_MAX 截断），offset 是本页第一条
 * 在完整歌单中的下标；两者用于计算页码与行的全局下标。 */
typedef struct
{
    char name[MUSICOL_TEXT_MAX];
    uint32_t playlist_id;
    int total;
    int offset;
    int count;
    /* 本次请求的条数（末页可能不足），列表页据此判断展示页是否匹配。 */
    int request_count;
    musicol_song_t songs[MUSICOL_LIST_ROWS_MAX];
} musicol_page_data_t;

/* ---- R4：播放前一次性预取元数据/歌词/封面/歌单，播放中不再发 HTTP ---- */
/* 预取用的 HTTPS GET：成功返回 PSRAM 中 NUL 结尾的正文，调用方用
 * epd_app_free 释放；失败返回 NULL。 */
char *musicol_https_get(const char *host, const char *path, int body_limit, long *size,
                        epd_service_t *cancel_service);
/* 按 song_id 取歌曲详情、歌词与封面；cover_px 为实际显示像素（会取偶）。
 * 返回的 track 由服务线程持有，失败时仍返回可显示的空壳。 */
musicol_track_t *musicol_track_load(const char *song_id, unsigned cover_px);
void musicol_track_free(musicol_track_t *track);
/* 下载 url（网易云 picUrl）的缩略图，硬件解码 + 4 级抖动后存成 L8 灰度。 */
void musicol_cover_load(musicol_track_t *track, const char *url);
/* 歌单分页：展示页与服务端 trackIds 播放队列解耦，翻页不打断播放。 */

/* UI 线程：懒加载配置里的歌单 ID，并确保分页 worker 已启动（幂等）。 */
void musicol_playlist_open(void);
/* 当前生效的歌单 ID。 */
uint32_t musicol_playlist_id(void);
/* 可选歌单：预置 4 个加用户新增（最多 3 个），index 从 0 开始。
 * name 指向配置内部存储，下次配置变化前有效。 */
int musicol_playlist_choice_count(void);
bool musicol_playlist_choice(int index, uint32_t *id, const char **name);
/* id 是否已在可选列表中（预置或已新增）。 */
bool musicol_playlist_contains(uint32_t id);
/* 用户新增的歌单数量。 */
int musicol_playlist_custom_count(void);
/* 只切换内存中的歌单并作废展示页，不写配置；用于新增前预加载，
 * 加载失败时可用 preview(previous) 回退，不影响已保存的配置。 */
void musicol_playlist_preview(uint32_t id);
/* 选中已有歌单并异步保存（服务线程落盘）。 */
bool musicol_playlist_select(uint32_t id);
/* 新增或更新一个自定义歌单并异步保存；列表已满返回 false（内存中也不切换）。 */
bool musicol_playlist_sync(uint32_t id, const char *name);

/* 请求一页；与已发布页或在途请求的 offset/count/id 相同则返回 false（去重）。
 * 任意线程可调用，内部只改请求槽并唤醒 worker。 */
bool musicol_page_request(int offset, int count);
/* 最近一次成功发布的页（双槽中较新的那个）；status 输出
 * MUSICOL_PLAYLIST_IDLE/LOADING/READY/FAILED/INVALID。UI 线程调用。 */
const musicol_page_data_t *musicol_page_get(int *status);
/* 状态/页每变化一次 +1，列表页据此决定是否重绘。 */
uint32_t musicol_page_revision(void);

/* 完整播放队列（trackIds）只读访问。song_id 返回的指针只在下次换歌单前
 * 有效，调用方需立即拷贝。 */
int musicol_playlist_count(void);
const char *musicol_playlist_song_id(int index);

#endif

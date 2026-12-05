/* SPDX-License-Identifier: Apache-2.0 */
/* 歌单配置：选中歌单、预置/自定义列表与掉电保存。
 * 网络与分页在 musicol_meta.c；本文件只负责内存配置与异步落盘。 */
#include "musicol_meta.h"
#include "musicol_meta_internal.h"

#include "storage_file.h"

/* 预置歌单：标题固定，首屏不必再为拿名称多发一次请求。 */
typedef struct
{
    uint32_t id;
    const char *name;
} musicol_preset_t;

static const musicol_preset_t s_presets[] = {
    {2819914042u, "一周日语上新"},
    {3778678u, "热歌榜"},
    {19723756u, "飙升榜"},
    {3001890046u, "VOCALOID榜"},
};

/* 配置记录 v2：选中歌单 + 用户新增的歌单（ID 与标题）。 */
typedef struct
{
    uint32_t selected_id;
    uint32_t custom_count;
    uint32_t custom_id[MUSICOL_PLAYLIST_CUSTOM_MAX];
    char custom_name[MUSICOL_PLAYLIST_CUSTOM_MAX][MUSICOL_TEXT_MAX];
} musicol_config_t;

static musicol_config_t s_config;
/* 待落盘快照：UI 线程在关中断区内拷入并由服务线程写存储，
 * 避免 storage 写入阻塞点击响应，也避免服务线程读到写了一半的配置。 */
static musicol_config_t s_save_record;
static volatile bool s_save_pending;
/* UI 线程懒加载配置；分页 worker 只读当前选中 ID。 */
static bool s_config_loaded;
static volatile uint32_t s_playlist_id = MUSICOL_PLAYLIST_ID;

/* 配置里的标题可能没有 NUL 结尾（旧数据或损坏），按上限截断拷贝。 */
static void config_name_copy(char *dst, const char *src)
{
    size_t len = 0;
    while (len + 1 < MUSICOL_TEXT_MAX && src[len]) ++len;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static bool preset_contains(uint32_t id)
{
    for (int i = 0; i < MUSICOL_PLAYLIST_PRESET_COUNT; ++i)
        if (s_presets[i].id == id) return true;
    return false;
}

static bool custom_contains(uint32_t id)
{
    for (uint32_t i = 0; i < s_config.custom_count; ++i)
        if (s_config.custom_id[i] == id) return true;
    return false;
}

static bool config_write(const musicol_config_t *config)
{
    char path[STORAGE_PATH_MAX];
    if (!storage_app_path(path, sizeof(path), "musicol", STORAGE_APP_DATA, "config.bin"))
        return false;
    return storage_record_save(path, MUSICOL_CONFIG_MAGIC, MUSICOL_CONFIG_VERSION, config,
                               sizeof(*config));
}

/* Ask the service thread to persist the current config. The caller may be on
 * the UI thread, so only a snapshot is taken here; storage_record_save can
 * stall on flash and must not run inside a click handler. */
static void config_save_request(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    memcpy(&s_save_record, &s_config, sizeof(s_save_record));
    s_save_pending = true;
    rt_hw_interrupt_enable(level);

    /* Service not reachable (queue full or not running): fall back to the old
     * synchronous behaviour so the setting is never silently lost. */
    if (!musicol_command(MUSICOL_CMD_SAVE_CONFIG))
        (void)musicol_config_flush();
}

bool musicol_config_flush(void)
{
    if (!s_save_pending) return true;

    musicol_config_t record;
    rt_base_t level = rt_hw_interrupt_disable();
    record = s_save_record;
    s_save_pending = false;
    rt_hw_interrupt_enable(level);

    if (config_write(&record)) return true;

    level = rt_hw_interrupt_disable();
    s_save_pending = true;
    rt_hw_interrupt_enable(level);
    return false;
}

/* 配置文件只在 UI 线程首次访问时读取一次；损坏或不存在时沿用默认歌单。
 * v1 记录版本不匹配，直接按默认配置处理。 */
void musicol_config_load(void)
{
    if (s_config_loaded) return;
    s_config_loaded = true;
    memset(&s_config, 0, sizeof(s_config));
    s_config.selected_id = MUSICOL_PLAYLIST_ID;

    char path[STORAGE_PATH_MAX];
    musicol_config_t stored;
    if (!storage_app_path(path, sizeof(path), "musicol", STORAGE_APP_DATA, "config.bin")) return;
    if (!storage_record_load(path, MUSICOL_CONFIG_MAGIC, MUSICOL_CONFIG_VERSION, &stored,
                             sizeof(stored)))
        return;

    uint32_t count = stored.custom_count;
    if (count > MUSICOL_PLAYLIST_CUSTOM_MAX) count = MUSICOL_PLAYLIST_CUSTOM_MAX;
    for (uint32_t i = 0; i < count; ++i)
    {
        uint32_t id = stored.custom_id[i];
        if (id == 0 || preset_contains(id) || custom_contains(id)) continue;
        uint32_t index = s_config.custom_count++;
        s_config.custom_id[index] = id;
        config_name_copy(s_config.custom_name[index], stored.custom_name[i]);
    }
    if (stored.selected_id != 0
        && (preset_contains(stored.selected_id) || custom_contains(stored.selected_id)))
        s_config.selected_id = stored.selected_id;
    s_playlist_id = s_config.selected_id;
}

uint32_t musicol_playlist_id(void)
{
    return s_playlist_id;
}

int musicol_playlist_choice_count(void)
{
    musicol_config_load();
    return MUSICOL_PLAYLIST_PRESET_COUNT + (int)s_config.custom_count;
}

bool musicol_playlist_choice(int index, uint32_t *id, const char **name)
{
    musicol_config_load();
    if (index < 0) return false;
    if (index < MUSICOL_PLAYLIST_PRESET_COUNT)
    {
        if (id) *id = s_presets[index].id;
        if (name) *name = s_presets[index].name;
        return true;
    }
    index -= MUSICOL_PLAYLIST_PRESET_COUNT;
    if ((uint32_t)index >= s_config.custom_count) return false;
    if (id) *id = s_config.custom_id[index];
    if (name) *name = s_config.custom_name[index];
    return true;
}

bool musicol_playlist_contains(uint32_t id)
{
    musicol_config_load();
    return id != 0 && (preset_contains(id) || custom_contains(id));
}

int musicol_playlist_custom_count(void)
{
    musicol_config_load();
    return (int)s_config.custom_count;
}

void musicol_playlist_preview(uint32_t id)
{
    if (id == 0) return;
    musicol_config_load();
    s_playlist_id = id;
    musicol_page_invalidate();
}

bool musicol_playlist_select(uint32_t id)
{
    if (id == 0) return false;
    musicol_config_load();
    s_playlist_id = id;
    s_config.selected_id = id;
    musicol_page_invalidate();
    config_save_request();
    return true;
}

bool musicol_playlist_sync(uint32_t id, const char *name)
{
    if (id == 0) return false;
    musicol_config_load();
    bool known = preset_contains(id) || custom_contains(id);
    if (!known)
    {
        if (s_config.custom_count >= MUSICOL_PLAYLIST_CUSTOM_MAX) return false;
        uint32_t index = s_config.custom_count++;
        s_config.custom_id[index] = id;
        s_config.custom_name[index][0] = '\0';
    }
    for (uint32_t i = 0; i < s_config.custom_count; ++i)
    {
        if (s_config.custom_id[i] != id) continue;
        if (name && name[0])
        {
            size_t len = strlen(name);
            if (len >= MUSICOL_TEXT_MAX) len = MUSICOL_TEXT_MAX - 1;
            memcpy(s_config.custom_name[i], name, len);
            s_config.custom_name[i][len] = '\0';
        }
    }
    s_playlist_id = id;
    s_config.selected_id = id;
    config_save_request();
    return true;
}

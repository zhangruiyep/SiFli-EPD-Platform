/* SPDX-License-Identifier: Apache-2.0 */
/* 网易云元数据预取：歌曲详情、LRC 歌词与歌单。全部在播放开始前完成，
 * 播放过程中不再发起任何 HTTP 请求。 */
#include "musicol_internal.h"

#include <cJSON.h>

#include "epd_http.h"
#include "epd_memory.h"
#include "storage_file.h"

static bool s_json_hooks;

/* ---- 歌单分页：展示页、播放队列与配置 ID 的状态都集中在本文件 ---- */
/* UI 线程懒加载配置；分页 worker 只读。 */
static volatile uint32_t s_playlist_id = MUSICOL_PLAYLIST_ID;
static bool s_config_loaded;
static epd_service_t *volatile s_page_service;

/* Pending page requests. The list page (any offset) and the service bootstrap
 * (offset 0) are independent producers; a single slot let one overwrite the
 * other, so keep a small FIFO. All fields are guarded by interrupts. */
#define MUSICOL_PAGE_REQUESTS 4
typedef struct
{
    int offset;
    int count;
    uint32_t id;
} page_request_t;

static page_request_t s_requests[MUSICOL_PAGE_REQUESTS];
static uint8_t s_request_head;
static uint8_t s_request_used;
/* worker 已取走、正在执行的请求参数；LOADING 期间据此去重，避免 UI 每轮
 * 刷新都追加一条相同请求，让状态永远停在 LOADING。 */
static volatile int s_active_offset;
static volatile int s_active_count;
static volatile uint32_t s_active_id;
static volatile int s_status = MUSICOL_PLAYLIST_IDLE;
static volatile uint32_t s_page_revision;

/* 展示页双槽与最近一次成功发布的参数。 */
static musicol_page_data_t *s_slots[MUSICOL_PAGE_SLOTS];
static volatile int s_slot;
static uint32_t s_published_id;
static int s_published_offset = -1;
static int s_published_count;

/* 播放队列双槽：worker 只写空闲槽，服务线程读已发布槽，换歌单时不释放旧块。 */
static char (*s_queues[MUSICOL_PAGE_SLOTS])[MUSICOL_SONG_ID_MAX];
static volatile int s_queue_slot;
static volatile int s_queue_count;
static uint32_t s_queue_id;

/* 当前歌单的元信息（名称/总数），由分页 worker 独占读写；ID 变更时作废。 */
static volatile uint32_t s_meta_id;
static volatile int s_meta_total;
static char s_meta_name[MUSICOL_TEXT_MAX];


/* cJSON 通过编译期宏把默认 malloc 指向下面两个函数；真正的解析分配由
 * json_hooks() 换成 PSRAM，避免几 KB 的节点挤占 SRAM 堆。 */
void *musicol_json_default_malloc(size_t size)
{
    return rt_malloc(size);
}

void *musicol_json_default_realloc(void *memory, size_t size)
{
    return rt_realloc(memory, size);
}

static void *json_alloc(size_t size)
{
    return epd_app_alloc(size, EPD_APP_PSRAM);
}

static void json_hooks(void)
{
    if (s_json_hooks) return;
    cJSON_Hooks hooks = {json_alloc, epd_app_free};
    cJSON_InitHooks(&hooks);
    s_json_hooks = true;
}

static bool http_cancelled(void *user)
{
    /* 分页 worker 只跟随自己的服务状态；播放线程的取消标志（换歌单时会置位）
     * 不应中断分页请求。 */
    if (user) return epd_service_cancelled(user);
    return musicol_cancelled();
}

char *musicol_https_get(const char *host, const char *path, int body_limit, long *size,
                        epd_service_t *cancel_service)
{
    epd_http_response_t response = {0};
    const epd_http_header_t headers[] = {
        {"Accept", "*/*"},
        {"User-Agent", "Mozilla/5.0"},
        /* 歌单 detail 明文约 80 KB，压缩后约 11.5 KB；HTTP 核心负责解压。 */
        {"Accept-Encoding", "gzip"},
    };
    const epd_http_request_t request = {
        .host = host,
        .path = path,
        .method = "GET",
        .headers = headers,
        .header_count = sizeof(headers) / sizeof(headers[0]),
        .timeout_ms = 20000,
        .body_limit = body_limit,
        .cancelled = http_cancelled,
        .user = cancel_service,
    };
    bool ok = epd_http_perform(&request, &response);
    char *body = NULL;
    if (ok && response.status == 200 && response.body && response.size > 0 &&
        !memchr(response.body, '\0', response.size))
    {
        body = response.body;
        if (size) *size = (long)response.size;
        /* 把 HTTP 层的 PSRAM 缓冲转交给调用方。 */
        response.body = NULL;
        response.size = 0;
    }
    if (!ok || response.status != 200)
    {
        rt_kprintf("[musicol] get failed %s%s ok=%d status=%d stage=%s ms=%lu\n", host, path,
                   ok, response.status, response.stage ? response.stage : "-", musicol_ms());
    }
    epd_http_response_clear(&response);
    return body;
}

/* 按 UTF-8 边界截断复制：宁可少显示一个字，也不要把汉字切成半个。 */
static void copy_text_n(char *dst, size_t capacity, const char *src, size_t count)
{
    if (count >= capacity)
    {
        count = capacity - 1;
        while (count > 0 && ((unsigned char)src[count] & 0xC0) == 0x80) --count;
        if (count > 0 && ((unsigned char)src[count] & 0xC0) == 0xC0) --count;
    }
    memcpy(dst, src, count);
    dst[count] = '\0';
}

static void copy_text(char *dst, size_t capacity, const char *src)
{
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    copy_text_n(dst, capacity, src, strlen(src));
}

static const cJSON *object_item(const cJSON *object, const char *name)
{
    return cJSON_IsObject(object) ? cJSON_GetObjectItemCaseSensitive(object, name) : NULL;
}

static const char *string_item(const cJSON *object, const char *name)
{
    const cJSON *item = object_item(object, name);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

/* 歌曲详情：songs[0] 的标题/歌手/专辑/时长与封面地址。 */
static void parse_detail(musicol_track_t *track, const cJSON *root, char *picture,
                         size_t picture_capacity)
{
    const cJSON *songs = object_item(root, "songs");
    const cJSON *song = cJSON_GetArrayItem(songs, 0);
    if (!cJSON_IsObject(song)) return;

    copy_text(track->title, sizeof(track->title), string_item(song, "name"));
    copy_text(track->artist, sizeof(track->artist),
              string_item(cJSON_GetArrayItem(object_item(song, "artists"), 0), "name"));
    const cJSON *album = object_item(song, "album");
    copy_text(track->album, sizeof(track->album), string_item(album, "name"));
    copy_text(picture, picture_capacity, string_item(album, "picUrl"));

    const cJSON *duration = object_item(song, "duration");
    if (cJSON_IsNumber(duration)) track->duration_ms = (uint32_t)duration->valuedouble;
}

/* 解析 [mm:ss]、[mm:ss.xx]、[mm:ss.xxx]；成功返回时间戳之后的指针。 */
static const char *lrc_timestamp(const char *p, const char *end, uint32_t *ms)
{
    if (p >= end || *p != '[') return NULL;
    const char *q = p + 1;
    unsigned minutes = 0, seconds = 0, fraction = 0, digits = 0;
    int minute_digits = 0, second_digits = 0;

    while (q < end && *q >= '0' && *q <= '9')
    {
        minutes = minutes * 10u + (unsigned)(*q - '0');
        ++q;
        ++minute_digits;
    }
    if (minute_digits == 0 || minute_digits > 3 || q >= end || *q != ':') return NULL;
    ++q;
    while (q < end && *q >= '0' && *q <= '9')
    {
        seconds = seconds * 10u + (unsigned)(*q - '0');
        ++q;
        ++second_digits;
    }
    if (second_digits == 0 || second_digits > 2 || seconds > 59) return NULL;
    if (q < end && *q == '.')
    {
        ++q;
        while (q < end && *q >= '0' && *q <= '9')
        {
            if (digits < 3)
            {
                fraction = fraction * 10u + (unsigned)(*q - '0');
                ++digits;
            }
            ++q;
        }
    }
    if (q >= end || *q != ']') return NULL;
    while (digits < 3)
    {
        fraction *= 10u;
        ++digits;
    }
    *ms = (minutes * 60u + seconds) * 1000u + fraction;
    return q + 1;
}

static void lyric_add(musicol_track_t *track, uint32_t ms, const char *text, size_t length)
{
    if (track->lyric_count >= MUSICOL_LYRIC_MAX) return;
    while (length > 0 && (text[length - 1] == '\r' || text[length - 1] == ' ' ||
                          text[length - 1] == '\t'))
        --length;
    while (length > 0 && (text[0] == ' ' || text[0] == '\t'))
    {
        ++text;
        --length;
    }
    if (length == 0) return;
    musicol_lyric_line_t *line = &track->lyric[track->lyric_count++];
    line->ms = ms;
    copy_text_n(line->text, sizeof(line->text), text, length);
}

static void lyric_parse(musicol_track_t *track, const char *text)
{
    const char *p = text;
    while (*p && track->lyric_count < MUSICOL_LYRIC_MAX)
    {
        const char *eol = strchr(p, '\n');
        const char *end = eol ? eol : p + strlen(p);
        /* 一行可以带多个时间戳：[00:12.00][01:20.00]歌词 */
        uint32_t stamps[8];
        unsigned count = 0;
        const char *q = p;
        while (count < 8)
        {
            uint32_t ms;
            const char *next = lrc_timestamp(q, end, &ms);
            if (!next) break;
            stamps[count++] = ms;
            q = next;
        }
        for (unsigned i = 0; i < count; ++i) lyric_add(track, stamps[i], q, (size_t)(end - q));
        if (!eol) break;
        p = eol + 1;
    }
    /* 多时间戳行可能打乱顺序，插排（最多 96 项）保证按时间递增。 */
    for (unsigned i = 1; i < track->lyric_count; ++i)
    {
        musicol_lyric_line_t line = track->lyric[i];
        unsigned j = i;
        while (j > 0 && track->lyric[j - 1].ms > line.ms)
        {
            track->lyric[j] = track->lyric[j - 1];
            --j;
        }
        track->lyric[j] = line;
    }
}

static void parse_lyric(musicol_track_t *track, const cJSON *root)
{
    const cJSON *lyric = object_item(object_item(root, "lrc"), "lyric");
    if (cJSON_IsString(lyric) && lyric->valuestring) lyric_parse(track, lyric->valuestring);
}

static char *load_json(const char *path, int limit)
{
    return musicol_https_get("music.163.com", path, limit, NULL, NULL);
}

musicol_track_t *musicol_track_load(const char *song_id, unsigned cover_px)
{
    static musicol_track_t *slots[2];
    static unsigned slot;

    if (cover_px < 32) cover_px = 32;
    cover_px &= ~1u;
    /* 显示缓冲是 L8（8bpp 灰度），封面也按 L8 存：解码/抖动后的 4 级灰度
     * 直接展开成字节，LVGL 绘制时与帧缓冲同格式，不需要调色板。 */
    size_t pixels = (size_t)cover_px * cover_px;
    size_t total = sizeof(musicol_track_t) + pixels + 64;
    musicol_track_t *track = epd_app_alloc(total, EPD_APP_PSRAM);
    if (!track)
    {
        rt_kprintf("[musicol] track alloc %u failed ms=%lu\n", (unsigned)total, musicol_ms());
        return NULL;
    }
    memset(track, 0, sizeof(*track));
    track->block = track;
    track->cover_px = (uint16_t)cover_px;
    track->cover_data = (uint8_t *)RT_ALIGN((rt_ubase_t)(track + 1), 64);
    track->cover.header.magic = LV_IMAGE_HEADER_MAGIC;
    track->cover.header.cf = LV_COLOR_FORMAT_L8;
    track->cover.header.w = cover_px;
    track->cover.header.h = cover_px;
    track->cover.header.stride = cover_px;
    track->cover.data_size = (uint32_t)pixels;
    track->cover.data = track->cover_data;

    char path[192];
    char picture[320] = {0};
    rt_snprintf(path, sizeof(path), "/api/song/detail/?id=%s&ids=%%5B%s%%5D", song_id, song_id);
    char *body = load_json(path, 16384);
    if (body)
    {
        json_hooks();
        cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
        if (root)
        {
            parse_detail(track, root, picture, sizeof(picture));
            cJSON_Delete(root);
        }
        epd_app_free(body);
    }

    rt_snprintf(path, sizeof(path), "/api/song/lyric?id=%s&lv=1&kv=1&tv=-1", song_id);
    body = load_json(path, 32768);
    if (body)
    {
        json_hooks();
        cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
        if (root)
        {
            parse_lyric(track, root);
            cJSON_Delete(root);
        }
        epd_app_free(body);
    }

    if (picture[0]) musicol_cover_load(track, picture);

    /* 两槽轮换：被覆盖的槽是上上首歌的数据，UI 早已切走，可以安全释放。 */
    musicol_track_t *old = slots[slot];
    slots[slot] = track;
    slot ^= 1u;
    musicol_track_free(old);
    return track;
}

void musicol_track_free(musicol_track_t *track)
{
    if (track && track->block) epd_app_free(track->block);
}

/* JSON 里的 id 是 number；不走浮点格式化，手工转十进制。歌曲 id 均小于 2^32，
 * 这里用 uint32 转换，避免 64 位软浮点符号（__aeabi_d2ulz）在应用包里不可用。 */
static void id_format(char *dst, size_t capacity, double value)
{
    char digits[MUSICOL_SONG_ID_MAX];
    size_t count = 0;
    if (!(value > 0) || capacity < 2)
    {
        dst[0] = '\0';
        return;
    }
    uint32_t id = (uint32_t)value;
    while (id && count < sizeof(digits))
    {
        digits[count++] = (char)('0' + (int)(id % 10u));
        id /= 10u;
    }
    if (count >= capacity) count = capacity - 1;
    for (size_t i = 0; i < count; ++i) dst[i] = digits[count - 1 - i];
    dst[count] = '\0';
}

/* 一页曲目只保留 id / 歌名 / 第一歌手；封面、歌词等大字段一律不解析。
 * detail 的 tracks 用 ar，song/detail 的 songs 用 artists，两种都要兼容。 */
static void parse_songs(musicol_page_data_t *page, const cJSON *tracks, int want)
{
    int count = cJSON_GetArraySize(tracks);
    if (count > want) count = want;
    if (count > MUSICOL_LIST_ROWS_MAX) count = MUSICOL_LIST_ROWS_MAX;
    for (int i = 0; i < count; ++i)
    {
        const cJSON *track = cJSON_GetArrayItem(tracks, i);
        if (!cJSON_IsObject(track)) continue;
        musicol_song_t *song = &page->songs[page->count];
        const cJSON *song_id = object_item(track, "id");
        if (cJSON_IsNumber(song_id)) id_format(song->id, sizeof(song->id), song_id->valuedouble);
        else if (cJSON_IsString(song_id)) copy_text(song->id, sizeof(song->id), song_id->valuestring);
        if (!song->id[0]) continue;
        copy_text(song->title, sizeof(song->title), string_item(track, "name"));
        const cJSON *artists = object_item(track, "ar");
        if (!cJSON_IsArray(artists)) artists = object_item(track, "artists");
        copy_text(song->artist, sizeof(song->artist),
                  string_item(cJSON_GetArrayItem(artists, 0), "name"));
        page->count++;
    }
}

/* 歌单元信息：名称与总条数，只有分页 worker 读写。 */
static void parse_meta(uint32_t id, const cJSON *root)
{
    const cJSON *node = object_item(root, "playlist");
    const cJSON *total = object_item(node, "trackCount");
    int count = cJSON_IsNumber(total) ? (int)total->valuedouble : 0;
    /* 播放队列同样上限截断，展示页的“总条数”必须与队列一致。 */
    if (count > MUSICOL_QUEUE_MAX) count = MUSICOL_QUEUE_MAX;
    copy_text(s_meta_name, sizeof(s_meta_name), string_item(node, "name"));
    s_meta_total = count;
    s_meta_id = id;
}

/* 用正在发布的元信息初始化一页。 */
static void page_init(musicol_page_data_t *page, uint32_t id, int offset, int count)
{
    memset(page, 0, sizeof(*page));
    page->playlist_id = id;
    page->offset = offset;
    page->request_count = count;
    page->total = s_meta_total;
    copy_text(page->name, sizeof(page->name), s_meta_name);
}

/* 按播放队列（trackIds）顺序批量查详情。detail 的 tracks 不支持 s 偏移，
 * 只有这个接口能取到第 0 页以外的曲目；空页直接成功。 */
static bool load_songs_page(musicol_page_data_t *page, int offset, int count,
                            epd_service_t *service)
{
    int available = s_queue_count - offset;
    if (available <= 0) return true;
    if (available > count) available = count;

    char path[MUSICOL_SONG_ID_MAX * MUSICOL_LIST_ROWS_MAX + 64];
    int used = rt_snprintf(path, sizeof(path), "/api/song/detail?ids=[");
    for (int i = 0; i < available; ++i)
        used += rt_snprintf(path + used, sizeof(path) - (size_t)used, "%s%s", i ? "," : "",
                            s_queues[s_queue_slot][offset + i]);
    rt_snprintf(path + used, sizeof(path) - (size_t)used, "]");

    char *body = musicol_https_get("music.163.com", path, MUSICOL_PAGE_BODY_LIMIT, NULL, service);
    if (!body) return false;
    json_hooks();
    cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
    if (root)
    {
        parse_songs(page, object_item(root, "songs"), available);
        cJSON_Delete(root);
    }
    epd_app_free(body);
    return root != NULL;
}

/* trackIds 是完整歌单（不受 n/s 影响）：每项通常带额外字段的对象，也可能
 * 直接是数字。解析成功返回条数，失败返回 0。 */
static int parse_queue(char (*queue)[MUSICOL_SONG_ID_MAX], const cJSON *root)
{
    const cJSON *ids = object_item(object_item(root, "playlist"), "trackIds");
    int count = cJSON_GetArraySize(ids);
    if (count > MUSICOL_QUEUE_MAX) count = MUSICOL_QUEUE_MAX;
    int filled = 0;
    for (int i = 0; i < count; ++i)
    {
        const cJSON *item = cJSON_GetArrayItem(ids, i);
        const cJSON *id = cJSON_IsObject(item) ? object_item(item, "id") : item;
        if (cJSON_IsNumber(id)) id_format(queue[filled], MUSICOL_SONG_ID_MAX, id->valuedouble);
        else if (cJSON_IsString(id)) copy_text(queue[filled], MUSICOL_SONG_ID_MAX, id->valuestring);
        if (queue[filled][0]) filled++;
    }
    return filled;
}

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
static void config_load(void)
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

/* 切换歌单：作废展示页与在途页状态，播放队列保留到新页发布，避免新增
 * 失败时打断正在播放的歌。 */
static void page_invalidate(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    s_meta_total = 0;
    s_published_offset = -1;
    s_request_head = 0;
    s_request_used = 0;
    s_status = MUSICOL_PLAYLIST_IDLE;
    s_page_revision++;
    rt_hw_interrupt_enable(level);
}

uint32_t musicol_playlist_id(void)
{
    return s_playlist_id;
}

int musicol_playlist_choice_count(void)
{
    config_load();
    return MUSICOL_PLAYLIST_PRESET_COUNT + (int)s_config.custom_count;
}

bool musicol_playlist_choice(int index, uint32_t *id, const char **name)
{
    config_load();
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
    config_load();
    return id != 0 && (preset_contains(id) || custom_contains(id));
}

int musicol_playlist_custom_count(void)
{
    config_load();
    return (int)s_config.custom_count;
}

void musicol_playlist_preview(uint32_t id)
{
    if (id == 0) return;
    config_load();
    s_playlist_id = id;
    page_invalidate();
}

bool musicol_playlist_select(uint32_t id)
{
    if (id == 0) return false;
    config_load();
    s_playlist_id = id;
    s_config.selected_id = id;
    page_invalidate();
    config_save_request();
    return true;
}

bool musicol_playlist_sync(uint32_t id, const char *name)
{
    if (id == 0) return false;
    config_load();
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

int musicol_playlist_count(void)
{
    return s_queue_count;
}

const char *musicol_playlist_song_id(int index)
{
    rt_base_t level = rt_hw_interrupt_disable();
    const char *id = NULL;
    if (index >= 0 && index < s_queue_count && s_queues[s_queue_slot]) id = s_queues[s_queue_slot][index];
    rt_hw_interrupt_enable(level);
    return id;
}

/* 两块槽按需分配；任一失败返回 NULL，由调用方按加载失败处理。 */
static bool slots_ensure(void)
{
    for (int i = 0; i < MUSICOL_PAGE_SLOTS; ++i)
    {
        if (!s_slots[i]) s_slots[i] = epd_app_alloc(sizeof(musicol_page_data_t), EPD_APP_PSRAM);
        if (!s_queues[i])
            s_queues[i] = epd_app_alloc(MUSICOL_SONG_ID_MAX * MUSICOL_QUEUE_MAX, EPD_APP_PSRAM);
        if (!s_slots[i] || !s_queues[i]) return false;
    }
    return true;
}

static void page_publish(musicol_page_data_t *page, int request_count,
                         char (*queue)[MUSICOL_SONG_ID_MAX], int queue_count)
{
    rt_base_t level = rt_hw_interrupt_disable();
    s_published_id = page->playlist_id;
    s_published_offset = page->offset;
    /* 记录请求条数而不是实际条数：末页不足一页时仍能命中请求去重。 */
    s_published_count = request_count;
    s_slot ^= 1;
    if (queue && queue_count > 0)
    {
        s_queue_slot ^= 1;
        s_queue_count = queue_count;
        s_queue_id = page->playlist_id;
    }
    s_status = MUSICOL_PLAYLIST_READY;
    s_page_revision++;
    rt_hw_interrupt_enable(level);
}

static void page_fail(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    s_status = MUSICOL_PLAYLIST_FAILED;
    s_page_revision++;
    rt_hw_interrupt_enable(level);
    rt_kprintf("[musicol] playlist page failed ms=%lu\n", musicol_ms());
}

/* 歌单不存在：接口仍返回 HTTP 200，正文是 {"code":404,"message":"歌单不存在"}。
 * 与网络失败分开，UI 提示「歌单 ID 无效」。 */
static void page_invalid(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    s_status = MUSICOL_PLAYLIST_INVALID;
    s_page_revision++;
    rt_hw_interrupt_enable(level);
    rt_kprintf("[musicol] playlist invalid ms=%lu\n", musicol_ms());
}

/* worker 线程：请求一页并解析。第 0 页复用 detail 的 tracks（一次请求同时带回
 * 元信息与 trackIds）；其余页按 trackIds 顺序批量查 song/detail。 */
static void page_load(epd_service_t *service, uint32_t id, int offset, int count)
{
    cJSON *root = NULL;
    char (*queue)[MUSICOL_SONG_ID_MAX] = NULL;
    int queue_count = 0;

    json_hooks();
    if (!slots_ensure())
    {
        page_fail();
        return;
    }

    bool want_meta = offset == 0 || s_meta_id != id || s_meta_total <= 0;
    if (want_meta)
    {
        char path[96];
        rt_snprintf(path, sizeof(path), "/api/v6/playlist/detail?id=%u&n=%d&s=0", (unsigned)id,
                    offset == 0 ? count : 1);
        char *body = musicol_https_get("music.163.com", path, MUSICOL_PAGE_BODY_LIMIT, NULL,
                                       service);
        if (!body)
        {
            page_fail();
            return;
        }
        root = cJSON_ParseWithOpts(body, NULL, 1);
        epd_app_free(body);
        if (!root)
        {
            page_fail();
            return;
        }
        /* 歌单不存在时接口返回 200 + code 404，正文没有 playlist 对象。 */
        if (!cJSON_IsObject(object_item(root, "playlist")))
        {
            cJSON_Delete(root);
            page_invalid();
            return;
        }
        parse_meta(id, root);
        if (s_queue_id != id)
        {
            queue = s_queues[s_queue_slot ^ 1];
            queue_count = parse_queue(queue, root);
        }
    }

    /* 歌单存在但曲目为 0 时正常发布空页，由 UI 显示「空歌单」。 */
    bool detail_page = offset == 0 && root;
    musicol_page_data_t *page = s_slots[s_slot ^ 1];
    page_init(page, id, offset, count);
    if (detail_page)
        parse_songs(page, object_item(object_item(root, "playlist"), "tracks"), count);
    if (root) cJSON_Delete(root);

    if (!detail_page && !load_songs_page(page, offset, count, service))
    {
        page_fail();
        return;
    }
    rt_kprintf("[musicol] page ok off=%d n=%d total=%d count=%d ms=%lu\n", offset, count,
               page->total, page->count, musicol_ms());
    page_publish(page, count, queue, queue_count);
}

static void page_run(epd_service_t *service)
{
    while (!epd_service_cancelled(service))
    {
        page_request_t request = {0};
        rt_base_t level = rt_hw_interrupt_disable();
        bool pending = s_request_used > 0;
        if (pending)
        {
            request = s_requests[s_request_head];
            s_request_head = (uint8_t)((s_request_head + 1u) % MUSICOL_PAGE_REQUESTS);
            s_request_used--;
            s_active_offset = request.offset;
            s_active_count = request.count;
            s_active_id = request.id;
            s_status = MUSICOL_PLAYLIST_LOADING;
            s_page_revision++;
        }
        rt_hw_interrupt_enable(level);
        if (!pending)
        {
            epd_service_wait(service, RT_WAITING_FOREVER);
            continue;
        }
        page_load(service, request.id, request.offset, request.count);
    }
    s_page_service = NULL;
}

static const epd_background_t musicol_page_definition = {
    .run = page_run,
    .stack_size = 16384,
    .priority = 22,
    .network = true,
};

bool musicol_page_request(int offset, int count)
{
    if (offset < 0 || count <= 0) return false;
    if (count > MUSICOL_LIST_ROWS_MAX) count = MUSICOL_LIST_ROWS_MAX;
    uint32_t id = s_playlist_id;

    rt_base_t level = rt_hw_interrupt_disable();
    bool duplicate = s_status == MUSICOL_PLAYLIST_LOADING && s_active_offset == offset
        && s_active_count == count && s_active_id == id;
    if (!duplicate && s_status == MUSICOL_PLAYLIST_READY && s_published_id == id
        && s_published_offset == offset && s_published_count == count)
        duplicate = true;
    for (uint8_t i = 0; !duplicate && i < s_request_used; ++i)
    {
        const page_request_t *queued =
            &s_requests[(s_request_head + i) % MUSICOL_PAGE_REQUESTS];
        duplicate = queued->offset == offset && queued->count == count && queued->id == id;
    }
    bool queued = false;
    if (!duplicate && s_request_used < MUSICOL_PAGE_REQUESTS)
    {
        uint8_t slot = (uint8_t)((s_request_head + s_request_used) % MUSICOL_PAGE_REQUESTS);
        s_requests[slot].offset = offset;
        s_requests[slot].count = count;
        s_requests[slot].id = id;
        s_request_used++;
        queued = true;
    }
    rt_hw_interrupt_enable(level);

    epd_service_t *service = s_page_service;
    if (service) epd_service_wake(service);
    return queued;
}

const musicol_page_data_t *musicol_page_get(int *status)
{
    rt_base_t level = rt_hw_interrupt_disable();
    int state = s_status;
    const musicol_page_data_t *page = state == MUSICOL_PLAYLIST_READY ? s_slots[s_slot] : NULL;
    rt_hw_interrupt_enable(level);
    if (status) *status = state;
    return page;
}

uint32_t musicol_page_revision(void)
{
    return s_page_revision;
}

void musicol_playlist_open(void)
{
    config_load();
    if (s_page_service) return;
    epd_service_t *owner = musicol_service_handle();
    if (!owner) return;
    s_page_service = app_service_start_auxiliary(owner, "page", &musicol_page_definition);
    rt_kprintf("[musicol] page worker %s ms=%lu\n", s_page_service ? "started" : "failed",
               musicol_ms());
}


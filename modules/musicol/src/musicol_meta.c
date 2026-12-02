/* SPDX-License-Identifier: Apache-2.0 */
/* 网易云元数据预取：歌曲详情、LRC 歌词与歌单。全部在播放开始前完成，
 * 播放过程中不再发起任何 HTTP 请求。 */
#include "musicol_internal.h"

#include <cJSON.h>

#include "epd_http.h"
#include "epd_memory.h"

static bool s_json_hooks;
static musicol_playlist_t *s_playlist;
static volatile int s_playlist_status = MUSICOL_PLAYLIST_IDLE;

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
    (void)user;
    return musicol_cancelled();
}

char *musicol_https_get(const char *host, const char *path, int body_limit, long *size)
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
    };
    bool ok = epd_http_perform(&request, &response);
    size_t received = response.size;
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
    rt_kprintf("[musicol] get %s%s ok=%d status=%d bytes=%u stage=%s ms=%lu\n", host, path,
               ok, response.status, (unsigned)received, response.stage ? response.stage : "-",
               musicol_ms());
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
    return musicol_https_get("music.163.com", path, limit, NULL);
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

    rt_kprintf("[musicol] track \"%s\" \"%s\" album=\"%s\" dur=%ums lyric=%u cover=%u ms=%lu\n",
               track->title, track->artist, track->album, (unsigned)track->duration_ms,
               (unsigned)track->lyric_count, (unsigned)track->cover_px, musicol_ms());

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

/* tracks 只保留 id / 歌名 / 第一歌手；trackIds（完整 200 个 id）与封面、
 * 歌词等大字段一律不解析。 */
static void parse_playlist(musicol_playlist_t *playlist, const cJSON *root)
{
    const cJSON *node = object_item(root, "playlist");
    copy_text(playlist->name, sizeof(playlist->name), string_item(node, "name"));
    const cJSON *tracks = object_item(node, "tracks");
    int count = cJSON_GetArraySize(tracks);
    if (count > MUSICOL_PLAYLIST_MAX) count = MUSICOL_PLAYLIST_MAX;
    for (int i = 0; i < count; ++i)
    {
        const cJSON *track = cJSON_GetArrayItem(tracks, i);
        if (!cJSON_IsObject(track)) continue;
        musicol_song_t *song = &playlist->songs[playlist->count];
        const cJSON *id = object_item(track, "id");
        if (cJSON_IsNumber(id)) id_format(song->id, sizeof(song->id), id->valuedouble);
        else if (cJSON_IsString(id)) copy_text(song->id, sizeof(song->id), id->valuestring);
        if (!song->id[0]) continue;
        copy_text(song->title, sizeof(song->title), string_item(track, "name"));
        copy_text(song->artist, sizeof(song->artist),
                  string_item(cJSON_GetArrayItem(object_item(track, "ar"), 0), "name"));
        playlist->count++;
    }
}

int musicol_playlist_status(void)
{
    return s_playlist_status;
}

const musicol_playlist_t *musicol_playlist_load(void)
{
    if (s_playlist) return s_playlist;
    /* 加载只发生在服务线程；这里的重入保护只防同线程误调。 */
    if (s_playlist_status == MUSICOL_PLAYLIST_LOADING) return NULL;
    s_playlist_status = MUSICOL_PLAYLIST_LOADING;

    char path[96];
    rt_snprintf(path, sizeof(path), "/api/v6/playlist/detail?id=%u&n=%d&s=0",
                (unsigned)MUSICOL_PLAYLIST_ID, MUSICOL_PLAYLIST_MAX);
    char *body = musicol_https_get("music.163.com", path, 131072, NULL);
    musicol_playlist_t *playlist = NULL;
    if (body)
    {
        json_hooks();
        cJSON *root = cJSON_ParseWithOpts(body, NULL, 1);
        if (root)
        {
            playlist = epd_app_alloc(sizeof(*playlist), EPD_APP_PSRAM);
            if (playlist)
            {
                memset(playlist, 0, sizeof(*playlist));
                parse_playlist(playlist, root);
                if (playlist->count <= 0)
                {
                    epd_app_free(playlist);
                    playlist = NULL;
                }
            }
            cJSON_Delete(root);
        }
        epd_app_free(body);
    }
    if (!playlist)
    {
        s_playlist_status = MUSICOL_PLAYLIST_FAILED;
        rt_kprintf("[musicol] playlist load failed ms=%lu\n", musicol_ms());
        return NULL;
    }
    s_playlist = playlist;
    s_playlist_status = MUSICOL_PLAYLIST_READY;
    rt_kprintf("[musicol] playlist \"%s\" songs=%d first=\"%s\" ms=%lu\n",
               playlist->name[0] ? playlist->name : "-", playlist->count,
               playlist->songs[0].title, musicol_ms());
    return playlist;
}

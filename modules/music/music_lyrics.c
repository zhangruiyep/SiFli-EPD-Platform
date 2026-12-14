#include "music_lyrics.h"
#include "../books/compute/gbk_table.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifndef MUSIC_LYRICS_HOST_TEST
#include "epd_memory.h"
#include "storage.h"
#include <dfs_posix.h>
static void *lrc_alloc(size_t size) { return epd_app_alloc(size, EPD_APP_PSRAM); }
static void lrc_free(void *ptr) { epd_app_free(ptr); }
#else
static void *lrc_alloc(size_t size) { return malloc(size); }
static void lrc_free(void *ptr) { free(ptr); }
#endif

enum { ENC_UTF8, ENC_GBK, ENC_UTF16_LE, ENC_UTF16_BE };

void music_lyrics_free(music_lyrics_t *lyrics)
{
    if (!lyrics) return;
    lrc_free(lyrics->entries);
    lrc_free(lyrics->text_pool);
    memset(lyrics, 0, sizeof(*lyrics));
}

bool music_lyrics_build_path(const char *audio_path, char *out, size_t out_size, bool upper_ext)
{
    if (!audio_path || !*audio_path || !out || out_size < 6) return false;
    const char *slash = strrchr(audio_path, '/');
    const char *dot = strrchr(audio_path, '.');
    if (!dot || (slash && dot <= slash) || dot == audio_path) return false;
    size_t stem = (size_t)(dot - audio_path);
    if (stem + 5 > out_size) return false;
    memcpy(out, audio_path, stem);
    memcpy(out + stem, upper_ext ? ".LRC" : ".lrc", 5);
    return true;
}

static int utf8_seq_len(unsigned c)
{
    if (c < 0x80u) return 1;
    if (c >= 0xC2u && c <= 0xDFu) return 2;
    if (c >= 0xE0u && c <= 0xEFu) return 3;
    if (c >= 0xF0u && c <= 0xF4u) return 4;
    return 0;
}

static bool is_valid_utf8(const uint8_t *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        unsigned c = p[i++];
        int k = utf8_seq_len(c);
        if (!k) return false;
        if (k == 1) continue;
        if ((size_t)(k - 1) > n - i) return false;
        unsigned cp = c & (0x7Fu >> k);
        for (int j = 1; j < k; ++j) {
            if ((p[i] & 0xC0u) != 0x80u) return false;
            cp = (cp << 6) | (p[i++] & 0x3Fu);
        }
        if (cp < (k == 2 ? 0x80u : k == 3 ? 0x800u : 0x10000u) ||
            cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
            return false;
    }
    return true;
}

static size_t encode_utf8_cp(uint32_t cp, char *dst)
{
    if (cp < 0x80u) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        dst[0] = (char)(0xC0u | (cp >> 6));
        dst[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        dst[0] = (char)(0xE0u | (cp >> 12));
        dst[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        dst[0] = (char)(0xF0u | (cp >> 18));
        dst[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        dst[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[3] = (char)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    return 0;
}

static char *decode_to_utf8(const uint8_t *raw, size_t size, size_t *out_len)
{
    if (!raw || !size) return NULL;
    int enc = ENC_UTF8;
    size_t start = 0;
    if (size >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        enc = ENC_UTF8;
        start = 3;
    } else if (size >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        enc = ENC_UTF16_LE;
        start = 2;
    } else if (size >= 2 && raw[0] == 0xFE && raw[1] == 0xFF) {
        enc = ENC_UTF16_BE;
        start = 2;
    } else {
        enc = is_valid_utf8(raw, size) ? ENC_UTF8 : ENC_GBK;
    }

    const uint8_t *p = raw + start;
    size_t n = size - start;
    if (!n) return NULL;

    size_t cap = (enc == ENC_UTF8) ? (n + 1) : (n * 2 + 4);
    char *buf = lrc_alloc(cap);
    if (!buf) return NULL;
    size_t used = 0;

    if (enc == ENC_UTF8) {
        for (size_t i = 0; i < n; ++i) {
            if (p[i] == 0) continue;
            buf[used++] = (char)p[i];
        }
        buf[used] = 0;
        *out_len = used;
        return buf;
    }

    if (enc == ENC_UTF16_LE || enc == ENC_UTF16_BE) {
        size_t i = 0;
        while (i + 1 < n && used + 4 < cap) {
            uint16_t u1 = (enc == ENC_UTF16_LE)
                ? (uint16_t)(p[i] | ((uint16_t)p[i + 1] << 8))
                : (uint16_t)(((uint16_t)p[i] << 8) | p[i + 1]);
            i += 2;
            uint32_t cp = u1;
            if (u1 >= 0xD800u && u1 <= 0xDBFFu && i + 1 < n) {
                uint16_t u2 = (enc == ENC_UTF16_LE)
                    ? (uint16_t)(p[i] | ((uint16_t)p[i + 1] << 8))
                    : (uint16_t)(((uint16_t)p[i] << 8) | p[i + 1]);
                if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                    i += 2;
                    cp = 0x10000u + (((uint32_t)(u1 - 0xD800u) << 10) | (uint32_t)(u2 - 0xDC00u));
                } else {
                    cp = 0xFFFDu;
                }
            } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                cp = 0xFFFDu;
            }
            if (cp == 0) continue;
            used += encode_utf8_cp(cp, buf + used);
        }
        buf[used] = 0;
        *out_len = used;
        return buf;
    }

    /* GBK / CP936 */
    size_t i = 0;
    while (i < n && used + 4 < cap) {
        uint8_t c = p[i++];
        if (c == 0) continue;
        if (c < 0x80u) {
            buf[used++] = (char)c;
            continue;
        }
        uint32_t cp = 0xFFFDu;
        if (c == 0x80u) {
            cp = 0x20ACu;
        } else if (c >= 0x81u && c <= 0xFEu && i < n) {
            uint8_t b = p[i];
            if (b >= 0x40u && b <= 0xFEu && b != 0x7Fu) {
                ++i;
                uint16_t mapped = book_gbk_unicode[(size_t)(c - 0x81u) * 190u + (size_t)(b - 0x40u) - (b > 0x7Fu ? 1u : 0u)];
                if (mapped) cp = mapped;
            }
        }
        used += encode_utf8_cp(cp, buf + used);
    }
    buf[used] = 0;
    *out_len = used;
    return buf;
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }

/* Parse timestamp inside [...] or <...>, e.g. mm:ss, mm:ss.x, mm:ss.xx, mm:ss.xxx, mm:ss:xx */
static bool parse_timestamp_span(const char *s, size_t len, uint32_t *out_ms)
{
    if (len < 4) return false;
    size_t i = 0;
    uint32_t minutes = 0;
    unsigned min_digits = 0;
    while (i < len && is_digit(s[i])) {
        if (min_digits >= 4) return false;
        minutes = minutes * 10u + (uint32_t)(s[i] - '0');
        ++min_digits;
        ++i;
    }
    if (!min_digits || i >= len || s[i] != ':') return false;
    ++i;

    uint32_t seconds = 0;
    unsigned sec_digits = 0;
    while (i < len && is_digit(s[i])) {
        if (sec_digits >= 2) return false;
        seconds = seconds * 10u + (uint32_t)(s[i] - '0');
        ++sec_digits;
        ++i;
    }
    if (!sec_digits || seconds >= 60u) return false;

    uint32_t ms = 0;
    if (i < len) {
        if (s[i] != '.' && s[i] != ':') return false;
        ++i;
        unsigned frac_digits = 0;
        uint32_t frac = 0;
        while (i < len && is_digit(s[i])) {
            if (frac_digits < 3) frac = frac * 10u + (uint32_t)(s[i] - '0');
            ++frac_digits;
            ++i;
        }
        if (!frac_digits || i != len) return false;
        if (frac_digits == 1) ms = frac * 100u;
        else if (frac_digits == 2) ms = frac * 10u;
        else ms = frac;
    }

    if (minutes > 6000u) return false;
    *out_ms = (minutes * 60u + seconds) * 1000u + ms;
    return true;
}

static bool parse_offset_tag(const char *s, size_t len, int32_t *out_offset)
{
    if (len < 8) return false;
    const char *key = "offset:";
    for (size_t k = 0; k < 7; ++k) {
        char c = s[k];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != key[k]) return false;
    }
    size_t i = 7;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) ++i;
    bool neg = false;
    if (i < len && (s[i] == '+' || s[i] == '-')) {
        neg = (s[i] == '-');
        ++i;
    }
    if (i >= len || !is_digit(s[i])) return false;
    int32_t val = 0;
    while (i < len && is_digit(s[i])) {
        if (val < 600000) val = val * 10 + (s[i] - '0');
        ++i;
    }
    if (val > 600000) val = 600000;
    *out_offset = neg ? -val : val;
    return true;
}

/* Strip enhanced-LRC inline timestamps like <00:12.34> and trim whitespace */
static size_t clean_lyric_text(const char *src, size_t len, char *dst, size_t cap)
{
    size_t out = 0;
    size_t i = 0;
    while (i < len && out + 1 < cap) {
        if (src[i] == '<') {
            size_t j = i + 1;
            while (j < len && src[j] != '>' && j - i < 16) ++j;
            uint32_t dummy = 0;
            if (j < len && src[j] == '>' && parse_timestamp_span(src + i + 1, j - i - 1, &dummy)) {
                i = j + 1;
                continue;
            }
        }
        char c = src[i++];
        if (c == '\t') c = ' ';
        if ((unsigned char)c < 0x20u) continue;
        dst[out++] = c;
    }
    /* Trim leading and trailing spaces */
    size_t start = 0;
    while (start < out && dst[start] == ' ') ++start;
    while (out > start && dst[out - 1] == ' ') --out;
    size_t final_len = out - start;
    if (start > 0 && final_len > 0) memmove(dst, dst + start, final_len);
    dst[final_len] = 0;
    return final_len;
}

typedef struct {
    uint32_t time_ms;
    const char *text;
    size_t len;
} raw_item_t;

bool music_lyrics_parse(music_lyrics_t *out, const uint8_t *raw, size_t size)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!raw || !size) return false;

    size_t utf8_len = 0;
    char *utf8 = decode_to_utf8(raw, size, &utf8_len);
    if (!utf8) return false;

    raw_item_t *items = lrc_alloc(sizeof(raw_item_t) * MUSIC_LYRICS_MAX_LINES);
    char *scratch = lrc_alloc(utf8_len + MUSIC_LYRICS_MAX_LINES + 4);
    if (!items || !scratch) {
        lrc_free(items);
        lrc_free(scratch);
        lrc_free(utf8);
        return false;
    }

    size_t count = 0;
    size_t scratch_used = 0;
    int32_t offset_ms = 0;

    /* Pass 1: parse timestamped LRC lines */
    size_t pos = 0;
    while (pos < utf8_len) {
        size_t line_start = pos;
        while (pos < utf8_len && utf8[pos] != '\n' && utf8[pos] != '\r') ++pos;
        size_t line_len = pos - line_start;
        if (pos < utf8_len && utf8[pos] == '\r') ++pos;
        if (pos < utf8_len && utf8[pos] == '\n') ++pos;

        const char *line = utf8 + line_start;
        size_t i = 0;
        while (i < line_len && (line[i] == ' ' || line[i] == '\t')) ++i;

        uint32_t stamps[16];
        size_t stamp_count = 0;
        bool had_tag = false;
        while (i < line_len && line[i] == '[') {
            size_t close = i + 1;
            while (close < line_len && line[close] != ']') ++close;
            if (close >= line_len) break;
            const char *tag = line + i + 1;
            size_t tag_len = close - i - 1;
            uint32_t ts = 0;
            int32_t off = 0;
            if (parse_timestamp_span(tag, tag_len, &ts)) {
                if (stamp_count < 16) stamps[stamp_count++] = ts;
                had_tag = true;
            } else if (parse_offset_tag(tag, tag_len, &off)) {
                offset_ms = off;
                had_tag = true;
            } else {
                had_tag = true;
            }
            i = close + 1;
            while (i < line_len && (line[i] == ' ' || line[i] == '\t')) ++i;
        }

        if (!stamp_count) {
            (void)had_tag;
            continue;
        }

        char cleaned[MUSIC_LYRICS_LINE_MAX];
        size_t clen = clean_lyric_text(line + i, line_len - i, cleaned, sizeof(cleaned));
        const char *stored = "";
        if (clen > 0 && scratch_used + clen + 1 <= utf8_len + MUSIC_LYRICS_MAX_LINES + 4) {
            memcpy(scratch + scratch_used, cleaned, clen + 1);
            stored = scratch + scratch_used;
            scratch_used += clen + 1;
        } else {
            clen = 0;
        }

        for (size_t s = 0; s < stamp_count && count < MUSIC_LYRICS_MAX_LINES; ++s) {
            items[count].time_ms = stamps[s];
            items[count].text = stored;
            items[count].len = clen;
            ++count;
        }
    }

    bool timed = true;

    /* Untimed fallback if the .lrc file has plain lyric lines without timestamps */
    if (count == 0) {
        timed = false;
        pos = 0;
        while (pos < utf8_len && count < MUSIC_LYRICS_MAX_LINES) {
            size_t line_start = pos;
            while (pos < utf8_len && utf8[pos] != '\n' && utf8[pos] != '\r') ++pos;
            size_t line_len = pos - line_start;
            if (pos < utf8_len && utf8[pos] == '\r') ++pos;
            if (pos < utf8_len && utf8[pos] == '\n') ++pos;

            const char *line = utf8 + line_start;
            size_t i = 0;
            while (i < line_len && (line[i] == ' ' || line[i] == '\t')) ++i;
            if (i < line_len && line[i] == '[' && line[line_len - 1] == ']') continue;

            char cleaned[MUSIC_LYRICS_LINE_MAX];
            size_t clen = clean_lyric_text(line + i, line_len - i, cleaned, sizeof(cleaned));
            if (!clen) continue;
            if (scratch_used + clen + 1 > utf8_len + MUSIC_LYRICS_MAX_LINES + 4) break;
            memcpy(scratch + scratch_used, cleaned, clen + 1);
            items[count].time_ms = (uint32_t)count;
            items[count].text = scratch + scratch_used;
            items[count].len = clen;
            scratch_used += clen + 1;
            ++count;
        }
    }

    if (count == 0) {
        lrc_free(items);
        lrc_free(scratch);
        lrc_free(utf8);
        return false;
    }

    if (timed) {
        /* Apply [offset:N]: positive shifts earlier, negative shifts later */
        for (size_t i = 0; i < count; ++i) {
            if (offset_ms > 0) {
                uint32_t shift = (uint32_t)offset_ms;
                items[i].time_ms = items[i].time_ms > shift ? (items[i].time_ms - shift) : 0u;
            } else if (offset_ms < 0) {
                uint32_t shift = (uint32_t)(-offset_ms);
                items[i].time_ms = (UINT32_MAX - items[i].time_ms < shift) ? UINT32_MAX : (items[i].time_ms + shift);
            }
        }
        /* Stable insertion sort by time_ms (preserves bilingual line ordering) */
        for (size_t i = 1; i < count; ++i) {
            raw_item_t key = items[i];
            size_t j = i;
            while (j > 0 && items[j - 1].time_ms > key.time_ms) {
                items[j] = items[j - 1];
                --j;
            }
            items[j] = key;
        }
    }

    /* Pack final deduplicated & same-timestamp-merged entries into compact PSRAM pool */
    size_t pool_cap = scratch_used + count * 2 + 16;
    char *pool = lrc_alloc(pool_cap);
    music_lyric_entry_t *entries = lrc_alloc(sizeof(music_lyric_entry_t) * count);
    if (!pool || !entries) {
        lrc_free(pool);
        lrc_free(entries);
        lrc_free(items);
        lrc_free(scratch);
        lrc_free(utf8);
        return false;
    }

    size_t out_count = 0;
    size_t pool_used = 0;
    bool any_non_empty = false;

    for (size_t i = 0; i < count; ) {
        uint32_t ts = items[i].time_ms;
        size_t j = i + 1;
        if (timed) {
            while (j < count && items[j].time_ms == ts) ++j;
        }

        char merged[MUSIC_LYRICS_LINE_MAX];
        size_t mlen = 0;
        merged[0] = 0;
        for (size_t k = i; k < j; ++k) {
            if (!items[k].len) continue;
            /* Skip exact duplicate lines at the same timestamp */
            if (mlen == items[k].len && !memcmp(merged, items[k].text, mlen)) continue;
            if (mlen > 0) {
                if (mlen + 1 >= sizeof(merged)) break;
                merged[mlen++] = '\n';
            }
            size_t copy = items[k].len;
            if (mlen + copy >= sizeof(merged)) copy = sizeof(merged) - 1 - mlen;
            if (copy > 0) {
                memcpy(merged + mlen, items[k].text, copy);
                mlen += copy;
            }
            merged[mlen] = 0;
        }

        /* Skip leading empty timestamps and collapse consecutive empty interludes */
        if (mlen == 0) {
            if (!any_non_empty) { i = j; continue; }
            if (out_count > 0 && entries[out_count - 1].text_len == 0) { i = j; continue; }
        } else {
            any_non_empty = true;
        }

        if (pool_used + mlen + 1 > pool_cap) break;
        entries[out_count].time_ms = ts;
        entries[out_count].text_offset = (uint32_t)pool_used;
        entries[out_count].text_len = (uint16_t)mlen;
        if (mlen > 0) memcpy(pool + pool_used, merged, mlen);
        pool[pool_used + mlen] = 0;
        pool_used += mlen + 1;
        ++out_count;
        i = j;
    }

    lrc_free(items);
    lrc_free(scratch);
    lrc_free(utf8);

    if (!any_non_empty || out_count == 0) {
        lrc_free(pool);
        lrc_free(entries);
        return false;
    }

    out->entries = entries;
    out->count = out_count;
    out->text_pool = pool;
    out->text_bytes = pool_used;
    out->timed = timed;
    return true;
}

int32_t music_lyrics_index_at(const music_lyrics_t *lyrics, uint32_t position_ms)
{
    if (!lyrics || !lyrics->entries || !lyrics->count) return -1;
    if (!lyrics->timed) return 0;
    if (position_ms < lyrics->entries[0].time_ms) return -1;

    size_t lo = 0, hi = lyrics->count;
    while (lo + 1 < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (lyrics->entries[mid].time_ms <= position_ms) lo = mid;
        else hi = mid;
    }
    return (int32_t)lo;
}

const char *music_lyrics_line_text(const music_lyrics_t *lyrics, size_t index)
{
    if (!lyrics || !lyrics->entries || !lyrics->text_pool || index >= lyrics->count) return "";
    return lyrics->text_pool + lyrics->entries[index].text_offset;
}

#ifndef MUSIC_LYRICS_HOST_TEST
static bool path_io_ready(const char *path, bool card)
{
    return storage_path_available(path) && (!card || storage_card_io_available());
}

static bool read_lrc_file(const char *path, bool card, uint8_t **out_buf, size_t *out_size)
{
    *out_buf = NULL;
    *out_size = 0;
    if (!path_io_ready(path, card)) return false;

    storage_lock();
    int fd = path_io_ready(path, card) ? open(path, O_RDONLY) : -1;
    struct stat st;
    bool st_ok = (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0);
    if (fd >= 0 && !st_ok) { close(fd); fd = -1; }
    storage_unlock();
    if (fd < 0) return false;

    size_t want = (size_t)st.st_size;
    if (want > MUSIC_LYRICS_MAX_BYTES) want = MUSIC_LYRICS_MAX_BYTES;
    uint8_t *buf = lrc_alloc(want);
    if (!buf) {
        storage_lock();
        close(fd);
        storage_unlock();
        return false;
    }

    size_t done = 0;
    bool ok = true;
    while (done < want) {
        size_t chunk = want - done;
        if (chunk > 4096u) chunk = 4096u;
        storage_lock();
        int got = path_io_ready(path, card) ? (int)read(fd, buf + done, chunk) : -1;
        storage_unlock();
        if (got < 0) { ok = false; break; }
        if (got == 0) break;
        done += (size_t)got;
    }

    storage_lock();
    close(fd);
    storage_unlock();

    if (!ok || done == 0) {
        lrc_free(buf);
        return false;
    }
    *out_buf = buf;
    *out_size = done;
    return true;
}

bool music_lyrics_load_for_track(music_lyrics_t *out, const char *audio_path)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!audio_path || !*audio_path) return false;

    const char *root = storage_path_root(audio_path);
    bool card = root && !strcmp(root, STORAGE_SD_ROOT);
    char lrc_path[STORAGE_PATH_MAX];
    uint8_t *raw = NULL;
    size_t raw_size = 0;

    if (music_lyrics_build_path(audio_path, lrc_path, sizeof(lrc_path), false))
        read_lrc_file(lrc_path, card, &raw, &raw_size);
    if (!raw && music_lyrics_build_path(audio_path, lrc_path, sizeof(lrc_path), true))
        read_lrc_file(lrc_path, card, &raw, &raw_size);
    if (!raw) return false;

    bool parsed = music_lyrics_parse(out, raw, raw_size);
    lrc_free(raw);
    return parsed;
}
#endif

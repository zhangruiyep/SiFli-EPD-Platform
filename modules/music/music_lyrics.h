#ifndef MUSIC_LYRICS_H
#define MUSIC_LYRICS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MUSIC_LYRICS_MAX_BYTES 65536u
#define MUSIC_LYRICS_MAX_LINES 512u
#define MUSIC_LYRICS_LINE_MAX  256u
#define MUSIC_LYRIC_WINDOW     5u

typedef struct {
    uint32_t time_ms;
    uint32_t text_offset;
    uint16_t text_len;
} music_lyric_entry_t;

typedef struct {
    music_lyric_entry_t *entries;
    size_t count;
    char *text_pool;
    size_t text_bytes;
    bool timed;
} music_lyrics_t;

void music_lyrics_free(music_lyrics_t *lyrics);
bool music_lyrics_build_path(const char *audio_path, char *out, size_t out_size, bool upper_ext);
bool music_lyrics_parse(music_lyrics_t *out, const uint8_t *raw, size_t size);
int32_t music_lyrics_index_at(const music_lyrics_t *lyrics, uint32_t position_ms);
const char *music_lyrics_line_text(const music_lyrics_t *lyrics, size_t index);

#ifndef MUSIC_LYRICS_HOST_TEST
bool music_lyrics_load_for_track(music_lyrics_t *out, const char *audio_path);
#endif

#endif

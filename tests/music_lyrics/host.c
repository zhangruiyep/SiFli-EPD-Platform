#include "music_lyrics.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed = 0;
#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        ++failed; \
    } \
} while (0)

static void test_path_builder(void)
{
    char out[128];
    CHECK(music_lyrics_build_path("/sdcard/Music/周杰伦 - 晴天.flac", out, sizeof(out), false));
    CHECK(!strcmp(out, "/sdcard/Music/周杰伦 - 晴天.lrc"));
    CHECK(music_lyrics_build_path("/sdcard/v1.0/track.mp3", out, sizeof(out), true));
    CHECK(!strcmp(out, "/sdcard/v1.0/track.LRC"));
    CHECK(!music_lyrics_build_path("/sdcard/v1.0/noext", out, sizeof(out), false));
    CHECK(!music_lyrics_build_path("", out, sizeof(out), false));
    CHECK(!music_lyrics_build_path("/sdcard/a.mp3", out, 6, false));
}

static void test_utf8_bom_multi_bilingual_offset(void)
{
    /* UTF-8 BOM + metadata + [offset:+500] + multi-timestamp chorus + enhanced inline tags + bilingual merge + interlude */
    const char body[] =
        "\xEF\xBB\xBF"
        "[ti:Test Song]\r\n"
        "[ar:Artist]\r\n"
        "[offset:500]\r\n"
        "[00:05.00][00:25.500]<00:05.00>Chorus <00:05.50>line\r\n"
        "[00:10.50]First line\r\n"
        "[00:10.50]第一句翻译\r\n"
        "[00:15:20]Colon fraction\r\n"
        "[00:20.00]\r\n"
        "[00:22.00]\r\n"
        "[00:30]Whole second\r\n";
    music_lyrics_t lrc;
    CHECK(music_lyrics_parse(&lrc, (const uint8_t *)body, sizeof(body) - 1));
    CHECK(lrc.timed);
    /* Expected sorted & offset(-500ms) entries:
     * 0: 4500ms  "Chorus line"
     * 1: 10000ms "First line\n第一句翻译"
     * 2: 14700ms "Colon fraction"
     * 3: 19500ms "" (collapsed interlude)
     * 4: 25000ms "Chorus line"
     * 5: 29500ms "Whole second"
     */
    CHECK(lrc.count == 6);
    CHECK(lrc.entries[0].time_ms == 4500);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 0), "Chorus line"));
    CHECK(lrc.entries[1].time_ms == 10000);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 1), "First line\n第一句翻译"));
    CHECK(lrc.entries[2].time_ms == 14700);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 2), "Colon fraction"));
    CHECK(lrc.entries[3].time_ms == 19500);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 3), ""));
    CHECK(lrc.entries[4].time_ms == 25000);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 4), "Chorus line"));
    CHECK(lrc.entries[5].time_ms == 29500);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 5), "Whole second"));

    CHECK(music_lyrics_index_at(&lrc, 0) == -1);
    CHECK(music_lyrics_index_at(&lrc, 4499) == -1);
    CHECK(music_lyrics_index_at(&lrc, 4500) == 0);
    CHECK(music_lyrics_index_at(&lrc, 9999) == 0);
    CHECK(music_lyrics_index_at(&lrc, 10000) == 1);
    CHECK(music_lyrics_index_at(&lrc, 19500) == 3);
    CHECK(music_lyrics_index_at(&lrc, 999999) == 5);
    music_lyrics_free(&lrc);
}

static void test_gbk_chinese(void)
{
    /* GBK bytes for "[00:01.00]晴天\n[00:04.25]刮风这天\n":
     * 晴=C7 E7, 天=CC EC, 刮=B9 CE, 风=B7 E7, 这=D5 E2, 天=CC EC
     */
    const uint8_t gbk[] = {
        '[','0','0',':','0','1','.','0','0',']', 0xC7, 0xE7, 0xCC, 0xEC, '\n',
        '[','0','0',':','0','4','.','2','5',']', 0xB9, 0xCE, 0xB7, 0xE7, 0xD5, 0xE2, 0xCC, 0xEC, '\n'
    };
    music_lyrics_t lrc;
    CHECK(music_lyrics_parse(&lrc, gbk, sizeof(gbk)));
    CHECK(lrc.timed);
    CHECK(lrc.count == 2);
    CHECK(lrc.entries[0].time_ms == 1000);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 0), "晴天"));
    CHECK(lrc.entries[1].time_ms == 4250);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 1), "刮风这天"));
    music_lyrics_free(&lrc);
}

static void test_utf16_le_and_be(void)
{
    /* UTF-16 LE BOM + "[00:02.50]你好" (你=0x4F60, 好=0x597D) */
    const uint8_t le[] = {
        0xFF, 0xFE,
        '[',0, '0',0, '0',0, ':',0, '0',0, '2',0, '.',0, '5',0, '0',0, ']',0,
        0x60, 0x4F, 0x7D, 0x59
    };
    music_lyrics_t lrc;
    CHECK(music_lyrics_parse(&lrc, le, sizeof(le)));
    CHECK(lrc.count == 1);
    CHECK(lrc.entries[0].time_ms == 2500);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 0), "你好"));
    music_lyrics_free(&lrc);

    /* UTF-16 BE BOM + "[00:03.00]世界" (世=0x4E16, 界=0x754C) */
    const uint8_t be[] = {
        0xFE, 0xFF,
        0,'[', 0,'0', 0,'0', 0,':', 0,'0', 0,'3', 0,'.', 0,'0', 0,'0', 0,']',
        0x4E, 0x16, 0x75, 0x4C
    };
    CHECK(music_lyrics_parse(&lrc, be, sizeof(be)));
    CHECK(lrc.count == 1);
    CHECK(lrc.entries[0].time_ms == 3000);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 0), "世界"));
    music_lyrics_free(&lrc);
}

static void test_untimed_and_empty(void)
{
    const char untimed[] = "[ti:Plain]\nFirst plain line\nSecond plain line\n";
    music_lyrics_t lrc;
    CHECK(music_lyrics_parse(&lrc, (const uint8_t *)untimed, sizeof(untimed) - 1));
    CHECK(!lrc.timed);
    CHECK(lrc.count == 2);
    CHECK(!strcmp(music_lyrics_line_text(&lrc, 0), "First plain line"));
    CHECK(music_lyrics_index_at(&lrc, 50000) == 0);
    music_lyrics_free(&lrc);

    const char only_tags[] = "[ti:Empty]\n[00:01.00]\n[00:02.00]   \n";
    CHECK(!music_lyrics_parse(&lrc, (const uint8_t *)only_tags, sizeof(only_tags) - 1));
}

int main(void)
{
    test_path_builder();
    test_utf8_bom_multi_bilingual_offset();
    test_gbk_chinese();
    test_utf16_le_and_be();
    test_untimed_and_empty();
    if (failed) {
        fprintf(stderr, "music_lyrics host test: %d failure(s)\n", failed);
        return 1;
    }
    printf("music_lyrics host test: ALL PASSED\n");
    return 0;
}

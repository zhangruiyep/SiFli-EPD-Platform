/* SPDX-License-Identifier: Apache-2.0 */
/* 通用小工具：时钟、URL 处理、字符串比较、重定向解析。 */
#include "musicol_internal.h"

unsigned long since_ms(rt_tick_t from)
{
    return (unsigned long)((uint64_t)(rt_tick_t)(rt_tick_get() - from) * 1000u / RT_TICK_PER_SECOND);
}

void url_set(musicol_url_t *url, const char *host, const char *path, uint16_t port)
{
    rt_snprintf(url->host, sizeof(url->host), "%s", host);
    rt_snprintf(url->path, sizeof(url->path), "%s", path);
    url->port = port;
}

bool url_from_location(musicol_url_t *url, const musicol_url_t *base,
                       const char *location)
{
    const char *authority = NULL, *path;
    size_t host_length;
    uint32_t port = 0;
    bool plain = false, explicit_port = false;

    if (!strncmp(location, "https://", 8)) authority = location + 8;
    else if (!strncmp(location, "http://", 7)) { authority = location + 7; plain = true; }
    else if (!strncmp(location, "//", 2))
    {
        authority = location + 2;
        plain = base->port == MUSICOL_PLAIN_PORT;
    }

    if (!authority)
    {
        /* A same-host absolute path is the only relative form we can rewrite. */
        if (location[0] != '/' || strlen(location) >= sizeof(url->path)) return false;
        rt_snprintf(url->host, sizeof(url->host), "%s", base->host);
        rt_snprintf(url->path, sizeof(url->path), "%s", location);
        url->port = base->port;
        return true;
    }

    path = strchr(authority, '/');
    host_length = path ? (size_t)(path - authority) : strlen(authority);
    const char *colon = memchr(authority, ':', host_length);
    if (colon)
    {
        for (const char *p = colon + 1; p < authority + host_length; ++p)
        {
            if (*p < '0' || *p > '9' || port > 65535u) return false;
            port = port * 10u + (uint32_t)(*p - '0');
        }
        if (port > 65535u) return false;
        host_length = (size_t)(colon - authority);
        explicit_port = true;
    }
    if (!host_length || host_length >= sizeof(url->host)) return false;

    memcpy(url->host, authority, host_length);
    url->host[host_length] = '\0';
    rt_snprintf(url->path, sizeof(url->path), "%s", path ? path : "/");
    if (explicit_port && port == 443u) url->port = MUSICOL_TLS_PORT;
    else if (explicit_port) url->port = (uint16_t)port;
    else url->port = plain ? MUSICOL_PLAIN_PORT : MUSICOL_TLS_PORT;
    /* Only the two well-known schemes are reachable: the transport decides
     * plaintext versus TLS from the port. */
    if (url->port != MUSICOL_TLS_PORT && url->port != MUSICOL_PLAIN_PORT) return false;
    return true;
}

/* UTF-8 encoding constants for the small decoder below. */
#define UTF8_LEAD2_PREFIX   0xC0u
#define UTF8_LEAD2_MASK     0xE0u
#define UTF8_LEAD3_PREFIX   0xE0u
#define UTF8_LEAD3_MASK     0xF0u
#define UTF8_LEAD4_PREFIX   0xF0u
#define UTF8_LEAD4_MASK     0xF8u
#define UTF8_CONT_PREFIX    0x80u
#define UTF8_CONT_MASK      0xC0u
#define UTF8_PAYLOAD_BITS   6u
#define UTF8_INVALID_CODE   0xFFFDu
/* C0 controls are not rendered by the label either, so treat them as missing. */
#define TEXT_PRINTABLE_MIN  0x20u

/* Decode one UTF-8 code point and advance *cursor. Invalid input consumes one
 * byte so the caller always makes progress. */
static uint32_t utf8_decode(const char **cursor)
{
    const unsigned char *bytes = (const unsigned char *)*cursor;
    uint32_t code = bytes[0];
    unsigned extra;

    if (code < UTF8_LEAD2_PREFIX)
    {
        *cursor += 1;
        return code;
    }
    if ((code & UTF8_LEAD2_MASK) == UTF8_LEAD2_PREFIX) { code &= ~UTF8_LEAD2_MASK; extra = 1; }
    else if ((code & UTF8_LEAD3_MASK) == UTF8_LEAD3_PREFIX) { code &= ~UTF8_LEAD3_MASK; extra = 2; }
    else if ((code & UTF8_LEAD4_MASK) == UTF8_LEAD4_PREFIX) { code &= ~UTF8_LEAD4_MASK; extra = 3; }
    else
    {
        *cursor += 1;
        return UTF8_INVALID_CODE;
    }
    for (unsigned index = 1; index <= extra; ++index)
    {
        if ((bytes[index] & UTF8_CONT_MASK) != UTF8_CONT_PREFIX)
        {
            *cursor += 1;
            return UTF8_INVALID_CODE;
        }
        code = (code << UTF8_PAYLOAD_BITS) | (bytes[index] & ~UTF8_CONT_MASK);
    }
    *cursor += extra + 1;
    return code;
}

void musicol_text_filter(char *text, size_t capacity, const char *source,
                         const lv_font_t *font)
{
    size_t used = 0;
    const char *cursor = source;

    if (!text || !source || !font || capacity == 0) return;
    while (*cursor && used + 1 < capacity)
    {
        const char *start = cursor;
        uint32_t code = utf8_decode(&cursor);
        size_t bytes = (size_t)(cursor - start);
        lv_font_glyph_dsc_t glyph;
        /* LVGL resolves the code point through the Emoji and Montserrat
         * fallbacks here; a miss means it would draw a placeholder box. */
        bool drawable = code >= TEXT_PRINTABLE_MIN &&
                        lv_font_get_glyph_dsc(font, &glyph, code, 0) &&
                        !glyph.is_placeholder;

        if (!drawable)
        {
            text[used++] = ' ';
            continue;
        }
        if (used + bytes >= capacity) break;
        memmove(text + used, start, bytes);
        used += bytes;
    }
    text[used] = '\0';
}

bool ci_equal(const char *a, const char *b)
{
    while (*a && *b)
    {
        char x = *a++;
        char y = *b++;
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return *a == *b;
}

bool resolve_redirect(const musicol_url_t *source, musicol_url_t *target)
{
    musicol_probe_t probe = {0};
    epd_http_stream_response_t response = {0};
    response.struct_size = sizeof(response);
    response.version = EPD_HTTP_STREAM_VERSION;
    probe.response = &response;

    static const epd_http_header_t headers[] = {
        {"Accept", "*/*"},
        /* The NetEase CDN rejects requests without a user agent. */
        {"User-Agent", "Mozilla/5.0"},
    };
    epd_http_stream_request_t request = {0};
    request.struct_size = sizeof(request);
    request.version = EPD_HTTP_STREAM_VERSION;
    request.host = source->host;
    request.port = source->port;
    request.path = source->path;
    request.method = "GET";
    request.headers = headers;
    request.header_count = sizeof(headers) / sizeof(headers[0]);
    request.connect_timeout_ms = 6000;
    request.first_data_timeout_ms = 8000;
    request.idle_timeout_ms = 8000;
    request.total_timeout_ms = 8000;
    request.cancelled = stream_cancelled;
    request.on_header = probe_header;
    request.on_body = probe_body;
    request.user = &probe;

    bool ok = epd_http_stream_perform(&request, &response);
    if (!ok || !probe.found) return false;
    if (!url_from_location(target, source, probe.location))
    {
        rt_kprintf("[musicol] redirect unsupported location=%s ms=%lu\n", probe.location,
                   musicol_ms());
        return false;
    }
    return true;
}

/* SPDX-License-Identifier: Apache-2.0 */
/* HTTP 请求构造：重定向探测回调与音频流请求。 */
#include "musicol_internal.h"

bool probe_header(void *user, const char *name, const char *value)
{
    musicol_probe_t *probe = user;
    if (probe->response->status < 300 || probe->response->status > 399) return true;
    if (probe->found || !ci_equal(name, "Location") || strlen(value) >= sizeof(probe->location))
        return true;
    strcpy(probe->location, value);
    probe->found = true;
    return true;
}

epd_http_stream_action_t probe_body(void *user, const unsigned char *data, size_t size,
                                    bool *valid_data)
{
    (void)user; (void)data; (void)size;
    *valid_data = false;
    /* The redirect body is not media: stop as soon as the headers are in. */
    return EPD_HTTP_STREAM_COMPLETE;
}

/* 首段请求同时完成两件事：响应头给出整曲长度，正文让 ring 里有了解码器 open
 * 所需的开头数据。支持 Range 的 CDN 回 206 + Content-Range（总长在斜杠后），
 * 忽略 Range 的回 200 + Content-Length（即总长）。 */
static bool head_header(void *user, const char *name, const char *value)
{
    musicol_stream_t *stream = user;
    int status = stream->response->status;

    if (status != 200 && status != 206)
    {
        rt_kprintf("[musicol] head reject status=%d name=%s ms=%lu\n", status, name,
                   musicol_ms());
        return false;
    }
    if (status == 206)
    {
        if (!ci_equal(name, "Content-Range")) return true;
        const char *slash = strchr(value, '/');
        if (!slash) return true;
        uint32_t total = 0;
        for (const char *p = slash + 1; *p >= '0' && *p <= '9'; ++p)
        {
            if (total > 100000000u) break;
            total = total * 10u + (uint32_t)(*p - '0');
        }
        if (total) stream->content_length = total;
        return true;
    }
    if (!ci_equal(name, "Content-Length")) return true;
    uint32_t length = 0;
    for (const char *p = value; *p >= '0' && *p <= '9'; ++p)
    {
        if (length > 100000000u) break;
        length = length * 10u + (uint32_t)(*p - '0');
    }
    if (length) stream->content_length = length;
    return true;
}

static epd_http_stream_action_t head_body(void *user, const unsigned char *data, size_t size,
                                          bool *valid_data)
{
    musicol_stream_t *stream = user;
    *valid_data = false;
    if (musicol_cancelled()) return EPD_HTTP_STREAM_CANCEL;
    if (stream->response->status != 200 && stream->response->status != 206)
        return EPD_HTTP_STREAM_COMPLETE;
    if (stream->content_length == 0) return EPD_HTTP_STREAM_COMPLETE;

    size_t offset = 0;
    while (offset < size && stream->received < MUSICOL_HEAD_BYTES)
    {
        size_t chunk = size - offset;
        size_t room = (size_t)(MUSICOL_HEAD_BYTES - stream->received);
        if (chunk > room) chunk = room;
        rt_size_t put = mp3_ring_buffer_put(data + offset, (int)chunk);
        /* ring 已满：首段到此为止，剩余部分交给 Range 续传，不能在这里等空间。 */
        if (put == 0) return EPD_HTTP_STREAM_COMPLETE;
        offset += put;
        stream->received += (uint32_t)put;
        *valid_data = true;
    }
    /* 200 响应会把整曲推过来：收够首段就断连，其余部分用 Range 续传。 */
    if (stream->received >= MUSICOL_HEAD_BYTES || stream->received >= stream->content_length)
        return EPD_HTTP_STREAM_COMPLETE;
    return EPD_HTTP_STREAM_CONTINUE;
}

/* Headers shared by both requests: Accept/UA plus an optional Range. Returns
 * the number of entries filled. */
static size_t request_headers(epd_http_header_t *headers, const char *range)
{
    size_t count = 0;

    headers[count].name = "Accept";
    headers[count].value = "audio/mpeg,*/*";
    ++count;
    headers[count].name = "User-Agent";
    headers[count].value = "Mozilla/5.0";
    ++count;
    if (range)
    {
        headers[count].name = "Range";
        headers[count].value = range;
        ++count;
    }
    return count;
}

/* Common request fields: bind the response to the stream and copy the URL,
 * method and headers. Timeouts and header/body callbacks are set by callers. */
static void request_init(epd_http_stream_request_t *request, const musicol_url_t *url,
                         musicol_stream_t *stream, epd_http_stream_response_t *response,
                         epd_http_header_t *headers, size_t header_count)
{
    memset(request, 0, sizeof(*request));
    response->struct_size = sizeof(*response);
    response->version = EPD_HTTP_STREAM_VERSION;
    stream->response = response;

    request->struct_size = sizeof(*request);
    request->version = EPD_HTTP_STREAM_VERSION;
    request->host = url->host;
    request->port = url->port;
    request->path = url->path;
    request->method = "GET";
    request->headers = headers;
    request->header_count = header_count;
    request->cancelled = stream_cancelled;
    request->user = stream;
}

bool fetch_head(const musicol_url_t *url, musicol_stream_t *stream,
                epd_http_stream_response_t *response)
{
    char range[32];
    epd_http_header_t headers[3];
    epd_http_stream_request_t request;

    rt_snprintf(range, sizeof(range), "bytes=0-%u", (unsigned)(MUSICOL_HEAD_BYTES - 1u));
    request_init(&request, url, stream, response, headers, request_headers(headers, range));
    request.connect_timeout_ms = 10000;
    request.first_data_timeout_ms = 15000;
    request.idle_timeout_ms = 15000;
    request.total_timeout_ms = 20000;
    request.on_header = head_header;
    request.on_body = head_body;

    bool ok = epd_http_stream_perform(&request, response);
    if (!ok || response->status != 200)
    {
        rt_kprintf("[musicol] head failed ok=%d status=%d stage=%s detail=%d body=%u ms=%lu\n",
                   ok, response->status, response->stage ? response->stage : "-",
                   response->detail, (unsigned)response->body_bytes, musicol_ms());
    }
    return ok && stream->content_length > 0 && stream->received > 0;
}

bool stream_url(const musicol_url_t *url, musicol_stream_t *stream,
                epd_http_stream_response_t *response)
{
    /* When resuming, ask for the remainder only: the ring already holds the
     * bytes up to stream->received and must not receive them twice. */
    char range[32];
    epd_http_header_t headers[3];
    const char *range_value = NULL;
    epd_http_stream_request_t request;

    if (stream->resuming)
    {
        rt_snprintf(range, sizeof(range), "bytes=%u-", (unsigned)stream->received);
        range_value = range;
    }
    request_init(&request, url, stream, response, headers,
                 request_headers(headers, range_value));
    request.connect_timeout_ms = 10000;
    request.first_data_timeout_ms = 15000;
    /* The peer (phone tethering) suspends its data path when its screen turns
     * off and stays silent for tens of seconds; a longer idle deadline lets the
     * body survive it, and a real drop is resumed with Range afterwards. */
    request.idle_timeout_ms = 60000;
    request.total_timeout_ms = 900000;
    request.on_header = stream_header;
    request.on_body = stream_body;

    bool ok = epd_http_stream_perform(&request, response);
    if (!ok || response->status != (stream->resuming ? 206 : 200))
    {
        rt_kprintf("[musicol] http failed ok=%d status=%d stage=%s detail=%d body=%u recv=%u"
                   " len=%u underruns=%u ms=%lu\n",
                   ok, response->status, response->stage ? response->stage : "-",
                   response->detail, (unsigned)response->body_bytes,
                   (unsigned)stream->received, (unsigned)stream->content_length,
                   (unsigned)stream->underruns, musicol_ms());
    }
    return ok;
}

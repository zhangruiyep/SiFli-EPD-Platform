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

bool stream_url(const musicol_url_t *url, musicol_stream_t *stream,
                epd_http_stream_response_t *response)
{
    /* When resuming, ask for the remainder only: the ring already holds the
     * bytes up to stream->received and must not receive them twice. */
    char range[32];
    epd_http_header_t headers[3] = {
        {"Accept", "audio/mpeg,*/*"},
        {"User-Agent", "Mozilla/5.0"},
        {NULL, NULL},
    };
    size_t header_count = 2;
    if (stream->resuming)
    {
        rt_snprintf(range, sizeof(range), "bytes=%u-", (unsigned)stream->received);
        headers[2].name = "Range";
        headers[2].value = range;
        header_count = 3;
    }
    response->struct_size = sizeof(*response);
    response->version = EPD_HTTP_STREAM_VERSION;
    stream->response = response;

    epd_http_stream_request_t request = {0};
    request.struct_size = sizeof(request);
    request.version = EPD_HTTP_STREAM_VERSION;
    request.host = url->host;
    request.port = url->port;
    request.path = url->path;
    request.method = "GET";
    request.headers = headers;
    request.header_count = header_count;
    request.connect_timeout_ms = 10000;
    request.first_data_timeout_ms = 15000;
    /* The peer (phone tethering) suspends its data path when its screen turns
     * off and stays silent for tens of seconds; a longer idle deadline lets the
     * body survive it, and a real drop is resumed with Range afterwards. */
    request.idle_timeout_ms = 60000;
    request.total_timeout_ms = 900000;
    request.cancelled = stream_cancelled;
    request.on_header = stream_header;
    request.on_body = stream_body;
    request.user = stream;

    rt_kprintf("[musicol] http start host=%s port=%u range=%s ms=%lu\n", url->host,
               (unsigned)url->port, stream->resuming ? range : "-", musicol_ms());
    bool ok = epd_http_stream_perform(&request, response);
    rt_kprintf("[musicol] http done ok=%d status=%d stage=%s detail=%d body=%u recv=%u len=%u"
               " underruns=%u ms=%lu\n",
               ok, response->status, response->stage ? response->stage : "-", response->detail,
               (unsigned)response->body_bytes, (unsigned)stream->received,
               (unsigned)stream->content_length, (unsigned)stream->underruns, musicol_ms());
    return ok;
}

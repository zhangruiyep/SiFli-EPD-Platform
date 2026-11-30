/* SPDX-License-Identifier: Apache-2.0 */
/* 音频流消费侧：响应头校验、取消条件与 ring 写入（含 pacing）。 */
#include "musicol_internal.h"

bool stream_header(void *user, const char *name, const char *value)
{
    musicol_stream_t *stream = user;
    /* A resume must be answered with 206; a 200 would resend the whole file and
     * duplicate everything already played into the ring. */
    int expected = stream->resuming ? 206 : 200;
    if (stream->response->status != expected)
    {
        rt_kprintf("[musicol] header reject status=%d expected=%d name=%s ms=%lu\n",
                   stream->response->status, expected, name, musicol_ms());
        return false;
    }
    if (ci_equal(name, "Content-Length") && !stream->resuming)
    {
        uint32_t length = 0;
        for (const char *p = value; *p >= '0' && *p <= '9'; ++p)
        {
            if (length > 100000000u) break;
            length = length * 10u + (uint32_t)(*p - '0');
        }
        stream->content_length = length;
        rt_kprintf("[musicol] header length=%u ms=%lu\n", (unsigned)length, musicol_ms());
    }
    return true;
}

bool stream_cancelled(void *user)
{
    (void)user;
    return musicol_cancelled();
}

epd_http_stream_action_t stream_body(void *user, const unsigned char *data,
                                     size_t size, bool *valid_data)
{
    musicol_stream_t *stream = user;
    *valid_data = false;
    if (!stream->first_tick)
    {
        stream->first_tick = rt_tick_get();
        rt_kprintf("[musicol] body first size=%u status=%d ms=%lu\n", (unsigned)size,
                   stream->response->status, musicol_ms());
    }
    if (musicol_cancelled()) return EPD_HTTP_STREAM_CANCEL;
    if (stream->response->status != (stream->resuming ? 206 : 200))
    {
        rt_kprintf("[musicol] body discarded status=%d size=%u ms=%lu\n",
                   stream->response->status, (unsigned)size, musicol_ms());
        musicol_error_set(MUSICOL_ERR_HTTP);
        return EPD_HTTP_STREAM_COMPLETE;
    }
    if (stream->content_length == 0)
    {
        musicol_error_set(MUSICOL_ERR_NO_LENGTH);
        return EPD_HTTP_STREAM_COMPLETE;
    }

    size_t offset = 0;
    while (offset < size)
    {
        if (musicol_cancelled()) return EPD_HTTP_STREAM_CANCEL;
        /* The ring must never be filled before the decoder runs, otherwise the
         * producer waits for space that nobody can free. Start on half a ring,
         * or on the final bytes when the whole body is smaller than that.
         * 这里只做记录并结束本次请求：解码器在 HTTP 回调里启动会落在
         * perform 的内存作用域内（owner 已被切走），SDK 侧取上下文/取内存
         * 会静默失败（2026-11-26 12:29 日志 error=5）。环里已有的字节保留，
         * worker 回到主循环后启动解码，再用 Range 续传剩余部分。 */
        if (!stream->started &&
            (mp3_ring_buffer_data_len() >= MUSICOL_PREBUFFER ||
             stream->received + (uint32_t)(size - offset) >= stream->content_length))
        {
            stream->want_start = true;
            return EPD_HTTP_STREAM_COMPLETE;
        }
        /* Consumption-driven pacing: once the decoder runs, the producer parks
         * at the high watermark and only resumes after the ring has drained to
         * the low watermark. While parked the socket is not read, so at most
         * one shallow slice stays in flight instead of a full ring. */
        if (stream->started && stream->pacing)
        {
            if (mp3_ring_buffer_data_len() > MUSICOL_LOW_WATER)
            {
                rt_thread_mdelay(10);
                continue;
            }
            stream->pacing = false;
        }
        if (stream->started && mp3_ring_buffer_data_len() >= MUSICOL_HIGH_WATER)
        {
            stream->pacing = true;
            rt_thread_mdelay(10);
            continue;
        }
        rt_size_t space = mp3_ring_buffer_space_len();
        if (space == 0)
        {
            /* Count underrun episodes, not the 10 ms polls inside one stall. */
            if (!stream->waiting)
            {
                stream->waiting = true;
                ++stream->underruns;
            }
            rt_thread_mdelay(10);
            continue;
        }
        size_t chunk = size - offset;
        if (chunk > space) chunk = space;
        rt_size_t put = mp3_ring_buffer_put(data + offset, (int)chunk);
        if (put == 0)
        {
            if (!stream->waiting)
            {
                stream->waiting = true;
                ++stream->underruns;
            }
            rt_thread_mdelay(10);
            continue;
        }
        stream->waiting = false;
        offset += put;
        stream->received += (uint32_t)put;
        *valid_data = true;
    }

    if (!stream->started &&
        (mp3_ring_buffer_data_len() >= MUSICOL_PREBUFFER ||
         stream->received >= stream->content_length))
    {
        stream->want_start = true;
        return EPD_HTTP_STREAM_COMPLETE;
    }
    return EPD_HTTP_STREAM_CONTINUE;
}

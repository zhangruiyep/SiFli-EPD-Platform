/* SPDX-License-Identifier: Apache-2.0 */
#include "mp3_ringbuffer.h"
#include "epd_memory.h"
#include "ipc/ringbuffer.h"

static struct rt_ringbuffer s_ring;
static rt_uint8_t *s_pool;
static volatile rt_bool_t s_eof;

int mp3_ring_buffer_init(void)
{
    if (!s_pool)
        s_pool = epd_app_alloc(MP3_RING_BUFFER_SIZE, EPD_APP_PSRAM);
    if (!s_pool)
        return -1;
    s_eof = RT_FALSE;
    rt_ringbuffer_init(&s_ring, s_pool, MP3_RING_BUFFER_SIZE);
    return 0;
}

void mp3_ring_buffer_reset(void)
{
    if (!s_pool)
        return;
    s_eof = RT_FALSE;
    rt_ringbuffer_reset(&s_ring);
}

rt_size_t mp3_ring_buffer_put(const rt_uint8_t *data, int length)
{
    if (!s_pool || !data || length <= 0)
        return 0;
    if (length > MP3_RING_BUFFER_SIZE)
        length = MP3_RING_BUFFER_SIZE;
    return rt_ringbuffer_put(&s_ring, data, (rt_uint16_t)length);
}

rt_size_t mp3_ring_buffer_get(rt_uint8_t *data, int length)
{
    if (!s_pool || !data || length <= 0)
        return 0;
    if (length > MP3_RING_BUFFER_SIZE)
        length = MP3_RING_BUFFER_SIZE;
    /* The decoder treats a 0-byte read as end of file, so wait for the
     * writer while the stream is still open instead of ending playback. */
    while (rt_ringbuffer_data_len(&s_ring) == 0 && !s_eof)
        rt_thread_mdelay(5);
    return rt_ringbuffer_get(&s_ring, data, (rt_uint16_t)length);
}

rt_size_t mp3_ring_buffer_data_len(void)
{
    return s_pool ? rt_ringbuffer_data_len(&s_ring) : 0;
}

rt_size_t mp3_ring_buffer_space_len(void)
{
    return s_pool ? rt_ringbuffer_space_len(&s_ring) : 0;
}

void mp3_ring_buffer_set_eof(int eof)
{
    s_eof = eof ? RT_TRUE : RT_FALSE;
}

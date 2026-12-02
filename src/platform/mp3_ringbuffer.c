/* SPDX-License-Identifier: Apache-2.0 */
#include "mp3_ringbuffer.h"
#include <string.h>
#include "epd_memory.h"
#include "ipc/ringbuffer.h"

static struct rt_ringbuffer s_ring;
static rt_uint8_t *s_pool;
static volatile rt_bool_t s_eof;
static rt_bool_t s_probe_mode;
static rt_uint32_t s_probe_pos;

/* 只读视图：从 ring 中已写入数据的 offset 处拷贝，不移动读指针、不阻塞，
 * 也不影响可用空间。长度超过当前可读数据时按实际数量截断。 */
rt_size_t mp3_ring_buffer_peek(rt_uint32_t offset, rt_uint8_t *dst, rt_size_t length)
{
    if (!s_pool || !dst || length == 0)
        return 0;

    rt_size_t avail = rt_ringbuffer_data_len(&s_ring);
    if (offset >= avail)
        return 0;
    if (length > avail - offset)
        length = avail - offset;

    rt_uint32_t size = (rt_uint32_t)s_ring.buffer_size;
    rt_uint32_t start = ((rt_uint32_t)s_ring.read_index + offset) % size;
    rt_uint32_t first = size - start;

    if (first > length)
        first = (rt_uint32_t)length;
    memcpy(dst, s_ring.rd_buffer_ptr + start, first);
    if (length > first)
        memcpy(dst + first, s_ring.rd_buffer_ptr, length - first);
    return length;
}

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
    if (s_probe_mode)
    {
        /* 探测阶段只读不消费：按 s_probe_pos 偏移 peek，探测结束后解码线程
         * 依然从 ring 起点读到 ID3 和首帧。peek 会把长度收敛到已有数据。 */
        if (s_probe_pos + (rt_uint32_t)length > (rt_uint32_t)MP3_RING_BUFFER_SIZE)
            length = (int)((rt_uint32_t)MP3_RING_BUFFER_SIZE - s_probe_pos);
        if (length <= 0)
            return 0;
        rt_uint32_t need = s_probe_pos + (rt_uint32_t)length;
        while (rt_ringbuffer_data_len(&s_ring) < need && !s_eof)
            rt_thread_mdelay(5);
        rt_size_t got = mp3_ring_buffer_peek(s_probe_pos, data, (rt_size_t)length);
        if (got == 0)
            return 0;
        s_probe_pos += (rt_uint32_t)got;
        return got;
    }
    /* The decoder treats a 0-byte read as end of file, so wait for the
     * writer while the stream is still open instead of ending playback. */
    while (rt_ringbuffer_data_len(&s_ring) == 0 && !s_eof)
        rt_thread_mdelay(5);
    return rt_ringbuffer_get(&s_ring, data, (rt_uint16_t)length);
}

void mp3_ring_buffer_probe_begin(void)
{
    s_probe_pos = 0;
    s_probe_mode = RT_TRUE;
}

void mp3_ring_buffer_probe_end(void)
{
    s_probe_mode = RT_FALSE;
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

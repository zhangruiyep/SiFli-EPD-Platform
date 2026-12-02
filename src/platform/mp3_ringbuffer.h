/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MP3_RINGBUFFER_H
#define MP3_RINGBUFFER_H

#include <rtthread.h>

/* Shared pool between the audio decoder (reader) and the streaming app
 * (writer). audio_mp3ctrl's ring-buffer mode reads it through
 * mp3_ring_buffer_get(); the application fills it with HTTP body bytes.
 * rt_ringbuffer keeps buffer_size in a signed 16-bit field, so the pool
 * cannot exceed 32767 bytes. */
#define MP3_RING_BUFFER_SIZE (32 * 1024 - 8)

/* Allocate the PSRAM pool on first use and reset it.
 * Returns 0 on success, -1 when the pool cannot be allocated. */
int mp3_ring_buffer_init(void);
void mp3_ring_buffer_reset(void);
rt_size_t mp3_ring_buffer_put(const rt_uint8_t *data, int length);
rt_size_t mp3_ring_buffer_get(rt_uint8_t *data, int length);

/* 只读视图：从已写入数据的 offset 处拷贝，不消费、不阻塞、不影响可用空间；
 * 长度超过可读数据时按实际数量截断。供探测/预读使用。 */
rt_size_t mp3_ring_buffer_peek(rt_uint32_t offset, rt_uint8_t *dst, rt_size_t length);

rt_size_t mp3_ring_buffer_data_len(void);
rt_size_t mp3_ring_buffer_space_len(void);

/* 探测会话：SDK 在 open 时会先读一段数据做 ID3/首帧探测，这段读取会消费
 * ring，导致解码线程从探测结束的位置开始、落在非帧边界上。会话开启后
 * mp3_ring_buffer_get() 内部改为按游标调用 mp3_ring_buffer_peek()，open 返回后
 * 关闭会话，解码线程仍从 ring 起点开始，由 find_sync 跳过 ID3。 */
void mp3_ring_buffer_probe_begin(void);
void mp3_ring_buffer_probe_end(void);

/* Tell the reader that no more bytes will arrive: mp3_ring_buffer_get()
 * returns 0 once the pool is drained instead of waiting for the writer.
 * Must be called before mp3ctrl_close() so the decoder thread can exit. */
void mp3_ring_buffer_set_eof(int eof);

#endif

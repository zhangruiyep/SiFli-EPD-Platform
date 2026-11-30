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
rt_size_t mp3_ring_buffer_data_len(void);
rt_size_t mp3_ring_buffer_space_len(void);

/* Tell the reader that no more bytes will arrive: mp3_ring_buffer_get()
 * returns 0 once the pool is drained instead of waiting for the writer.
 * Must be called before mp3ctrl_close() so the decoder thread can exit. */
void mp3_ring_buffer_set_eof(int eof);

#endif

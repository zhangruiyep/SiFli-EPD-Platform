/* SPDX-License-Identifier: Apache-2.0 */
/* 解码器控制：结束回调与 ring 模式下的起播。 */
#include "musicol_internal.h"

int decoder_event(audio_server_callback_cmt_t command, void *userdata, uint32_t reserved)
{
    (void)userdata;
    if (command == as_callback_cmd_play_to_end)
        musicol_play_end_set();
    else if (command == as_callback_cmd_user)
        musicol_position_update(reserved); /* reserved 为已播秒数，每秒回调一次 */
    return 0;
}

/* open 与 play 分开打印：mp3ctrl_open_ringbuffer 返回 NULL 时 SDK 内部有几个
 * 静默失败点（取回调上下文、取音频内存、ID3 解析），只有 h=%p 能区分是 open
 * 还是 play 失败；owner 记录调用点的内存归属，用来判断是不是在别人的作用域里。 */
bool start_playback(musicol_stream_t *stream)
{
    int played;

    if (stream->content_length == 0)
    {
        musicol_error_set(MUSICOL_ERR_NO_LENGTH);
        musicol_abort();
        return false;
    }
    /* open 内部的 ID3/首帧探测只 peek 不消费，解码线程仍从 ring 起点开始。 */
    mp3_ring_buffer_probe_begin();
    stream->ctrl = mp3ctrl_open_ringbuffer(AUDIO_TYPE_LOCAL_MUSIC, NULL,
                                           stream->content_length, decoder_event, NULL);
    mp3_ring_buffer_probe_end();
    rt_kprintf("[musicol] playback open h=%p len=%u buffered=%u owner=%lu ms=%lu\n",
               (void *)stream->ctrl, (unsigned)stream->content_length,
               (unsigned)mp3_ring_buffer_data_len(),
               (unsigned long)epd_memory_owner_current(), musicol_ms());
    if (!stream->ctrl)
    {
        musicol_error_set(MUSICOL_ERR_AUDIO);
        musicol_abort();
        return false;
    }
    played = mp3ctrl_play(stream->ctrl);
    rt_kprintf("[musicol] playback play ret=%d ms=%lu\n", played, musicol_ms());
    if (played != 0)
    {
        musicol_error_set(MUSICOL_ERR_AUDIO);
        musicol_abort();
        return false;
    }
    stream->started = true;
    musicol_state_set(MUSICOL_PLAYING);
    rt_kprintf("[musicol] playback start len=%u buffered=%u ms=%lu\n",
               (unsigned)stream->content_length, (unsigned)mp3_ring_buffer_data_len(),
               musicol_ms());
    return true;
}

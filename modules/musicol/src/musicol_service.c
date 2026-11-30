/* SPDX-License-Identifier: Apache-2.0 */
/* 播放服务：单线程持有全部播放状态，UI 只通过命令队列与快照交互。
 * 线程内的网络/解码调用保持同步；DNS 由 HTTP 核心在连接前解析一次。 */
#include "musicol_internal.h"

#define MUSICOL_COMMANDS 8

static epd_service_t *volatile s_service;
static rt_mq_t s_commands;
static bool s_ring_ready;

/* 服务线程只读 s_stop 之外的状态；s_stop 由 UI 线程置位以取消进行中的取流。 */
static volatile bool s_stop;
static volatile bool s_busy;
static volatile bool s_play_end;

static rt_tick_t s_clock_start;
static musicol_snapshot_t s_published = { .revision = 1u };
static musicol_snapshot_t s_working;

unsigned long musicol_ms(void)
{
    return since_ms(s_clock_start);
}

static void publish(int state, int error)
{
    bool changed = false;
    rt_base_t level = rt_hw_interrupt_disable();
    s_working.state = state;
    s_working.error = error;
    if (s_working.state != s_published.state || s_working.error != s_published.error)
    {
        s_working.revision = s_published.revision + 1u;
        s_published = s_working;
        changed = true;
    }
    rt_hw_interrupt_enable(level);
    if (changed && s_service) epd_service_ui_request(s_service, 0);
}

static int current_error(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    int error = s_working.error;
    rt_hw_interrupt_enable(level);
    return error;
}

void musicol_snapshot_get(musicol_snapshot_t *out)
{
    rt_base_t level = rt_hw_interrupt_disable();
    *out = s_published;
    rt_hw_interrupt_enable(level);
}

void musicol_state_set(int state)
{
    publish(state, current_error());
}

void musicol_error_set(int error)
{
    int state;
    rt_base_t level = rt_hw_interrupt_disable();
    state = s_working.state;
    rt_hw_interrupt_enable(level);
    publish(state, error);
}

void musicol_abort(void)
{
    s_stop = true;
}

void musicol_play_end_set(void)
{
    s_play_end = true;
}

bool musicol_cancelled(void)
{
    return s_stop || (s_service && epd_service_cancelled(s_service));
}

bool musicol_command(int command)
{
    if (command == MUSICOL_CMD_STOP)
    {
        /* Not queued: the streaming loop polls this flag, and queueing it
         * would only replay a stale stop after the next play. */
        s_stop = true;
        if (s_service) epd_service_wake(s_service);
        return true;
    }

    musicol_snapshot_t snapshot;
    musicol_snapshot_get(&snapshot);
    if (snapshot.state == MUSICOL_CONNECTING || snapshot.state == MUSICOL_PLAYING) return true;
    if (!s_commands || !s_service)
    {
        publish(MUSICOL_ERROR, MUSICOL_ERR_MEMORY);
        return false;
    }
    /* STOP 不入队，只置位 s_stop；这里必须先清掉上一轮的取消标志，否则服务
     * 取到这条 PLAY 时会把它当成已经被停止。 */
    s_stop = false;
    if (rt_mq_send(s_commands, &command, sizeof(command)) != RT_EOK) return false;
    /* Give the page immediate feedback; the service republishes CONNECTING
     * when it picks the command up. */
    publish(MUSICOL_CONNECTING, MUSICOL_ERR_NONE);
    epd_service_wake(s_service);
    return true;
}

/* A cached CDN URL is only good while it still serves the body: an expired
 * token answers 403/404 (or redirects elsewhere), and a peer that accepted the
 * connection but sends nothing yields no status at all. Both must fall back to
 * the outer link, whose 302 carries a freshly signed URL. */
static bool cdn_url_stale(const epd_http_stream_response_t *response, bool got_bytes)
{
    if (response->status == 0) return !got_bytes;
    return response->status < 200 || response->status >= 300;
}

static void play_track(void)
{
    musicol_stream_t stream = {0};
    epd_http_stream_response_t response = {0};

    /* 环形缓冲按需分配：background 应用在开机阶段就会被平台拉起，这里若在
     * run() 里初始化会白白常驻 32 KB。失败时保留标志，下次播放再试。 */
    if (!s_ring_ready) s_ring_ready = mp3_ring_buffer_init() == 0;
    if (!s_ring_ready)
    {
        rt_kprintf("[musicol] ring init failed ms=%lu\n", musicol_ms());
        publish(MUSICOL_ERROR, MUSICOL_ERR_MEMORY);
        return;
    }

    s_busy = true;
    s_stop = false;
    s_play_end = false;
    s_clock_start = rt_tick_get();
    mp3_ring_buffer_reset();
    publish(MUSICOL_CONNECTING, MUSICOL_ERR_NONE);

    /* 超时按真实时间计算：被饿死时 mdelay(100) 会一次睡过去很久，按次数计会
     * 把一分钟的等待报成几百毫秒。 */
    rt_tick_t wait_from = rt_tick_get();
    unsigned wait_iters = 0;

    while (!network_ready())
    {
        if (musicol_cancelled()) break;
        if (since_ms(wait_from) >= MUSICOL_WAIT_NETWORK_MS) break;
        rt_thread_mdelay(100);
        ++wait_iters;
    }
    {
        network_snapshot_t net = {0};

        network_snapshot(&net);
        rt_kprintf("[musicol] network ready=%d iters=%u wait=%lums src=%d ip=0x%08lx ms=%lu\n",
                   network_ready(), wait_iters, since_ms(wait_from), (int)net.source,
                   (unsigned long)net.address, musicol_ms());
    }

    if (musicol_cancelled())
    {
        /* 页面已离开，不再发起请求。 */
    }
    else if (!network_ready())
    {
        musicol_error_set(MUSICOL_ERR_NETWORK);
    }
    else
    {
        musicol_url_t source, cdn = {0};
        bool cdn_valid = false;

        url_set(&source, MUSICOL_PRIMARY_HOST, MUSICOL_PRIMARY_PATH, MUSICOL_PLAIN_PORT);

        /* Playback only starts once the body is flowing, so a connection that
         * stalls before that point is dropped and redone on a fresh socket
         * without losing audio. Once the decoder is running the body must not
         * restart from byte 0: the request is repeated for the remaining bytes
         * instead. */
        bool resolved = false;
        unsigned fresh = 0, resumes = 0;
        while (!musicol_cancelled())
        {
            bool resume = stream.started;
            if (resume)
            {
                if (resumes == MUSICOL_RESUMES) break;
                resumes++;
                rt_kprintf("[musicol] resume %u/%u at=%u len=%u ms=%lu\n", resumes,
                           MUSICOL_RESUMES, (unsigned)stream.received,
                           (unsigned)stream.content_length, musicol_ms());
            }
            else
            {
                if (fresh == MUSICOL_ATTEMPTS) break;
                fresh++;
                if (fresh > 1)
                {
                    rt_kprintf("[musicol] retry attempt=%u/%u ms=%lu\n", fresh, MUSICOL_ATTEMPTS,
                               musicol_ms());
                    /* A handle opened by the previous attempt owns a decoder
                     * thread that keeps reading the shared ring. It must be
                     * stopped before the ring is reused, otherwise two decoders
                     * split one byte stream. */
                    if (stream.ctrl)
                    {
                        mp3_ring_buffer_set_eof(1);
                        mp3ctrl_close(stream.ctrl);
                        stream.ctrl = NULL;
                    }
                    mp3_ring_buffer_reset();
                    memset(&stream, 0, sizeof(stream));
                    memset(&response, 0, sizeof(response));
                    musicol_error_set(MUSICOL_ERR_NONE);
                }
            }
            stream.resuming = resume;
            /* The outer link answers 302 with a short-lived CDN URL. Asking for
             * it again on every resume costs 0.2-1.4 s of silence, so the target
             * is kept for the rest of this track and dropped as soon as the CDN
             * stops serving it: the next round then runs the 302 again and gets
             * a fresh URL. */
            if (!cdn_valid && resolve_redirect(&source, &cdn))
            {
                resolved = true;
                cdn_valid = true;
            }
            if (cdn_valid)
            {
                uint32_t before = stream.received;
                stream_url(&cdn, &stream, &response);
                if (cdn_url_stale(&response, stream.received > before))
                {
                    rt_kprintf("[musicol] cdn url stale status=%d stage=%s detail=%d ms=%lu\n",
                               response.status, response.stage ? response.stage : "-",
                               response.detail, musicol_ms());
                    cdn_valid = false;
                }
            }
            if (musicol_cancelled()) break;
            /* 解码器只在 HTTP 回调之外启动：on_body 运行在 perform 的 work 作用域
             * 内，SDK 的音频线程创建与内存申请在该上下文里会静默失败。 */
            if (stream.want_start && !stream.started)
            {
                if (!start_playback(&stream)) break;
            }
            /* A complete body ends the loop; anything else that happened after
             * the decoder started is a stall and is resumed. */
            if (stream.started && stream.received >= stream.content_length) break;
        }
        stream.resuming = false;
        if (!musicol_cancelled() && current_error() == MUSICOL_ERR_NONE)
        {
            if (!resolved || !stream.started || stream.received < stream.content_length)
                musicol_error_set(MUSICOL_ERR_NETWORK);
        }

        if (stream.ctrl)
        {
            /* No more body bytes will arrive; let the decoder drain and stop. */
            mp3_ring_buffer_set_eof(1);
            for (int i = 0; i < MUSICOL_TAIL_WAIT_MS / 100 && !musicol_cancelled() && !s_play_end; ++i)
                rt_thread_mdelay(100);
            rt_kprintf("[musicol] tail done end=%d ring=%u ms=%lu\n", s_play_end,
                       (unsigned)mp3_ring_buffer_data_len(), musicol_ms());
            mp3ctrl_close(stream.ctrl);
            stream.ctrl = NULL;
        }
    }

    int error = current_error();
    s_busy = false;
    publish(error ? MUSICOL_ERROR : MUSICOL_IDLE, error);
    rt_kprintf("[musicol] play done state=%d error=%d ms=%lu\n",
               error ? MUSICOL_ERROR : MUSICOL_IDLE, error, musicol_ms());
}

static void run(epd_service_t *service)
{
    s_service = service;
    s_stop = false;
    s_busy = false;
    s_play_end = false;
    s_clock_start = rt_tick_get();
    publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);

    if (!s_commands)
        s_commands = rt_mq_create("musicol", sizeof(int), MUSICOL_COMMANDS, RT_IPC_FLAG_FIFO);
    rt_kprintf("[musicol] service start mq=%d ms=%lu\n", s_commands ? 1 : 0, musicol_ms());
    if (!s_commands) publish(MUSICOL_ERROR, MUSICOL_ERR_MEMORY);

    while (!epd_service_cancelled(service))
    {
        int command;
        if (s_commands && rt_mq_recv(s_commands, &command, sizeof(command), 0) == RT_EOK)
        {
            if (command == MUSICOL_CMD_PLAY && !s_busy)
            {
                /* 命令入队后、服务取出前页面已经离开（STOP 置位）：这条播放作废，
                 * 否则服务会在页面退出后照样开始取流。 */
                if (s_stop) publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);
                else play_track();
            }
            continue;
        }
        if (epd_service_cancelled(service)) break;
        epd_service_wait(service, RT_WAITING_FOREVER);
    }

    s_service = NULL;
    rt_kprintf("[musicol] service stop ms=%lu\n", musicol_ms());
}

static bool ui_process(epd_service_t *service, bool stopping)
{
    (void)service;
    if (stopping)
    {
        musicol_ui_retire();
        return true;
    }
    musicol_ui_update();
    return false;
}

const epd_background_t epd_app_background = {
    .run = run,
    .ui_process = ui_process,
    .stack_size = MUSICOL_STACK,
    .priority = MUSICOL_PRIO_NET,
};

void musicol_module_init(void)
{
    if (!s_commands)
        s_commands = rt_mq_create("musicol", sizeof(int), MUSICOL_COMMANDS, RT_IPC_FLAG_FIFO);
}

void musicol_module_cleanup(void)
{
    if (s_commands)
    {
        rt_mq_delete(s_commands);
        s_commands = NULL;
    }
}

MODULE_INIT_DEF(musicol_module_init)
MODULE_CLEANUP_DEF(musicol_module_cleanup)

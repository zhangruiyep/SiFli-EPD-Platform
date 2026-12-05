/* SPDX-License-Identifier: Apache-2.0 */
/* 播放服务：单线程持有全部播放状态，UI 只通过命令队列与快照交互。
 * 线程内的网络/解码调用保持同步；DNS 由 HTTP 核心在连接前解析一次。 */
#include "musicol_internal.h"

#include "platform/epd_system.h"

#define MUSICOL_COMMANDS 8
/* 歌单第 0 页等待上限：分页 worker 独立联网，服务线程只在起播/预取时等它。 */
#define MUSICOL_PLAYLIST_WAIT_MS 8000
/* Poll period of the play-queue wait: short enough to keep media buttons
 * responsive, long enough not to spin the service thread. */
#define MUSICOL_PLAYLIST_POLL_MS 20
/* 桌面小工具封面边长：桌面按 88/112 显示，发布 96 留一点采样余量。 */
#define MUSICOL_WIDGET_COVER 96u
/* 桌面小工具在 app.json 里声明的 widget id。 */
#define MUSICOL_WIDGET_ID "player"

static epd_service_t *volatile s_service;
/* 服务线程句柄：快照/封面/媒体会话只由它发布，UI 线程的命令入队不写文件。 */
static rt_thread_t s_thread;
static rt_mq_t s_commands;
static bool s_ring_ready;
/* 本曲 96x96 封面是否已成功发布；换曲时重算。 */
static bool s_cover_ready;
/* 当前播放实例编号，换曲时 +1，供媒体会话区分同一应用的多次播放。 */
static uint64_t s_media_item;
static bool s_media_published;

/* 服务线程只读 s_stop 之外的状态；s_stop 由 UI 线程置位以取消进行中的取流。 */
static volatile bool s_stop;
static volatile bool s_busy;
static volatile bool s_play_end;
/* 暂停标志同样由 UI 线程置位：取流循环在 HTTP 回调里自旋等待它变回 false。 */
static volatile bool s_pause;
/* 切歌不排队：UI 只写目标下标/步数并置 s_switch 取消当前流，服务在
 * play_track() 返回后统一处理，连续点击只保留最后一次。 */
static volatile bool s_switch;
/* 自然播完后指向下一首；置位时不发布 IDLE，由服务循环直接续播。 */
static volatile bool s_advance;
static volatile int s_pending_index = -1;
static volatile int s_pending_delta;
/* 当前歌单下标与已加载到 s_working.track 的下标。 */
static int s_index = -1;
static int s_loaded_index = -1;
/* 自动跳过：本轮已连续尝试的不可播放曲目数；整张歌单都试过一遍后置位
 * s_playlist_exhausted，由 UI 线程取走并返回列表页。 */
static int s_skip_tried;
static volatile bool s_playlist_exhausted;
/* 换歌单（用户输入了新 ID）：停播并把下标归零，旧曲目从快照里摘掉。 */
static volatile bool s_playlist_changed;
/* s_working.track 是否来自固定测试曲（队列为空时的兜底）；用于判断能否复用。 */
static bool s_loaded_fallback;

static rt_tick_t s_clock_start;
static musicol_snapshot_t s_published = { .revision = 1u };
static musicol_snapshot_t s_working;

unsigned long musicol_ms(void)
{
    return since_ms(s_clock_start);
}

static void copy_text(char *dst, size_t capacity, const char *src)
{
    if (!capacity) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= capacity) n = capacity - 1u;
    if (n) memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 把曲目封面最近邻缩成 96x96 的 L8 画布交给桌面。曲目封面是连续 stride=cover_px
 * 的灰度数据，桌面按自己的显示尺寸再缩放一次。 */
static bool widget_cover_publish(const musicol_track_t *track)
{
    if (!track || !track->cover_data || track->cover_px < 2u) return false;
    size_t bytes = (size_t)MUSICOL_WIDGET_COVER * MUSICOL_WIDGET_COVER;
    uint8_t *buf = epd_app_alloc(bytes, EPD_APP_PSRAM);
    if (!buf) return false;
    unsigned src = track->cover_px;
    for (unsigned y = 0; y < MUSICOL_WIDGET_COVER; ++y)
    {
        const uint8_t *row = track->cover_data + (size_t)(y * src / MUSICOL_WIDGET_COVER) * src;
        uint8_t *dst = buf + (size_t)y * MUSICOL_WIDGET_COVER;
        for (unsigned x = 0; x < MUSICOL_WIDGET_COVER; ++x)
            dst[x] = row[x * src / MUSICOL_WIDGET_COVER];
    }
    bool ok = epd_widget_publish_canvas("musicol", MUSICOL_WIDGET_ID, buf,
                                        MUSICOL_WIDGET_COVER, MUSICOL_WIDGET_COVER);
    epd_app_free(buf);
    return ok;
}

/* 换曲时重建封面：先清掉上一首的快照与画布，避免封面还没取到时显示旧图。 */
static void widget_cover_sync(void)
{
    if (!s_service || rt_thread_self() != s_thread) return;
    epd_widget_clear("musicol", MUSICOL_WIDGET_ID);
    s_cover_ready = widget_cover_publish(s_working.track);
}

/* 发布桌面小工具快照。2x1 只用画布，4x1 另取标题/歌手；播放状态由媒体会话
 * 决定按钮图标，这里不写状态文字。 */
static void widget_snapshot_sync(void)
{
    if (!s_service || rt_thread_self() != s_thread) return;
    epd_widget_snapshot_t ws;
    memset(&ws, 0, sizeof(ws));
    ws.tpl = EPD_WIDGET_TPL_MEDIA_LARGE;
    const musicol_track_t *track = s_working.track;
    if (track)
    {
        copy_text(ws.title, sizeof(ws.title), track->title);
        copy_text(ws.secondary, sizeof(ws.secondary), track->artist);
    }
    if (s_cover_ready && track && track->cover_px) ws.flags |= EPD_WIDGET_FLAG_HAS_THUMB;
    if (s_working.state == MUSICOL_PLAYING || s_working.state == MUSICOL_CONNECTING)
        ws.flags |= EPD_WIDGET_FLAG_PLAYING;
    epd_widget_publish("musicol", MUSICOL_WIDGET_ID, &ws);
}

/* 发布/撤销控制中心与桌面共用的媒体会话。空闲与出错时撤销，避免长期占用
 * 其它音乐应用的会话所有权。 */
static void media_sync(void)
{
    if (!s_service || rt_thread_self() != s_thread) return;
    const musicol_track_t *track = s_working.track;
    int state = s_working.state;
    bool active = track && (state == MUSICOL_CONNECTING || state == MUSICOL_PLAYING ||
                            state == MUSICOL_PAUSED);
    if (!active)
    {
        if (s_media_published)
        {
            epd_media_publish(s_service, NULL);
            s_media_published = false;
        }
        return;
    }
    epd_media_t media;
    memset(&media, 0, sizeof(media));
    copy_text(media.title, sizeof(media.title), track->title);
    copy_text(media.artist, sizeof(media.artist), track->artist);
    media.audio_type = AUDIO_TYPE_LOCAL_MUSIC;
    media.playing = state == MUSICOL_PLAYING || state == MUSICOL_CONNECTING;
    media.capabilities = EPD_MEDIA_CAN_PLAY | EPD_MEDIA_CAN_PAUSE | EPD_MEDIA_CAN_STOP |
                         (musicol_playlist_count() > 1 ?
                          (EPD_MEDIA_CAN_PREVIOUS | EPD_MEDIA_CAN_NEXT) : 0);
    if (epd_media_publish_state(s_service, &media, s_media_item, state == MUSICOL_PAUSED))
        s_media_published = true;
}

/* 状态/曲目变化后统一刷新桌面快照与媒体会话；只允许服务线程执行。 */
static void sync_outputs(void)
{
    widget_snapshot_sync();
    media_sync();
}

/* 桌面/控制中心按钮：poll 成功即拿到服务的 sleep hold，命令交给既有命令通道后
 * 立刻归还（播放本身不持有该 hold）。 */
static bool media_pump(void)
{
    epd_media_command_t command;
    bool any = false;
    while (s_service && epd_media_poll(s_service, &command))
    {
        any = true;
        switch (command)
        {
        case EPD_MEDIA_PREVIOUS: musicol_command_prev(); break;
        case EPD_MEDIA_NEXT: musicol_command_next(); break;
        case EPD_MEDIA_PAUSE: musicol_command(MUSICOL_CMD_PAUSE); break;
        case EPD_MEDIA_PLAY:
            musicol_command(s_working.state == MUSICOL_PAUSED ? MUSICOL_CMD_RESUME :
                                                                 MUSICOL_CMD_PLAY);
            break;
        case EPD_MEDIA_STOP: musicol_command(MUSICOL_CMD_STOP); break;
        default: break;
        }
        epd_service_sleep_release(s_service);
    }
    return any;
}

/* 供 HTTP 取流回调调用：播放阻塞在引擎里时仍能接收桌面按钮命令。 */
void musicol_media_poll(void)
{
    (void)media_pump();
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
    if (changed) sync_outputs();
}

/* 强制发布一次：即使 state/error 没变也要让 UI 看到新的曲目/歌词位置。 */
static void publish_now(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    s_working.revision = s_published.revision + 1u;
    s_published = s_working;
    rt_hw_interrupt_enable(level);
    if (s_service) epd_service_ui_request(s_service, 0);
    sync_outputs();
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
    /* 切歌与停止都要求当前取流尽快在块边界退出。 */
    return s_stop || s_switch || (s_service && epd_service_cancelled(s_service));
}

bool musicol_paused(void)
{
    return s_pause;
}

static int playlist_count(void)
{
    return musicol_playlist_count();
}

static const char *current_song_id(void)
{
    const char *id = musicol_playlist_song_id(s_working.song_index);
    return id ? id : MUSICOL_SONG_ID;
}

/* The page worker loads the play queue asynchronously. Keep draining media
 * commands while waiting: blocking here would leave the desktop widget buttons
 * unresponsive for up to MUSICOL_PLAYLIST_WAIT_MS. */
static void playlist_wait(void)
{
    unsigned long start = musicol_ms();

    while (!musicol_cancelled())
    {
        int status = MUSICOL_PLAYLIST_IDLE;

        if (playlist_count() > 0) return;
        (void)musicol_page_get(&status);
        if (status == MUSICOL_PLAYLIST_FAILED) return;
        if (musicol_ms() - start >= MUSICOL_PLAYLIST_WAIT_MS) return;
        (void)media_pump();
        rt_thread_mdelay(MUSICOL_PLAYLIST_POLL_MS);
    }
}

/* R6：起播前按当前下标取曲目/歌词/封面；队列为空时退回固定测试曲，
 * 保证不联网也能验证播放链路。切歌只重取当前曲的元数据，队列本身复用。 */
static void prefetch_metadata(void)
{
    int count = playlist_count();
    if (count <= 0)
    {
        /* 展示页由 worker 加载，这里只需要第 0 页带回的完整 trackIds。
         * 一次取满一页，列表页打开时可直接复用已发布的数据。 */
        musicol_page_request(0, MUSICOL_LIST_ROWS_MAX);
        playlist_wait();
        count = playlist_count();
    }

    int index = 0;
    if (count > 0)
    {
        if (s_index < 0 || s_index >= count) s_index = 0;
        index = s_index;
    }
    else
    {
        s_index = 0;
    }

    const char *song_id = count > 0 ? musicol_playlist_song_id(index) : NULL;
    bool fallback = song_id == NULL;
    if (!s_working.track || s_loaded_index != index || s_loaded_fallback != fallback)
    {
        s_working.track = musicol_track_load(fallback ? MUSICOL_SONG_ID : song_id,
                                             epd_ui_px(MUSICOL_COVER_DESIGN_PX));
        s_loaded_index = index;
        s_loaded_fallback = fallback;
        /* 新曲目对应新的媒体实例，并重建桌面封面。 */
        s_media_item++;
        widget_cover_sync();
    }
    s_working.song_index = index;
    s_working.position_s = 0;
    s_working.lyric_line = -1;
    publish_now();
}

/* 解码回调每秒上报已播秒数。只有歌词行变化时才发布快照，避免每秒整屏重绘。 */
void musicol_position_update(uint32_t seconds)
{
    int line = -1;
    rt_base_t level = rt_hw_interrupt_disable();
    const musicol_track_t *track = s_working.track;
    if (track && track->lyric_count)
    {
        uint32_t ms = seconds * 1000u;
        for (unsigned i = 0; i < track->lyric_count; ++i)
        {
            if (track->lyric[i].ms > ms) break;
            line = (int)i;
        }
    }
    bool changed = line != s_working.lyric_line;
    s_working.position_s = seconds;
    if (changed)
    {
        s_working.lyric_line = line;
        s_working.revision = s_published.revision + 1u;
        s_published = s_working;
    }
    rt_hw_interrupt_enable(level);
    if (changed && s_service) epd_service_ui_request(s_service, 0);
}

/* 切歌请求：不排队，只更新目标并取消当前流。STOP 会清掉未处理的切歌。 */
static bool request_switch(int index, int delta)
{
    if (!s_commands || !s_service) return false;
    rt_base_t level = rt_hw_interrupt_disable();
    if (index >= 0)
    {
        s_pending_index = index;
        s_pending_delta = 0;
    }
    else
    {
        s_pending_delta += delta;
    }
    s_switch = true;
    s_stop = true;
    s_pause = false;
    /* 用户主动切歌，结束上一轮的自动跳过计数。 */
    s_skip_tried = 0;
    s_playlist_exhausted = false;
    rt_hw_interrupt_enable(level);
    epd_service_wake(s_service);
    return true;
}

bool musicol_command_play_index(int index)
{
    return request_switch(index < 0 ? 0 : index, 0);
}

bool musicol_command_prev(void)
{
    return request_switch(-1, -1);
}

bool musicol_command_next(void)
{
    return request_switch(-1, 1);
}

void musicol_command_playlist_changed(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    s_stop = true;
    s_switch = false;
    s_pending_index = -1;
    s_pending_delta = 0;
    s_skip_tried = 0;
    s_playlist_exhausted = false;
    s_playlist_changed = true;
    rt_hw_interrupt_enable(level);
    if (s_service) epd_service_wake(s_service);
}

epd_service_t *musicol_service_handle(void)
{
    return s_service;
}

bool musicol_command(int command)
{
    if (command == MUSICOL_CMD_STOP)
    {
        /* Not queued: the streaming loop polls this flag, and queueing it
         * would only replay a stale stop after the next play. */
        rt_base_t level = rt_hw_interrupt_disable();
        s_pause = false;
        s_stop = true;
        s_switch = false;
        s_pending_index = -1;
        s_pending_delta = 0;
        s_skip_tried = 0;
        s_playlist_exhausted = false;
        rt_hw_interrupt_enable(level);
        if (s_service) epd_service_wake(s_service);
        return true;
    }
    /* 暂停/恢复只改标志：取流阻塞在 HTTP 回调里，只能由回调自己观察到变化。
     * 不排队是因为它们必须在取流进行中就生效，不能等这一轮请求结束。 */
    if (command == MUSICOL_CMD_PAUSE)
    {
        s_pause = true;
        if (s_service) epd_service_wake(s_service);
        return true;
    }
    if (command == MUSICOL_CMD_RESUME)
    {
        s_pause = false;
        if (s_service) epd_service_wake(s_service);
        return true;
    }

    if (command == MUSICOL_CMD_PLAY)
    {
        musicol_snapshot_t snapshot;
        musicol_snapshot_get(&snapshot);
        if (snapshot.state == MUSICOL_CONNECTING || snapshot.state == MUSICOL_PLAYING) return true;
    }
    if (!s_commands || !s_service)
    {
        publish(MUSICOL_ERROR, MUSICOL_ERR_MEMORY);
        return false;
    }
    /* STOP 不入队，只置位 s_stop；PLAY 入队前必须先清掉上一轮的取消标志，
     * 否则服务取到这条 PLAY 时会把它当成已经被停止。未处理的切歌也一并丢弃。 */
    rt_base_t level = rt_hw_interrupt_disable();
    if (command == MUSICOL_CMD_PLAY)
    {
        s_stop = false;
        s_pause = false;
        s_switch = false;
        s_pending_index = -1;
        s_pending_delta = 0;
        s_skip_tried = 0;
        s_playlist_exhausted = false;
    }
    else if ((command == MUSICOL_CMD_LOAD_PLAYLIST || command == MUSICOL_CMD_PREPARE) && !s_busy)
    {
        /* 列表页重试与播放页预取只清停止位：不能顺带恢复暂停，也不能丢掉待处理的切歌。 */
        s_stop = false;
    }
    rt_hw_interrupt_enable(level);
    if (rt_mq_send(s_commands, &command, sizeof(command)) != RT_EOK) return false;
    if (command == MUSICOL_CMD_PLAY)
    {
        /* Give the page immediate feedback; the service republishes CONNECTING
         * when it picks the command up. */
        publish(MUSICOL_CONNECTING, MUSICOL_ERR_NONE);
    }
    epd_service_wake(s_service);
    return true;
}

/* 一次性取走“整张歌单都不可播放”的标志；UI 线程据此回到列表页。 */
bool musicol_playlist_exhausted_take(void)
{
    if (!s_playlist_exhausted) return false;
    rt_base_t level = rt_hw_interrupt_disable();
    bool taken = s_playlist_exhausted;
    s_playlist_exhausted = false;
    rt_hw_interrupt_enable(level);
    return taken;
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

/* 失败归类：额度不足与传输错误分开，UI 才能给出不同提示。HTTP 核心把
 * rt_malloc 失败记成 -RT_ENOMEM，连 stage 都已写好时 status 仍为 0。 */
static int failure_error(const epd_http_stream_response_t *response)
{
    if (response->detail == -RT_ENOMEM) return MUSICOL_ERR_MEMORY;
    if (response->status != 0) return MUSICOL_ERR_HTTP;
    return MUSICOL_ERR_NETWORK;
}

/* 服务线程取一次切歌目标并清掉取消位；歌单为空/未加载时返回 -1。 */
static int take_pending_switch(void)
{
    int target = -1;
    rt_base_t level = rt_hw_interrupt_disable();
    if (s_switch)
    {
        int count = playlist_count();
        if (count > 0)
        {
            int base = s_index >= 0 ? s_index : 0;
            target = s_pending_index >= 0 ? s_pending_index : base + s_pending_delta;
            target %= count;
            if (target < 0) target += count;
        }
        s_switch = false;
        s_stop = false;
        s_pending_index = -1;
        s_pending_delta = 0;
    }
    rt_hw_interrupt_enable(level);
    return target;
}

static void play_track(void)
{
    musicol_stream_t stream = {0};
    epd_http_stream_response_t response = {0};
    /* 服务端以 3xx/4xx 明确拒绝这首歌（例如外链 302 指向自身、CDN 对过期
     * token 回 403）时置位：从未出声的这类曲目按歌单顺序逐首跳过。 */
    bool unplayable = false;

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
    s_pause = false;
    s_clock_start = rt_tick_get();
    mp3_ring_buffer_reset();
    publish(MUSICOL_CONNECTING, MUSICOL_ERR_NONE);

    /* 超时按真实时间计算：被饿死时 mdelay(100) 会一次睡过去很久，按次数计会
     * 把一分钟的等待报成几百毫秒。 */
    rt_tick_t wait_from = rt_tick_get();

    while (!network_ready())
    {
        media_pump();
        if (musicol_cancelled()) break;
        if (since_ms(wait_from) >= MUSICOL_WAIT_NETWORK_MS) break;
        rt_thread_mdelay(100);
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
        prefetch_metadata();

        musicol_url_t source, cdn = {0};
        bool cdn_valid = false, head_ok = false;

        char path[MUSICOL_PATH_MAX];
        rt_snprintf(path, sizeof(path), MUSICOL_OUTER_PATH_FMT, current_song_id());
        url_set(&source, MUSICOL_PRIMARY_HOST, path, MUSICOL_PLAIN_PORT);

        /* 起播顺序固定为：302 解析 → 首段（长度 + ring 开头数据）→ 开解码器
         * → Range 续传到曲尾。解码器只能在 HTTP 回调之外启动，而 open 又要读
         * ring 里的 ID3/首帧，所以不能把它挪到任何请求之前；首段已经把这两件
         * 事合并成一次连接，起播点不再靠「半环预缓冲后主动断连」达成。 */
        unsigned fresh = 0;
        while (!musicol_cancelled())
        {
            media_pump();
            if (fresh == MUSICOL_ATTEMPTS) break;
            fresh++;
            /* The outer link answers 302 with a short-lived CDN URL. Asking for
             * it again on every resume costs 0.2-1.4 s of silence, so the target
             * is kept for the rest of this track and dropped as soon as the CDN
             * stops serving it: the next round then runs the 302 again and gets
             * a fresh URL. */
            if (!cdn_valid) cdn_valid = resolve_redirect(&source, &cdn);
            if (!cdn_valid)
            {
                rt_kprintf("[musicol] redirect failed attempt=%u/%u ms=%lu\n", fresh,
                           MUSICOL_ATTEMPTS, musicol_ms());
                /* 解析失败分不清是网络还是曲目问题，按网络错误处理，不跳歌。 */
                unplayable = false;
                continue;
            }
            uint32_t before = stream.received;
            head_ok = fetch_head(&cdn, &stream, &response);
            if (!head_ok || cdn_url_stale(&response, stream.received > before))
            {
                rt_kprintf("[musicol] head unusable attempt=%u/%u status=%d ms=%lu\n", fresh,
                           MUSICOL_ATTEMPTS, response.status, musicol_ms());
                unplayable = response.status >= 300 && response.status < 500;
                cdn_valid = false;
                /* 重试前丢掉这半截数据，避免 ring 里残留上一次的字节。 */
                mp3_ring_buffer_reset();
                memset(&stream, 0, sizeof(stream));
                memset(&response, 0, sizeof(response));
                continue;
            }
            /* 首段已经可用：ring 里已有开头数据，立刻去开解码器，不再重试。 */
            unplayable = false;
            break;
        }

        if (head_ok && !musicol_cancelled())
        {
            /* 主请求从首段末尾续传；解码器此时才启动，ring 里已有开头数据。 */
            stream.resuming = true;
            if (!start_playback(&stream)) head_ok = false;
            else s_skip_tried = 0; /* 这首能播，自动跳过计数清零。 */
        }

        unsigned resumes = 0;
        while (head_ok && !musicol_cancelled() && stream.received < stream.content_length)
        {
            media_pump();
            if (resumes == MUSICOL_RESUMES) break;
            /* 暂停断连后不再立刻重发 Range：等 UI 恢复，避免白连。此时解码器
             * 停住，ring 保持原样，恢复后先放完 ring 里的字节再从 received 续传。 */
            if (musicol_paused())
            {
                musicol_state_set(MUSICOL_PAUSED);
                if (!stream.paused)
                {
                    stream.paused = true;
                    mp3ctrl_pause(stream.ctrl);
                }
                while (musicol_paused() && !musicol_cancelled())
                {
                    /* 暂停自旋里也要响应桌面按钮：PLAY 会把暂停标志清掉。 */
                    media_pump();
                    if (!musicol_paused() || musicol_cancelled()) break;
                    rt_thread_mdelay(50);
                }
                if (musicol_cancelled()) break;
                stream.paused = false;
                mp3ctrl_resume(stream.ctrl);
                musicol_state_set(MUSICOL_PLAYING);
            }
            resumes++;
            uint32_t before = stream.received;
            stream_url(&cdn, &stream, &response);
            if (musicol_cancelled()) break;
            if (cdn_url_stale(&response, stream.received > before))
            {
                rt_kprintf("[musicol] cdn url stale status=%d stage=%s detail=%d ms=%lu\n",
                           response.status, response.stage ? response.stage : "-",
                           response.detail, musicol_ms());
                cdn_valid = false;
                if (!resolve_redirect(&source, &cdn)) break;
                cdn_valid = true;
            }
        }
        stream.resuming = false;
        if (!musicol_cancelled() && current_error() == MUSICOL_ERR_NONE &&
            (!head_ok || !stream.started || stream.received < stream.content_length))
            musicol_error_set(failure_error(&response));

        if (stream.ctrl)
        {
            /* No more body bytes will arrive; let the decoder drain and stop.
             * 暂停期间不推进倒计时，否则一暂停就被当成尾部放完。 */
            mp3_ring_buffer_set_eof(1);
            unsigned waited = 0;
            while (waited < MUSICOL_TAIL_WAIT_MS / 100 && !musicol_cancelled() && !s_play_end)
            {
                media_pump();
                if (musicol_paused())
                {
                    if (!stream.paused)
                    {
                        stream.paused = true;
                        mp3ctrl_pause(stream.ctrl);
                        musicol_state_set(MUSICOL_PAUSED);
                    }
                    rt_thread_mdelay(100);
                    continue;
                }
                if (stream.paused)
                {
                    stream.paused = false;
                    mp3ctrl_resume(stream.ctrl);
                    musicol_state_set(MUSICOL_PLAYING);
                }
                rt_thread_mdelay(100);
                ++waited;
            }
            mp3ctrl_close(stream.ctrl);
            stream.ctrl = NULL;
        }
    }

    int error = current_error();
    /* 自然播完且歌单不止一首时直接续播：不发布 IDLE，避免播放页闪回空闲态。
     * 出错、被停止或正在切歌都不自动续播，防止失败连跳。 */
    bool advance = error == MUSICOL_ERR_NONE && s_play_end && !musicol_cancelled() &&
                   playlist_count() > 1;
    /* 从未出声且服务端以 3xx/4xx 拒绝：这首不可播放，按歌单顺序换下一首。
     * 不做“连续 N 首”提前放弃，一直试到整张歌单都试过一遍才回列表。 */
    bool skip = !stream.started && unplayable && !musicol_cancelled() &&
                playlist_count() > 0;
    s_busy = false;
    if (skip)
    {
        ++s_skip_tried;
        if (s_skip_tried < playlist_count())
        {
            s_advance = true;
        }
        else
        {
            /* 整张歌单都不可播放：发布空闲态，UI 取走标志后打开列表页。 */
            s_skip_tried = 0;
            s_playlist_exhausted = true;
            publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);
            rt_kprintf("[musicol] playlist exhausted count=%d ms=%lu\n",
                       playlist_count(), musicol_ms());
        }
    }
    else if (advance)
    {
        s_advance = true;
    }
    else if (!s_switch)
    {
        publish(error ? MUSICOL_ERROR : MUSICOL_IDLE, error);
    }
    rt_kprintf("[musicol] play done state=%d error=%d index=%d advance=%d skip=%d tried=%d ms=%lu\n",
               error ? MUSICOL_ERROR : MUSICOL_IDLE, error, s_index, advance, skip,
               s_skip_tried, musicol_ms());
}

static void run(epd_service_t *service)
{
    s_service = service;
    s_thread = rt_thread_self();
    s_stop = false;
    s_busy = false;
    s_play_end = false;
    s_pause = false;
    s_switch = false;
    s_advance = false;
    s_pending_index = -1;
    s_pending_delta = 0;
    s_skip_tried = 0;
    s_playlist_exhausted = false;
    s_clock_start = rt_tick_get();
    publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);

    if (!s_commands)
        s_commands = rt_mq_create("musicol", sizeof(int), MUSICOL_COMMANDS, RT_IPC_FLAG_FIFO);
    rt_kprintf("[musicol] service start mq=%d ms=%lu\n", s_commands ? 1 : 0, musicol_ms());
    if (!s_commands) publish(MUSICOL_ERROR, MUSICOL_ERR_MEMORY);

    while (!epd_service_cancelled(service))
    {
        if (!s_busy && s_playlist_changed)
        {
            /* 新歌单已生效：旧曲目与下标全部作废，回到空闲等用户重新选曲。 */
            s_playlist_changed = false;
            s_index = -1;
            s_loaded_index = -1;
            s_loaded_fallback = false;
            s_working.track = NULL;
            s_working.song_index = 0;
            s_working.position_s = 0;
            s_working.lyric_line = -1;
            publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);
            continue;
        }
        if (!s_busy && s_switch)
        {
            int target = take_pending_switch();
            if (target >= 0)
            {
                s_index = target;
                play_track();
            }
            else
            {
                publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);
            }
            continue;
        }
        if (!s_busy && s_advance)
        {
            s_advance = false;
            int count = playlist_count();
            if (s_stop || count <= 1)
            {
                publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);
            }
            else
            {
                s_index = (s_index + 1) % count;
                play_track();
            }
            continue;
        }
        /* 桌面/控制中心的播放控制：取到命令就交给下面的命令通道处理。 */
        if (media_pump()) continue;
        int command;
        if (s_commands && rt_mq_recv(s_commands, &command, sizeof(command), 0) == RT_EOK)
        {
            if (command == MUSICOL_CMD_SAVE_CONFIG)
            {
                /* Playlist config was snapshotted on the UI thread; write it
                 * here so flash access never runs inside a click handler. */
                (void)musicol_config_flush();
            }
            else if (command == MUSICOL_CMD_PLAY && !s_busy)
            {
                /* 命令入队后、服务取出前页面已经离开（STOP 置位）：这条播放作废，
                 * 否则服务会在页面退出后照样开始取流。 */
                if (s_stop) publish(MUSICOL_IDLE, MUSICOL_ERR_NONE);
                else play_track();
            }
            else if (command == MUSICOL_CMD_LOAD_PLAYLIST && !s_busy)
            {
                /* 列表页重试：worker 失败后由状态条点击触发，只保证第 0 页
                 * 与播放队列可用；展示页内容由列表页自己的请求填充。 */
                if (!s_stop)
                {
                    if (playlist_count() <= 0)
                    {
                        musicol_page_request(0, MUSICOL_LIST_ROWS_MAX);
                        playlist_wait();
                    }
                    int count = playlist_count();
                    if (count > 0 && (s_index < 0 || s_index >= count)) s_index = 0;
                    s_working.song_index = count > 0 ? s_index : 0;
                    publish_now();
                }
            }
            else if (command == MUSICOL_CMD_PREPARE && !s_busy)
            {
                /* 进入播放页先取歌单、曲目、歌词与封面并发布快照，状态保持空闲
                 * 不取流。用户点播放时 play_track 复用同一份曲目信息，直接进入
                 * 302 解析与首段请求，省掉起播前的元数据等待。 */
                if (!s_stop)
                {
                    if (network_ready())
                    {
                        prefetch_metadata();
                    }
                    else
                    {
                        /* 无网络也要发布一次，界面才能把“正在获取”切成“暂无歌曲”。 */
                        publish_now();
                    }
                }
            }
            continue;
        }
        if (epd_service_cancelled(service)) break;
        epd_service_wait(service, RT_WAITING_FOREVER);
    }

    /* Persist a config change that was queued right before shutdown. */
    (void)musicol_config_flush();
    s_thread = RT_NULL;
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

    /* 页面退出后保留模块与运行状态（STATE 留存），下次打开直接复用。
     * 否则模块会停在“已加载但非常驻”状态：导航清理阶段会把它当成未退出的
     * 旧应用并永久等待，表现为退出后再次点击提示“应用打开失败，请重试”。 */
    epd_app_background_snapshot_t background;
    if (epd_app_background_get(&background) == EPD_MEMORY_OK &&
        background.effective != EPD_APP_BG_STATE)
    {
        const epd_app_background_policy_t retention = {
            .mode = EPD_APP_BG_STATE,
            .group = EPD_APP_TASK_GROUP_NONE,
            .after_tasks = EPD_APP_BG_RELEASE
        };
        epd_app_background_set(&retention, NULL);
    }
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

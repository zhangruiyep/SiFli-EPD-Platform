/* SPDX-License-Identifier: Apache-2.0 */
/* musicol 流式内部声明：URL、HTTP 取流与解码启动。
 * 只被取流/HTTP/播放器实现使用；UI 与元数据层不依赖本头。 */
#ifndef MUSICOL_INTERNAL_H
#define MUSICOL_INTERNAL_H

#include <rtthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <audio_mp3ctrl.h>
#include <audio_server.h>

#include "platform/mp3_ringbuffer.h"
#include "app_service.h"
#include "network.h"

#include "epd_http_stream.h"

#include "musicol_api.h"

/* N0 uses one fixed public MP3 so the streaming path can be verified without
 * playlist/backend work. The NetEase outer link answers 302 with a short-lived
 * CDN URL, so it is resolved on the device before streaming. Plain HTTP is
 * used on purpose: the CDN serves the same bytes without TLS, which removes
 * the handshake stall seen on this link. */
#define MUSICOL_PRIMARY_HOST "music.163.com"
/* 播放地址按当前曲目拼出；固定曲只作歌单加载失败时的兜底。 */
#define MUSICOL_OUTER_PATH_FMT "/song/media/outer/url?id=%s.mp3"
/* The HTTP transport selects plaintext from the port alone. */
#define MUSICOL_PLAIN_PORT 80u
#define MUSICOL_TLS_PORT 0u
/* The outer link sometimes accepts the TCP connection and then never answers.
 * A fresh connection usually gets through, so the whole resolve + stream
 * sequence is retried a few times. */
#define MUSICOL_ATTEMPTS 3u
/* Once the decoder runs, a dropped body must not restart the song. Instead the
 * request is repeated with "Range: bytes=<received>-" so the ring keeps its
 * order and playback continues across a stalled or closed socket. The peer
 * (phone tethering) suspends its data path when its screen turns off, which
 * closes the stream every few minutes, so this budget is generous. */
#define MUSICOL_RESUMES 30u
#define MUSICOL_HOST_MAX 96
#define MUSICOL_PATH_MAX 640
#define MUSICOL_STACK 24576
/* 服务线程负责 HTTP 取流与解码启动。app_service 的 worker_config
 * 只接受 priority >= 20（小于 20 直接 -RT_EINVAL），所以这里取允许范围内的
 * 最高值，与 wlan_app(20) 同级；main 为 19，无法再高。 */
#define MUSICOL_PRIO_NET 20
/* 首段请求：先向 CDN 要开头 MUSICOL_HEAD_BYTES 字节，响应头里带着总长度，
 * 正文则让解码器 open 时的 ID3/首帧探测有数据可读。取 24 KB 而不是最早的一
 * 个环水位：open 会先吃掉整段 ID3（实测约 5.9 KB），8 KB 首段起播时只剩
 * 2.2 KB，1 s 内就欠载去等对端 1~1.8 s 的发包间隙（17-37-00 日志）。24 KB
 * 扣掉 ID3 仍有约 4.5 s 余量，够跨过这个间隙，又不必把 32 KB 环写满。 */
#define MUSICOL_HEAD_BYTES (24u * 1024u)
/* Consumption-driven pacing. Before playback starts the ring is filled to the
 * prebuffer mark, but once the decoder runs the producer may only keep a
 * shallow slice in flight: it parks at the high mark and resumes after the
 * decoder has drained the ring to the low mark. A full 32K ring means the
 * socket stays unread for ~2 s at a time, which a tethering peer sees as an
 * idle link; staying between 10K and 20K keeps the transfers small and even
 * while still leaving room for the decoder's 2K read and ring wrap-around. */
#define MUSICOL_HIGH_WATER (20 * 1024)
#define MUSICOL_LOW_WATER (10 * 1024)
#define MUSICOL_WAIT_NETWORK_MS 10000
#define MUSICOL_TAIL_WAIT_MS 30000

typedef struct
{
    char host[MUSICOL_HOST_MAX];
    char path[MUSICOL_PATH_MAX];
    uint16_t port; /* MUSICOL_TLS_PORT = 443/TLS, MUSICOL_PLAIN_PORT = plaintext */
} musicol_url_t;

void url_set(musicol_url_t *url, const char *host, const char *path, uint16_t port);
/* Accept the forms a redirect Location may use and keep its scheme: http goes
 * to port 80 (plaintext), https to 443 (TLS). Anything else is unsupported. */
bool url_from_location(musicol_url_t *url, const musicol_url_t *base,
                       const char *location);
bool ci_equal(const char *a, const char *b);

typedef struct
{
    const epd_http_stream_response_t *response;
    mp3ctrl_handle ctrl;
    uint32_t content_length;
    uint32_t received;
    uint32_t underruns;
    rt_tick_t first_tick;
    bool started;
    bool waiting;
    /* Set while the producer is parked at the high watermark waiting for the
     * decoder to drain the ring down to the low watermark. */
    bool pacing;
    /* Set while requesting the remainder of a body already playing. */
    bool resuming;
    /* 已对解码器执行过 pause；恢复时据此决定是否 resume。 */
    bool paused;
} musicol_stream_t;

bool stream_header(void *user, const char *name, const char *value);
bool stream_cancelled(void *user);
epd_http_stream_action_t stream_body(void *user, const unsigned char *data,
                                     size_t size, bool *valid_data);

typedef struct
{
    const epd_http_stream_response_t *response;
    char location[MUSICOL_HOST_MAX + MUSICOL_PATH_MAX];
    bool found;
} musicol_probe_t;

/* The transport delivers 3xx response headers to on_header, so a redirect can
 * be read without any change to the shared HTTP core. */
bool probe_header(void *user, const char *name, const char *value);
epd_http_stream_action_t probe_body(void *user, const unsigned char *data, size_t size,
                                    bool *valid_data);
/* Resolve the redirect of a source URL into its final HTTPS target. */
bool resolve_redirect(const musicol_url_t *source, musicol_url_t *target);
/* 取首段：从响应头得到总长度，并把开头若干字节写进 ring，供随后启动的解码器
 * 解析 ID3/首帧。成功后 stream->content_length 与 stream->received 都已就绪。 */
bool fetch_head(const musicol_url_t *url, musicol_stream_t *stream,
                epd_http_stream_response_t *response);
bool stream_url(const musicol_url_t *url, musicol_stream_t *stream,
                epd_http_stream_response_t *response);

int decoder_event(audio_server_callback_cmt_t command, void *userdata, uint32_t reserved);
/* 解码器启动必须在 HTTP 回调之外调用（见服务主循环里的说明）。 */
bool start_playback(musicol_stream_t *stream);

#endif

/* SPDX-License-Identifier: Apache-2.0 */
#include "epd_http_internal.h"
#include "epd_memory.h"
#include "network.h"
#include <tls_client.h>
#include <lwip/api.h>
#include <lwip/sockets.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <errno.h>

#define LINE_SIZE 4096u
#define HEADERS_LIMIT 32768u
#define BODY_INITIAL 1024u
/* 流式请求只声明真正会用到的额度：明文路径的固定开销是 1 KB 收包缓冲
 * （IO_SLICE）、4 KB 行缓冲、1~2 KB 头部和 TLS 上下文结构体，远不到 256 KB。
 * 旧的统一 256 KB 会一次占满一整份额度，使同一应用的 redirect 与 stream
 * 无法接力（2026-11-26 日志：第二次准入每次都在 500 ms 超时）。
 * 只有明文 80 端口降到 64 KB；https 维持 256 KB，避免牵连其他应用的 https 流。 */
#define STREAM_WORK_PSRAM (64u * 1024u)
/* https 的固定开销是根证书链（18 张，约 30~40 KB）加两个 16 KB 的 SSL 收发
 * 缓冲，再加最大 32 KB 的头部缓冲，128 KB 余量偏紧，故保持原来的 256 KB。 */
#define STREAM_WORK_TLS_PSRAM (256u * 1024u)
/* 这 8 KB 不能省：lwip 的 netconn_gethostbyname() 在调用线程里 rt_malloc 一个
 * dns_api_msg，该分配记在本作用域的 SRAM 额度上；额度为 0 时 DNS 直接返回
 * ERR_MEM(-1)，表现为「[http] dns-end v=-1」且每次请求都在 dns 阶段失败
 * （2026-11-30 17:32 日志）。它是这块预留的唯一实际用途。 */
#define STREAM_WORK_SRAM 8192u
#define CLOSE_TIMEOUT_MS 100u

#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
/* Per-call connection timing; no state survives the synchronous request. */
typedef struct {
    rt_tick_t started, mark, elapsed[5];
    rt_tick_t ssl_mark, ssl_elapsed;
    const char *stage;
    size_t ssl_pending;
    int last_ret, ssl_state, ssl_previous;
    unsigned seen, active;
} connection_diag_t;

static void connection_mark(connection_diag_t *diag, unsigned next, const char *stage)
{
    rt_tick_t now = rt_tick_get();
    if (diag->active < 5) diag->elapsed[diag->active] += (rt_tick_t)(now - diag->mark);
    diag->mark = now;
    diag->active = next;
    if (next < 5) diag->seen |= 1u << next;
    if (stage) diag->stage = stage;
}

static unsigned long connection_ms(rt_tick_t ticks)
{
    return (unsigned long)((uint64_t)ticks * 1000u / RT_TICK_PER_SECOND);
}

static void connection_report(connection_diag_t *diag, http_reader_t *reader,
                              unsigned phase, bool complete)
{
    connection_mark(diag, 5, NULL);
    rt_kprintf("http_conn ok=%u phase=%u conn=%s stage=%s seen=%x "
               "init_ms=%lu ca_ms=%lu dns_ms=%lu tcp_ms=%lu hs_ms=%lu total_ms=%lu "
               "last_ret=%d detail=%d ssl_state=%d verify=%lx\n",
               (unsigned)complete, phase, diag->stage,
               reader->response->stage ? reader->response->stage : "none", diag->seen,
               connection_ms(diag->elapsed[0]), connection_ms(diag->elapsed[1]),
               connection_ms(diag->elapsed[2]), connection_ms(diag->elapsed[3]),
               connection_ms(diag->elapsed[4]), connection_ms((rt_tick_t)(rt_tick_get() - diag->started)),
               diag->last_ret, reader->response->detail, diag->ssl_state,
               (unsigned long)reader->response->verify_flags);
    if (diag->seen & (1u << 4))
        rt_kprintf("http_tls_wait state=%d ms=%lu pending=%lu\n", diag->ssl_previous,
                   connection_ms(diag->ssl_elapsed), (unsigned long)diag->ssl_pending);
}
#define CONNECTION_ARG , connection_diag_t *diag
#define CONNECTION_PASS , &diag
#define CONNECTION_STAGE(index, name) connection_mark(diag, index, name)
#define CONNECTION_RET(value) (diag->last_ret = (value))
#else
#define CONNECTION_ARG
#define CONNECTION_PASS
#define CONNECTION_STAGE(index, name) ((void)0)
#define CONNECTION_RET(value) (value)
#endif

bool epd_http_core_fail(http_reader_t *reader, const char *stage, int detail)
{
    reader->response->stage = stage;
    reader->response->detail = detail;
#if defined(BUILD_DLMODULE)
    /* Every failure path funnels through here: one line per request is enough
     * to tell which stage gave up and with which raw code. */
    rt_kprintf("[http] fail stage=%s detail=%d ms=%u\n", stage, detail,
               (unsigned)((uint64_t)(rt_tick_t)(rt_tick_get() - reader->start) * 1000u /
                          RT_TICK_PER_SECOND));
#endif
    return false;
}

#if defined(BUILD_DLMODULE)
/* N0 streaming diagnostics, app builds only: elapsed milliseconds since the
 * request started. The firmware build of this file must stay free of them. */
static unsigned trace_ms(rt_tick_t from)
{
    return (unsigned)((uint64_t)(rt_tick_t)(rt_tick_get() - from) * 1000u / RT_TICK_PER_SECOND);
}

static const char *trace_ip(char *out, uint32_t value)
{
    rt_snprintf(out, 16, "%u.%u.%u.%u", (unsigned)(value & 0xffu), (unsigned)((value >> 8) & 0xffu),
                (unsigned)((value >> 16) & 0xffu), (unsigned)((value >> 24) & 0xffu));
    return out;
}

static void trace_request(http_reader_t *reader, const char *what, int value)
{
    rt_kprintf("[http] %s ms=%u v=%d stage=%s\n", what, trace_ms(reader->start), value,
               reader->response->stage ? reader->response->stage : "-");
}
#else
#define trace_ms(from) ((void)(from), 0u)
#define trace_ip(out, value) ((void)(out), (void)(value), "")
#define trace_request(reader, what, value) ((void)(reader), (void)(what), (void)(value))
#endif

#if defined(BUILD_DLMODULE)
/* Deadlines are only evaluated between socket calls. This check itself calls
 * into the network layer, which can be parked behind a lock, so time it rather
 * than the request: a slow line here names the layer that swallowed the wait. */
static bool http_expired(http_reader_t *reader)
{
    rt_tick_t before = rt_tick_get();
    bool stopped = expired(reader);
    unsigned elapsed = (unsigned)((uint64_t)(rt_tick_t)(rt_tick_get() - before) * 1000u /
                                  RT_TICK_PER_SECOND);
    if (elapsed >= 100u)
        rt_kprintf("[http] exp blk=%ums ms=%u\n", elapsed, trace_ms(reader->start));
    return stopped;
}
#else
#define http_expired(reader) expired(reader)
#endif

/* perform is synchronous. Its outer activity guard retains this exact caller
 * token until transport teardown, including a caller's own admission credit. */
static bool callback_enter(http_reader_t *reader, epd_memory_owner_t *previous)
{
#if defined(RT_USING_MEMHEAP_OWNER) && defined(RT_USING_THREAD_MEM_CONTEXT)
    *previous = epd_memory_owner_enter(reader->callback_owner);
    if (*previous == EPD_MEMORY_OWNER_INVALID)
        return fail(reader, "callback-context", -RT_EINTR);
#else
    (void)reader; (void)previous;
#endif
    return true;
}
static void callback_leave(epd_memory_owner_t previous)
{
#if defined(RT_USING_MEMHEAP_OWNER) && defined(RT_USING_THREAD_MEM_CONTEXT)
    epd_memory_owner_leave(previous);
#else
    (void)previous;
#endif
}
static bool callback_cancelled(http_reader_t *reader)
{
    if (!reader->request->cancelled) return false;
    epd_memory_owner_t previous = 0;
    if (!callback_enter(reader, &previous)) return true;
    bool stopped = reader->request->cancelled(reader->request->user);
    callback_leave(previous);
    return stopped;
}
static bool sent_callback(http_reader_t *reader)
{
    if (!reader->stream || !reader->stream->on_sent) return true;
    epd_memory_owner_t previous = 0;
    if (!callback_enter(reader, &previous)) return false;
    reader->stream->on_sent(reader->stream->user);
    callback_leave(previous);
    return true;
}

bool epd_http_core_expired(http_reader_t *reader)
{
    network_snapshot_t route;
    if (callback_cancelled(reader))
        return !fail(reader, "cancelled", -RT_ERROR);
    if (reader->local_route)
    {
        network_interface_snapshot_t current;
        if (network_interface_snapshot(reader->route.source, &current) != RT_EOK || !current.ready ||
            current.address != reader->local_interface.address ||
            current.netmask != reader->local_interface.netmask ||
            memcmp(current.mac, reader->local_interface.mac, sizeof(current.mac)))
            return !fail(reader, "network-changed", -RT_ERROR);
    }
    else
    {
        network_snapshot(&route);
        if (!route.ready || route.generation != reader->route.generation)
            return !fail(reader, "network-changed", -RT_ERROR);
    }
    if ((uint64_t)(rt_tick_t)(rt_tick_get() - reader->start) >= reader->timeout_ticks)
        return !fail(reader, "timeout", -RT_ETIMEOUT);
    if (reader->stream)
    {
        rt_tick_t now = rt_tick_get();
        if (reader->phase == 0 && (uint64_t)(rt_tick_t)(now - reader->start) >= reader->connect_ticks)
            return !fail(reader, "connect-timeout", -RT_ETIMEOUT);
        if (reader->phase == 1 && (uint64_t)(rt_tick_t)(now - reader->progress) >= reader->send_ticks)
            return !fail(reader, "send-timeout", -RT_ETIMEOUT);
        if (reader->phase == 2)
        {
            if (!reader->valid_data && (uint64_t)(rt_tick_t)(now - reader->phase_start) >= reader->first_ticks)
                return !fail(reader, "first-data-timeout", -RT_ETIMEOUT);
            if (reader->valid_data && (uint64_t)(rt_tick_t)(now - reader->progress) >= reader->idle_ticks)
                return !fail(reader, "idle-timeout", -RT_ETIMEOUT);
        }
    }
    return false;
}

static unsigned char lower(unsigned char ch)
{
    return ch >= 'A' && ch <= 'Z' ? (unsigned char)(ch + 'a' - 'A') : ch;
}

static bool equal(const char *a, const char *b)
{
    while (*a && lower((unsigned char)*a) == lower((unsigned char)*b)) { ++a; ++b; }
    return *a == *b;
}

static bool alpha(unsigned char ch)
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

static bool digit(unsigned char ch) { return ch >= '0' && ch <= '9'; }

static bool token(unsigned char ch)
{
    return alpha(ch) || digit(ch) || (ch && strchr("!#$%&'*+-.^_`|~", ch));
}

/* Validate the authority before DNS or writing credentials to the connection. */
static bool valid_host(const char *host)
{
    size_t length = 0, label = 0;
    bool numeric = true;
    if (!host || !*host) return false;
    for (const unsigned char *p = (const unsigned char *)host; *p; ++p)
    {
        if (++length > 253) return false;
        if (*p == '.')
        {
            if (!label || p[-1] == '-') return false;
            label = 0;
        }
        else
        {
            if (!(alpha(*p) || digit(*p) || *p == '-') || (!label && *p == '-')) return false;
            if (++label > 63) return false;
            if (!digit(*p)) numeric = false;
        }
    }
    if (host[length - 1] == '-') return false;
    if (numeric)
    {
        unsigned parts = 0;
        const char *p = host;
        do
        {
            unsigned value = 0, digits = 0;
            while (digit((unsigned char)*p))
            {
                if (++digits > 3) return false;
                value = value * 10 + (unsigned)(*p++ - '0');
            }
            if (!digits || value > 255 || ++parts > 4) return false;
            if (!*p) break;
            if (*p++ != '.' || !*p) return false;
        } while (*p);
        return parts == 4;
    }
    return true;
}

static bool request_valid(http_reader_t *reader)
{
    const epd_http_request_t *request = reader->request;
    if (!valid_host(request->host) || !request->path || request->path[0] != '/' ||
        (request->method && strcmp(request->method, "GET") && strcmp(request->method, "POST")) ||
        (request->body_size && !request->body) || (request->header_count && !request->headers))
        return fail(reader, "request-invalid", -RT_EINVAL);
    for (const unsigned char *p = (const unsigned char *)request->path; *p; ++p)
        if (*p <= 32 || *p >= 127 || *p == '#') return fail(reader, "request-path", -RT_EINVAL);
    for (size_t i = 0; i < request->header_count; ++i)
    {
        if (http_expired(reader)) return false;
        const epd_http_header_t *header = &request->headers[i];
        if (!header->name || !*header->name || !header->value)
            return fail(reader, "request-header", -RT_EINVAL);
        for (const unsigned char *p = (const unsigned char *)header->name; *p; ++p)
            if (!token(*p)) return fail(reader, "request-header", -RT_EINVAL);
        for (const unsigned char *p = (const unsigned char *)header->value; *p; ++p)
            if ((*p < 32 && *p != '\t') || *p == 127)
                return fail(reader, "request-header", -RT_EINVAL);
        if (equal(header->name, "Host") || equal(header->name, "Connection") ||
            equal(header->name, "Content-Length") || equal(header->name, "Transfer-Encoding") ||
            equal(header->name, "Expect"))
            return fail(reader, "request-header-reserved", -RT_EINVAL);
        if (reader->stream && equal(header->name, "Accept-Encoding") && !equal(header->value, "identity"))
            return fail(reader, "request-content-encoding", -RT_EINVAL);
    }
    return !expired(reader);
}

static bool body_reserve(http_reader_t *reader, char **body, size_t used,
                         size_t *capacity, size_t needed, bool exact)
{
    if (expired(reader)) return false;
    if (reader->stream) return true;
    if (needed > reader->limit) return fail(reader, "body-limit", -RT_EFULL);
    if (*body && needed <= *capacity) return true;
    size_t next = exact ? needed : (*capacity ? *capacity : BODY_INITIAL);
    if (next > reader->limit) next = reader->limit;
    while (next < needed) next = next > reader->limit / 2 ? reader->limit : next * 2;
    if (next > SIZE_MAX - 257u ||
        !epd_activity_work_reserve(reader->memory_work, EPD_APP_PSRAM, next + 257u))
        return fail(reader, "body-memory-admission", -RT_ENOMEM);
    char *resized = epd_app_alloc(next + 1, EPD_APP_PSRAM);
    if (!resized) return fail(reader, "body-alloc", -RT_ENOMEM);
    for (size_t offset = 0; offset < used;)
    {
        size_t count = used - offset > IO_SLICE ? IO_SLICE : used - offset;
        if (expired(reader)) { epd_app_free(resized); return false; }
        memcpy(resized + offset, *body + offset, count);
        offset += count;
    }
    epd_app_free(*body);
    *body = resized;
    *capacity = next;
    return true;
}

/* Plaintext HTTP exists for the musicol dlmodule only; the firmware copy stays
 * lean because every byte of ROM counts on this part. */
#if defined(BUILD_DLMODULE)
/* Per-second receive summary for the streaming path. `avail` reports bytes that
 * already reached the stack: zero means the peer sent nothing, non-zero means
 * the caller stopped reading. `calls` tells a blocked worker (no polling at
 * all) apart from a silent peer. Counters are only touched by the thread that
 * runs the request. */
static rt_tick_t s_recv_report;
static uint32_t s_recv_report_bytes;
static uint32_t s_recv_report_calls;
static uint32_t s_recv_report_want;
static int s_recv_report_error;

/* Plaintext HTTP reads and writes bypass mbedTLS entirely. MSG_DONTWAIT makes
 * the stack return immediately instead of parking inside one call, so the
 * request deadlines are always evaluated between attempts. */
static int plain_recv(http_reader_t *reader, unsigned char *buffer, size_t size)
{
    int fd = reader->tls->server_fd.fd;
    if (fd < 0) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    rt_tick_t tick = rt_tick_get();
    int result = (int)recv(fd, buffer, size, MSG_DONTWAIT);
    int error = result < 0 ? errno : 0;
    /* recv is MSG_DONTWAIT, so a long call means it blocked inside lwIP rather
     * than waiting for the peer. */
    if (trace_ms(tick) >= 1000u)
        rt_kprintf("[http] rx blk %ums ret=%d errno=%d ms=%u\n", trace_ms(tick), result, error,
                   trace_ms(reader->start));
    if (!s_recv_report) s_recv_report = tick;
    ++s_recv_report_calls;
    if (result > 0) s_recv_report_bytes += (uint32_t)result;
    else if (result < 0)
    {
        ++s_recv_report_want;
        s_recv_report_error = error;
    }
    if (trace_ms(s_recv_report) >= 1000u)
    {
        int avail = -1, socket_error = 0;
        socklen_t socket_error_size = sizeof(socket_error);
        ioctlsocket(fd, FIONREAD, &avail);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &socket_error_size);
        rt_kprintf("[http] rx mon fd=%d gap=%ums d=%u calls=%u want=%u err=%d avail=%d so=%d\n",
                   fd, trace_ms(s_recv_report), (unsigned)s_recv_report_bytes,
                   (unsigned)s_recv_report_calls, (unsigned)s_recv_report_want,
                   s_recv_report_error, avail, socket_error);
        s_recv_report = rt_tick_get();
        s_recv_report_bytes = s_recv_report_calls = s_recv_report_want = 0;
        s_recv_report_error = 0;
    }
    if (result > 0)
    {
        reader->progress = rt_tick_get();
        reader->response->detail = result;
        return result;
    }
    /* Zero bytes without MSG_PEEK is the peer's FIN, which completes an
     * EOF-framed body exactly like a TLS close_notify. */
    if (result == 0) return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR) return MBEDTLS_ERR_SSL_WANT_READ;
#if defined(BUILD_DLMODULE)
    if (error == 0) return MBEDTLS_ERR_SSL_WANT_READ;
    rt_kprintf("[http] plain rx err got=%d errno=%d\n", result, error);
#endif
    return MBEDTLS_ERR_NET_RECV_FAILED;
}

static int plain_send(http_reader_t *reader, const unsigned char *buffer, size_t size)
{
    int fd = reader->tls->server_fd.fd;
    if (fd < 0) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    int result = (int)send(fd, buffer, size, MSG_DONTWAIT);
    if (result >= 0)
    {
        if (result) reader->progress = rt_tick_get();
        return result;
    }
    int error = errno;
    if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR || error == 0)
        return MBEDTLS_ERR_SSL_WANT_WRITE;
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] plain tx err sent=%d errno=%d\n", result, error);
#endif
    return MBEDTLS_ERR_NET_SEND_FAILED;
}
#endif /* BUILD_DLMODULE */

static int tls_read(http_reader_t *reader, unsigned char *buffer, size_t size)
{
    if (size > IO_SLICE) size = IO_SLICE;
    while (!http_expired(reader))
    {
#if defined(BUILD_DLMODULE)
        int ret = reader->plain ? plain_recv(reader, buffer, size)
                                : mbedtls_ssl_read(&reader->tls->ssl, buffer, size);
#else
        int ret = mbedtls_ssl_read(&reader->tls->ssl, buffer, size);
#endif
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
        {
            if (http_expired(reader)) return -1;
            if (ret > 0) reader->progress = rt_tick_get();
            reader->response->detail = ret;
            return ret;
        }
        rt_thread_mdelay(10);
    }
    return -1;
}

static bool tls_write(http_reader_t *reader, const void *buffer, size_t size)
{
    const unsigned char *bytes = buffer;
    while (size)
    {
        if (http_expired(reader)) return false;
        size_t slice = size > IO_SLICE ? IO_SLICE : size;
#if defined(BUILD_DLMODULE)
        int ret = reader->plain ? plain_send(reader, bytes, slice)
                                : mbedtls_ssl_write(&reader->tls->ssl, bytes, slice);
#else
        int ret = mbedtls_ssl_write(&reader->tls->ssl, bytes, slice);
#endif
        if (ret > 0 && (size_t)ret <= slice)
        {
            if (http_expired(reader)) return false;
            reader->progress = rt_tick_get();
            bytes += ret;
            size -= (size_t)ret;
        }
        else if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
            rt_thread_mdelay(10);
        else return fail(reader, "request-write", ret ? ret : -RT_ERROR);
    }
    return !http_expired(reader);
}

static bool deliver(http_reader_t *reader, size_t count, size_t *used)
{
    epd_http_stream_response_t *response = reader->stream_response;
    bool valid_data = false;
#if defined(BUILD_DLMODULE)
    /* First payload chunk: the point where connect/TLS/headers all succeeded. */
    if (!response->first_data_received)
        rt_kprintf("[http] body first=%u status=%d ms=%u\n", (unsigned)count,
                   reader->response->status, trace_ms(reader->start));
#endif
    if (count > reader->limit - *used) return fail(reader, "body-limit", -RT_EFULL);
    *used += count;
    response->body_bytes = *used;
    response->status = reader->response->status;
    epd_memory_owner_t previous = 0;
    if (!callback_enter(reader, &previous)) return false;
    response->action = reader->stream->on_body(reader->stream->user, reader->buffer, count, &valid_data);
    callback_leave(previous);
    if (response->action == EPD_HTTP_STREAM_CANCEL) return fail(reader, "body-cancelled", -RT_ERROR);
    if (response->action == EPD_HTTP_STREAM_ERROR) return fail(reader, "body-callback", -RT_ERROR);
    if (response->action != EPD_HTTP_STREAM_CONTINUE && response->action != EPD_HTTP_STREAM_COMPLETE)
        return fail(reader, "body-action", -RT_EINVAL);
    if (expired(reader)) return false;
    if (valid_data || reader->error_status || (reader->stream->options & EPD_HTTP_STREAM_FIRST_BODY_DATA))
        reader->valid_data = response->first_data_received = true;
    if (response->action == EPD_HTTP_STREAM_COMPLETE)
    {
        response->protocol_complete = true;
        reader->stopped = true;
    }
    return true;
}

static bool diagnostic_limit(http_reader_t *reader, size_t used)
{
    if (!reader->stream || !reader->error_status || used < reader->limit) return false;
    reader->stream_response->error_body_truncated = true;
    reader->stopped = true;
    return true;
}

static bool read_exact(http_reader_t *reader, char *body, size_t size, size_t *used, bool final_segment)
{
    while (size)
    {
        if (diagnostic_limit(reader, *used)) return true;
        size_t want = size;
        if (reader->stream && reader->error_status && want > reader->limit - *used)
            want = reader->limit - *used;
        int count = tls_read(reader, reader->stream ? reader->buffer : (unsigned char *)body + *used, want);
        if (count <= 0) return false;
        if ((size_t)count > want) return fail(reader, "body-read", -RT_EINVAL);
        size -= (size_t)count;
        if (final_segment && !size) reader->http_complete = true;
        if (reader->stream)
        {
            if (!deliver(reader, (size_t)count, used)) return false;
            if (reader->stopped) return true;
        }
        else *used += (size_t)count;
    }
    return true;
}

static int read_line(http_reader_t *reader, char *line)
{
    size_t used = 0;
    while (used < LINE_SIZE)
    {
        unsigned char ch;
        if (tls_read(reader, &ch, 1) != 1) return -1;
        if (ch == '\n')
        {
            if (!used || line[used - 1] != '\r') break;
            line[--used] = '\0';
            return (int)used;
        }
        if (!ch || (ch < 32 && ch != '\r' && ch != '\t') || ch == 127 ||
            (used && line[used - 1] == '\r')) break;
        line[used++] = (char)ch;
    }
    reader->response->detail = -RT_EINVAL;
    return -1;
}

static int socket_result(int result, int retry, int failure)
{
    if (result >= 0) return result;
    int error = errno;
    if (error == EAGAIN || error == EWOULDBLOCK || error == EINTR) return retry;
    if (error == ECONNRESET || error == EPIPE) return MBEDTLS_ERR_NET_CONN_RESET;
#if defined(BUILD_DLMODULE)
    /* App modules sometimes read errno as 0 after a firmware-side socket call
     * fails. These sockets are always O_NONBLOCK, so an unreadable errno is
     * far more likely to be "would block" than a hard failure; retrying keeps
     * the request alive until a real deadline fires. */
    if (error == 0) return retry;
#endif
    return failure;
}

/* The SDK BIO treats every error on an O_NONBLOCK socket as retryable. */
static int socket_send(void *context, const unsigned char *buffer, size_t size)
{
    int fd = ((mbedtls_net_context *)context)->fd;
    if (fd < 0) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    int result = (int)send(fd, buffer, size, 0);
    int ret = socket_result(result, MBEDTLS_ERR_SSL_WANT_WRITE, MBEDTLS_ERR_NET_SEND_FAILED);
#if defined(BUILD_DLMODULE)
    /* Log only real errors: EAGAIN maps to WANT_WRITE and is the normal
     * nonblocking path, so it must stay quiet. */
    if (result < 0 && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
        rt_kprintf("[http] tx err sent=%d ret=%d errno=%d\n", result, ret, errno);
#endif
    return ret;
}

static int socket_recv(void *context, unsigned char *buffer, size_t size)
{
    int fd = ((mbedtls_net_context *)context)->fd;
    if (fd < 0) return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    int result = (int)recv(fd, buffer, size, 0);
    int ret = socket_result(result, MBEDTLS_ERR_SSL_WANT_READ, MBEDTLS_ERR_NET_RECV_FAILED);
#if defined(BUILD_DLMODULE)
    /* A zero-length read is the peer's FIN: with TLS that means the response
     * was cut short unless a close_notify preceded it. */
    if (result == 0)
        rt_kprintf("[http] rx peer-close\n");
    else if (result < 0 && ret != MBEDTLS_ERR_SSL_WANT_READ)
        rt_kprintf("[http] rx err got=%d ret=%d errno=%d\n", result, ret, errno);
#endif
    return ret;
}

static bool local_route(http_reader_t *reader, uint32_t destination, bool resolved)
{
    const network_source_t sources[] = {NETWORK_WIFI, NETWORK_PAN, NETWORK_WIFI_AP};
    bool found = false;
    unsigned best_prefix = 0;
    for (size_t i = 0; i < sizeof(sources) / sizeof(*sources); ++i)
    {
        network_interface_snapshot_t state;
        if (network_interface_snapshot(sources[i], &state) != RT_EOK || !state.ready ||
            !state.address || !state.netmask) continue;
        if (resolved && (destination & state.netmask) != (state.address & state.netmask)) continue;
        unsigned prefix = 0;
        for (uint32_t mask = state.netmask; mask; mask >>= 1) prefix += mask & 1u;
        if (found && (!resolved || prefix <= best_prefix)) continue;
        reader->route.source = sources[i]; reader->route.address = state.address;
        reader->local_interface = state;
        reader->local_route = found = true; best_prefix = prefix;
    }
    return found;
}

static bool tls_connect(http_reader_t *reader CONNECTION_ARG)
{
    ip_addr_t ip;
    struct sockaddr_in address = {0}, local = {0};
    int ret, nonblocking = 1, socket_error = 0;
    socklen_t error_size = sizeof(socket_error);
    reader->response->stage = "dns";
    CONNECTION_STAGE(2, "dns");
    if (expired(reader)) return false;
    trace_request(reader, "dns-begin", 0);
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] dns host=%s ms=%u\n", reader->request->host, trace_ms(reader->start));
#endif
    ret = CONNECTION_RET(netconn_gethostbyname(reader->request->host, &ip));
    trace_request(reader, "dns-end", ret);
    if (expired(reader)) return false;
    if (ret != ERR_OK) return fail(reader, "dns", ret);
    address.sin_family = AF_INET;
    address.sin_port = htons(reader->port);
    address.sin_addr.s_addr = ip4_addr_get_u32(ip_2_ip4(&ip));
    /* Local destinations use their own interface, independent of the uplink. */
    if (!local_route(reader, address.sin_addr.s_addr, true) && reader->local_route)
        return fail(reader, "network-no-route", -RT_ERROR);
    reader->response->stage = "tcp-connect";
    CONNECTION_STAGE(3, "tcp-connect");
#if defined(BUILD_DLMODULE)
    {
        char target_text[16], local_text[16];
        rt_kprintf("[http] tcp target=%s:%u ip=%s bind=%s source=%u ms=%u\n",
                   reader->request->host, (unsigned)reader->port,
                   trace_ip(target_text, address.sin_addr.s_addr),
                   trace_ip(local_text, reader->route.address), (unsigned)reader->route.source,
                   trace_ms(reader->start));
    }
#endif
    int fd = CONNECTION_RET(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (fd < 0) return fail(reader, "tcp-connect", errno);
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] socket fd=%d ms=%u\n", fd, trace_ms(reader->start));
#endif
    reader->tls->server_fd.fd = fd;
    if (CONNECTION_RET(ioctlsocket(fd, FIONBIO, &nonblocking)) != 0) return fail(reader, "tcp-nonblock", errno);
    if (reader->stream)
    {
        /* lwIP also uses SO_SNDTIMEO to bound close retries when FIN allocation
         * fails. Nonblocking send/receive still use the request deadlines. */
#if LWIP_SO_SNDRCVTIMEO_NONSTANDARD
        int close_timeout = CLOSE_TIMEOUT_MS;
#else
        struct timeval close_timeout = {0, CLOSE_TIMEOUT_MS * 1000u};
#endif
        if (CONNECTION_RET(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &close_timeout, sizeof(close_timeout))) != 0)
            return fail(reader, "tcp-close-timeout", errno);
    }
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = reader->route.address;
    if (expired(reader)) return false;
    if (CONNECTION_RET(bind(fd, (struct sockaddr *)&local, sizeof(local))) != 0) return fail(reader, "tcp-bind", errno);
    ret = CONNECTION_RET(connect(fd, (struct sockaddr *)&address, sizeof(address)));
    trace_request(reader, "tcp-connect", ret);
    unsigned wait_iter = 0;
    if (ret < 0)
    {
#if defined(BUILD_DLMODULE)
        /* errno does not survive the app-module boundary: the same call that
         * the firmware sees as EINPROGRESS can read back as 0 here, which used
         * to be turned into a bogus "-1" failure. Ask the stack instead and
         * only give up when it reports a real error. */
        int pending = 0, connect_errno = errno;
        socklen_t pending_size = sizeof(pending);
        if (CONNECTION_RET(getsockopt(fd, SOL_SOCKET, SO_ERROR, &pending, &pending_size)) != 0)
            return fail(reader, "tcp-connect", connect_errno ? connect_errno : -RT_ERROR);
        rt_kprintf("[http] tcp connect ret=%d errno=%d pending=%d ms=%u\n", ret, connect_errno,
                   pending, trace_ms(reader->start));
        if (pending) return fail(reader, "tcp-connect", pending);
        if (connect_errno && connect_errno != EINPROGRESS && connect_errno != EWOULDBLOCK)
            return fail(reader, "tcp-connect", connect_errno);
#else
        if (errno != EINPROGRESS && errno != EWOULDBLOCK)
            return fail(reader, "tcp-connect", errno);
#endif
    }
    while (ret < 0)
    {
        fd_set writefds;
        struct timeval timeout = {0, 100000};
        if (http_expired(reader)) return false;
        FD_ZERO(&writefds);
        FD_SET(fd, &writefds);
#if defined(BUILD_DLMODULE)
        rt_tick_t select_start = rt_tick_get();
#endif
        ret = CONNECTION_RET(select(fd + 1, RT_NULL, &writefds, RT_NULL, &timeout));
        ++wait_iter;
#if defined(BUILD_DLMODULE)
        /* The timeout above is 100 ms; a longer call means it was parked inside
         * lwIP (the core lock is taken with FOREVER) rather than timing out. */
        unsigned select_ms = trace_ms(select_start);
        if (select_ms >= 200u)
            rt_kprintf("[http] sel blk=%ums iter=%u ret=%d errno=%d ms=%u\n", select_ms, wait_iter,
                       ret, errno, trace_ms(reader->start));
#endif
        if (http_expired(reader)) return false;
        if (ret < 0) return fail(reader, "tcp-select", errno ? errno : -RT_ERROR);
        if (ret > 0)
        {
            if (CONNECTION_RET(getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_size)) != 0)
                return fail(reader, "tcp-connect", errno ? errno : -RT_ERROR);
            (void)CONNECTION_RET(socket_error);
#if defined(BUILD_DLMODULE)
            rt_kprintf("[http] tcp writable iter=%u so_error=%d ms=%u\n", wait_iter, socket_error,
                       trace_ms(reader->start));
#endif
            if (socket_error) return fail(reader, "tcp-connect", socket_error);
            break;
        }
        ret = -1;
    }
    if (expired(reader)) return false;
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] tcp connected iter=%u ms=%u\n", wait_iter, trace_ms(reader->start));
#endif
#if defined(BUILD_DLMODULE)
    if (reader->plain)
    {
        /* Port 80: the transport is plain HTTP, so the socket is ready here. */
        rt_kprintf("[http] plain connected fd=%d ms=%u\n", fd, trace_ms(reader->start));
        return true;
    }
#endif
    mbedtls_ssl_set_bio(&reader->tls->ssl, &reader->tls->server_fd,
                        socket_send, socket_recv, RT_NULL);
    reader->response->stage = "tls-handshake";
    CONNECTION_STAGE(4, "tls-handshake");
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    diag->ssl_previous = reader->tls->ssl.state;
    diag->ssl_mark = rt_tick_get();
#else
#if defined(BUILD_DLMODULE)
    unsigned hs_iter = 0;
#endif
#endif
    while (!expired(reader))
    {
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
        rt_tick_t ssl_call = rt_tick_get();
#if defined(BUILD_DLMODULE)
        ret = CONNECTION_RET(mbedtls_ssl_handshake(&reader->tls->ssl));
#else
        /* Measure individual HTTPS steps without adding an import to dynamic apps. */
        ret = CONNECTION_RET(mbedtls_ssl_handshake_step(&reader->tls->ssl));
#endif
        diag->ssl_state = reader->tls->ssl.state;
        rt_tick_t ssl_now = rt_tick_get();
        diag->ssl_pending = reader->tls->ssl.out_left;
        diag->ssl_elapsed = (rt_tick_t)(ssl_now - diag->ssl_mark);
        if (reader->tls->ssl.state != diag->ssl_previous)
        {
            rt_kprintf("http_tls_step state=%d next=%d ms=%lu call_ms=%lu pending=%lu ret=%d\n",
                       diag->ssl_previous, reader->tls->ssl.state, connection_ms(diag->ssl_elapsed),
                       connection_ms((rt_tick_t)(ssl_now - ssl_call)),
                       (unsigned long)diag->ssl_pending, ret);
            diag->ssl_previous = reader->tls->ssl.state;
            diag->ssl_mark = ssl_now;
            diag->ssl_elapsed = 0;
        }
#else
#if defined(BUILD_DLMODULE)
        {
            rt_tick_t hs_start = rt_tick_get();
            ret = mbedtls_ssl_handshake(&reader->tls->ssl);
            unsigned hs_ms = trace_ms(hs_start);
            if (hs_iter < 2 || hs_ms >= 300u || (hs_iter % 32u) == 31u)
                rt_kprintf("[http] hs iter=%u call_ms=%u state=%d ret=%d\n", hs_iter, hs_ms,
                           reader->tls->ssl.state, ret);
            ++hs_iter;
        }
#else
        ret = mbedtls_ssl_handshake(&reader->tls->ssl);
#endif
#endif
        reader->response->verify_flags = mbedtls_ssl_get_verify_result(&reader->tls->ssl);
        if (http_expired(reader)) return false;
        if (!ret)
        {
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED && !defined(BUILD_DLMODULE)
            if (reader->tls->ssl.state != MBEDTLS_SSL_HANDSHAKE_OVER) continue;
#endif
#if defined(BUILD_DLMODULE)
            rt_kprintf("[http] tls ok state=%d verify=%lx ms=%u\n", reader->tls->ssl.state,
                       (unsigned long)reader->response->verify_flags, trace_ms(reader->start));
#endif
            if (reader->response->verify_flags) return fail(reader, "tls-verify", -RT_ERROR);
            return true;
        }
        if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE)
        {
#if defined(BUILD_DLMODULE)
            rt_kprintf("[http] tls err ret=%d/0x%x state=%d verify=%lx ms=%u\n", ret,
                       (unsigned)ret, reader->tls->ssl.state,
                       (unsigned long)reader->response->verify_flags, trace_ms(reader->start));
#endif
            return fail(reader, "tls-handshake", ret);
        }
        rt_thread_mdelay(10);
    }
    return false;
}

static bool append_text(http_reader_t *reader, char *buffer, size_t *used, const char *text)
{
    size_t size = strlen(text);
    if (size > SIZE_MAX - 1 - *used) return fail(reader, "request-size", -RT_EFULL);
    for (size_t offset = 0; offset < size;)
    {
        if (http_expired(reader)) return false;
        size_t count = size - offset > IO_SLICE ? IO_SLICE : size - offset;
        if (buffer) memcpy(buffer + *used + offset, text + offset, count);
        offset += count;
    }
    *used += size;
    return true;
}

static bool request_headers(http_reader_t *reader, char *buffer, size_t *used)
{
    const epd_http_request_t *request = reader->request;
    const char *method = request->method ? request->method : "GET";
    char length[3 * sizeof(size_t) + 4];
    if (!append_text(reader, buffer, used, method) || !append_text(reader, buffer, used, " ") ||
        !append_text(reader, buffer, used, request->path) || !append_text(reader, buffer, used, " HTTP/1.1\r\nHost: ") ||
        !append_text(reader, buffer, used, request->host)) return false;
    if (reader->port != (reader->plain ? 80u : 443u))
    {
        snprintf(length, sizeof(length), ":%u", (unsigned)reader->port);
        if (!append_text(reader, buffer, used, length)) return false;
    }
    if (!append_text(reader, buffer, used, "\r\nConnection: close\r\n")) return false;
    if (reader->stream && !append_text(reader, buffer, used, "Accept-Encoding: identity\r\n")) return false;
    for (size_t i = 0; i < request->header_count; ++i)
    {
        if (reader->stream && equal(request->headers[i].name, "Accept-Encoding")) continue;
        if (!append_text(reader, buffer, used, request->headers[i].name) || !append_text(reader, buffer, used, ": ") ||
            !append_text(reader, buffer, used, request->headers[i].value) || !append_text(reader, buffer, used, "\r\n")) return false;
    }
    if (request->body_size || !strcmp(method, "POST"))
    {
        snprintf(length, sizeof(length), "%zu", request->body_size);
        if (!append_text(reader, buffer, used, "Content-Length: ") || !append_text(reader, buffer, used, length) ||
            !append_text(reader, buffer, used, "\r\n")) return false;
    }
    return append_text(reader, buffer, used, "\r\n");
}

static bool send_request(http_reader_t *reader)
{
    size_t size = 0, used = 0;
    reader->response->stage = "request-build";
    if (!request_headers(reader, NULL, &size)) return false;
    char *headers = epd_app_alloc(size + 1, EPD_APP_PSRAM);
    if (!headers) return fail(reader, "request-alloc", -RT_ENOMEM);
    bool ok = request_headers(reader, headers, &used);
    if (ok)
    {
        headers[used] = '\0';
        reader->response->stage = "request-write";
        ok = tls_write(reader, headers, used);
    }
    epd_app_free(headers);
    return ok && tls_write(reader, reader->request->body, reader->request->body_size);
}

static bool number(const char *value, unsigned base, size_t *result, const char **end)
{
    size_t total = 0;
    const char *p = value;
    for (;; ++p)
    {
        unsigned ch = lower((unsigned char)*p);
        unsigned n = digit((unsigned char)ch) ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : base;
        if (n >= base) break;
        if (total > (SIZE_MAX - n) / base) return false;
        total = total * base + n;
    }
    if (p == value) return false;
    *end = p;
    *result = total;
    return true;
}

static bool split_header(char *line, char **value)
{
    char *p = line;
    while (token((unsigned char)*p)) ++p;
    if (p == line || *p != ':') return false;
    *p++ = '\0';
    while (*p == ' ' || *p == '\t') ++p;
    *value = p;
    p += strlen(p);
    while (p > *value && (p[-1] == ' ' || p[-1] == '\t')) --p;
    *p = '\0';
    return true;
}

static bool header_callback(http_reader_t *reader, const char *name, const char *value)
{
    if (expired(reader)) return false;
    if (reader->request->on_header) {
        epd_memory_owner_t previous = 0;
        if (!callback_enter(reader, &previous)) return false;
        bool accepted = reader->request->on_header(reader->request->user, name, value);
        callback_leave(previous);
        if (!accepted) return fail(reader, "header-cancelled", -RT_ERROR);
    }
    return !expired(reader);
}

static int header_line(http_reader_t *reader, char *line, size_t *total)
{
    int n = read_line(reader, line);
    if (n < 0) return -1;
    if ((size_t)n + 2 > HEADERS_LIMIT - *total)
    {
        fail(reader, "headers-limit", -RT_EFULL);
        return -1;
    }
    *total += (size_t)n + 2;
    return n;
}

static bool receive_body(http_reader_t *reader, char *line, char **body, size_t *used, bool *gzip)
{
    size_t total = 0, capacity = 0, length = 0;
    bool has_length = false, chunked = false, has_encoding = false;
    int status = 0;
    for (unsigned interim = 0;; ++interim)
    {
        reader->response->stage = "status-read";
        int n = header_line(reader, line, &total);
        if (n < 0) return false;
        if (n < 12 || (strncmp(line, "HTTP/1.0 ", 9) && strncmp(line, "HTTP/1.1 ", 9)) ||
            line[9] < '1' || line[9] > '5' || !digit((unsigned char)line[10]) ||
            !digit((unsigned char)line[11]) || (n > 12 && line[12] != ' '))
            return fail(reader, "status-read", -RT_EINVAL);
        status = (line[9] - '0') * 100 + (line[10] - '0') * 10 + line[11] - '0';
        reader->response->status = status;
        if (reader->stream_response) reader->stream_response->status = status;
        if (status == 101 || interim >= 8) return fail(reader, "http-status", -RT_EINVAL);
        has_length = chunked = has_encoding = *gzip = false;
        for (;;)
        {
            char *value;
            reader->response->stage = "headers-read";
            n = header_line(reader, line, &total);
            if (n < 0) return false;
            if (!n) break;
            if (!split_header(line, &value)) return fail(reader, "headers-read", -RT_EINVAL);
            if (equal(line, "content-length"))
            {
                size_t parsed;
                const char *end;
                if (!number(value, 10, &parsed, &end) || *end || (has_length && length != parsed))
                    return fail(reader, "headers-content-length", -RT_EINVAL);
                length = parsed;
                has_length = true;
            }
            else if (equal(line, "transfer-encoding"))
            {
                if (chunked || !equal(value, "chunked"))
                    return fail(reader, "headers-transfer-encoding", -RT_EINVAL);
                chunked = true;
            }
            else if (equal(line, "content-encoding"))
            {
                if (reader->stream && !equal(value, "identity"))
                    return fail(reader, "content-encoding", -RT_EINVAL);
                if (has_encoding || (!equal(value, "gzip") && !equal(value, "identity")))
                    return fail(reader, "headers-content-encoding", -RT_EINVAL);
                *gzip = equal(value, "gzip");
                has_encoding = true;
            }
            if (status >= 200 && !header_callback(reader, line, value)) return false;
        }
        if ((chunked && has_length) || ((status < 200 || status == 204) && (chunked || has_length)))
            return fail(reader, "headers-framing", -RT_EINVAL);
        if (status >= 200) break;
    }
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] rx status=%d hdr_bytes=%u ms=%u\n", status, (unsigned)total,
               trace_ms(reader->start));
#endif
    reader->error_status = status >= 300;
    if (reader->stream && reader->error_status) reader->limit = EPD_HTTP_STREAM_ERROR_BODY_LIMIT;
    if (status == 204 || status == 304)
    {
        *gzip = false;
        reader->http_complete = true;
        return body_reserve(reader, body, 0, &capacity, 0, true);
    }
    if (chunked)
    {
        for (;;)
        {
            size_t chunk;
            const char *end;
            reader->response->stage = "chunk-size";
            int n = read_line(reader, line);
            if (n < 0) return false;
            if (!number(line, 16, &chunk, &end) || (*end && *end != ';'))
                return fail(reader, "chunk-size", -RT_EINVAL);
            if (!chunk) break;
            if (diagnostic_limit(reader, *used)) return true;
            if (!(reader->stream && reader->error_status) && chunk > reader->limit - *used)
                return fail(reader, "body-limit", -RT_EFULL);
            if (!reader->stream && !body_reserve(reader, body, *used, &capacity, *used + chunk, false)) return false;
            reader->response->stage = "chunk-read";
            if (!read_exact(reader, *body, chunk, used, false)) return false;
            if (reader->stopped) return true;
            reader->response->stage = "chunk-terminator";
            n = read_line(reader, line);
            if (n < 0) return false;
            if (n) return fail(reader, "chunk-terminator", -RT_EINVAL);
        }
        for (;;)
        {
            char *value;
            reader->response->stage = "trailers-read";
            int n = header_line(reader, line, &total);
            if (n < 0) return false;
            if (!n) break;
            if (!split_header(line, &value) || equal(line, "content-length") ||
                equal(line, "transfer-encoding") || equal(line, "content-encoding"))
                return fail(reader, "trailers-read", -RT_EINVAL);
            if (!header_callback(reader, line, value)) return false;
        }
    }
    else if (has_length)
    {
        if (!body_reserve(reader, body, 0, &capacity, length, true)) return false;
        if (reader->stream && !reader->error_status && length > reader->limit)
            return fail(reader, "body-limit", -RT_EFULL);
        reader->response->stage = "body-read";
        if (!read_exact(reader, *body, length, used, true)) return false;
        reader->http_complete = *used == length;
        if (reader->stopped) return true;
    }
    else
    {
        for (;;)
        {
            if (diagnostic_limit(reader, *used)) return true;
            reader->response->stage = "body-eof";
            size_t want = IO_SLICE;
            if (reader->stream && reader->error_status && want > reader->limit - *used)
                want = reader->limit - *used;
            int count = tls_read(reader, reader->buffer, want);
            /* Only authenticated TLS close_notify completes an EOF body. A
             * bare TCP FIN cannot distinguish a complete body from truncation. */
            if (count == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) break;
            if (count <= 0) return false;
            if ((size_t)count > want) return fail(reader, "body-read", -RT_EINVAL);
            if (reader->stream)
            {
                if (!deliver(reader, (size_t)count, used)) return false;
                if (reader->stopped) return true;
                continue;
            }
            if ((size_t)count > reader->limit - *used) return fail(reader, "body-limit", -RT_EFULL);
            if (!body_reserve(reader, body, *used, &capacity, *used + (size_t)count, false)) return false;
            memcpy(*body + *used, reader->buffer, (size_t)count);
            *used += (size_t)count;
        }
    }
    reader->http_complete = true;
    return body_reserve(reader, body, *used, &capacity, *used, true);
}

static uint64_t deadline_ticks(uint32_t milliseconds, uint32_t fallback)
{
    return ((uint64_t)(milliseconds ? milliseconds : fallback) * RT_TICK_PER_SECOND + 999u) / 1000u;
}

bool epd_http_core_perform(http_reader_t *reader, char **body, size_t *used, bool *gzip)
{
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    connection_diag_t diag = {.ssl_state = -1};
    diag.started = diag.mark = rt_tick_get();
    diag.active = 5;
    diag.stage = "prepare";
#define CONNECTION_RETURN(value) do { bool result = (value); \
    connection_report(&diag, reader, reader->phase, result); return result; } while (0)
#else
#define CONNECTION_RETURN(value) return (value)
#endif
    const epd_http_request_t *request = reader->request;
    const epd_http_stream_request_t *stream = reader->stream;
    char *line = NULL;
    bool complete = false;
    if (!request) CONNECTION_RETURN(fail(reader, "request-invalid", -RT_EINVAL));
    reader->start = reader->progress = reader->phase_start = rt_tick_get();
    reader->port = stream && stream->port ? stream->port : 443;
    reader->plain = reader->port == 80u;
    reader->timeout_ticks = deadline_ticks(stream ? stream->total_timeout_ms : request->timeout_ms,
                                            stream ? 300000u : 30000u);
    if (stream)
    {
        reader->connect_ticks = deadline_ticks(stream->connect_timeout_ms, 30000u);
        reader->send_ticks = deadline_ticks(stream->send_idle_timeout_ms, 30000u);
        reader->first_ticks = deadline_ticks(stream->first_data_timeout_ms, 90000u);
        reader->idle_ticks = deadline_ticks(stream->idle_timeout_ms, 60000u);
        if (stream->total_timeout_ms > 900000u || reader->connect_ticks > (rt_tick_t)-1 ||
            reader->send_ticks > (rt_tick_t)-1 || reader->first_ticks > (rt_tick_t)-1 ||
            reader->idle_ticks > (rt_tick_t)-1)
            CONNECTION_RETURN(fail(reader, "request-timeout", -RT_EINVAL));
    }
    /* Unsigned subtraction remains valid through one monotonic tick wrap. */
    if (reader->timeout_ticks > (rt_tick_t)-1) CONNECTION_RETURN(fail(reader, "request-timeout", -RT_EINVAL));
    reader->limit = request->body_limit && request->body_limit < SIZE_MAX ? request->body_limit : SIZE_MAX - 1;
    network_snapshot(&reader->route);
    if (!reader->route.ready) local_route(reader, 0, false);
    if (expired(reader) || !request_valid(reader)) CONNECTION_RETURN(false);
    line = epd_app_alloc(LINE_SIZE, EPD_APP_PSRAM);
    if (!line) CONNECTION_RETURN(fail(reader, "headers-alloc", -RT_ENOMEM));
    reader->buffer = epd_app_alloc(IO_SLICE, EPD_APP_PSRAM);
    if (!reader->buffer) { fail(reader, "receive-alloc", -RT_ENOMEM); goto finish; }
    reader->tls = stream ? epd_app_alloc(sizeof(*reader->tls), EPD_APP_PSRAM) : rt_calloc(1, sizeof(*reader->tls));
    if (!reader->tls) { fail(reader, "tls-session-alloc", -RT_ENOMEM); goto finish; }
    if (stream) memset(reader->tls, 0, sizeof(*reader->tls));
    trace_request(reader, "alloc-ok", 0);
    reader->response->stage = "tls-init";
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    connection_mark(&diag, 0, "tls-init");
#endif
    reader->response->detail = mbedtls_client_init(reader->tls, "epd-http", 8);
    trace_request(reader, "tls-init", reader->response->detail);
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    diag.last_ret = reader->response->detail;
#endif
    if (reader->response->detail || expired(reader)) goto finish;
#if defined(BUILD_DLMODULE)
    /* 明文 80 端口由 plain_recv/plain_send 直连（会话结构体只用来存 fd），
     * 不需要主机名、根证书链和 SSL 上下文。若也走 context，会白白拉起 18 张
     * 根证书和两个 16 KB 的 SSL 收发缓冲（合计约 80 KB），必然超出流式请求
     * 额度（2026-11-26 日志：music.163.com:80 的 302 探测在 tls-context 报
     * -0x7f00 = ALLOC_FAILED）。 */
    if (reader->plain) goto transport;
#endif
    if (stream)
    {
        size_t length = strlen(request->host) + 1;
        reader->tls->host = epd_app_alloc(length, EPD_APP_PSRAM);
        if (reader->tls->host) memcpy(reader->tls->host, request->host, length);
    }
    else reader->tls->host = rt_strdup(request->host);
    if (!reader->tls->host) { fail(reader, "tls-host-alloc", -RT_ENOMEM); goto finish; }
    reader->response->stage = "tls-context";
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    connection_mark(&diag, 1, "tls-context");
#endif
    reader->response->detail = mbedtls_client_context(reader->tls);
    trace_request(reader, "tls-context", reader->response->detail);
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    diag.last_ret = reader->response->detail;
#endif
    if (reader->response->detail || expired(reader)) goto finish;
    if (reader->tls->conf.authmode != MBEDTLS_SSL_VERIFY_REQUIRED)
    { fail(reader, "tls-authmode", -RT_ERROR); goto finish; }
#if defined(BUILD_DLMODULE)
transport:
#endif
    if (!tls_connect(reader CONNECTION_PASS)) goto finish;
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    connection_mark(&diag, 5, NULL);
#endif
    reader->phase = 1;
    reader->progress = rt_tick_get();
    if (!send_request(reader)) goto finish;
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] tx ms=%u\n", trace_ms(reader->start));
#endif
    reader->phase = 2;
    reader->phase_start = reader->progress = rt_tick_get();
    if (stream && stream->on_sent)
    {
        if (!sent_callback(reader)) goto finish;
        if (expired(reader)) goto finish;
    }
    complete = receive_body(reader, line, body, used, gzip) && !expired(reader);
finish:
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    /* Stop connection timing before teardown and retain its original stage:
     * expired() may already have replaced the public stage with a timeout. */
    connection_mark(&diag, 5, NULL);
    unsigned diagnostic_phase = reader->phase;
#endif
    /* Once reception ends, only cancellation, route and total time apply. */
    if (stream) reader->phase = 3;
    epd_app_free(line);
    epd_app_free(reader->buffer);
    reader->buffer = NULL;
    /* SDK tls_free is rt_free; MEMHEAP_AS_HEAP finds the owning PSRAM heap.
     * Release record buffers here before the legacy wrapper allocates gzip. */
    if (reader->tls) mbedtls_client_close(reader->tls);
    reader->tls = NULL;
    if (stream && complete) complete = !expired(reader);
    if (!complete && !reader->response->detail) reader->response->detail = -RT_ERROR;
#if defined(BUILD_DLMODULE)
    /* Single summary line: correlates every stage above with the final result. */
    rt_kprintf("[http] end complete=%d status=%d body=%u stage=%s detail=%d verify=%lx ms=%u\n",
               complete, reader->response->status, (unsigned)(used ? *used : 0),
               reader->response->stage ? reader->response->stage : "-", reader->response->detail,
               (unsigned long)reader->response->verify_flags, trace_ms(reader->start));
#endif
#if defined(EPD_INPUT_TEST_ENABLED) && EPD_INPUT_TEST_ENABLED
    connection_report(&diag, reader, diagnostic_phase, complete);
#endif
    return complete;
#undef CONNECTION_RETURN
}

bool epd_http_stream_perform(const epd_http_stream_request_t *request,
                             epd_http_stream_response_t *response)
{
    epd_http_request_t base = {0};
    epd_http_response_t diagnostics = {0};
    http_reader_t reader = {0};
    char *body = NULL;
    size_t used = 0;
    bool gzip = false, complete = false;
    uint32_t response_size;
    if (!response || response->struct_size < sizeof(*response) || response->version != EPD_HTTP_STREAM_VERSION)
        return false;
    response_size = response->struct_size;
    memset(response, 0, sizeof(*response));
    response->struct_size = response_size;
    response->version = EPD_HTTP_STREAM_VERSION;
    reader.response = &diagnostics;
    if (!request || request->struct_size < sizeof(*request) || request->version != EPD_HTTP_STREAM_VERSION ||
        (request->options & ~EPD_HTTP_STREAM_FIRST_BODY_DATA) || !request->on_body)
    {
        fail(&reader, "request-version-options", -RT_EINVAL);
        goto finish;
    }
    base.host = request->host;
    base.path = request->path;
    base.method = request->method;
    base.headers = request->headers;
    base.header_count = request->header_count;
    base.body = request->body;
    base.body_size = request->body_size;
    base.body_limit = request->body_limit;
    base.cancelled = request->cancelled;
    base.on_header = request->on_header;
    base.user = request->user;
    reader.request = &base;
    reader.stream = request;
    reader.stream_response = response;
#if defined(RT_USING_MEMHEAP_OWNER) && defined(RT_USING_THREAD_MEM_CONTEXT)
    reader.callback_owner = rt_thread_mem_context_get(RT_NULL);
#endif
    if (request->cancelled && request->cancelled(request->user)) {
        fail(&reader, "cancelled", -RT_EINTR); goto finish;
    }
#if defined(BUILD_DLMODULE)
    rt_tick_t stream_start = rt_tick_get();
    /* The receive counters are static; clear them per request, otherwise the
     * first report of a new connection mixes in the previous one's bytes. */
    s_recv_report = 0;
    s_recv_report_bytes = s_recv_report_calls = s_recv_report_want = 0;
    s_recv_report_error = 0;
#endif
    reader.memory_work = epd_activity_work_open(
        request->port == 80u ? STREAM_WORK_PSRAM : STREAM_WORK_TLS_PSRAM, STREAM_WORK_SRAM);
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] work open ok=%d ms=%u\n", reader.memory_work != NULL, trace_ms(stream_start));
#endif
    if (!reader.memory_work) { fail(&reader, "memory-admission", -RT_ENOMEM); goto finish; }
    epd_activity_guard_t memory_guard;
    if (!epd_activity_work_enter(reader.memory_work, &memory_guard)) {
        epd_activity_work_close(reader.memory_work);
        fail(&reader, "memory-stopped", -RT_ENOMEM); goto finish;
    }
#if defined(BUILD_DLMODULE)
    rt_kprintf("[http] work enter ms=%u\n", trace_ms(stream_start));
#endif
    complete = epd_http_core_perform(&reader, &body, &used, &gzip);
    epd_activity_work_leave(&memory_guard);
    epd_activity_work_close(reader.memory_work);
finish:
    response->status = diagnostics.status;
    response->verify_flags = diagnostics.verify_flags;
    response->http_complete = reader.http_complete;
    response->stage = complete ? (response->error_body_truncated ? "http-error-body-limit" :
        response->protocol_complete ? "protocol-complete" : "complete") : diagnostics.stage;
    response->detail = complete ? 0 : diagnostics.detail;
    return complete;
}

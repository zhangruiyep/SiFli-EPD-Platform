/* SPDX-License-Identifier: Apache-2.0 */
/* 封面：按 UI 实际显示的像素尺寸向网易云 CDN 要 JPEG 缩略图（imageView 接口），
 * 下载后用硬件 JPEGD 解码，再由 EPIC 缩放到目标尺寸并抖动成 4 级灰度，展开成
 * L8 直接作为 LVGL 图片源（与 8bpp 显示缓冲同格式）。整个流程只在播放前的
 * 预取阶段执行一次。 */
#include "musicol_internal.h"

#include "epd_http.h"
#include "epd_image.h"
#include "epd_memory.h"

static bool cover_cancelled(void *user)
{
    (void)user;
    return musicol_cancelled();
}

/* 从 picUrl 拆出 host 与 path；只保留两个公开 scheme，其余交给 443/TLS。 */
static bool split_url(const char *url, char *host, size_t host_capacity, char *path,
                      size_t path_capacity)
{
    const char *p = url;
    if (!strncmp(p, "https://", 8)) p += 8;
    else if (!strncmp(p, "http://", 7)) p += 7;
    else return false;

    const char *slash = strchr(p, '/');
    size_t length = slash ? (size_t)(slash - p) : strlen(p);
    if (length == 0 || length >= host_capacity) return false;
    memcpy(host, p, length);
    host[length] = '\0';
    char *colon = strchr(host, ':');
    if (colon) *colon = '\0';
    if (!host[0]) return false;

    if (rt_snprintf(path, path_capacity, "%s", slash ? slash : "/") >= (int)path_capacity)
        return false;
    return true;
}

/* 网易云 CDN 对 ?param=WxH 实际回 PNG，硬件 JPEGD 解不了；改用七牛 imageView
 * 接口并显式指定 jpg，仍然按显示像素出缩略图（实测 220 约 8 KB）。 */
static bool add_param(char *path, size_t capacity, unsigned pixels)
{
    size_t length = strlen(path);
    const char *separator = strchr(path, '?') ? "&" : "?";
    int written = rt_snprintf(path + length, capacity - length,
                              "%simageView&thumbnail=%ux%u&type=jpg", separator, pixels, pixels);
    return written > 0 && (size_t)written < capacity - length;
}

/* 二进制下载：JPEG 里必然有 0x00，不能复用只收文本的 musicol_https_get。 */
static uint8_t *cover_get(const char *host, const char *path, long *size)
{
    epd_http_response_t response = {0};
    const epd_http_header_t headers[] = {
        {"Accept", "image/*"},
        {"User-Agent", "Mozilla/5.0"},
    };
    const epd_http_request_t request = {
        .host = host,
        .path = path,
        .method = "GET",
        .headers = headers,
        .header_count = sizeof(headers) / sizeof(headers[0]),
        .timeout_ms = 20000,
        .body_limit = 262144,
        .cancelled = cover_cancelled,
    };
    bool ok = epd_http_perform(&request, &response);
    uint8_t *body = NULL;
    if (ok && response.status == 200 && response.body && response.size > 0)
    {
        body = (uint8_t *)response.body;
        if (size) *size = (long)response.size;
        response.body = NULL;
        response.size = 0;
    }
    rt_kprintf("[musicol] cover %s ok=%d status=%d bytes=%u stage=%s ms=%lu\n", host, ok,
               response.status, (unsigned)(size && body ? *size : 0),
               response.stage ? response.stage : "-", musicol_ms());
    epd_http_response_clear(&response);
    return body;
}

/* 只用 SOF 段里的真实尺寸：服务端偶尔忽略 param，按实际宽高解码再由 EPIC
 * 缩放到显示尺寸，比假定请求尺寸更稳。 */
static bool jpeg_size(const uint8_t *data, size_t size, unsigned *width, unsigned *height)
{
    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t i = 2;
    while (i + 4 <= size)
    {
        if (data[i] != 0xFF)
        {
            ++i;
            continue;
        }
        uint8_t marker = data[i + 1];
        if (marker == 0xFF || marker == 0x00 || marker == 0xD8 ||
            (marker >= 0xD0 && marker <= 0xD7))
        {
            i += (marker == 0xFF) ? 1 : 2;
            continue;
        }
        if (marker == 0xD9) return false;
        unsigned length = ((unsigned)data[i + 2] << 8) | data[i + 3];
        if (length < 2) return false;
        if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 &&
            marker != 0xCC)
        {
            if (i + 9 > size) return false;
            *height = ((unsigned)data[i + 5] << 8) | data[i + 6];
            *width = ((unsigned)data[i + 7] << 8) | data[i + 8];
            return *width > 0 && *height > 0;
        }
        i += 2u + length;
    }
    return false;
}

void musicol_cover_load(musicol_track_t *track, const char *url)
{
    if (!track || !track->cover_data || track->cover_px < 2 || !url || !url[0]) return;

    unsigned pixels = track->cover_px;
    char host[MUSICOL_HOST_MAX];
    char path[MUSICOL_PATH_MAX];
    if (!split_url(url, host, sizeof(host), path, sizeof(path)) ||
        !add_param(path, sizeof(path), pixels))
    {
        rt_kprintf("[musicol] cover url unsupported url=%s ms=%lu\n", url, musicol_ms());
        track->cover_px = 0;
        return;
    }

    long size = 0;
    uint8_t *body = cover_get(host, path, &size);
    if (!body)
    {
        track->cover_px = 0;
        return;
    }

    unsigned width = 0, height = 0;
    epd_jpeg_layout_t layout;
    void *input_memory = NULL, *output_memory = NULL;
    bool ok = jpeg_size(body, (size_t)size, &width, &height) &&
              epd_image_jpeg_layout(width, height, &layout);
    if (ok)
    {
        size_t input_size = RT_ALIGN((size_t)size, 32);
        input_memory = epd_app_alloc(input_size + 31, EPD_APP_PSRAM);
        output_memory = epd_app_alloc(layout.buffer_size + 63, EPD_APP_PSRAM);
        ok = input_memory && output_memory;
    }
    if (ok)
    {
        uint8_t *input = (uint8_t *)RT_ALIGN((rt_ubase_t)input_memory, 32);
        uint8_t *output = (uint8_t *)RT_ALIGN((rt_ubase_t)output_memory, 64);
        memset(input, 0, RT_ALIGN((size_t)size, 32));
        memcpy(input, body, (size_t)size);
        ok = epd_image_jpeg_decode(input, (size_t)size, &layout, output, cover_cancelled, NULL);
        if (ok)
        {
            /* EPIC 先抖成 4 级灰度并打包 4bpp，再原地从后往前展开成 L8：
             * 面板驱动只取 L8 的高 4 位，所以 level << 4 正好落回该灰度级。 */
            unsigned packed_stride = pixels / 2u;
            size_t capacity = RT_ALIGN((size_t)packed_stride * pixels, 32);
            ok = epd_image_epic_gray_transform(output + layout.work_size, layout.stride,
                                               0, 0, width, height, track->cover_data, pixels,
                                               pixels, packed_stride, capacity, true, true,
                                               cover_cancelled, NULL);
            if (ok)
            {
                uint32_t count = (uint32_t)pixels * pixels;
                for (uint32_t i = count; i-- > 0;)
                {
                    uint8_t packed = track->cover_data[i >> 1];
                    uint8_t level = (i & 1u) ? (packed & 0x0Fu) : (uint8_t)(packed >> 4);
                    track->cover_data[i] = (uint8_t)(level << 4);
                }
            }
        }
        else
        {
            rt_kprintf("[musicol] cover decode failed %ux%u ms=%lu\n", width, height,
                       musicol_ms());
        }
    }
    else
    {
        rt_kprintf("[musicol] cover memory failed %ux%u ms=%lu\n", width, height,
                   musicol_ms());
    }
    epd_app_free(output_memory);
    epd_app_free(input_memory);
    epd_app_free(body);
    if (!ok) track->cover_px = 0;
    else rt_kprintf("[musicol] cover ready %ux%u -> %u ms=%lu\n", width, height, pixels,
                    musicol_ms());
}

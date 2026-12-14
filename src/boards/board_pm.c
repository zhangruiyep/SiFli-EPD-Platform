/* SPDX-License-Identifier: Apache-2.0 */
#include "board_pm.h"
#include <rtthread.h>
#include <rtdevice.h>
#include <rthw.h>
#include "board.h"
#include "mem_section.h"
#include <string.h>

#if defined(BSP_USING_PM) && defined(PM_DEEP_ENABLE)
#include "bf0_pm.h"
#include "bf0_hal_aon.h"
#include <drivers/pin.h>
#include "drv_gpio.h"
#include "drv_io.h"
#ifdef BSP_USING_NOR_FLASH2
#include "drv_flash.h"
#endif
#include "drv_lcd.h"
#include "epd_panel_pm.h"
#include "bsp_touch_pm.h"
#include "bsp_touch_ft5446.h"
#include "platform/epd_power.h"
#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
#include <finsh.h>
#endif
#if defined(BSP_USING_SDMMC2) && defined(PKG_USING_EPD_SDCARD)
#include <drivers/mmcsd_core.h>
#include <drivers/sd.h>
#include <dfs_fs.h>
#include <dfs_file.h>
#include <dfs_posix.h>
#include "sdcard.h"
#include "sdcard_sdio_bridge.h"
#include "bsp_tf_card.h"
#include "storage.h"

/* Tuned above the ~14.6 s PPK2-measured cold-reinit break-even (~2.0 mC / 137 uA)
 * and aligned to 2x FOREGROUND_STANDBY_MAX_WAIT_MS (10 s) for zero extra wakes. */
#ifndef BOARD_PM_TF_POWEROFF_IDLE_MS
#define BOARD_PM_TF_POWEROFF_IDLE_MS 20000u
#endif
#define BOARD_PM_TF_POST_WRITE_GUARD_MS 2000u
#define BOARD_PM_TF_MIN_POWEROFF_MS     20u
#define BOARD_PM_TF_REINIT_POLL_MS      2u
#define BOARD_PM_TF_REINIT_TIMEOUT_MS   1000u

static struct rt_mmcsd_host *tf_host;
static const struct rt_mmcsd_host_ops *sdk_tf_ops;
static struct rt_mmcsd_host_ops board_tf_ops;
static bool tf_clock_parked, tf_clock_eligible;
static bool tf_silent_powered_off, tf_silent_fault, tf_reinit_in_progress;
static struct rt_mmcsd_card *tf_saved_card;
static uint32_t tf_saved_cid[4];
static uint32_t tf_saved_clock;
static uint8_t tf_saved_bus_width;
static uint16_t tf_saved_vdd;
static rt_tick_t tf_last_io_tick, tf_last_write_tick, tf_poweroff_tick;
static bool tf_io_seen, tf_write_seen;
static uint32_t tf_clock_parks, tf_clock_resumes;
static uint32_t tf_poweroffs, tf_poweroff_resumes, tf_poweroff_resume_fails;
static uint32_t tf_last_resume_us;

static uint32_t board_tf_ticks_to_ms(rt_tick_t ticks)
{
    return (uint32_t)(((uint64_t)ticks * 1000u) / RT_TICK_PER_SECOND);
}

static bool board_tf_has_open_writer(void)
{
    bool busy = false;
    dfs_lock();
    struct dfs_fdtable *table = dfs_fdtable_get();
    for (unsigned i = 0; i < table->maxfd; ++i)
    {
        const struct dfs_fd *fd = table->fds[i];
        if (fd && fd->ref_count && fd->fs && fd->fs->path &&
            (fd->flags & (O_WRONLY | O_RDWR)) &&
            strcmp(fd->fs->path, STORAGE_SD_ROOT) == 0)
        {
            busy = true;
            break;
        }
    }
    dfs_unlock();
    return busy;
}

static void board_tf_apply_iocfg_locked(struct rt_mmcsd_host *host)
{
    sdk_tf_ops->set_iocfg(host, &host->io_cfg);
}

static rt_err_t board_tf_send_app_cmd_locked(struct rt_mmcsd_host *host,
                                             struct rt_mmcsd_card *card,
                                             struct rt_mmcsd_cmd *cmd,
                                             int retry)
{
    rt_err_t err = -RT_ERROR;
    for (int i = 0; i <= retry; ++i)
    {
        struct rt_mmcsd_cmd app;
        memset(&app, 0, sizeof(app));
        app.cmd_code = APP_CMD;
        if (card)
        {
            app.arg = card->rca << 16;
            app.flags = RESP_R1 | CMD_AC;
        }
        else
        {
            app.arg = 0;
            app.flags = RESP_R1 | CMD_BCR;
        }
        err = mmcsd_send_cmd(host, &app, 0);
        if (err != RT_EOK) continue;
        if (!(app.resp[0] & R1_APP_CMD))
        {
            err = -RT_ERROR;
            continue;
        }
        err = mmcsd_send_cmd(host, cmd, 0);
        if (err == RT_EOK) break;
    }
    return err;
}

static rt_err_t board_tf_send_app_op_cond_fast(struct rt_mmcsd_host *host,
                                               rt_uint32_t ocr,
                                               rt_uint32_t *rocr)
{
    struct rt_mmcsd_cmd cmd;
    rt_err_t err = -RT_ETIMEOUT;
    unsigned max_polls = BOARD_PM_TF_REINIT_TIMEOUT_MS / BOARD_PM_TF_REINIT_POLL_MS;
    for (unsigned i = 0; i < max_polls; ++i)
    {
        memset(&cmd, 0, sizeof(cmd));
        cmd.cmd_code = SD_APP_OP_COND;
        cmd.arg = ocr;
        cmd.flags = RESP_R3 | CMD_BCR;
        err = board_tf_send_app_cmd_locked(host, RT_NULL, &cmd, 3);
        if (err != RT_EOK) return err;
        if (cmd.resp[0] & CARD_BUSY)
        {
            if (rocr) *rocr = cmd.resp[0];
            return RT_EOK;
        }
        if (rt_pin_read(EPD_SDCARD_DETECT_PIN) != PIN_LOW) return -RT_EIO;
        rt_thread_mdelay(BOARD_PM_TF_REINIT_POLL_MS);
    }
    return -RT_ETIMEOUT;
}

static rt_err_t board_tf_switch_highspeed_locked(struct rt_mmcsd_card *card)
{
    struct rt_mmcsd_host *host = card->host;
    if (!(host->flags & MMCSD_SUP_HIGHSPEED) || card->scr.sd_version < SCR_SPEC_VER_1)
        return RT_EOK;

    rt_uint8_t *buf = (rt_uint8_t *)rt_malloc(64);
    if (!buf) return -RT_ENOMEM;

    struct rt_mmcsd_req req;
    struct rt_mmcsd_cmd cmd;
    struct rt_mmcsd_data data;
    memset(&req, 0, sizeof(req));
    memset(&cmd, 0, sizeof(cmd));
    memset(&data, 0, sizeof(data));
    cmd.cmd_code = SD_SWITCH;
    cmd.arg = 0x80FFFFF1u;
    cmd.flags = RESP_R1 | CMD_ADTC;
    data.blksize = 64;
    data.blks = 1;
    data.flags = DATA_DIR_READ;
    data.buf = (rt_uint32_t *)buf;
    mmcsd_set_data_timeout(&data, card);
    req.cmd = &cmd;
    req.data = &data;
    mmcsd_send_request(host, &req);
    rt_err_t err = cmd.err ? cmd.err : data.err;
    if (err == RT_EOK && (buf[16] & 0x0Fu) != 1u) err = -RT_ERROR;
    rt_free(buf);
    return err;
}

static void board_tf_patch_outer_rca(struct rt_mmcsd_req *req, uint32_t old_rca, uint32_t new_rca)
{
    if (!req || !req->cmd || old_rca == new_rca) return;
    uint32_t code = req->cmd->cmd_code;
    if (code == SELECT_CARD || code == SEND_CSD || code == SEND_CID ||
        code == SEND_STATUS || code == APP_CMD)
    {
        if ((req->cmd->arg >> 16) == old_rca)
            req->cmd->arg = (new_rca << 16) | (req->cmd->arg & 0xFFFFu);
    }
}

static rt_err_t board_tf_reinit_once_locked(struct rt_mmcsd_host *host,
                                            struct rt_mmcsd_card *card,
                                            uint32_t settle_ms,
                                            uint32_t *out_rca)
{
    if (rt_pin_read(EPD_SDCARD_DETECT_PIN) != PIN_LOW) return -RT_EIO;

    bsp_tf_card_set_power(true);
    rt_thread_mdelay(settle_ms);
    if (rt_pin_read(EPD_SDCARD_DETECT_PIN) != PIN_LOW) return -RT_EIO;

    bsp_tf_card_connect_bus();
    CLEAR_BIT(hwp_sdmmc2->CLKCR, SD_CLKCR_STOP_CLK);

    host->io_cfg.vdd = tf_saved_vdd;
    host->io_cfg.chip_select = MMCSD_CS_IGNORE;
    host->io_cfg.bus_mode = MMCSD_BUSMODE_OPENDRAIN;
    host->io_cfg.bus_width = MMCSD_BUS_WIDTH_1;
    host->io_cfg.clock = host->freq_min ? host->freq_min : 400000u;
    host->io_cfg.power_mode = MMCSD_POWER_UP;
    board_tf_apply_iocfg_locked(host);
    rt_thread_mdelay(1);

    host->io_cfg.power_mode = MMCSD_POWER_ON;
    board_tf_apply_iocfg_locked(host);
    /* >= 74 SDCLK cycles at 400 kHz (~185 us); 1 ms gives >5x margin. */
    rt_thread_mdelay(1);

    struct rt_mmcsd_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd_code = GO_IDLE_STATE;
    cmd.arg = 0;
    cmd.flags = RESP_NONE | CMD_BC;
    rt_err_t err = mmcsd_send_cmd(host, &cmd, 0);
    if (err != RT_EOK) return err;
    rt_thread_mdelay(1);

    rt_uint32_t ocr = (3u << tf_saved_vdd) & host->valid_ocr;
    if (!ocr) ocr = 0x00FF8000u & host->valid_ocr;
    if (mmcsd_send_if_cond(host, ocr) == RT_EOK)
        ocr |= (1u << 30);

    err = board_tf_send_app_op_cond_fast(host, ocr, RT_NULL);
    if (err != RT_EOK) return err;

    rt_uint32_t cid[4];
    err = mmcsd_all_get_cid(host, cid);
    if (err != RT_EOK) return err;
    /* Strict identity check: refuse to resume a different card under live FatFs. */
    if (memcmp(cid, tf_saved_cid, sizeof(cid)) != 0) return -RT_EINVAL;

    rt_uint32_t new_rca = 0;
    err = mmcsd_get_card_addr(host, &new_rca);
    if (err != RT_EOK) return err;

    host->io_cfg.bus_mode = MMCSD_BUSMODE_PUSHPULL;
    board_tf_apply_iocfg_locked(host);

    card->rca = new_rca;
    err = mmcsd_select_card(card);
    if (err != RT_EOK) return err;

    if (card->flags & CARD_FLAG_HIGHSPEED)
    {
        err = board_tf_switch_highspeed_locked(card);
        if (err != RT_EOK) return err;
    }

    if (tf_saved_bus_width == MMCSD_BUS_WIDTH_4)
    {
        memset(&cmd, 0, sizeof(cmd));
        cmd.cmd_code = SD_APP_SET_BUS_WIDTH;
        cmd.arg = MMCSD_BUS_WIDTH_4;
        cmd.flags = RESP_R1 | CMD_AC;
        err = board_tf_send_app_cmd_locked(host, card, &cmd, 3);
        if (err != RT_EOK) return err;
        host->io_cfg.bus_width = MMCSD_BUS_WIDTH_4;
        board_tf_apply_iocfg_locked(host);
    }

    host->io_cfg.clock = tf_saved_clock;
    board_tf_apply_iocfg_locked(host);
    *out_rca = new_rca;
    return RT_EOK;
}

static rt_err_t board_tf_silent_resume_locked(struct rt_mmcsd_host *host,
                                              struct rt_mmcsd_req *outer_req)
{
    struct rt_mmcsd_card *card = host->card;
    if (tf_silent_fault || !card || card != tf_saved_card ||
        rt_pin_read(EPD_SDCARD_DETECT_PIN) != PIN_LOW)
        return -RT_EIO;

    uint32_t old_rca = card->rca;
    uint32_t new_rca = old_rca;
    uint32_t t0 = HAL_GTIMER_READ();

    rt_pm_request(PM_SLEEP_MODE_IDLE);
    tf_reinit_in_progress = true;

    /* Ensure VDD_TF bulk capacitor discharged cleanly before re-powering. */
    uint32_t off_ms = board_tf_ticks_to_ms((rt_tick_t)(rt_tick_get() - tf_poweroff_tick));
    if (off_ms < BOARD_PM_TF_MIN_POWEROFF_MS)
        rt_thread_mdelay(BOARD_PM_TF_MIN_POWEROFF_MS - off_ms);

    rt_err_t err = board_tf_reinit_once_locked(host, card, BSP_TF_POWER_SETTLE_MS, &new_rca);
    if (err != RT_EOK && err != -RT_EINVAL &&
        rt_pin_read(EPD_SDCARD_DETECT_PIN) == PIN_LOW)
    {
        SET_BIT(hwp_sdmmc2->CLKCR, SD_CLKCR_STOP_CLK);
        bsp_tf_card_set_power(false);
        rt_thread_mdelay(BOARD_PM_TF_MIN_POWEROFF_MS);
        err = board_tf_reinit_once_locked(host, card, BSP_TF_POWER_SETTLE_MS + 5u, &new_rca);
    }

    if (err == RT_EOK)
    {
        uint32_t dt = HAL_GTIMER_READ() - t0;
        rt_base_t level = rt_hw_interrupt_disable();
        tf_reinit_in_progress = false;
        tf_silent_powered_off = false;
        tf_clock_parked = false;
        ++tf_poweroff_resumes;
        tf_last_resume_us = (uint32_t)(((uint64_t)dt * 1000000u) / 32768u);
        rt_hw_interrupt_enable(level);
        board_tf_patch_outer_rca(outer_req, old_rca, new_rca);
        rt_pm_release(PM_SLEEP_MODE_IDLE);
        return RT_EOK;
    }

    card->rca = old_rca;
    SET_BIT(hwp_sdmmc2->CLKCR, SD_CLKCR_STOP_CLK);
    bsp_tf_card_set_power(false);
    host->io_cfg.clock = tf_saved_clock;
    host->io_cfg.bus_width = tf_saved_bus_width;
    host->io_cfg.power_mode = MMCSD_POWER_OFF;
    rt_base_t level = rt_hw_interrupt_disable();
    tf_reinit_in_progress = false;
    tf_silent_powered_off = true;
    tf_silent_fault = true;
    ++tf_poweroff_resume_fails;
    rt_hw_interrupt_enable(level);
    rt_pm_release(PM_SLEEP_MODE_IDLE);
    return -RT_EIO;
}

static void board_tf_unpark_locked(bool *was_parked)
{
    bool parked = tf_clock_parked;
    if (parked)
    {
        CLEAR_BIT(hwp_sdmmc2->CLKCR, SD_CLKCR_STOP_CLK);
        tf_clock_parked = false;
        ++tf_clock_resumes;
    }
    if (was_parked) *was_parked = parked;
}

void board_pm_tf_clock_ensure_running(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool was_parked = false;
    board_tf_unpark_locked(&was_parked);
    if (!tf_silent_powered_off && !tf_io_seen)
    {
        tf_last_io_tick = rt_tick_get();
        tf_io_seen = true;
    }
    rt_hw_interrupt_enable(level);
    /* Allow >= 8 SD clock cycles after un-gating before sending the next CMD. */
    if (was_parked) HAL_Delay_us(20);
}

void board_pm_tf_clock_reset(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    tf_clock_parked = false;
    tf_silent_powered_off = false;
    tf_silent_fault = false;
    tf_saved_card = RT_NULL;
    tf_io_seen = false;
    tf_write_seen = false;
    rt_hw_interrupt_enable(level);
}

bool board_pm_tf_is_silent_powered_off(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool off = tf_silent_powered_off;
    rt_hw_interrupt_enable(level);
    return off;
}

static void board_tf_request(struct rt_mmcsd_host *host, struct rt_mmcsd_req *req)
{
    if (!tf_reinit_in_progress)
    {
        if (tf_silent_powered_off)
        {
            if (board_tf_silent_resume_locked(host, req) != RT_EOK)
            {
                if (req && req->cmd) req->cmd->err = -RT_EIO;
                mmcsd_req_complete(host);
                return;
            }
        }
        else
        {
            board_pm_tf_clock_ensure_running();
        }
        rt_tick_t now = rt_tick_get();
        tf_last_io_tick = now;
        tf_io_seen = true;
        if (req && req->data && (req->data->flags & DATA_DIR_WRITE))
        {
            tf_last_write_tick = now;
            tf_write_seen = true;
        }
    }
    sdk_tf_ops->request(host, req);
}

static void board_tf_set_iocfg(struct rt_mmcsd_host *host, struct rt_mmcsd_io_cfg *io_cfg)
{
    if (!tf_reinit_in_progress)
    {
        if (!io_cfg || io_cfg->power_mode == MMCSD_POWER_OFF || !io_cfg->clock)
            board_pm_tf_clock_reset();
        else if (!tf_silent_powered_off)
            board_pm_tf_clock_ensure_running();
    }
    sdk_tf_ops->set_iocfg(host, io_cfg);
}

static bool board_tf_attach_ops_locked(struct rt_mmcsd_host *host)
{
    if (!host || !host->ops || !host->ops->request || !host->ops->set_iocfg) return false;
    if (host->ops != &board_tf_ops)
    {
        if (sdk_tf_ops && sdk_tf_ops != host->ops) return false;
        sdk_tf_ops = host->ops;
        board_tf_ops = *sdk_tf_ops;
        board_tf_ops.request = board_tf_request;
        board_tf_ops.set_iocfg = board_tf_set_iocfg;
        host->ops = &board_tf_ops;
    }
    if (!tf_io_seen)
    {
        tf_last_io_tick = rt_tick_get();
        tf_io_seen = true;
    }
    return true;
}

bool board_pm_tf_maybe_power_down(bool immediate)
{
    if (tf_silent_powered_off) return true;
    if (tf_silent_fault || tf_reinit_in_progress) return false;
    if (!storage_try_lock()) return false;

    bool powered_off = false;
    sdcard_snapshot_t snap;
    sdcard_get_snapshot(&snap);
    if (snap.state != SDCARD_READY || !snap.mounted || !snap.available ||
        snap.export_requested || snap.release_id != 0)
        goto out_storage;

    if (!tf_host) tf_host = sdcard_sdio_find(EPD_SDCARD_DEVICE_NAME);
    struct rt_mmcsd_host *host = tf_host;
    if (!host) goto out_storage;

    /* Read-only open handles (books/fonts) remain valid across transparent reinit;
     * any open writer vetoes silent power-off to protect FAT metadata and writes. */
    if (board_tf_has_open_writer()) goto out_storage;

    if (rt_mutex_take(&host->bus_lock, 0) != RT_EOK) goto out_storage;

    rt_base_t level = rt_hw_interrupt_disable();
    bool ok = !tf_silent_powered_off && !tf_silent_fault && !tf_reinit_in_progress &&
              sdcard_sdio_state(host) == SDCARD_SDIO_DONE &&
              host->card && host->card->card_type == CARD_TYPE_SD &&
              host->card->sdio_function_num == 0 &&
              host->io_cfg.power_mode != MMCSD_POWER_OFF &&
              host->io_cfg.clock != 0 &&
              rt_pin_read(EPD_SDCARD_DETECT_PIN) == PIN_LOW &&
              !(hwp_sdmmc2->SR & (SD_SR_CMD_BUSY | SD_SR_DATA_BUSY)) &&
              HAL_GPIO_ReadPin(hwp_gpio1, 49) == GPIO_PIN_SET &&
              board_tf_attach_ops_locked(host);
    if (ok)
    {
        rt_tick_t now = rt_tick_get();
        uint32_t idle_ms = board_tf_ticks_to_ms((rt_tick_t)(now - tf_last_io_tick));
        uint32_t write_ms = tf_write_seen ?
            board_tf_ticks_to_ms((rt_tick_t)(now - tf_last_write_tick)) : UINT32_MAX;
        if (write_ms < BOARD_PM_TF_POST_WRITE_GUARD_MS ||
            (!immediate && idle_ms < BOARD_PM_TF_POWEROFF_IDLE_MS))
            ok = false;
    }
    if (ok)
    {
        tf_saved_card = host->card;
        memcpy(tf_saved_cid, host->card->resp_cid, sizeof(tf_saved_cid));
        tf_saved_clock = host->io_cfg.clock;
        tf_saved_bus_width = host->io_cfg.bus_width;
        tf_saved_vdd = host->io_cfg.vdd;
        /* Keep clock non-zero so mmcsd_set_data_timeout() never divides by zero
         * before board_tf_request() resumes; MMCSD_POWER_OFF also lets drv_sdio
         * skip frequency-change register touches while U14 is off. */
        host->io_cfg.power_mode = MMCSD_POWER_OFF;
        tf_clock_parked = false;
        tf_silent_powered_off = true;
        tf_poweroff_tick = rt_tick_get();
        ++tf_poweroffs;
    }
    rt_hw_interrupt_enable(level);

    if (ok)
    {
        SET_BIT(hwp_sdmmc2->CLKCR, SD_CLKCR_STOP_CLK);
        bsp_tf_card_set_power(false);
        powered_off = true;
    }
    mmcsd_host_unlock(host);

out_storage:
    storage_unlock();
    return powered_off;
}

uint32_t board_pm_tf_poweroff_remaining_ms(void)
{
    if (tf_silent_powered_off || tf_silent_fault || tf_reinit_in_progress)
        return UINT32_MAX;

    sdcard_snapshot_t snap;
    sdcard_get_snapshot(&snap);
    if (snap.state != SDCARD_READY || !snap.mounted || !snap.available ||
        snap.export_requested || snap.release_id != 0)
        return UINT32_MAX;

    rt_base_t level = rt_hw_interrupt_disable();
    bool active = !tf_silent_powered_off && !tf_silent_fault && !tf_reinit_in_progress &&
                  tf_io_seen;
    rt_tick_t now = rt_tick_get();
    rt_tick_t last_io = tf_last_io_tick;
    bool has_write = tf_write_seen;
    rt_tick_t last_write = tf_last_write_tick;
    rt_hw_interrupt_enable(level);

    if (!active) return UINT32_MAX;

    uint32_t idle_ms = board_tf_ticks_to_ms((rt_tick_t)(now - last_io));
    uint32_t rem_idle = idle_ms >= BOARD_PM_TF_POWEROFF_IDLE_MS ?
                        0u : (BOARD_PM_TF_POWEROFF_IDLE_MS - idle_ms);
    uint32_t rem_write = 0u;
    if (has_write)
    {
        uint32_t write_ms = board_tf_ticks_to_ms((rt_tick_t)(now - last_write));
        rem_write = write_ms >= BOARD_PM_TF_POST_WRITE_GUARD_MS ?
                    0u : (BOARD_PM_TF_POST_WRITE_GUARD_MS - write_ms);
    }
    uint32_t rem = rem_idle > rem_write ? rem_idle : rem_write;
    /* If already past deadline yet board_pm_tf_maybe_power_down() declined (e.g.
     * open writer or busy lock), do not shrink the standby sleep slice to 30 ms. */
    return rem ? rem : UINT32_MAX;
}
#else
void board_pm_tf_clock_ensure_running(void) {}
void board_pm_tf_clock_reset(void) {}
bool board_pm_tf_is_silent_powered_off(void) { return false; }
bool board_pm_tf_maybe_power_down(bool immediate) { (void)immediate; return false; }
uint32_t board_pm_tf_poweroff_remaining_ms(void) { return UINT32_MAX; }
#endif

/* low_power_init uses this weak SDK policy before board_pm_init runs.
 * Keep boot safe even when initialization fails. The SDK still owns WFE/WFI,
 * device suspend/resume, RAM retention and tick compensation. */
const pm_policy_t pm_policy[] = {{30, PM_SLEEP_MODE_IDLE}};
/* Policy thresholds are milliseconds. Fit inside the 8 ms pointer poll and
 * 20 ms UI wait cap; 2 ms matches the SDK's two-tick tickless floor at 1 kHz.
 * Shorter deadlines and NONE/IDLE requests still keep the CPU in IDLE. */
#ifdef EPD_TEST_DEBUG
/* LIGHT masks UART interrupts on SF32LB57. Keep ordinary test interactions
 * in IDLE so the first console command can be received without a wake aid. */
static const pm_policy_t normal_policy[] = {{2, PM_SLEEP_MODE_IDLE}};
#else
static const pm_policy_t normal_policy[] = {{2, PM_SLEEP_MODE_LIGHT}};
#endif
static const pm_policy_t sleep_policy[] = {{30, PM_SLEEP_MODE_DEEP}};
static bool initialized;
static bool system_sleep, foreground_standby, touch_poll_standby;
static bool deep_attempt;
#ifdef BSP_USING_PSRAM1
static char psram1_name[] = "psram1";
static bool deep_psram_low_power;
#endif
#ifdef BSP_USING_NOR_FLASH2
static FLASH_HandleTypeDef *deep_flash2_handle;
static bool deep_flash2_dpd;
#endif
static uint32_t foreground_returns, touch_poll_returns;
static uint32_t deep_returns, timer_wakes, wake_bits;
static uint32_t sd_clock_seen;
static rt_tick_t sleep_started;
L2_RET_BSS_SECT_BEGIN(board_pm_tele)
static uint64_t total_deep_sleep_ticks L2_RET_BSS_SECT(board_pm_tele);
static rt_tick_t standby_started L2_RET_BSS_SECT(board_pm_tele);
static uint32_t total_deep_returns L2_RET_BSS_SECT(board_pm_tele);
L2_RET_BSS_SECT_END
static bool pm_tele_zeroed;
static rt_err_t touch_resume_result;
static uint32_t key_wsr_mask;
static const struct rt_pin_ops *sdk_pin_ops;
static struct rt_pin_ops board_pin_ops;
static void (*key_irq_handler)(void *);
static void *key_irq_args;
static rt_uint32_t key_irq_mode;
static volatile rt_tick_t key_press_tick;
static volatile bool key_press_valid;

static void record_key_edge(void)
{
    if (board_pm_key_pressed())
    {
        if (!key_press_valid)
        {
            key_press_tick = rt_tick_get();
            key_press_valid = true;
        }
    }
    else
    {
        key_press_valid = false;
    }
}

static void board_key_irq(void *args)
{
    (void)args;
    /* GPIO dispatch has already cleared WSR. Even an already-released short
     * pulse must reach the coordinator before SDK debounce/ADC sampling.
     * Keep both edges: the coordinator consumes the whole wake gesture, and
     * the original handler still needs the release to finish its state. */
    record_key_edge();
    (void)epd_power_key_wakeup();
    if (key_irq_handler) key_irq_handler(key_irq_args);
}

static rt_err_t board_pin_attach_irq(struct rt_device *device, rt_int32_t pin,
                                    rt_uint32_t mode, void (*handler)(void *), void *args)
{
    if (pin != BSP_KEY1_PIN || !handler)
        return sdk_pin_ops->pin_attach_irq(device, pin, mode, handler, args);

    rt_base_t level = rt_hw_interrupt_disable();
    rt_err_t result;
    if (key_irq_handler && (key_irq_handler != handler || key_irq_args != args || key_irq_mode != mode))
        result = RT_EBUSY; /* Preserve this SDK's positive attach-error convention. */
    else
    {
        result = sdk_pin_ops->pin_attach_irq(device, pin, mode, board_key_irq, RT_NULL);
        if (result == RT_EOK)
        {
            key_irq_handler = handler;
            key_irq_args = args;
            key_irq_mode = mode;
        }
    }
    rt_hw_interrupt_enable(level);
    return result;
}

static rt_err_t board_pin_detach_irq(struct rt_device *device, rt_int32_t pin)
{
    if (pin != BSP_KEY1_PIN) return sdk_pin_ops->pin_detach_irq(device, pin);
    rt_base_t level = rt_hw_interrupt_disable();
    rt_err_t result = sdk_pin_ops->pin_detach_irq(device, pin);
    if (pin == BSP_KEY1_PIN && result == RT_EOK)
    {
        key_irq_handler = RT_NULL;
        key_irq_args = RT_NULL;
        if (initialized)
        {
            rt_pm_policy_register(1, normal_policy);
            system_sleep = foreground_standby = touch_poll_standby = false;
            /* Touch restoration can use I2C; defer it to the UI thread. */
            (void)epd_power_key_wakeup();
        }
    }
    rt_hw_interrupt_enable(level);
    return result;
}

static void capture_key_wakeup(void)
{
    if (initialized && (HAL_HPAON_GET_WSR() & key_wsr_mask))
    {
        record_key_edge();
        (void)epd_power_key_wakeup();
    }
}

static void board_pm_notify(uint8_t event, uint8_t mode, void *data)
{
    (void)data;
    bool entering = event == RT_PM_ENTER_SLEEP;
    deep_attempt = entering && (system_sleep || foreground_standby || touch_poll_standby) &&
                   mode == PM_SLEEP_MODE_DEEP;
#if defined(BSP_USING_SDMMC2) && defined(PKG_USING_EPD_SDCARD)
    tf_clock_eligible = entering && (mode == PM_SLEEP_MODE_LIGHT || mode == PM_SLEEP_MODE_DEEP);
#endif
    /* pm.c calls EXIT with interrupts masked, before GPIO1_IRQHandler clears
     * PMUC PIN WSR. SF57 HAL_HPAON_GET_WSR includes those PMUC bits. */
    if (event == RT_PM_EXIT_SLEEP)
    {
        if (mode == PM_SLEEP_MODE_DEEP) epd_panel_resume();
        capture_key_wakeup();
    }
}

#if defined(BSP_USING_PSRAM1) || defined(BSP_USING_NOR_FLASH2)
L1_RET_CODE_SECT(board_pm_mpi_dma_idle, static bool board_pm_mpi_dma_idle(void))
{
    if ((hwp_hpsys_rcc->ENR1 & HPSYS_RCC_ENR1_EPIC) &&
        (hwp_epic->STATUS & EPIC_STATUS_IA_BUSY))
        return false;
    if (!(hwp_hpsys_rcc->ENR1 & HPSYS_RCC_ENR1_DMAC1)) return true;
    if ((hwp_gpdma1->LCR1 | hwp_gpdma1->LCR2 | hwp_gpdma1->LCR3 | hwp_gpdma1->LCR4 |
         hwp_gpdma1->LCR5 | hwp_gpdma1->LCR6 | hwp_gpdma1->LCR7 | hwp_gpdma1->LCR8) &
        (GPDMA_LCR1_START | GPDMA_LCR1_BUSY))
        return false;
    GPDMA_Channel_TypeDef *const channels[] = {
        (GPDMA_Channel_TypeDef *)DMA1_Channel1, (GPDMA_Channel_TypeDef *)DMA1_Channel2,
        (GPDMA_Channel_TypeDef *)DMA1_Channel3, (GPDMA_Channel_TypeDef *)DMA1_Channel4,
        (GPDMA_Channel_TypeDef *)DMA1_Channel5, (GPDMA_Channel_TypeDef *)DMA1_Channel6,
        (GPDMA_Channel_TypeDef *)DMA1_Channel7, (GPDMA_Channel_TypeDef *)DMA1_Channel8,
    };
    for (unsigned i = 0; i < sizeof(channels) / sizeof(channels[0]); ++i)
    {
        GPDMA_Channel_TypeDef *channel = channels[i];
        uint32_t control = channel->CCR;
        if (!(control & GPDMA_CCR1_EN)) continue;
        uint32_t src = channel->CPAR;
        uint32_t dst = channel->CM0AR;
        bool targets_mpi = HCPU_IS_MPI_CBUS_ADDR(src) ||
                           HCPU_IS_MPI_CBUS_ADDR(HCPU_MPI_SBUS_ADDR_2_CBUS_ADDR(src)) ||
                           HCPU_IS_MPI_CBUS_ADDR(dst) ||
                           HCPU_IS_MPI_CBUS_ADDR(HCPU_MPI_SBUS_ADDR_2_CBUS_ADDR(dst));
        if (!targets_mpi) continue;
        if ((control & GPDMA_CCR1_CIRC) ||
            (channel->CNDTR & GPDMA_CNDTR1_NDT) ||
            (channel->CSR & GPDMA_CSR1_DSTNDT))
            return false;
    }
    return true;
}
#endif

/* The SF57 SDK calls these hooks with IRQs masked on either side of WFI.
 * A device suspend veto never reaches them. Keep code in RETM_RAM1 so Flash2
 * DPD and PSRAM Half-Sleep never fetch instructions or data across MPI. */
L1_RET_CODE_SECT(BSP_PowerDownCustom, void BSP_PowerDownCustom(int coreid, bool is_deep_sleep))
{
    if (coreid != CORE_ID_HCPU) return;
#if defined(BSP_USING_SDMMC2) && defined(PKG_USING_EPD_SDCARD)
    if (tf_clock_eligible && !tf_host) tf_host = sdcard_sdio_find(EPD_SDCARD_DEVICE_NAME);
    /* Keep a mounted card powered while parking SD2_CLK on demand. Only park
     * after chaining host->ops so the next SD transaction restores SD2_CLK
     * before issuing a command; waking the MCU without TF I/O keeps the clock
     * stopped so the card stays in low-power sleep instead of burning ~7 mA.
     * DAT0 low can mean internal programming even after host transfer ends. */
    if (tf_clock_eligible && !tf_silent_powered_off && !tf_reinit_in_progress &&
        tf_host && !tf_host->bus_lock.owner &&
        tf_host->io_cfg.power_mode != MMCSD_POWER_OFF && tf_host->io_cfg.clock != 0 &&
        sdcard_sdio_state(tf_host) == SDCARD_SDIO_DONE &&
        tf_host->card && tf_host->card->card_type == CARD_TYPE_SD &&
        !(hwp_sdmmc2->SR & (SD_SR_CMD_BUSY | SD_SR_DATA_BUSY)) &&
        HAL_GPIO_ReadPin(hwp_gpio1, 49) == GPIO_PIN_SET &&
        !(hwp_sdmmc2->CLKCR & SD_CLKCR_STOP_CLK) &&
        board_tf_attach_ops_locked(tf_host))
    {
        SET_BIT(hwp_sdmmc2->CLKCR, SD_CLKCR_STOP_CLK);
        tf_clock_parked = (hwp_sdmmc2->CLKCR & SD_CLKCR_STOP_CLK) != 0;
        if (tf_clock_parked) ++tf_clock_parks;
    }
#endif
    if (!deep_attempt) return;
    if (system_sleep)
    {
#ifdef BSP_USING_SDMMC1
        if (!(hwp_sdmmc1->CLKCR & SD_CLKCR_STOP_CLK)) sd_clock_seen |= 1u;
#endif
#ifdef BSP_USING_SDMMC2
        if (!(hwp_sdmmc2->CLKCR & SD_CLKCR_STOP_CLK)) sd_clock_seen |= 2u;
#endif
    }
#if defined(BSP_USING_PSRAM1) || defined(BSP_USING_NOR_FLASH2)
    /* In SiFli SDK, is_deep_sleep==false covers LIGHT/DEEP (RAM retained);
     * is_deep_sleep==true is STANDBY. Gate on deep_attempt so only DEEP puts
     * PSRAM into Half-Sleep and Flash2 into DPD. */
    if (!is_deep_sleep && board_pm_mpi_dma_idle())
    {
#ifdef BSP_USING_PSRAM1
        SCB_CleanDCache();
        __DSB();
        bsp_psram_wait_idle(psram1_name);
        if (bsp_psram_enter_low_power(psram1_name) == 0)
            deep_psram_low_power = true;
#endif
#ifdef BSP_USING_NOR_FLASH2
        FLASH_HandleTypeDef *fh = (FLASH_HandleTypeDef *)rt_flash_get_handle_by_addr(MPI2_MEM_BASE);
        if (fh && !fh->isNand && !fh->cs_ctrl && (fh->Instance->CR & MPI_CR_EN))
        {
            HAL_FLASH_DEEP_PWRDOWN(fh);
            HAL_Delay_us(3);
            deep_flash2_handle = fh;
            deep_flash2_dpd = true;
        }
#endif
    }
#else
    (void)is_deep_sleep;
#endif
}

L1_RET_CODE_SECT(BSP_PowerUpCustom, void BSP_PowerUpCustom(bool is_deep_sleep))
{
    /* Restore Flash2 DPD and PSRAM Half-Sleep only when !is_deep_sleep
     * (LIGHT/DEEP retained wake, not STANDBY cold resume), before touching any
     * XIP Flash2 code or PSRAM L2_RET_BSS data. */
    if (!is_deep_sleep)
    {
#ifdef BSP_USING_NOR_FLASH2
        if (deep_flash2_dpd)
        {
            FLASH_HandleTypeDef *fh = deep_flash2_handle;
            deep_flash2_dpd = false;
            deep_flash2_handle = RT_NULL;
            if (fh)
            {
                HAL_FLASH_RELEASE_DPD(fh);
                HAL_Delay_us(80);
            }
        }
#endif
#ifdef BSP_USING_PSRAM1
        if (deep_psram_low_power)
        {
            deep_psram_low_power = false;
            (void)bsp_psram_exit_low_power(psram1_name);
        }
#endif
    }
    else
    {
#ifdef BSP_USING_NOR_FLASH2
        deep_flash2_dpd = false;
        deep_flash2_handle = RT_NULL;
#endif
#ifdef BSP_USING_PSRAM1
        deep_psram_low_power = false;
#endif
    }

    /* SDMMC2 clock stays parked on MCU wake until an actual TF command runs
     * via board_tf_request/board_tf_set_iocfg -> board_pm_tf_clock_ensure_running. */
    if (!deep_attempt) return;
    if (foreground_standby || touch_poll_standby)
    {
        if (touch_poll_standby) ++touch_poll_returns;
        else ++foreground_returns;
        return;
    }
    uint32_t source = HAL_HPAON_GET_WSR();
    ++deep_returns;
    if (pm_tele_zeroed) ++total_deep_returns;
    if (source & HPSYS_AON_WSR_LPTIM1) ++timer_wakes;
    wake_bits |= source;
}

void aon_irq_handler_hook(uint32_t status)
{
    /* The SDK removed PIN bits from status; read the still-latched register.
     * GPIO dispatch remains owned by the SDK and performs the eventual clear. */
    (void)status;
    capture_key_wakeup();
}

void board_pm_init(void)
{
    if (initialized || !rt_device_find("pm")) return;
    struct rt_device_pin *pins = (struct rt_device_pin *)rt_device_find("pin");
    if (!pins || !pins->ops || !pins->ops->pin_attach_irq || !pins->ops->pin_detach_irq) return;
    rt_base_t level = rt_hw_interrupt_disable();
    int8_t pin = HAL_HPAON_QueryWakeupPin(GET_GPIO_INSTANCE(BSP_KEY1_PIN),
                                        GET_GPIOx_PIN(BSP_KEY1_PIN));
    if (pin >= 0 && pm_enable_pin_wakeup((uint8_t)pin, AON_PIN_MODE_POS_EDGE) == RT_EOK)
    {
        key_wsr_mask = 1UL << (HPSYS_AON_WSR_PIN_FIRST_POS + pin);
        /* Install before buttons_init. Keep the SDK's pin operations intact;
         * only PA34 registration is chained, not the shared GPIO1 vector.
         * Missing/failed button registration keeps available() false. */
        sdk_pin_ops = pins->ops;
        board_pin_ops = *sdk_pin_ops;
        board_pin_ops.pin_attach_irq = board_pin_attach_irq;
        board_pin_ops.pin_detach_irq = board_pin_detach_irq;
        pins->ops = &board_pin_ops;
        rt_pm_notify_set(board_pm_notify, RT_NULL);
        bsp_touch_ft5446_set_standby_wake_cb(epd_power_notify);
        /* This SDK's selector ignores LIGHT request counts. Use its policy
         * API to cap ordinary idle at LIGHT; NONE/IDLE device requests still
         * veto both policies in _pm_enter_sleep. */
        rt_pm_policy_register(1, normal_policy);
        if (!pm_tele_zeroed)
        {
            total_deep_sleep_ticks = 0;
            standby_started = 0;
            total_deep_returns = 0;
            pm_tele_zeroed = true;
        }
        initialized = true;
    }
    rt_hw_interrupt_enable(level);
}

/* Retained PSRAM BSS is outside startup's .zero.table because PSRAM is only
 * initialized during HAL_PreInit() inside HAL_Init(). Clear small L2_RET_BSS
 * static structures right after HAL_Init() on non-standby boots so cold
 * power-on PSRAM garbage can never leak into state tables. */
#if defined(BSP_USING_PSRAM) && defined(SOC_BF0_HCPU)
extern uint8_t __rw_psram1_bss_start__[];
extern uint8_t __rw_psram1_bss_end__[];

void SystemClock_Config(void)
{
    if (PM_STANDBY_BOOT != SystemPowerOnModeGet())
    {
#ifdef BSP_USING_PSRAM1
        /* A hardware RST during DEEP sleep leaves Winbond HyperBus PSRAM in
         * Hybrid/Half-Sleep (LDO18 stays on) while HAL_HYPER_PSRAM_Init() in
         * HAL_PreInit() does not issue HAL_MPI_EXIT_LOWP(). Emit the CS wake
         * pulse + tXHS delay and re-run bsp_psramc_init() so CR0 lands on an
         * awake chip before any PSRAM access. */
        (void)bsp_psram_exit_low_power(psram1_name);
        (void)bsp_psramc_init();
#endif
        size_t len = (size_t)(__rw_psram1_bss_end__ - __rw_psram1_bss_start__);
        if (len)
        {
            memset(__rw_psram1_bss_start__, 0, len);
#ifdef PSRAM_CACHE_WB
            SCB_CleanDCache();
            __DSB();
#endif
        }
    }
}
#endif

static int board_pm_auto_init(void)
{
    board_pm_init();
    return RT_EOK;
}
INIT_ENV_EXPORT(board_pm_auto_init);

bool board_pm_available(void)
{
    return initialized && key_irq_handler != RT_NULL;
}

bool board_pm_touch_poll_standby_enabled(void)
{
#ifdef EPD_TEST_DEBUG
    return false;
#else
    return initialized;
#endif
}

void board_pm_panel_sleep(void)
{
    epd_panel_sleep();
}

bool board_pm_panel_clock_owned(void)
{
    return epd_panel_clock_owned();
}

uint32_t board_pm_non_aon_snapshot(void)
{
    uint32_t bits = 0;
#ifdef EPD_USB_DETECT_PIN
    if (rt_pin_read(EPD_USB_DETECT_PIN) == PIN_HIGH) bits |= 1u;
#else
    if (rt_pin_read(6) == PIN_HIGH) bits |= 1u;
#endif
#ifdef EPD_SDCARD_DETECT_PIN
    if (rt_pin_read(EPD_SDCARD_DETECT_PIN) == PIN_HIGH) bits |= 2u;
#endif
    return bits;
}

bool board_pm_set_foreground_standby(bool enabled)
{
    if (!initialized) return false;
    rt_base_t level = rt_hw_interrupt_disable();
    if (!system_sleep && !touch_poll_standby)
    {
        /* PA02 is not an AON wake pin. Do not select DEEP with live touch. */
        bool allowed = enabled && key_irq_handler && bsp_touch_disabled() &&
                       !board_pm_key_pressed() && !(HAL_HPAON_GET_WSR() & key_wsr_mask);
#ifdef BSP_USING_SDMMC1
        allowed = allowed && rt_pin_read(8) == PIN_LOW;
#endif
        if (foreground_standby != allowed)
        {
            if (pm_tele_zeroed)
            {
                if (allowed) standby_started = rt_tick_get();
                else if (standby_started)
                {
                    total_deep_sleep_ticks += (uint32_t)(rt_tick_get() - standby_started);
                    standby_started = 0;
                }
            }
            foreground_standby = allowed;
            if (allowed) epd_panel_sleep();
            rt_pm_policy_register(1, allowed ? sleep_policy : normal_policy);
        }
    }
    bool active = foreground_standby;
    rt_hw_interrupt_enable(level);
    return active;
}

bool board_pm_set_touch_poll_standby(bool enabled)
{
    if (!initialized) return false;
    rt_base_t level = rt_hw_interrupt_disable();
    if (!system_sleep && !foreground_standby)
    {
        bool allowed = enabled && key_irq_handler &&
                       board_pm_touch_poll_standby_enabled() &&
                       bsp_touch_ft5446_in_poll_standby() &&
                       !bsp_touch_ft5446_poll_contact() &&
                       !board_pm_key_pressed() && !(HAL_HPAON_GET_WSR() & key_wsr_mask);
#ifdef BSP_USING_SDMMC1
        allowed = allowed && rt_pin_read(8) == PIN_LOW;
#endif
        if (touch_poll_standby != allowed)
        {
            if (pm_tele_zeroed)
            {
                if (allowed) standby_started = rt_tick_get();
                else if (standby_started)
                {
                    total_deep_sleep_ticks += (uint32_t)(rt_tick_get() - standby_started);
                    standby_started = 0;
                }
            }
            touch_poll_standby = allowed;
            if (allowed) epd_panel_sleep();
            rt_pm_policy_register(1, allowed ? sleep_policy : normal_policy);
        }
    }
    bool active = touch_poll_standby;
    rt_hw_interrupt_enable(level);
    return active;
}

bool board_pm_display_idle(void)
{
    rt_device_t lcd = rt_device_find("lcd");
    bool busy = true;
    if (!lcd || rt_device_control(lcd, RTGRAPHIC_CTRL_GET_BUSY, &busy) != RT_EOK || busy)
        return false;
    return epd_panel_idle();
}

bool board_pm_display_succeeded(void)
{
    return epd_panel_last_frame_succeeded();
}

rt_err_t board_pm_touch_resume_result(void)
{
    if (touch_resume_result != RT_EOK && bsp_touch_ft5446_active())
        touch_resume_result = RT_EOK;
    return touch_resume_result;
}

static void board_touch_resume(void)
{
    rt_err_t result = bsp_touch_set_sleep(false);
    if (result != RT_EOK && result != touch_resume_result)
        rt_kprintf("sleep: touch resume failed (%d); input disabled\n", result);
    touch_resume_result = result;
}

bool board_pm_exit_sleep_for_shutdown(void)
{
    if (!initialized) return false;
    rt_base_t level = rt_hw_interrupt_disable();
    rt_pm_policy_register(1, normal_policy);
    system_sleep = foreground_standby = touch_poll_standby = false;
    rt_hw_interrupt_enable(level);
    return true;
}

bool board_pm_set_system_sleep(bool enabled)
{
    if (!initialized) return false;
    if (enabled && (!board_pm_available() || !board_pm_display_idle()))
    {
        (void)board_pm_set_system_sleep(false);
        return false;
    }

    rt_base_t level = rt_hw_interrupt_disable();
    if (!enabled)
    {
        bool report = system_sleep;
        rt_tick_t sleep_dur = report ? (rt_tick_t)(rt_tick_get() - sleep_started) : 0;
        if (report && pm_tele_zeroed) total_deep_sleep_ticks += sleep_dur;
        rt_pm_policy_register(1, normal_policy);
        system_sleep = foreground_standby = touch_poll_standby = false;
        rt_hw_interrupt_enable(level);
        if (report)
            rt_kprintf("sleep: ticks=%u deep_returns=%u lptim1=%u wake_bits=0x%x sd_clk_seen=0x%x\n",
                       (unsigned)sleep_dur, deep_returns, timer_wakes, wake_bits,
                       sd_clock_seen);
        board_touch_resume();
        return true;
    }
    if (system_sleep)
    {
        rt_hw_interrupt_enable(level);
        return true;
    }
    rt_pm_policy_register(1, normal_policy);
    bool key = board_pm_key_pressed() || (HAL_HPAON_GET_WSR() & key_wsr_mask);
    bool ok = key_irq_handler != RT_NULL && !key;
    if (key) (void)epd_power_key_wakeup();
    rt_hw_interrupt_enable(level);

    /* Touch register access and reset delays require normal thread context. */
    if (ok) ok = bsp_touch_set_sleep(true) == RT_EOK;
#if defined(BSP_USING_SDMMC2) && defined(PKG_USING_EPD_SDCARD)
    if (ok) tf_host = sdcard_sdio_find(EPD_SDCARD_DEVICE_NAME);
#endif
    level = rt_hw_interrupt_disable();
    key = board_pm_key_pressed() || (HAL_HPAON_GET_WSR() & key_wsr_mask);
    if (key) (void)epd_power_key_wakeup();
    ok = ok && key_irq_handler != RT_NULL && !key;
    if (ok)
    {
        epd_panel_sleep();
        deep_returns = timer_wakes = wake_bits = sd_clock_seen = 0;
        sleep_started = rt_tick_get();
        foreground_standby = touch_poll_standby = false;
        system_sleep = true;
        rt_pm_policy_register(1, sleep_policy);
    }
    rt_hw_interrupt_enable(level);
    if (!ok) board_touch_resume();
    return ok;
}

#if defined(RT_USING_FINSH) && defined(EPD_DEBUG_CONSOLE)
static void epd_pm_stats(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    uint32_t foreground = foreground_returns;
    uint32_t touch_poll = touch_poll_returns;
    unsigned tf = 0, tf_res = 0, wifi_stop = 0;
    unsigned tf_off = 0, tf_offs = 0, tf_off_res = 0, tf_off_fail = 0, tf_us = 0;
#if defined(BSP_USING_SDMMC2) && defined(PKG_USING_EPD_SDCARD)
    tf = tf_clock_parks;
    tf_res = tf_clock_resumes;
    tf_off = tf_silent_powered_off;
    tf_offs = tf_poweroffs;
    tf_off_res = tf_poweroff_resumes;
    tf_off_fail = tf_poweroff_resume_fails;
    tf_us = tf_last_resume_us;
#endif
#ifdef BSP_USING_SDMMC1
    wifi_stop = (hwp_sdmmc1->CLKCR & SD_CLKCR_STOP_CLK) != 0;
#endif
    unsigned touch_disabled = bsp_touch_disabled();
    unsigned touch_supply = rt_pin_read(5) == PIN_HIGH;
    rt_hw_interrupt_enable(level);
    rt_kprintf("epd_pm %lu %lu %u/%u %u %u %u tf_off=%u(%u/%u/%u %uus)\n",
               (unsigned long)foreground, (unsigned long)touch_poll,
               tf, tf_res, wifi_stop, touch_disabled, touch_supply,
               tf_off, tf_offs, tf_off_res, tf_off_fail, tf_us);
}
MSH_CMD_EXPORT(epd_pm_stats, DEEP touch_poll TF SD1 touch_disabled touch_rail);

#ifdef EPD_TEST_DEBUG
static void epd_touch_test(int argc, char **argv)
{
    if (argc != 2 || argv[1][0] < '0' || argv[1][0] > '2' || argv[1][1]) return;
    /* Exercise the supply lifecycle without saving a user preference. */
    char mode = argv[1][0];
    rt_err_t result = bsp_touch_set_enabled(mode == '1');
    epd_power_notify();
    if (result == RT_EOK && mode == '2')
    {
        /* UART cannot wake DEEP; restore by a board-side timer. */
        rt_thread_mdelay(4000);
        result = bsp_touch_set_enabled(true);
        epd_power_notify();
    }
    rt_kprintf("touch_pm %d\n", result);
}
MSH_CMD_EXPORT(epd_touch_test, Touch test);
#endif
#endif

#else
void board_pm_init(void) {}
bool board_pm_available(void) { return false; }
bool board_pm_set_system_sleep(bool enabled) { return !enabled; }
bool board_pm_exit_sleep_for_shutdown(void) { return true; }
bool board_pm_set_foreground_standby(bool enabled) { (void)enabled; return false; }
bool board_pm_set_touch_poll_standby(bool enabled) { (void)enabled; return false; }
bool board_pm_touch_poll_standby_enabled(void) { return false; }
void board_pm_panel_sleep(void) {}
bool board_pm_panel_clock_owned(void) { return false; }
uint32_t board_pm_non_aon_snapshot(void) { return 0; }
void board_pm_tf_clock_ensure_running(void) {}
void board_pm_tf_clock_reset(void) {}
bool board_pm_tf_is_silent_powered_off(void) { return false; }
bool board_pm_tf_maybe_power_down(bool immediate) { (void)immediate; return false; }
uint32_t board_pm_tf_poweroff_remaining_ms(void) { return UINT32_MAX; }
rt_err_t board_pm_touch_resume_result(void) { return RT_EOK; }
bool board_pm_display_idle(void) { return false; }
bool board_pm_display_succeeded(void) { return false; }
#endif

bool board_pm_key_pressed(void)
{
#ifdef BSP_KEY1_PIN
    return rt_pin_read(BSP_KEY1_PIN) != 0;
#else
    return false;
#endif
}

bool board_pm_key_press_tick(rt_tick_t *tick)
{
#if defined(BSP_USING_PM) && defined(PM_DEEP_ENABLE)
    if (!tick) return false;
    rt_base_t level = rt_hw_interrupt_disable();
    bool valid = key_press_valid;
    if (valid) *tick = key_press_tick;
    rt_hw_interrupt_enable(level);
    return valid;
#else
    (void)tick;
    return false;
#endif
}

void board_pm_get_stats(board_pm_stats_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
#if defined(BSP_USING_PM) && defined(PM_DEEP_ENABLE)
    rt_base_t level = rt_hw_interrupt_disable();
    uint64_t ticks = pm_tele_zeroed ? total_deep_sleep_ticks : 0;
    out->deep_sleep_ms = ticks * 1000u / RT_TICK_PER_SECOND;
    out->deep_returns = pm_tele_zeroed ? total_deep_returns : deep_returns;
    out->foreground_returns = foreground_returns;
    out->touch_poll_returns = touch_poll_returns;
    out->timer_wakes = timer_wakes;
    rt_hw_interrupt_enable(level);
#endif
}

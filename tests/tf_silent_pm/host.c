/* SPDX-License-Identifier: Apache-2.0 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ---- Minimal RT-Thread / HAL / MMCSD / DFS mocks ---- */
#define RT_EOK 0
#define RT_ERROR 1
#define RT_ETIMEOUT 2
#define RT_ENOMEM 5
#define RT_EBUSY 8
#define RT_EIO 9
#define RT_EINVAL 10
#define RT_NULL NULL
#define RT_TICK_PER_SECOND 1000u

typedef int rt_err_t;
typedef int rt_int32_t;
typedef int rt_base_t;
typedef uint32_t rt_uint32_t;
typedef uint16_t rt_uint16_t;
typedef uint8_t rt_uint8_t;
typedef uint32_t rt_tick_t;
typedef bool rt_bool_t;

#define PIN_LOW  0
#define PIN_HIGH 1
#define GPIO_PIN_RESET 0
#define GPIO_PIN_SET   1
#define EPD_SDCARD_DETECT_PIN 51
#define EPD_SDCARD_DEVICE_NAME "sd1"
#define BSP_TF_POWER_SETTLE_MS 10u
#define STORAGE_SD_ROOT "/sdcard"

#define O_RDONLY 0x0000
#define O_WRONLY 0x0001
#define O_RDWR   0x0002

#define PM_SLEEP_MODE_IDLE 1

#define SD_CLKCR_STOP_CLK (1u << 8)
#define SD_SR_CMD_BUSY    (1u << 0)
#define SD_SR_DATA_BUSY   (1u << 1)
#define SET_BIT(reg, bit)   ((reg) |= (bit))
#define CLEAR_BIT(reg, bit) ((reg) &= ~(bit))

typedef struct {
    uint32_t CLKCR;
    uint32_t SR;
} mock_sdmmc_t;
static mock_sdmmc_t mock_sdmmc2;
static mock_sdmmc_t *hwp_sdmmc2 = &mock_sdmmc2;
static int mock_gpio1_sentinel;
static void *hwp_gpio1 = &mock_gpio1_sentinel;

/* MMCSD constants matching SiFli-SDK */
#define CARD_TYPE_SD 1
#define CARD_FLAG_HIGHSPEED (1u << 2)
#define MMCSD_SUP_HIGHSPEED (1u << 5)
#define SCR_SPEC_VER_1 1
#define MMCSD_POWER_OFF 0
#define MMCSD_POWER_UP  1
#define MMCSD_POWER_ON  2
#define MMCSD_BUSMODE_OPENDRAIN 1
#define MMCSD_BUSMODE_PUSHPULL  2
#define MMCSD_BUS_WIDTH_1 0
#define MMCSD_BUS_WIDTH_4 2
#define MMCSD_CS_IGNORE 0

#define GO_IDLE_STATE      0
#define ALL_SEND_CID       2
#define SD_SEND_RELATIVE_ADDR 3
#define SD_SWITCH          6
#define SELECT_CARD        7
#define SD_SEND_IF_COND    8
#define SEND_CSD           9
#define SEND_CID           10
#define SEND_STATUS        13
#define APP_CMD            55
#define SD_APP_SET_BUS_WIDTH 6
#define SD_APP_OP_COND     41

#define RESP_NONE 0
#define RESP_R1   1
#define RESP_R2   3
#define RESP_R3   4
#define RESP_R6   6
#define RESP_R7   7
#define CMD_AC    (0 << 4)
#define CMD_ADTC  (1 << 4)
#define CMD_BC    (2 << 4)
#define CMD_BCR   (3 << 4)
#define DATA_DIR_WRITE (1 << 0)
#define DATA_DIR_READ  (1 << 1)
#define R1_APP_CMD (1u << 5)
#define CARD_BUSY  0x80000000u

struct rt_mutex { int locked; int depth; };
struct rt_mmcsd_host;
struct rt_mmcsd_req;

struct rt_mmcsd_io_cfg {
    rt_uint32_t clock;
    rt_uint16_t vdd;
    rt_uint8_t bus_mode;
    rt_uint8_t chip_select;
    rt_uint8_t power_mode;
    rt_uint8_t bus_width;
};

struct rt_mmcsd_host_ops {
    void (*request)(struct rt_mmcsd_host *host, struct rt_mmcsd_req *req);
    void (*set_iocfg)(struct rt_mmcsd_host *host, struct rt_mmcsd_io_cfg *io_cfg);
};

struct rt_sd_scr { uint8_t sd_version; };

struct rt_mmcsd_card {
    struct rt_mmcsd_host *host;
    rt_uint32_t rca;
    rt_uint32_t resp_cid[4];
    rt_uint16_t card_type;
    rt_uint16_t flags;
    struct rt_sd_scr scr;
    rt_uint8_t sdio_function_num;
};

struct rt_mmcsd_host {
    struct rt_mmcsd_card *card;
    const struct rt_mmcsd_host_ops *ops;
    rt_uint32_t freq_min;
    rt_uint32_t freq_max;
    struct rt_mmcsd_io_cfg io_cfg;
    rt_uint32_t valid_ocr;
    rt_uint32_t flags;
    struct rt_mutex bus_lock;
};

struct rt_mmcsd_data {
    rt_uint32_t blksize;
    rt_uint32_t blks;
    rt_uint32_t *buf;
    rt_int32_t err;
    rt_uint32_t flags;
};

struct rt_mmcsd_cmd {
    rt_uint32_t cmd_code;
    rt_uint32_t arg;
    rt_uint32_t resp[4];
    rt_uint32_t flags;
    rt_int32_t retries;
    rt_int32_t err;
    struct rt_mmcsd_data *data;
};

struct rt_mmcsd_req {
    struct rt_mmcsd_data *data;
    struct rt_mmcsd_cmd *cmd;
    struct rt_mmcsd_cmd *stop;
};

typedef enum {
    SDCARD_ABSENT = 0, SDCARD_READY = 2, SDCARD_SUSPENDED = 8
} sdcard_state_t;

typedef struct {
    sdcard_state_t state;
    rt_bool_t present;
    rt_bool_t mounted;
    rt_bool_t available;
    uint32_t session;
    uint32_t release_id;
    rt_bool_t export_requested;
} sdcard_snapshot_t;

typedef enum {
    SDCARD_SDIO_NONE = 0, SDCARD_SDIO_PENDING = 1, SDCARD_SDIO_DONE = 2
} sdcard_sdio_state_t;

struct dfs_filesystem { const char *path; };
struct dfs_fd { int ref_count; int flags; struct dfs_filesystem *fs; };
struct dfs_fdtable { unsigned maxfd; struct dfs_fd **fds; };

/* ---- Mock state ---- */
static rt_tick_t mock_tick = 1000;
static uint32_t mock_gtimer = 0;
static int mock_irq_level = 0;
static int mock_detect_pin = PIN_LOW;
static int mock_dat0_pin = GPIO_PIN_SET;
static bool mock_storage_locked = false;
static int mock_storage_lock_depth = 0;
static int mock_pm_idle_holds = 0;
static bool mock_tf_power_on = true;
static int mock_tf_power_off_calls = 0;
static int mock_tf_power_on_calls = 0;
static int mock_tf_connect_bus_calls = 0;
static int mock_delay_us_calls = 0;
static uint32_t mock_delay_ms_total = 0;

static sdcard_snapshot_t mock_snap;
static sdcard_sdio_state_t mock_sdio_state = SDCARD_SDIO_DONE;
static struct rt_mmcsd_host mock_host;
static struct rt_mmcsd_card mock_card;

static struct dfs_filesystem fs_sd = { "/sdcard" };
static struct dfs_filesystem fs_flash = { "/flash" };
static struct dfs_fd mock_fds[4];
static struct dfs_fd *mock_fd_ptrs[4];
static struct dfs_fdtable mock_fdt = { 4, mock_fd_ptrs };

/* Mock SD card physical state */
static uint32_t phys_cid[4] = { 0x11223344u, 0x55667788u, 0x99aabbccu, 0xddeeff00u };
static uint32_t phys_next_rca = 0x1234u;
static int phys_acmd41_busy_polls = 2;
static int phys_acmd41_counter = 0;
static int phys_fail_first_cmd0 = 0;
static bool phys_selected = true;
static bool phys_highspeed = true;
static int phys_bus_width = MMCSD_BUS_WIDTH_4;
static int mock_outer_requests_seen = 0;
static uint32_t mock_last_outer_cmd_code = 0;
static uint32_t mock_last_outer_cmd_arg = 0;
static int mock_sem_ack = 0;
static int mock_app_cmd_armed = 0;

/* ---- Mock helpers ---- */
static rt_base_t rt_hw_interrupt_disable(void) { return ++mock_irq_level; }
static void rt_hw_interrupt_enable(rt_base_t level) { (void)level; --mock_irq_level; }
static rt_tick_t rt_tick_get(void) { return mock_tick; }
static uint32_t HAL_GTIMER_READ(void) { return mock_gtimer; }
static void HAL_Delay_us(uint32_t us) { (void)us; ++mock_delay_us_calls; }
static void rt_thread_mdelay(uint32_t ms) { mock_tick += ms; mock_gtimer += ms * 33u; mock_delay_ms_total += ms; }
static void *rt_malloc(size_t n) { return malloc(n); }
static void rt_free(void *p) { free(p); }
static void rt_pm_request(int mode) { (void)mode; ++mock_pm_idle_holds; }
static void rt_pm_release(int mode) { (void)mode; --mock_pm_idle_holds; CHECK(mock_pm_idle_holds >= 0); }

static int rt_pin_read(int pin) { CHECK(pin == EPD_SDCARD_DETECT_PIN); return mock_detect_pin; }
static int HAL_GPIO_ReadPin(void *gpio, int pin) { (void)gpio; CHECK(pin == 49); return mock_dat0_pin; }

static void bsp_tf_card_set_power(bool enabled) {
    mock_tf_power_on = enabled;
    if (enabled) {
        ++mock_tf_power_on_calls;
        phys_selected = false;
        phys_highspeed = false;
        phys_bus_width = MMCSD_BUS_WIDTH_1;
        phys_acmd41_counter = 0;
        mock_app_cmd_armed = 0;
    } else {
        ++mock_tf_power_off_calls;
        phys_selected = false;
        phys_highspeed = false;
        phys_bus_width = MMCSD_BUS_WIDTH_1;
        mock_dat0_pin = GPIO_PIN_RESET; /* Analog input when unpowered */
    }
}
static void bsp_tf_card_connect_bus(void) { ++mock_tf_connect_bus_calls; mock_dat0_pin = GPIO_PIN_SET; }

static void dfs_lock(void) {}
static void dfs_unlock(void) {}
static struct dfs_fdtable *dfs_fdtable_get(void) { return &mock_fdt; }

static bool storage_try_lock(void) {
    if (mock_storage_locked) return false;
    mock_storage_locked = true;
    ++mock_storage_lock_depth;
    return true;
}
static void storage_unlock(void) {
    CHECK(mock_storage_locked);
    mock_storage_locked = false;
    --mock_storage_lock_depth;
}

static void sdcard_get_snapshot(sdcard_snapshot_t *out) { *out = mock_snap; }
static struct rt_mmcsd_host *sdcard_sdio_find(const char *name) {
    CHECK(strcmp(name, EPD_SDCARD_DEVICE_NAME) == 0);
    return &mock_host;
}
static sdcard_sdio_state_t sdcard_sdio_state(struct rt_mmcsd_host *h) {
    (void)h;
    return mock_sdio_state;
}

static rt_err_t rt_mutex_take(struct rt_mutex *m, int timeout) {
    if (m->locked && timeout == 0) return -RT_ETIMEOUT;
    m->locked = 1;
    ++m->depth;
    return RT_EOK;
}
static void mmcsd_host_unlock(struct rt_mmcsd_host *h) {
    CHECK(h->bus_lock.depth > 0);
    if (--h->bus_lock.depth == 0) h->bus_lock.locked = 0;
}
static void mmcsd_req_complete(struct rt_mmcsd_host *h) { (void)h; ++mock_sem_ack; }
static void mmcsd_set_data_timeout(struct rt_mmcsd_data *d, const struct rt_mmcsd_card *c) {
    (void)d;
    CHECK(c->host->io_cfg.clock != 0); /* Verify zero-division invariant! */
}

/* Forward declarations of SDK request dispatch */
static void mmcsd_send_request(struct rt_mmcsd_host *host, struct rt_mmcsd_req *req);
static rt_int32_t mmcsd_send_cmd(struct rt_mmcsd_host *host, struct rt_mmcsd_cmd *cmd, int retries) {
    struct rt_mmcsd_req req;
    memset(&req, 0, sizeof(req));
    memset(cmd->resp, 0, sizeof(cmd->resp));
    cmd->retries = retries;
    req.cmd = cmd;
    cmd->data = NULL;
    mmcsd_send_request(host, &req);
    return cmd->err;
}
static rt_err_t mmcsd_send_if_cond(struct rt_mmcsd_host *host, rt_uint32_t ocr) {
    struct rt_mmcsd_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd_code = SD_SEND_IF_COND;
    cmd.arg = (((ocr & 0xFF8000u) != 0) << 8) | 0xAAu;
    cmd.flags = RESP_R7 | CMD_BCR;
    rt_err_t err = mmcsd_send_cmd(host, &cmd, 0);
    if (err != RT_EOK) return err;
    return (cmd.resp[0] & 0xFFu) == 0xAAu ? RT_EOK : -RT_ERROR;
}
static rt_int32_t mmcsd_all_get_cid(struct rt_mmcsd_host *host, rt_uint32_t *cid) {
    struct rt_mmcsd_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd_code = ALL_SEND_CID;
    cmd.flags = RESP_R2 | CMD_BCR;
    rt_int32_t err = mmcsd_send_cmd(host, &cmd, 3);
    if (err == RT_EOK) memcpy(cid, cmd.resp, 16);
    return err;
}
static rt_err_t mmcsd_get_card_addr(struct rt_mmcsd_host *host, rt_uint32_t *rca) {
    struct rt_mmcsd_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd_code = SD_SEND_RELATIVE_ADDR;
    cmd.flags = RESP_R6 | CMD_BCR;
    rt_err_t err = mmcsd_send_cmd(host, &cmd, 3);
    if (err == RT_EOK) *rca = cmd.resp[0] >> 16;
    return err;
}
static rt_int32_t mmcsd_select_card(struct rt_mmcsd_card *card) {
    struct rt_mmcsd_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd_code = SELECT_CARD;
    cmd.arg = card->rca << 16;
    cmd.flags = RESP_R1 | CMD_AC;
    return mmcsd_send_cmd(card->host, &cmd, 3);
}

/* Mock low-level SDK host ops */
static void mock_sdk_set_iocfg(struct rt_mmcsd_host *host, struct rt_mmcsd_io_cfg *cfg) {
    (void)host;
    (void)cfg;
}

static void mock_sdk_request(struct rt_mmcsd_host *host, struct rt_mmcsd_req *req) {
    CHECK(mock_tf_power_on);
    CHECK(!(mock_sdmmc2.CLKCR & SD_CLKCR_STOP_CLK));
    struct rt_mmcsd_cmd *c = req->cmd;
    c->err = RT_EOK;
    if (mock_app_cmd_armed) {
        mock_app_cmd_armed = 0;
        if (c->cmd_code == SD_APP_OP_COND) {
            CHECK(c->arg & (1u << 30)); /* SD 2.0 HCS set */
            if (++phys_acmd41_counter > phys_acmd41_busy_polls)
                c->resp[0] = CARD_BUSY | 0x40FF8000u;
            else
                c->resp[0] = 0x00FF8000u;
            mmcsd_req_complete(host);
            return;
        }
        if (c->cmd_code == SD_APP_SET_BUS_WIDTH) {
            CHECK(phys_selected);
            phys_bus_width = (int)c->arg;
            mmcsd_req_complete(host);
            return;
        }
    }
    switch (c->cmd_code) {
    case GO_IDLE_STATE:
        if (phys_fail_first_cmd0 > 0) {
            --phys_fail_first_cmd0;
            c->err = -RT_ETIMEOUT;
        }
        break;
    case SD_SEND_IF_COND:
        c->resp[0] = c->arg;
        break;
    case APP_CMD:
        mock_app_cmd_armed = 1;
        c->resp[0] = R1_APP_CMD;
        if (phys_selected && c->arg != 0)
            CHECK((c->arg >> 16) == host->card->rca);
        break;
    case ALL_SEND_CID:
        memcpy(c->resp, phys_cid, 16);
        break;
    case SD_SEND_RELATIVE_ADDR:
        c->resp[0] = phys_next_rca << 16;
        break;
    case SELECT_CARD:
        CHECK((c->arg >> 16) == phys_next_rca);
        phys_selected = true;
        break;
    case SD_SWITCH:
        CHECK(phys_selected);
        CHECK(c->arg == 0x80FFFFF1u);
        CHECK(req->data != NULL && req->data->buf != NULL && req->data->blksize == 64);
        memset(req->data->buf, 0, 64);
        ((uint8_t *)req->data->buf)[16] = 1u;
        phys_highspeed = true;
        break;
    default:
        CHECK(phys_selected);
        CHECK(phys_highspeed);
        CHECK(host->io_cfg.power_mode == MMCSD_POWER_ON);
        CHECK(host->io_cfg.clock == 48000000u);
        CHECK(host->io_cfg.bus_width == MMCSD_BUS_WIDTH_4);
        CHECK(phys_bus_width == MMCSD_BUS_WIDTH_4);
        ++mock_outer_requests_seen;
        mock_last_outer_cmd_code = c->cmd_code;
        mock_last_outer_cmd_arg = c->arg;
        break;
    }
    mmcsd_req_complete(host);
}

static const struct rt_mmcsd_host_ops mock_sdk_ops = {
    .request = mock_sdk_request,
    .set_iocfg = mock_sdk_set_iocfg,
};

static void mmcsd_send_request(struct rt_mmcsd_host *host, struct rt_mmcsd_req *req) {
    do {
        req->cmd->retries--;
        req->cmd->err = RT_EOK;
        rt_mutex_take(&host->bus_lock, -1);
        host->ops->request(host, req);
        CHECK(mock_sem_ack == 1);
        --mock_sem_ack;
        mmcsd_host_unlock(host);
    } while (req->cmd->err && req->cmd->retries > 0);
}

/* ---- Include exact production TF Stage 2 implementation ---- */
#include "tf_pm_prod.inc"

static void reset_env(void) {
    board_pm_tf_clock_reset();
    sdk_tf_ops = NULL;
    tf_host = NULL;
    tf_poweroffs = tf_poweroff_resumes = tf_poweroff_resume_fails = 0;
    tf_last_resume_us = 0;
    mock_tick = 1000;
    mock_gtimer = 0;
    mock_irq_level = 0;
    mock_detect_pin = PIN_LOW;
    mock_dat0_pin = GPIO_PIN_SET;
    mock_storage_locked = false;
    mock_storage_lock_depth = 0;
    mock_pm_idle_holds = 0;
    mock_tf_power_on = true;
    mock_tf_power_off_calls = mock_tf_power_on_calls = mock_tf_connect_bus_calls = 0;
    mock_delay_us_calls = 0;
    mock_delay_ms_total = 0;
    mock_sdmmc2.CLKCR = 0;
    mock_sdmmc2.SR = 0;
    memset(mock_fds, 0, sizeof(mock_fds));
    for (int i = 0; i < 4; ++i) mock_fd_ptrs[i] = &mock_fds[i];

    mock_snap.state = SDCARD_READY;
    mock_snap.present = true;
    mock_snap.mounted = true;
    mock_snap.available = true;
    mock_snap.session = 1;
    mock_snap.release_id = 0;
    mock_snap.export_requested = false;
    mock_sdio_state = SDCARD_SDIO_DONE;

    memset(&mock_host, 0, sizeof(mock_host));
    memset(&mock_card, 0, sizeof(mock_card));
    mock_card.host = &mock_host;
    mock_card.rca = 0x0001u;
    memcpy(mock_card.resp_cid, phys_cid, 16);
    mock_card.card_type = CARD_TYPE_SD;
    mock_card.flags = CARD_FLAG_HIGHSPEED;
    mock_card.scr.sd_version = SCR_SPEC_VER_1;
    mock_host.card = &mock_card;
    mock_host.ops = &mock_sdk_ops;
    mock_host.flags = MMCSD_SUP_HIGHSPEED;
    mock_host.freq_min = 400000u;
    mock_host.freq_max = 48000000u;
    mock_host.valid_ocr = 0x00FFFF80u;
    mock_host.io_cfg.clock = 48000000u;
    mock_host.io_cfg.vdd = 15;
    mock_host.io_cfg.bus_mode = MMCSD_BUSMODE_PUSHPULL;
    mock_host.io_cfg.power_mode = MMCSD_POWER_ON;
    mock_host.io_cfg.bus_width = MMCSD_BUS_WIDTH_4;

    phys_next_rca = 0x1234u;
    phys_acmd41_busy_polls = 2;
    phys_fail_first_cmd0 = 0;
    phys_selected = true;
    phys_highspeed = true;
    phys_bus_width = MMCSD_BUS_WIDTH_4;
    mock_outer_requests_seen = 0;
    mock_last_outer_cmd_code = 0;
    mock_last_outer_cmd_arg = 0;
    mock_sem_ack = 0;
    mock_app_cmd_armed = 0;
}

int main(void) {
    /* 1. Initial attach, idle countdown, and Stage 2 power-down */
    reset_env();
    CHECK(!board_pm_tf_maybe_power_down(false));
    CHECK(mock_tf_power_on);
    CHECK(board_pm_tf_poweroff_remaining_ms() == 20000u);
    mock_tick += 10000u;
    CHECK(!board_pm_tf_maybe_power_down(false));
    CHECK(board_pm_tf_poweroff_remaining_ms() == 10000u);
    mock_tick += 10000u;
    CHECK(board_pm_tf_maybe_power_down(false));
    CHECK(!mock_tf_power_on);
    CHECK(board_pm_tf_is_silent_powered_off());
    CHECK(mock_host.io_cfg.power_mode == MMCSD_POWER_OFF);
    CHECK(mock_host.io_cfg.clock == 48000000u); /* Non-zero for timeout math */
    CHECK((mock_sdmmc2.CLKCR & SD_CLKCR_STOP_CLK) != 0);
    CHECK(board_pm_tf_poweroff_remaining_ms() == UINT32_MAX);
    CHECK(tf_poweroffs == 1u);

    /* 2. Transparent SDIO fast reinit on sector read (with RCA change & discharge guard) */
    struct rt_mmcsd_cmd rcmd;
    struct rt_mmcsd_data rdata;
    struct rt_mmcsd_req rreq;
    memset(&rcmd, 0, sizeof(rcmd));
    memset(&rdata, 0, sizeof(rdata));
    memset(&rreq, 0, sizeof(rreq));
    rcmd.cmd_code = 17; /* READ_SINGLE_BLOCK */
    rcmd.arg = 0x00001234u; /* Sector number, must NOT be RCA-patched */
    rdata.flags = DATA_DIR_READ;
    rreq.cmd = &rcmd;
    rreq.data = &rdata;
    mock_tick += 5u; /* Only 5 ms since poweroff -> must wait remaining 15 ms */
    uint32_t delay_before = mock_delay_ms_total;
    mmcsd_send_request(&mock_host, &rreq);
    CHECK(rcmd.err == RT_EOK);
    CHECK(mock_tf_power_on);
    CHECK(!board_pm_tf_is_silent_powered_off());
    CHECK(mock_card.rca == 0x1234u);
    CHECK(mock_outer_requests_seen == 1);
    CHECK(mock_last_outer_cmd_code == 17u);
    CHECK(mock_last_outer_cmd_arg == 0x00001234u);
    CHECK(mock_delay_ms_total - delay_before >= 15u + BSP_TF_POWER_SETTLE_MS);
    CHECK(tf_poweroff_resumes == 1u);
    CHECK(mock_pm_idle_holds == 0);
    CHECK(mock_irq_level == 0);

    /* 3. Open writer vetoes power-down & remaining_ms does NOT spin; read-only allows it */
    mock_fds[0].ref_count = 1;
    mock_fds[0].flags = O_RDWR;
    mock_fds[0].fs = &fs_sd;
    mock_tick += 20000u;
    CHECK(!board_pm_tf_maybe_power_down(false));
    CHECK(!board_pm_tf_maybe_power_down(true));
    CHECK(board_pm_tf_poweroff_remaining_ms() == UINT32_MAX); /* No 30ms spin! */
    /* Flash writer + SD read-only open file must allow silent power-down */
    mock_fds[0].flags = O_RDONLY;
    mock_fds[1].ref_count = 1;
    mock_fds[1].flags = O_WRONLY;
    mock_fds[1].fs = &fs_flash;
    CHECK(board_pm_tf_maybe_power_down(false));
    CHECK(board_pm_tf_is_silent_powered_off());

    /* 4. Outer RCA-bearing command (SEND_STATUS) patched when RCA changes on resume */
    phys_next_rca = 0x5678u;
    mock_tick += 100u;
    struct rt_mmcsd_cmd scmd;
    memset(&scmd, 0, sizeof(scmd));
    scmd.cmd_code = SEND_STATUS;
    scmd.arg = 0x1234u << 16; /* Old RCA before power-cycle */
    CHECK(mmcsd_send_cmd(&mock_host, &scmd, 1) == RT_EOK);
    CHECK(mock_card.rca == 0x5678u);
    CHECK(mock_last_outer_cmd_code == SEND_STATUS);
    CHECK(mock_last_outer_cmd_arg == (0x5678u << 16));

    /* 5. Post-write 2s guard blocks even immediate=true until 2s elapsed */
    struct rt_mmcsd_cmd wcmd;
    struct rt_mmcsd_data wdata;
    struct rt_mmcsd_req wreq;
    memset(&wcmd, 0, sizeof(wcmd));
    memset(&wdata, 0, sizeof(wdata));
    memset(&wreq, 0, sizeof(wreq));
    wcmd.cmd_code = 24; /* WRITE_BLOCK */
    wcmd.arg = 42u;
    wdata.flags = DATA_DIR_WRITE;
    wreq.cmd = &wcmd;
    wreq.data = &wdata;
    mmcsd_send_request(&mock_host, &wreq);
    CHECK(wcmd.err == RT_EOK);
    mock_tick += 1500u;
    CHECK(!board_pm_tf_maybe_power_down(true));
    mock_tick += 500u;
    CHECK(board_pm_tf_maybe_power_down(true)); /* Immediate allowed after 2s post-write */
    CHECK(board_pm_tf_is_silent_powered_off());

    /* 6. Transient CMD0 glitch triggers one automatic retry and succeeds */
    phys_fail_first_cmd0 = 1;
    phys_next_rca = 0x9abcu;
    mock_tick += 100u;
    memset(&rcmd, 0, sizeof(rcmd));
    rcmd.cmd_code = 17;
    rcmd.arg = 99u;
    rreq.cmd = &rcmd;
    rreq.data = &rdata;
    mmcsd_send_request(&mock_host, &rreq);
    CHECK(rcmd.err == RT_EOK);
    CHECK(mock_card.rca == 0x9abcu);
    CHECK(tf_poweroff_resume_fails == 0u);
    CHECK(mock_pm_idle_holds == 0);

    /* 7. Card swap (CID mismatch) fails immediately, cuts U14, never forwards I/O */
    mock_tick += 20000u;
    CHECK(board_pm_tf_maybe_power_down(false));
    int outer_before = mock_outer_requests_seen;
    phys_cid[3] ^= 0x00000001u; /* Different card inserted! */
    mock_tick += 100u;
    memset(&wcmd, 0, sizeof(wcmd));
    wcmd.cmd_code = 24;
    wcmd.arg = 7u;
    wreq.cmd = &wcmd;
    wreq.data = &wdata;
    mmcsd_send_request(&mock_host, &wreq);
    CHECK(wcmd.err == -RT_EIO);
    CHECK(!mock_tf_power_on);
    CHECK(mock_outer_requests_seen == outer_before); /* ZERO writes to wrong card! */
    CHECK(tf_silent_fault);
    CHECK(tf_poweroff_resume_fails == 1u);
    /* Second attempt short-circuits immediately without powering U14 */
    int power_on_before = mock_tf_power_on_calls;
    mmcsd_send_request(&mock_host, &wreq);
    CHECK(wcmd.err == -RT_EIO);
    CHECK(mock_tf_power_on_calls == power_on_before);
    CHECK(mock_pm_idle_holds == 0);

    /* 8. Card removal + board_pm_tf_clock_reset() clears fault cleanly */
    board_pm_tf_clock_reset();
    CHECK(!board_pm_tf_is_silent_powered_off());
    CHECK(!tf_silent_fault);
    phys_cid[3] ^= 0x00000001u; /* Restore original CID */
    mock_host.io_cfg.power_mode = MMCSD_POWER_ON;
    mock_tf_power_on = true;
    mock_dat0_pin = GPIO_PIN_SET;
    mock_sdmmc2.CLKCR = 0;
    CHECK(!board_pm_tf_maybe_power_down(false)); /* Seeds tf_io_seen */
    mock_tick += 21000u;
    CHECK(board_pm_tf_maybe_power_down(false));
    mock_detect_pin = PIN_HIGH; /* Card physically removed */
    power_on_before = mock_tf_power_on_calls;
    memset(&rcmd, 0, sizeof(rcmd));
    rcmd.cmd_code = 17;
    rreq.cmd = &rcmd;
    rreq.data = &rdata;
    mmcsd_send_request(&mock_host, &rreq);
    CHECK(rcmd.err == -RT_EIO);
    CHECK(mock_tf_power_on_calls == power_on_before); /* Did not power empty slot */
    CHECK(mock_irq_level == 0);
    CHECK(mock_storage_lock_depth == 0);

    puts("PASS tf_silent_pm (all 8 test groups: idle/write guards, writer veto, RO allowed, RCA patch, retry, CID mismatch isolation, removal)");
    return 0;
}

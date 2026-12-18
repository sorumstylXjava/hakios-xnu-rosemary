#ifndef _HAKIOS_MTK6785_H_
#define _HAKIOS_MTK6785_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Internal to the MT6785 drivers. PMIC transactions can sleep while acquiring the lock. */
bool hakios_mtk6785_pmic_read(const uint16_t *regs, uint16_t *values, unsigned count);
bool hakios_mtk6785_pmic_write(uint16_t reg, uint16_t value);
void hakios_mtk6785_battery_probe_init(void);
/* The last MT6360 charger reading (external, POWER_SUPPLY_STATUS_*) from the touch worker. */
void hakios_mtk6785_charger_state(int *external, int *status);
void hakios_mtk6785_connsys_probe_init(void);
void hakios_mtk6785_emi_init(void);

/* AP-side CONN registers: clk-mt6785-pg.c, mtk_spm_reg.h and platform/include/mt6785.h. */
#define MTK6785_CONN_SPM_CONFIG   0x000
#define MTK6785_CONN_PWR_STATUS   0x160
#define MTK6785_CONN_PWR_STATUS2  0x164
#define MTK6785_CONN_PWR_CTRL     0x320
#define MTK6785_CONN_PWR_ACK      (1u << 1)
#define MTK6785_CONN_PROT_REQ     0x220
#define MTK6785_CONN_PROT_REQ2    0x250
#define MTK6785_CONN_PROT_ACK     0x228
#define MTK6785_CONN_PROT_ACK2    0x258
#define MTK6785_CONN_PROT_STEP1   ((1u << 13) | (1u << 18))
#define MTK6785_CONN_PROT_STEP2   (1u << 14)
#define MTK6785_CONN_PROT_MASK    (MTK6785_CONN_PROT_STEP1 | MTK6785_CONN_PROT_STEP2)
#define MTK6785_CONN_PROT_MASK2   (1u << 10)
#define MTK6785_CONN_CPU_SW_RST   0x018
/* consys_emi_set_remapping_reg(): the AP EMI window and INFRACFG_AO, as CONN sees them. */
#define MTK6785_CONN_EMI_MAPPING  0x380
#define MTK6785_CONN_EMI_PERI     0x388

enum mtk6785_conn_block { MTK6785_CONN_SPM, MTK6785_CONN_INFRA, MTK6785_CONN_RGU };

struct mtk6785_conn_io {
	void *context;
	uint32_t (*read)(void *, enum mtk6785_conn_block, unsigned);
	void (*write)(void *, enum mtk6785_conn_block, unsigned, uint32_t); /* ordered before return */
	void (*delay_us)(void *, unsigned);
};

enum mtk6785_conn_stage {
	MTK6785_CONN_OK, MTK6785_CONN_NOT_COLD, MTK6785_CONN_UNPROTECTED,
	MTK6785_CONN_SPM_DISABLED, MTK6785_CONN_RESET_ASSERT, MTK6785_CONN_HOLD_LOST,
	MTK6785_CONN_ON_TIMEOUT, MTK6785_CONN_OFF_TIMEOUT, MTK6785_CONN_RESET_RESTORE,
};

struct mtk6785_conn_result {
	enum mtk6785_conn_stage test, cleanup;
};

/* One-shot, exclusive ownership of CONN at boot. Never enables bus access or leaves it on intentionally. */
struct mtk6785_conn_result mtk6785_conn_ap_cycle(const struct mtk6785_conn_io *io);

/* MT6359 RTC_AL_MTH: bits 14:8 hold the charge the boot chain left for the UI, 0..100 percent. */
#define MTK6785_PMIC_RTC_AL_MTH 0x05aa

static inline int
mtk6785_soc_from_rtc(uint16_t al_mth)
{
	int percent = (al_mth >> 8) & 0x7f;

	return percent <= 100 ? percent : -1;
}

/* Read-only WACS2 protocol; the caller owns the channel for the whole transaction. */
struct mtk6785_wacs2 {
	void *context;
	uint32_t (*read)(void *, uint32_t);
	void (*write)(void *, uint32_t, uint32_t);
	uint64_t (*ticks)(void *);
	uint64_t timeout;             /* each wait, in the units of ticks() */
};

bool mtk6785_wacs2_read(const struct mtk6785_wacs2 *io, uint16_t reg, uint16_t *value);
bool mtk6785_wacs2_write(const struct mtk6785_wacs2 *io, uint16_t reg, uint16_t value);
int mtk6785_baton_presence(uint16_t ena, uint16_t test, uint16_t deb_before,
    uint16_t mon_before, uint16_t mon_after, uint16_t deb_after);

struct mtk6785_mfg_meter {
	void *context;
	uint32_t (*read)(void *, uint32_t);
	void (*write)(void *, uint32_t, uint32_t);
	void (*delay_us)(unsigned);
};

uint32_t mtk6785_mfgpll_measure_khz(const struct mtk6785_mfg_meter *io);
bool mtk6785_mfgpll_rate_matches(uint32_t measured, uint32_t target);
bool mtk6785_vgpu_uv(const uint16_t samples[4], uint32_t *uv);
bool mtk6785_vgpu_vosel(uint32_t uv, uint16_t *vosel);

#define MTK6785_FTS_REPORT_LEN  63
enum mtk6785_fts_reject {
	MTK6785_FTS_BAD_LENGTH = -1,
	MTK6785_FTS_BAD_COUNT = -2,
	MTK6785_FTS_BAD_RECORD = -3,
	MTK6785_FTS_NO_RECORDS = -4,
	MTK6785_FTS_ACTIVE_AT_ZERO = -5,
	MTK6785_FTS_COUNT_MISMATCH = -6,
};

struct mtk6785_fts_frame_info {
	uint32_t down, up;      /* bitmasks of the contact IDs actually posted */
	unsigned points, active; /* header count and decoded live records */
};

/* Number of events posted, or one of the reject codes above. info is optional. */
int hakios_mtk6785_touch_frame(const uint8_t *data, unsigned length, struct mtk6785_fts_frame_info *info);
unsigned hakios_mtk6785_touch_release_all(void);

/* With the MT6785 Mali driver's host_keep buffer; line includes its newline. */
void hakios_mtk6785_host_keep_append(const char *line, size_t length);

/* MT6785 touch pin and clock init. write() orders the MMIO write before returning. */
struct mtk6785_touch_mmio {
	void *context;
	uint32_t (*read)(void *, uint32_t);
	void (*write)(void *, uint32_t, uint32_t);
};

struct mtk6785_touch_clocks {
	uint32_t axi_before, axi_after, i2c_after, cg[3];
};

void mtk6785_touch_gpio_input(const struct mtk6785_touch_mmio *io, unsigned pin);
void mtk6785_touch_gpio_output(const struct mtk6785_touch_mmio *io, unsigned pin, bool high);
bool mtk6785_touch_clocks_on(const struct mtk6785_touch_mmio *top, const struct mtk6785_touch_mmio *infra,
    struct mtk6785_touch_clocks *state);

enum mtk6785_i2c_result {
	MTK6785_I2C_DONE, MTK6785_I2C_ERROR, MTK6785_I2C_EXPIRED,
};

struct mtk6785_i2c_poll {
	void *context;
	uint16_t (*status)(void *);
	bool (*dma_busy)(void *);       /* NULL for a FIFO transfer */
	uint64_t (*ticks)(void *);
	void (*pause)(void *);
	uint64_t timeout;             /* in the units of ticks() */
};

enum mtk6785_i2c_result mtk6785_i2c_wait(const struct mtk6785_i2c_poll *poll, uint16_t *status);
bool mtk6785_i2c_dma_reset(const struct mtk6785_touch_mmio *io, void (*delay_us)(unsigned));

struct mtk6785_i2c_timing {
	uint16_t io, control, timing, ltiming, hs, hw_timeout, ext;
};

const struct mtk6785_i2c_timing *mtk6785_touch_i2c_timing(bool subpmic);

#define MT6360_LDO_ADDR       0x64
#define MT6360_LDO_WRITE_LEN  4
#define MT6360_LDO_READ_LEN   2
bool mtk6785_ldo_write_msg(uint8_t reg, uint8_t value, uint8_t msg[MT6360_LDO_WRITE_LEN]);
bool mtk6785_ldo_read_value(uint8_t reg, const uint8_t msg[MT6360_LDO_READ_LEN], uint8_t *value);

#endif

/*
 * AP-side CONNSYS diagnostics. Neither mode reads radio MMIO.
 * mtk_connsys_probe=1     Read SPM power and bus protection requests and acknowledgements without writing.
 * mtk_connsys_ap_cycle=1  Test only the power switch, with reset, isolation and bus protection held (off by default).
 * mtk_wifi_power=1        Vendor-order CONNSYS power-on to the IP_VER read, then vendor power-off and restore (stage B).
 * mtk_wifi_rompatch=1     The same with the three CONNSYS ROM patches (payload firmware_mcu/bt/wifi, table
 *                         at consys_fw_pa=) copied from XNU before the MCU reset is released (stage C);
 *                         needs mtk_emi=1 and the window owned by XNU.
 * mtk_wifi_wmt=1          Stage C plus, while the MCU is idle: BTIF/STP-MAND PDA download of
 *                         firmware_mcupatch, WMT reset, SET_CHIP_ID 0x6785, QUERY_A_DIE (stage D).
 */
#include <kern/clock.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "hakios.mtk6785.h"
#include "hakios.mtk6785_emi.h"
#include "hakios.mtk6785_connsys_power.h"
#include "hakios.mtk6785_rompatch.h"
#include "hakios.mtk6785_wlan.h"
#include "hakios.mtk6785_wmt.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern int hakios_mtk6785_wlan_dma_alloc(uint32_t size, uint64_t *pa, void **va);
extern void hakios_mtk6785_wlan_dma_free(void);
/* osfmk/arm/pmap/pmap.h:533: the kernel's cached linear map of its RAM window (arm_vm_init.c:1569
 * maps everything below topOfKernelData), which is where the loader leaves the patch files. */
extern vm_map_address_t phystokv(uint64_t pa);

/* mt6785.dts, consys@18002000: TOP_RGU_BASE, INFRACFG_AO_BASE and SPM_BASE. */
#define SPM_PHYS                 0x10006000
#define INFRACFG_PHYS            0x10001000
#define TOPRGU_PHYS              0x10007000

struct conn_mmio {
	vm_offset_t base[3];
};

static uint32_t
rd(void *context, enum mtk6785_conn_block block, unsigned offset)
{
	const struct conn_mmio *mmio = context;
	return *(volatile uint32_t *)(mmio->base[block] + offset);
}

static void
wr(void *context, enum mtk6785_conn_block block, unsigned offset, uint32_t value)
{
	const struct conn_mmio *mmio = context;
	*(volatile uint32_t *)(mmio->base[block] + offset) = value;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
delay_us(void *context, unsigned us)
{
	(void)context;
	delay(us);
}

static void
log_snapshot(struct conn_mmio *mmio)
{
	uint32_t ack = rd(mmio, MTK6785_CONN_SPM, MTK6785_CONN_PWR_STATUS);
	uint32_t ack2 = rd(mmio, MTK6785_CONN_SPM, MTK6785_CONN_PWR_STATUS2);
	uint32_t ctrl = rd(mmio, MTK6785_CONN_SPM, MTK6785_CONN_PWR_CTRL);
	uint32_t prot = rd(mmio, MTK6785_CONN_INFRA, MTK6785_CONN_PROT_ACK);
	uint32_t prot2 = rd(mmio, MTK6785_CONN_INFRA, MTK6785_CONN_PROT_ACK2);
	uint32_t req = rd(mmio, MTK6785_CONN_INFRA, MTK6785_CONN_PROT_REQ);
	uint32_t req2 = rd(mmio, MTK6785_CONN_INFRA, MTK6785_CONN_PROT_REQ2);
	uint32_t cfg = rd(mmio, MTK6785_CONN_SPM, MTK6785_CONN_SPM_CONFIG);
	const char *power = ((ack ^ ack2) & MTK6785_CONN_PWR_ACK) ? "inconsistent" :
	    (ack & MTK6785_CONN_PWR_ACK) ? "on" : "off";
	const char *protection;

	if ((prot & MTK6785_CONN_PROT_MASK) == MTK6785_CONN_PROT_MASK &&
	    (prot2 & MTK6785_CONN_PROT_MASK2) == MTK6785_CONN_PROT_MASK2) {
		protection = "asserted";
	} else {
		protection = ((prot & MTK6785_CONN_PROT_MASK) || (prot2 & MTK6785_CONN_PROT_MASK2)) ? "partial" : "clear";
	}
	printf("mtk6785connsys: AP snapshot: power %s (SPM %#x/%#x, CTRL %#x), protection %s (%#x/%#x); radio not probed\n",
	    power, ack, ack2, ctrl, protection, prot, prot2);
	printf("mtk6785connsys: SPM config %#x, protection requests %#x/%#x\n", cfg, req, req2);
	printf("mtk6785connsys: CONN protection bits (13|14|18, 10): request %#x/%#x, ack %#x/%#x\n",
	    req & MTK6785_CONN_PROT_MASK, req2 & MTK6785_CONN_PROT_MASK2,
	    prot & MTK6785_CONN_PROT_MASK, prot2 & MTK6785_CONN_PROT_MASK2);
}

static const char *
stage_name(enum mtk6785_conn_stage stage)
{
	switch (stage) {
	case MTK6785_CONN_OK: return "ok";
	case MTK6785_CONN_NOT_COLD: return "CONN not cold and isolated";
	case MTK6785_CONN_UNPROTECTED: return "CONN bus protection not confirmed";
	case MTK6785_CONN_SPM_DISABLED: return "SPM BCLK_CG_EN clear";
	case MTK6785_CONN_RESET_ASSERT: return "could not hold MCU reset";
	case MTK6785_CONN_HOLD_LOST: return "isolation or MCU reset lost";
	case MTK6785_CONN_ON_TIMEOUT: return "power-on not acknowledged by both banks";
	case MTK6785_CONN_OFF_TIMEOUT: return "power-off not confirmed";
	case MTK6785_CONN_RESET_RESTORE: return "could not restore MCU reset state";
	}
	return "unknown";
}

/* mtk_wifi_power: the MMIO pages the loader's power-on test touches (mtkconnsys.h:219-228). */
struct wifi_region {
	uint64_t pa;
	vm_offset_t va;
};

static struct wifi_region wifi_regions[] = {
	{ 0x10006000ULL, 0 }, { 0x10001000ULL, 0 }, { 0x10007000ULL, 0 }, { 0x10003000ULL, 0 },
	{ 0x1024c000ULL, 0 }, { 0x10005000ULL, 0 }, { 0x11ea0000ULL, 0 }, { 0x18002000ULL, 0 },
	{ 0x180b1000ULL, 0 }, { 0x18007000ULL, 0 }, { 0x1100c000ULL, 0 }, /* mt6785.dts btif@1100c000 */
	{ 0x18004000ULL, 0 }, { 0x18006000ULL, 0 }, { 0x180c1000ULL, 0 }, /* stage E2: WPDMA + DMASHDL regs, SW_SYNC0 page */
	{ 0x18000000ULL, 0 }, /* v7: WCIR at the CSR base */
};

static volatile uint32_t *
wifi_reg(uint64_t pa)
{
	for (unsigned i = 0; i < sizeof(wifi_regions) / sizeof(wifi_regions[0]); i++) {
		if ((pa & ~0xfffULL) == wifi_regions[i].pa) {
			return (volatile uint32_t *)(wifi_regions[i].va + (pa & 0xfffULL));
		}
	}
	return NULL;
}

static uint32_t
wifi_rd(void *context, uint64_t pa)
{
	volatile uint32_t *reg = wifi_reg(pa);

	(void)context;
	return reg ? *reg : 0xffffffffu;
}

static void
wifi_wr(void *context, uint64_t pa, uint32_t value)
{
	volatile uint32_t *reg = wifi_reg(pa);

	(void)context;
	if (reg) {
		*reg = value;
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

/* BTIF THR/RBR are byte registers at offset 0 of their page (btif_priv.h). */
static uint8_t
wifi_rd8(void *context, uint64_t pa)
{
	volatile uint32_t *reg = wifi_reg(pa);

	(void)context;
	return reg ? (uint8_t)(*(volatile uint8_t *)reg) : 0xffu;
}

static void
wifi_wr8(void *context, uint64_t pa, uint8_t value)
{
	volatile uint32_t *reg = wifi_reg(pa);

	(void)context;
	if (reg) {
		*(volatile uint8_t *)reg = value;
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

static bool
wifi_pmic_rd(void *context, uint16_t reg, uint16_t *value)
{
	(void)context;
	return hakios_mtk6785_pmic_read(&reg, value, 1);
}

static bool
wifi_pmic_wr(void *context, uint16_t reg, uint16_t value)
{
	(void)context;
	return hakios_mtk6785_pmic_write(reg, value);
}

static void
wifi_delay(void *context, unsigned us)
{
	(void)context;
	delay(us);
}

static void
wifi_log(void *context, const char *what, uint32_t a, uint32_t b)
{
	(void)context;
	printf("mtk6785connsys: [%llu] %s %#x %#x\n", mach_absolute_time(), what, a, b);
}

static const char *
wifi_status_name(enum mtk6785_wifi_status status)
{
	switch (status) {
	case MTK6785_WIFI_OK: return "ok";
	case MTK6785_WIFI_PMIC: return "PMIC access failed";
	case MTK6785_WIFI_DOMAIN_TIMEOUT: return "CONN domain not acknowledged";
	case MTK6785_WIFI_CHIPID_TIMEOUT: return "IP_VER did not match";
	case MTK6785_WIFI_PATCH: return "ROM patch failed";
	case MTK6785_WIFI_MCU_TIMEOUT: return "MCU did not reach idle";
	}
	return "unknown";
}

static const char *
wmt_status_name(enum mtk6785_wmt_status status)
{
	switch (status) {
	case MTK6785_WMT_OK: return "ok";
	case MTK6785_WMT_BTIF: return "BTIF clock gate did not come up";
	case MTK6785_WMT_TIMEOUT: return "timed out waiting for the MCU (byte, frame or TX drain)";
	case MTK6785_WMT_PROTOCOL: return "bad STP frame (sync/type/length/CRC)";
	case MTK6785_WMT_EVENT: return "event payload differs from the vendor's";
	case MTK6785_WMT_PATCH: return "patch shorter than its 28+2 byte header";
	}
	return "unknown";
}

/* Stage E1 reports through a u32 so 0xffffffff can mean "never reached". */
static const char *
wmt_stp_status_name(uint32_t status)
{
	if (status == 0xffffffffu) {
		return "skipped, stage D did not finish";
	}
	return wmt_status_name((enum mtk6785_wmt_status)status);
}

/* mt6785.dts consys@18002000: the MCU's HW/FW registers (power .c:19, MCU+0x000/0x004). */
#define WIFI_MCU_PHYS 0x18002000ULL

/* Stage C: the three files and where each body goes in the EMI window (offsets measured from the
 * phone's Android WLAN driver, dmesg 2026-12-12: soc1_0_ram_{mcu,bt,wifi}_2a_1_hdr.bin). */
static const struct {
	uint32_t id;
	uint32_t offset;
	const char *name;
} wifi_patches[] = {
	{ MTK6785_FW_MCU, 0x000000, "mcu" },
	{ MTK6785_FW_BT, 0x080000, "bt" },
	{ MTK6785_FW_WIFI, 0x140000, "wifi" },
};

struct rompatch_ctx {
	const struct mtk6785_fw_table *table;
	vm_offset_t window;
};

static uint32_t
bswap16(uint32_t v)
{
	return ((v & 0xffu) << 8) | ((v >> 8) & 0xffu);
}

static uint32_t
bswap32(uint32_t v)
{
	return ((v & 0xffu) << 24) | ((v & 0xff00u) << 8) | ((v >> 8) & 0xff00u) | ((v >> 24) & 0xffu);
}

static const char *
rompatch_status_name(enum mtk6785_rompatch_status status)
{
	switch (status) {
	case MTK6785_ROMPATCH_OK: return "ok";
	case MTK6785_ROMPATCH_SHORT: return "shorter than the header";
	case MTK6785_ROMPATCH_OUT_OF_WINDOW: return "does not fit the window";
	case MTK6785_ROMPATCH_VERIFY_FAILED: return "read back different";
	}
	return "unknown";
}

static void
rompatch_write(void *context, uint32_t offset, const uint8_t *data, uint32_t length)
{
	struct rompatch_ctx *ctx = context;
	volatile uint8_t *dst = (volatile uint8_t *)ctx->window + offset;

	for (uint32_t i = 0; i < length; i++) {
		dst[i] = data[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
rompatch_read(void *context, uint32_t offset, uint8_t *data, uint32_t length)
{
	struct rompatch_ctx *ctx = context;
	volatile const uint8_t *src = (volatile const uint8_t *)ctx->window + offset;

	for (uint32_t i = 0; i < length; i++) {
		data[i] = src[i];
	}
}

static const struct mtk6785_fw_entry *
rompatch_entry(const struct mtk6785_fw_table *table, uint32_t id)
{
	for (uint32_t i = 0; i < table->count && i < MTK6785_FW_TABLE_MAX; i++) {
		if (table->entry[i].id == id) {
			return &table->entry[i];
		}
	}
	return NULL;
}

/* vendor: wmt_ic_soc.c:3510, mtk_wcn_soc_rom_patch_dwn(), all three types before the MCU reset */
static bool
wifi_rompatch_install(void *context, const struct mtk6785_wifi_io *io)
{
	struct rompatch_ctx *ctx = context;
	const struct mtk6785_rompatch_sink sink = { ctx, rompatch_write, rompatch_read };
	uint32_t chip_hw = io->read(io->context, WIFI_MCU_PHYS + 0x000);
	uint32_t chip_fw = io->read(io->context, WIFI_MCU_PHYS + 0x004);
	bool ok = true;

	printf("mtk6785connsys: rompatch chip HW %#x FW %#x\n", chip_hw, chip_fw);
	for (unsigned i = 0; i < sizeof(wifi_patches) / sizeof(wifi_patches[0]); i++) {
		const struct mtk6785_fw_entry *entry = rompatch_entry(ctx->table, wifi_patches[i].id);
		struct mtk6785_rompatch_header header = { 0 };
		uint32_t body = 0;
		enum mtk6785_rompatch_status status;

		if (!entry) {
			printf("mtk6785connsys: rompatch %s: not in the firmware table\n", wifi_patches[i].name);
			ok = false;
			continue;
		}
		status = mtk6785_rompatch_install(&sink, (const uint8_t *)phystokv(entry->pa), entry->size,
		    wifi_patches[i].offset, MTK6785_EMI_SIZE, &header, &body);
		printf("mtk6785connsys: rompatch %s: file %u B, body %#x at EMI+%#x, hw %#x/%#x sw %#x/%#x type %#x/%#x: %s\n",
		    wifi_patches[i].name, entry->size, body, wifi_patches[i].offset,
		    header.hw, bswap16(header.hw), header.sw, bswap16(header.sw),
		    header.type, bswap32(header.type), rompatch_status_name(status));
		if (i == 0) {
			printf("mtk6785connsys: rompatch mcu: hw matches chip: %s (the header is printed byte-swapped, as the vendor does)\n",
			    bswap16(header.hw) == chip_hw ? "yes" : "no");
		}
		ok = ok && status == MTK6785_ROMPATCH_OK;
	}
	return ok;
}

static bool
wifi_map_regions(void)
{
	for (unsigned i = 0; i < sizeof(wifi_regions) / sizeof(wifi_regions[0]); i++) {
		if (!wifi_regions[i].va) {
			wifi_regions[i].va = ml_io_map((vm_offset_t)wifi_regions[i].pa, 0x1000);
		}
		if (!wifi_regions[i].va) {
			printf("mtk6785connsys: test skipped; %#llx not mappable\n", (unsigned long long)wifi_regions[i].pa);
			return false;
		}
	}
	return true;
}

static bool
wifi_is_cold(void)
{
	if (wifi_rd(NULL, 0x10006160ULL) & 2u) {
		printf("mtk6785connsys: test skipped; CONN domain already on\n");
		return false;
	}
	return true;
}


static const char *
wlan_status_name(enum mtk6785_wlan_status status)
{
	switch (status) {
	case MTK6785_WLAN_OK: return "ok";
	case MTK6785_WLAN_PARSE: return "firmware tailer parse failed";
	case MTK6785_WLAN_FUNC_CTRL: return "FUNC_CTRL(WIFI,on) send failed";
	case MTK6785_WLAN_CSR: return "HIF CSR window did not answer";
	case MTK6785_WLAN_RING_TIMEOUT: return "TX ring DIDX never caught up";
	case MTK6785_WLAN_EMI: return "EMI section out of the 4 MiB window";
	case MTK6785_WLAN_SYNC_TIMEOUT: return "SW_SYNC0 ready bits never asserted";
	case MTK6785_WLAN_FUNC_EVENT: return "FUNC_CTRL event missing or status nonzero";
	case MTK6785_WLAN_DMA: return "DMA buffers unavailable";
	case MTK6785_WLAN_CMD_FAIL: return "an init command (ACCESS_REG/CFG/START) failed";
	}
	return "unknown";
}

struct wlan_ctx {
	const struct mtk6785_wmt_io *wio;
	struct mtk6785_wmt_stp_state *stp;
	uint32_t *tx_bytes;
	vm_offset_t window;
};

static uint32_t
wlan_rd(void *context, uint64_t pa)
{
	(void)context;
	return wifi_rd(NULL, pa);
}

static void
wlan_wr(void *context, uint64_t pa, uint32_t value)
{
	(void)context;
	wifi_wr(NULL, pa, value);
}

static int
wlan_btif_send(void *context, const uint8_t *cmd, uint32_t cmd_len)
{
	struct wlan_ctx *ctx = context;

	return mtk6785_wmt_send_full(ctx->wio, ctx->stp, cmd, cmd_len, ctx->tx_bytes) ==
	    MTK6785_WMT_OK ? 0 : -1;
}

static int
wlan_btif_recv(void *context, uint8_t *evt, uint32_t room, uint32_t *len)
{
	struct wlan_ctx *ctx = context;

	return mtk6785_wmt_read_event_full(ctx->wio, ctx->stp, evt, room, len, ctx->tx_bytes) ==
	    MTK6785_WMT_OK ? 0 : -1;
}

static bool
wlan_emi_write(void *context, uint32_t offset, const uint8_t *data, uint32_t length)
{
	struct wlan_ctx *ctx = context;
	volatile uint8_t *dst = (volatile uint8_t *)ctx->window + offset;
	uint32_t bad = 0;

	for (uint32_t i = 0; i < length; i++) {
		dst[i] = data[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");
	for (uint32_t i = 0; i < length; i++) {
		if (dst[i] != data[i]) {
			bad++;
		}
	}
	printf("mtk6785connsys: wlan: emi readback off %#x len %#x mismatch %u\n", offset, length, bad);
	return bad == 0;
}

static void
wifi_rompatch_test(bool do_wmt, bool do_wlan)
{
	const struct mtk6785_wifi_io io = { NULL, wifi_rd, wifi_wr, wifi_pmic_rd, wifi_pmic_wr, wifi_delay, wifi_log };
	const struct mtk6785_fw_table *table;
	struct rompatch_ctx ctx;
	struct mtk6785_wifi_snap snap;
	struct mtk6785_wifi_report rep;
	enum mtk6785_wifi_status status;
	uint64_t fw_pa = 0;

	if (!hakios_mtk6785_emi_owned) {
		printf("mtk6785connsys: rompatch test refused; the EMI window is not XNU's (mtk_emi=1 must own it)\n");
		return;
	}
	if (!PE_parse_boot_argn("consys_fw_pa", &fw_pa, sizeof(fw_pa)) || fw_pa == 0) {
		printf("mtk6785connsys: rompatch test skipped; the loader passed no consys_fw_pa=\n");
		return;
	}
	if (!wifi_map_regions() || !wifi_is_cold()) {
		return;
	}
	table = (const struct mtk6785_fw_table *)phystokv(fw_pa);
	if (table->magic != MTK6785_FW_TABLE_MAGIC || table->count == 0 || table->count > MTK6785_FW_TABLE_MAX) {
		printf("mtk6785connsys: rompatch test skipped; %#llx has no firmware table (magic %#x, count %u)\n",
		    (unsigned long long)fw_pa, table->magic, table->count);
		return;
	}
	ctx.table = table;
	ctx.window = (vm_offset_t)hakios_mtk6785_emi_window;
	if (!ctx.window) {
		printf("mtk6785connsys: rompatch test skipped; the EMI window is not mapped\n");
		return;
	}
	mtk6785_wifi_snapshot(&io, &snap);
	printf("mtk6785connsys: rompatch test, vendor order, before: spm %#x/%#x ctrl %#x rgu %#x; table %#llx, count %u\n",
	    wifi_rd(NULL, 0x10006160ULL), wifi_rd(NULL, 0x10006164ULL), snap.ctrl, snap.rgu,
	    (unsigned long long)fw_pa, table->count);
	status = mtk6785_wifi_on(&io, wifi_rompatch_install, &ctx, &rep);
	printf("mtk6785connsys: IP_VER %#x HW %#x FW %#x CONF %#x CPUPCR %#x: %s\n",
	    rep.ip_ver, rep.hw, rep.fw, rep.conf, rep.cpupcr, wifi_status_name(status));
	printf("mtk6785connsys: MCU alive %#x (want %#x), +0x16c %#x\n",
	    rep.mcu_alive, 0x1d1eu, rep.mcu_16c);
	if (do_wmt) {
		const struct mtk6785_fw_entry *entry = rompatch_entry(table, MTK6785_FW_MCU_PATCH);

		if (status != MTK6785_WIFI_OK || rep.mcu_alive != 0x1d1eu) {
			printf("mtk6785connsys: wmt test skipped; power/patch did not reach MCU idle\n");
		} else if (!entry) {
			printf("mtk6785connsys: wmt test skipped; firmware_mcupatch is not in the firmware table\n");
		} else {
			const struct mtk6785_wmt_io wio = { NULL, wifi_rd, wifi_wr, wifi_rd8, wifi_wr8,
			    wifi_delay, wifi_log };
			struct mtk6785_wmt_report wrep;
			enum mtk6785_wmt_status wstatus = mtk6785_wmt_run(&wio,
			    (const uint8_t *)phystokv(entry->pa), entry->size, &wrep);

			printf("mtk6785connsys: wmt: patch file %u B, addr %#x, body %#x, tx %u B, gate sta %#x, lsr %#x, pda rx %u/%#x, adie %#x: %s\n",
			    entry->size, wrep.patch_addr, wrep.patch_body, wrep.tx_bytes,
			    wrep.gate_sta, wrep.lsr, wrep.pda_rx_count, wrep.pda_rx_head,
			    wrep.adie, wmt_status_name(wstatus));
			printf("mtk6785connsys: wmt: stp query %#x, full %#x: %s\n",
			    wrep.stp_query, wrep.stp_full, wmt_stp_status_name(wrep.stp_status));
			if (do_wlan) {
				const struct mtk6785_fw_entry *wentry = rompatch_entry(table, MTK6785_FW_WLANRAM);

				if (wstatus != MTK6785_WMT_OK || wrep.stp_status != MTK6785_WMT_OK) {
					printf("mtk6785connsys: wlan test skipped; stage D/E1 did not finish\n");
				} else if (!wentry) {
					printf("mtk6785connsys: wlan test skipped; firmware_wlanram is not in the firmware table\n");
				} else {
					struct wlan_ctx wctx = { &wio, &wrep.stp, &wrep.tx_bytes, ctx.window };
					struct mtk6785_wlan_io wio2 = { &wctx, wlan_rd, wlan_wr, wifi_delay, wifi_log,
					    wlan_btif_send, wlan_btif_recv, wlan_emi_write, { 0 },
					    { NULL }, { 0 },
					    { NULL }, { 0 }, { NULL }, MTK6785_EMI_SIZE };
					struct mtk6785_wlan_report lrep;
					uint64_t dma_pa = 0;
					void *dma_va = NULL;
					enum mtk6785_wlan_status lstatus;

					/* mtk6785_wmt_run() re-gated BTIF on exit; open it again. */
					wifi_wr(NULL, 0x10001084ULL, 1u << 31);
					delay(10);
					if (hakios_mtk6785_wlan_dma_alloc(MTK6785_WLAN_DMA_SIZE, &dma_pa, &dma_va) != 0) {
						printf("mtk6785connsys: wlan test skipped; DMA allocation failed\n");
					} else {
						memset(dma_va, 0, MTK6785_WLAN_DMA_SIZE);
						for (uint32_t di = 0; di < MTK6785_WLAN_DMA_COUNT; di++) {
							wio2.dma_pa[di] = dma_pa + di * 0x1000;
							wio2.dma_va[di] = (uint8_t *)dma_va + di * 0x1000;
						}
						for (uint32_t pi = 0; pi < MTK6785_WLAN_PKT_COUNT; pi++) {
							wio2.pkt_pa[pi] = dma_pa + MTK6785_WLAN_DMA_PKT_OFF + pi * 0x1000;
							wio2.pkt_va[pi] = (uint8_t *)dma_va + MTK6785_WLAN_DMA_PKT_OFF + pi * 0x1000;
						}
						wio2.rxpkt_pa[0] = dma_pa + MTK6785_WLAN_DMA_RXPACKET_OFF;
						wio2.rxpkt_va[0] = (uint8_t *)dma_va + MTK6785_WLAN_DMA_RXPACKET_OFF;
						wio2.rxpkt_pa[1] = dma_pa + MTK6785_WLAN_DMA_RXPACKET1_OFF;
						wio2.rxpkt_va[1] = (uint8_t *)dma_va + MTK6785_WLAN_DMA_RXPACKET1_OFF;
						printf("mtk6785connsys: wlan: DMA %#llx file %u B\n",
						    (unsigned long long)dma_pa, wentry->size);
						lstatus = mtk6785_wlan_run(&wio2,
						    (const uint8_t *)phystokv(wentry->pa), wentry->size, &lrep);
						printf("mtk6785connsys: wlan: sections %u chip %u eco %u csr %#x glo %#x->%#x->%#x int_msk %#x sync0 %#x ready_pre %#x hvr %#x fvr %#x hcr %#x strap %#x func status %#x packets %u failed section %u ring cidx/didx %u/%u rxev %u cfgack %#x startack %#x lastevt eid %u seq %u status %#x int_sta %#x dbgcr %#x mailbox %#x irq %#x mcu2host %#x txdidx %u/%u/%u rxdidx %u/%u: %s\n",
						    lrep.sections, lrep.chip_info, lrep.eco, lrep.csr_rev,
						    lrep.glo_before, lrep.glo_after, lrep.glo_end, lrep.int_msk,
						    lrep.sync0, lrep.ready_pre, lrep.top_hvr, lrep.top_fvr,
						    lrep.top_hcr, lrep.strap,
						    lrep.func_status, lrep.packets_sent,
						    lrep.failed_section, lrep.ring_cidx, lrep.ring_didx,
						    lrep.rx_events, lrep.cfg_ack_status, lrep.start_ack_status,
						    lrep.last_evt_eid, lrep.last_evt_seq, lrep.last_evt_status,
						    lrep.int_sta, lrep.dbgcr, lrep.mailbox, lrep.irq_stat,
						    lrep.mcu2host_sta, lrep.tx_didx0, lrep.tx_didx3,
						    lrep.tx_didx15, lrep.rx0_didx, lrep.rx1_didx,
						    wlan_status_name(lstatus));
						hakios_mtk6785_wlan_dma_free();
					}
					wifi_wr(NULL, 0x10001080ULL, 1u << 31); /* re-gate BTIF */
				}
			}
		}
	}
	mtk6785_wifi_off(&io, &snap);
	printf("mtk6785connsys: rompatch test done: protect req %#x/%#x ack %#x/%#x, rgu %#x\n",
	    wifi_rd(NULL, 0x10001220ULL) & 0x46000u, wifi_rd(NULL, 0x10001250ULL) & 0x400u,
	    wifi_rd(NULL, 0x10001228ULL) & 0x46000u, wifi_rd(NULL, 0x10001258ULL) & 0x400u,
	    wifi_rd(NULL, 0x10007018ULL));
}

static void
wifi_power_test(void)
{
	const struct mtk6785_wifi_io io = { NULL, wifi_rd, wifi_wr, wifi_pmic_rd, wifi_pmic_wr, wifi_delay, wifi_log };
	struct mtk6785_wifi_snap snap;
	struct mtk6785_wifi_report rep;
	enum mtk6785_wifi_status status;

	if (!wifi_map_regions() || !wifi_is_cold()) {
		return;
	}
	mtk6785_wifi_snapshot(&io, &snap);
	printf("mtk6785connsys: power test, vendor order, before: spm %#x/%#x ctrl %#x rgu %#x\n",
	    wifi_rd(NULL, 0x10006160ULL), wifi_rd(NULL, 0x10006164ULL), snap.ctrl, snap.rgu);
	status = mtk6785_wifi_on(&io, NULL, NULL, &rep);
	printf("mtk6785connsys: IP_VER %#x HW %#x FW %#x CONF %#x CPUPCR %#x: %s\n",
	    rep.ip_ver, rep.hw, rep.fw, rep.conf, rep.cpupcr, wifi_status_name(status));
	mtk6785_wifi_off(&io, &snap);
	printf("mtk6785connsys: power test done: protect req %#x/%#x ack %#x/%#x, rgu %#x\n",
	    wifi_rd(NULL, 0x10001220ULL) & 0x46000u, wifi_rd(NULL, 0x10001250ULL) & 0x400u,
	    wifi_rd(NULL, 0x10001228ULL) & 0x46000u, wifi_rd(NULL, 0x10001258ULL) & 0x400u,
	    wifi_rd(NULL, 0x10007018ULL));
}

void
hakios_mtk6785_connsys_probe_init(void)
{
	uint32_t probe_arg = 0, cycle_arg = 0, wifi_arg = 0, rompatch_arg = 0, wmt_arg = 0, wlan_arg = 0;
	uint64_t emi_pa = 0;
	bool probe = PE_parse_boot_argn("mtk_connsys_probe", &probe_arg, sizeof(probe_arg)) && probe_arg == 1;
	bool cycle = PE_parse_boot_argn("mtk_connsys_ap_cycle", &cycle_arg, sizeof(cycle_arg)) && cycle_arg == 1;
	bool emi = PE_parse_boot_argn("connsys_emi_pa", &emi_pa, sizeof(emi_pa)) && emi_pa != 0;
	bool wifi = PE_parse_boot_argn("mtk_wifi_power", &wifi_arg, sizeof(wifi_arg)) && wifi_arg == 1;
	bool rompatch = PE_parse_boot_argn("mtk_wifi_rompatch", &rompatch_arg, sizeof(rompatch_arg)) &&
	    rompatch_arg == 1;
	bool wmt = PE_parse_boot_argn("mtk_wifi_wmt", &wmt_arg, sizeof(wmt_arg)) && wmt_arg == 1;
	bool wlan = PE_parse_boot_argn("mtk_wifi_wlan", &wlan_arg, sizeof(wlan_arg)) && wlan_arg == 1;

	wmt = wmt || wlan; /* stage E2 implies D */
	rompatch = rompatch || wmt; /* stage D implies stage C */
	if (!probe && !cycle && !emi && !wifi && !rompatch) {
		return;
	}
	struct conn_mmio mmio = { .base = {
		[MTK6785_CONN_SPM] = ml_io_map(SPM_PHYS, 0x1000),
		[MTK6785_CONN_INFRA] = ml_io_map(INFRACFG_PHYS, 0x1000),
	} };
	if (!mmio.base[MTK6785_CONN_SPM] || !mmio.base[MTK6785_CONN_INFRA]) {
		printf("mtk6785connsys: AP status unavailable; radio not probed\n");
		return;
	}
	log_snapshot(&mmio);
	if (emi) {
		uint32_t mapping = rd(&mmio, MTK6785_CONN_INFRA, MTK6785_CONN_EMI_MAPPING);
		uint32_t peri = rd(&mmio, MTK6785_CONN_INFRA, MTK6785_CONN_EMI_PERI);
		uint32_t want = (uint32_t)((emi_pa >> 16) & 0xfffffu);

		printf("mtk6785connsys: EMI %#llx: remap %#x/%#x, %s\n", emi_pa, mapping, peri,
		    (mapping == want && peri == 0x1000) ? "as the loader left it" : "not what the loader set");
	}
	if (rompatch) {
		if (wifi) {
			printf("mtk6785connsys: rompatch test skipped; mtk_wifi_power is also set\n");
		} else if (cycle) {
			printf("mtk6785connsys: rompatch test skipped; mtk_connsys_ap_cycle is also set\n");
		} else {
			wifi_rompatch_test(wmt, wlan);
			log_snapshot(&mmio);
		}
		return;
	}
	if (wifi) {
		if (cycle) {
			printf("mtk6785connsys: power test skipped; mtk_connsys_ap_cycle is also set\n");
		} else {
			wifi_power_test();
			log_snapshot(&mmio);
		}
		return;
	}
	if (!cycle) {
		return;
	}
	mmio.base[MTK6785_CONN_RGU] = ml_io_map(TOPRGU_PHYS, 0x100);
	if (!mmio.base[MTK6785_CONN_RGU]) {
		printf("mtk6785connsys: AP cycle skipped; TOPRGU unavailable\n");
		return;
	}

	const struct mtk6785_conn_io io = { &mmio, rd, wr, delay_us };
	uint32_t rst_before = rd(&mmio, MTK6785_CONN_RGU, MTK6785_CONN_CPU_SW_RST);
	struct mtk6785_conn_result result = mtk6785_conn_ap_cycle(&io);
	uint32_t rst_after = rd(&mmio, MTK6785_CONN_RGU, MTK6785_CONN_CPU_SW_RST);
	printf("mtk6785connsys: isolated AP cycle: %s; cleanup: %s; MCU reset register %#x -> %#x\n",
	    stage_name(result.test), stage_name(result.cleanup), rst_before, rst_after);
	log_snapshot(&mmio);
}

/*
 * The GPU of the Xiaomi Redmi Note 10S (`rosemary`), a Mali-G76 MC4, brought up from the kernel.
 * Only with boot-arg mali=1: every address below belongs to this SoC (the other phone's GPU is an
 * Adreno, bsd/dev/hakios.adreno.c).
 *
 * A Bifrost Mali needs no firmware, so bringing it up is power and clocks and nothing else, in the
 * order MediaTek's own kernel uses -- the same sequence the loader's GPU probe writes out with its
 * sources (mtkloader/mtkmali6785.h):
 *
 *   1  the "mfg_sel" clock mux in topckgen, to the crystal (26 MHz, parent 0). That is the clock
 *      the block runs on out of reset and needs no PLL programmed, and it is what the GPU runs
 *      on unless boot-arg mali_mhz=<N> asks for more: then mfgpll is brought up (after the GPU
 *      is powered and reset) and the mux moved to it at the fastest OPP the VGPU the preloader
 *      left on allows (mtk_gpufreq_core.h's table; VGPU is read from the PMIC, not changed)
 *   2  the six power domains in the SPM: MFG_ASYNC (the bridge to the rest of the chip), MFG_TOP,
 *      and the four shader cores SHADER0..3. MFG_TOP has two SRAM banks, each core one. Once
 *      MFG_TOP is up the bus protection between the GPU block and the rest is released, in the
 *      two steps MediaTek's own kernel takes (step 2 in PROTECTEN, then step 1 in PROTECTEN_1)
 *   3  the block's own clock gate (BG3D in mfgcfg, which on this SoC is 0x13fbf000 -- not the
 *      MT6768's 0x13000000, and not the GPU's own registers either)
 *   4  the GPU: which one it is, a soft reset, and its L2, tiler and four shader cores powered
 *   5  one job, the smallest there is -- write a value into memory -- through address space 0 in
 *      identity mode (a GPU address is the physical one), and the processor reads the value back
 *   6  the same job again through the GPU's own page tables, at a GPU address of their making
 *
 * The page tables are AArch64 stage 1 with 4 KB pages (AS_TRANSCFG mode 6), as Linux's panfrost
 * gives this GPU. How many levels they have is not this file's choice: the GPU says how many
 * address bits it translates in GPU_MMU_FEATURES, and the tables are built for that -- three
 * levels for 35 bits (the G52's), four for 48 (which this G76 may well report). Hard-coding the
 * G52's 35 bits would have the top-level index wrap on a GPU with more.
 *
 * The PMIC's two GPU rails, VGPU and VSRAM_GPU, are left on by the preloader; this only reads VGPU,
 * to choose an OPP, and changes neither rail. Afterwards the GPU stays powered, for what is to drive it next. sysctl kern.hakios.mali
 * says how far it got: 6 means every step above worked.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);
extern vm_offset_t phystokv(uint64_t pa);
extern void HakiosMaliStart(void);
extern uint32_t gMaliClients, gMaliBuffers, gMaliSubmits, gMaliFailed, gMaliShown;   /* hakios.mali.cpp */
extern struct mali_made { uint64_t address, size; uint32_t asked, flags; } gMaliMade[32];

#define TOPCKGEN_PHYS   0x10000000
#define INFRACFG_PHYS   0x10001000
#define SPM_PHYS        0x10006000
#define MFGCFG_PHYS     0x13fbf000      /* mt6785.dts mfgcfg@13fbf000, not the MT6768's 0x13000000 */
#define MALI_PHYS       0x13040000

/*
 * The clock above the crystal: MFGPLL. clk-mt6785.c registers it as
 * PLL(APMIXED_MFGPLL, "mfgpll", 0x0250, 0x025C, BIT(0), PLL_AO, ...): CON0 0x250 (PLL_EN, bit 0),
 * CON1 0x254 (SDM_PCW_CHG bit 31, POSDIV bits 26:24, SDM_PCW bits 21:0), PWR_CON0 0x25C
 * (PLL_PWR_ON bit 0, PLL_ISO_EN bit 1). apmixed is mt6785.dts apmixed@1000c000.
 */
#define APMIXED_PHYS    0x1000c000
#define MFGPLL_CON0     0x250
#define MFGPLL_CON1     0x254
#define MFGPLL_PWR_CON0 0x25C

/*
 * VGPU, to know which OPP is safe before the mux is moved. MT6359's buck_vgpu11
 * (mt6359-regulator.c: 400000 uV at VOSEL 0, 6250 uV a step; mt6359-registers.h:
 * PMIC_DA_VGPU11_VOSEL is BUCK_VGPU11_DBG0 0x15a6, mask 0x7f). Read only: the preloader leaves
 * VGPU and VSRAM_GPU on, and this does not change either rail. The wrapper is the one the keys
 * driver uses (hakios.mtk6785_keys.c, from the MT6785 vendor pwrap_hal.h).
 */
#define PWRAP_PHYS      0x1000d000
#define PWRAP_WACS2_CMD     0xc20
#define PWRAP_WACS2_RDATA   0xc24
#define PWRAP_WACS2_VLDCLR  0xc28
#define PWRAP_FSM(r)        (((r) >> 16) & 7u)
#define PWRAP_FSM_IDLE      0
#define PWRAP_FSM_WFVLDCLR  6
#define PWRAP_SYS_IDLE2     (1u << 22)
#define MT6359_VGPU11_DBG0  0x15a6      /* PMIC_DA_VGPU11_VOSEL: what the buck reports */
#define MT6359_VGPU11_ELR0  0x15ac      /* PMIC_RG_BUCK_VGPU11_VOSEL: what was asked for */
#define VGPU_MIN_UV         400000u
#define VGPU_STEP_UV        6250u

/*
 * The GPU OPP table of MediaTek's own driver, mtk_gpufreq_core.h SEG_GPU_DVFS_FREQ0..40 and
 * VOLT0..40. The top is 900 MHz; the voltages fall 625 (mV x 100) a step from 87500 at 900 MHz
 * (SEG_GPU_DVFS_VOLT0) to 62500 at 320 MHz (VOLT40), so the voltage of entry n is
 * 87500 - n * 625. boot-arg mali_mhz=<N> is the most the run may use; 0 leaves the crystal.
 */
static const uint32_t gpu_freq_khz[] = {
	900000, 897000, 892000, 888000, 884000, 880000, 875000, 871000, 867000, 862000,
	858000, 854000, 850000, 835000, 821000, 806000, 792000, 778000, 763000, 749000,
	735000, 720000, 706000, 691000, 677000, 663000, 648000, 634000, 620000, 595000,
	570000, 545000, 520000, 495000, 470000, 445000, 420000, 395000, 370000, 345000,
	320000,
};
#define GPU_OPP_COUNT   (sizeof(gpu_freq_khz) / sizeof(gpu_freq_khz[0]))
#define GPU_OPP_MV1000  87500u          /* SEG_GPU_DVFS_VOLT0: mV x 100 at 900 MHz */
#define GPU_OPP_STEP    625u            /* mV x 100 between the table's entries */

SYSCTL_DECL(_kern_hakios);

static vm_offset_t topckgen, infracfg, spm, mfgcfg, mali, pwrap;
static uint32_t reached, gpu_id, shader_mask;
static uint32_t mali_max_mhz;           /* boot-arg mali_mhz: the most the GPU may run at; 0: the crystal */

SYSCTL_UINT(_kern_hakios, OID_AUTO, mali, CTLFLAG_RD | CTLFLAG_LOCKED, &reached, 0,
    "how far the Mali came up: 6 is a job run through page tables");
/*
 * What a program said about the GPU (userland/src/mali_test.c writes it): repeated in the log once a
 * minute, so that it lands in the end of a run's log, which is the part that is kept.
 */
static uint32_t user_said;
SYSCTL_UINT(_kern_hakios, OID_AUTO, mali_user, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, &user_said, 0,
    "what user space found: 1 a job ran, 2 no service, 3 no client, 4 no buffer, 5 no mapping, 6 the job did nothing");

/*
 * What gl_test drew, for the log's end as well: who drew it (1 the Mali, 2 the processor) times 1000
 * plus the share of the picture inside the triangle in percent; and the middle pixel, red in the
 * low byte.
 */
/*
 * kern.hakios.say: a line from a program, into the kernel's log (a job's own output is kept nowhere):
 * sysctlbyname("kern.hakios.say", NULL, NULL, line, strlen(line)).
 */
#define KEPT_LINES 96
static char kept_lines[KEPT_LINES][200];
static uint32_t kept_next;
static LCK_GRP_DECLARE(kept_lock_group, "hakios-said");
static LCK_MTX_DECLARE(kept_lock, &kept_lock_group);

/* A line from the kernel itself, kept and said again every minute as kern.hakios.say's "!" ones are. */
void hakios_keep(const char *format, ...) __printflike(1, 2);
void
hakios_keep(const char *format, ...)
{
	char line[200];
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	printf("%s\n", line);
	lck_mtx_lock(&kept_lock);
	strlcpy(kept_lines[kept_next % KEPT_LINES], line, sizeof(kept_lines[0]));
	kept_next++;
	lck_mtx_unlock(&kept_lock);
}

static int
say_line(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char line[512];
	size_t length = req->newlen;

	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	if (length > sizeof(line) - 1) {
		length = sizeof(line) - 1;
	}
	if (SYSCTL_IN(req, line, length) != 0) {
		return EINVAL;
	}
	line[length] = 0;
	printf("%s%s", line, length != 0 && line[length - 1] == '\n' ? "" : "\n");
	if (line[0] == '!') {                   /* kept, and said again every minute (mali_thread) */
		lck_mtx_lock(&kept_lock);
		strlcpy(kept_lines[kept_next % KEPT_LINES], line + 1, sizeof(kept_lines[0]));
		kept_next++;
		lck_mtx_unlock(&kept_lock);
	}
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, say, CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    say_line, "A", "");

/*
 * kern.hakios.host_keep: lines for the host that must not be lost with the log's middle. The log the
 * host gets is a 256 KB head and tail of a run's (mtkloader save_log): the pipeline recipes a two-hour
 * run built (run 352) were in neither. A line written here goes into this buffer only (the writer says
 * in the log what it wants said there), and mtkloader puts the buffer into ramoops' pmsg zone when the
 * kernel comes back, by whatever way it does (its end, a panic, the watchdog), where Android shows it
 * as /sys/fs/pstore/pmsg-ramoops-0 and tools/xnu-cycle.sh appends it to the log. Lines that do not fit
 * are counted, not kept.
 */
#define HOST_KEEP_SIZE 0xff00          /* the pmsg zone is 64 KB, less its header and mtkloader's first line */
char hakios_host_keep[HOST_KEEP_SIZE];
uint32_t hakios_host_keep_len, hakios_host_keep_dropped;

static int
host_keep_line(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char line[512];
	size_t length = req->newlen;

	if (req->newptr == USER_ADDR_NULL) {
		return 0;
	}
	if (length > sizeof(line) - 2) {
		length = sizeof(line) - 2;
	}
	if (SYSCTL_IN(req, line, length) != 0) {
		return EINVAL;
	}
	if (length == 0 || line[length - 1] != '\n') {
		line[length++] = '\n';
	}
	line[length] = 0;
	lck_mtx_lock(&kept_lock);
	if (hakios_host_keep_len + length <= sizeof(hakios_host_keep)) {
		memcpy(hakios_host_keep + hakios_host_keep_len, line, length);
		hakios_host_keep_len += length;
	} else {
		hakios_host_keep_dropped++;
	}
	lck_mtx_unlock(&kept_lock);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, host_keep, CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    host_keep_line, "A", "a line for the host, kept whole however long the log grows");

/* ... and from the kernel itself: a line said, kept for the end of the log, and kept for the host (a bring-up's results,
 * which the minute's 96 kept lines lose to the display's in a run of some minutes: CONNSYS's in run 355) */
void hakios_host_keep_add(const char *format, ...) __printflike(1, 2);
void
hakios_host_keep_add(const char *format, ...)
{
	char line[200];
	size_t length;
	va_list ap;

	va_start(ap, format);
	vsnprintf(line, sizeof(line) - 1, format, ap);
	va_end(ap);
	hakios_keep("%s", line);
	length = strlen(line);
	line[length++] = '\n';
	lck_mtx_lock(&kept_lock);
	if (hakios_host_keep_len + length <= sizeof(hakios_host_keep)) {
		memcpy(hakios_host_keep + hakios_host_keep_len, line, length);
		hakios_host_keep_len += (uint32_t)length;
	} else {
		hakios_host_keep_dropped++;
	}
	lck_mtx_unlock(&kept_lock);
}
SYSCTL_UINT(_kern_hakios, OID_AUTO, host_keep_len, CTLFLAG_RD | CTLFLAG_LOCKED, &hakios_host_keep_len, 0, "");
SYSCTL_UINT(_kern_hakios, OID_AUTO, host_keep_dropped, CTLFLAG_RD | CTLFLAG_LOCKED, &hakios_host_keep_dropped, 0, "");

static uint32_t gl_said, gl_middle;
/*
 * sysctl kern.hakios.bind_cpu=N: the calling thread runs on logical processor N from now on (-1: on
 * any). The scheduler of this kernel does not tell the two Cortex-A75s (logical 1 and 2, cores 7
 * and 6: mtkloader's core_order) from the A55s, and CoreAnimation's render thread spent 14 to 18
 * ms a frame wherever it happened to be (run 147, 26 October: the GPU busy a third of the time).
 * The Metal driver puts that thread and its own worker on the big cores.
 */
extern void *cpu_to_processor(int cpu);
extern void *thread_bind(void *processor);
extern int thread_block(void *continuation);
extern unsigned int real_ncpus;

static int
bind_cpu(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int cpu = -1, error;

	error = SYSCTL_IN(req, &cpu, sizeof(cpu));
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (cpu >= (int)real_ncpus) {
		return EINVAL;
	}
	(void)thread_bind(cpu < 0 ? NULL : cpu_to_processor(cpu));
	(void)thread_block(NULL);             /* over to it now */
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, bind_cpu, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, NULL, 0,
    bind_cpu, "I", "bind the calling thread to a logical processor");

SYSCTL_UINT(_kern_hakios, OID_AUTO, mali_gl, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, &gl_said, 0, "");
SYSCTL_UINT(_kern_hakios, OID_AUTO, mali_gl_middle, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY, &gl_middle, 0, "");
SYSCTL_UINT(_kern_hakios, OID_AUTO, mali_id, CTLFLAG_RD | CTLFLAG_LOCKED, &gpu_id, 0, "GPU_ID");

static inline uint32_t
rd(vm_offset_t base, uint32_t at)
{
	return *(volatile uint32_t *)(base + at);
}

static inline void
wr(vm_offset_t base, uint32_t at, uint32_t value)
{
	*(volatile uint32_t *)(base + at) = value;
	__asm__ volatile ("dsb sy");
}

/* Until (register & mask) == want, for at most `ms`. */
static bool
wait_for(vm_offset_t base, uint32_t at, uint32_t mask, uint32_t want, uint32_t ms)
{
	for (uint32_t us = 0; us < ms * 1000; us += 10) {
		if ((rd(base, at) & mask) == want) {
			return true;
		}
		delay(10);
	}
	return (rd(base, at) & mask) == want;
}

/* ---- power ---- */

/*
 * The SPM's register map is the MT6785 one (mtk_spm_reg.h): PWR_STATUS is 0x160 and
 * PWR_STATUS_2ND 0x164. 0x180/0x184 are TWAM counters on this SoC, not the power status the
 * MT6768 has there. POWERON_CONFIG_EN is 0x000: bit 0 is BCLK_CG_EN and bits 31:16 the project
 * code, 0xb16 (SPM_PROJECT_CODE); begonia_mali_probe.c writes 0x0b160001 before power-up on
 * this same SoC.
 */
#define PWR_STATUS       0x160
#define PWR_STATUS_2ND   0x164
#define POWERON_CONFIG_EN 0x000
#define SPM_POWER_ON_KEY 0x0b160001u
#define PWR_RST_B       (1u << 0)
#define PWR_ISO         (1u << 1)
#define PWR_ON          (1u << 2)
#define PWR_ON_2ND      (1u << 3)
#define PWR_CLK_DIS     (1u << 4)
#define PWR_SRAM_PDN    (1u << 8)      /* bank 0 at bit 8, bank 1 at bit 9 */
#define PWR_SRAM_ACK    (1u << 12)     /* ... their acknowledgements at bits 12 and 13 */

/*
 * The six MFG domains of the MT6785, in the order MediaTek's GPU driver switches them on
 * (mtk_gpufreq_core.c: mtcmos_mfg_async, mtcmos_mfg, then core0..core3): the async bridge, the
 * top (which has two SRAM banks), then the four shader cores of the Mali-G76 MC4. The numbers
 * are clk-mt6785-pg.c's: MFG0_PWR_CON 0x328, MFG1 0x32c, MFG2 0x330, MFG3 0x334, MFG4 0x338,
 * MFG5 0x350, and the status bits 4, 7, 20, 22, 23, 13.
 */
static const struct {
	const char *name;
	uint32_t con, status;
	unsigned sram_banks;
} domains[6] = {
	{ "MFG_ASYNC", 0x328, 1u << 4, 0 },
	{ "MFG_TOP", 0x32c, 1u << 7, 2 },
	{ "SHADER0", 0x330, 1u << 20, 1 },
	{ "SHADER1", 0x334, 1u << 22, 1 },
	{ "SHADER2", 0x338, 1u << 23, 1 },
	{ "SHADER3", 0x350, 1u << 13, 1 },
};

/*
 * The bus protection around the GPU block, in infracfg_ao. SET asserts a request, CLR releases
 * it, and STA is where the hardware acknowledges. The release is clk-mt6785-pg.c's
 * spm_mtcmos_ctrl_mfg1() power-on tail; the SET pair is how begonia_mali_probe.c puts the
 * MFG-only requests into a known state before power-up on this same SoC.
 */
#define INFRA_TOPAXI_PROTECTEN_STA1     0x228
#define INFRA_TOPAXI_PROTECTEN_SET      0x2a0
#define INFRA_TOPAXI_PROTECTEN_CLR      0x2a4
#define INFRA_TOPAXI_PROTECTEN_1_STA1   0x258
#define INFRA_TOPAXI_PROTECTEN_1_SET    0x2a8
#define INFRA_TOPAXI_PROTECTEN_1_CLR    0x2ac
#define MFG_PROT_STEP1                  ((1u << 19) | (1u << 20) | (1u << 21))
#define MFG_PROT_STEP2                  ((1u << 21) | (1u << 22))

static bool
domain_on(unsigned i)
{
	uint32_t con = domains[i].con, bit = domains[i].status;

	wr(spm, con, rd(spm, con) | PWR_ON);
	wr(spm, con, rd(spm, con) | PWR_ON_2ND);
	if (!wait_for(spm, PWR_STATUS, bit, bit, 20) || !wait_for(spm, PWR_STATUS_2ND, bit, bit, 20)) {
		return false;
	}
	wr(spm, con, rd(spm, con) & ~PWR_CLK_DIS);
	wr(spm, con, rd(spm, con) & ~PWR_ISO);
	wr(spm, con, rd(spm, con) | PWR_RST_B);
	for (unsigned bank = 0; bank < domains[i].sram_banks; bank++) {
		uint32_t pdn = PWR_SRAM_PDN << bank, ack = PWR_SRAM_ACK << bank;

		wr(spm, con, rd(spm, con) & ~pdn);
		if (!wait_for(spm, con, ack, 0, 20)) {
			return false;
		}
	}
	return true;
}

/* After MFG_TOP: step 2 of the protection, then step 1 (clk-mt6785-pg.c's power-on tail). */
static void
bus_open(void)
{
	wr(infracfg, INFRA_TOPAXI_PROTECTEN_CLR, MFG_PROT_STEP2);
	wr(infracfg, INFRA_TOPAXI_PROTECTEN_1_CLR, MFG_PROT_STEP1);
}

/* ---- the GPU's registers (Linux drivers/gpu/drm/panfrost/panfrost_regs.h) ---- */

#define GPU_ID              0x000
#define GPU_MMU_FEATURES    0x014
#define GPU_INT_RAWSTAT     0x020
#define GPU_INT_CLEAR       0x024
#define GPU_INT_MASK        0x028
#define GPU_CMD             0x030
#define GPU_JM_CONFIG       0xf00      /* panfrost_regs.h: implementation specific */
#define GPU_SHADER_CONFIG   0xf04
#define SC_TLS_HASH_ENABLE  (1u << 17) /* panfrost_regs.h SC_TLS_HASH_ENABLE */
#define JM_IDVS_GROUP_SIZE_SHIFT   16
#define JM_DEFAULT_IDVS_GROUP_SIZE 0xf
#define SHADER_PRESENT      0x100
#define TILER_PRESENT       0x110
#define L2_PRESENT          0x120
#define SHADER_READY        0x140
#define TILER_READY         0x150
#define L2_READY            0x160
#define SHADER_PWRON        0x180
#define TILER_PWRON         0x190
#define L2_PWRON            0x1a0
#define IRQ_RESET_COMPLETED (1u << 8)

#define JOB_INT_RAWSTAT     0x1000
#define JOB_INT_CLEAR       0x1004
#define JOB_INT_MASK        0x1008
#define JS1                 0x1880      /* job slot 1, where compute-like jobs go */
#define JS_STATUS           0x24
#define JS_HEAD_NEXT_LO     0x40
#define JS_HEAD_NEXT_HI     0x44
#define JS_AFFINITY_NEXT_LO 0x50
#define JS_AFFINITY_NEXT_HI 0x54
#define JS_CONFIG_NEXT      0x58
#define JS_COMMAND_NEXT     0x60
#define JS_CONFIG           ((3u << 8) | (3u << 12) | (8u << 16))  /* AS 0, caches flushed both ends */

#define AS0                 0x2400
#define AS_TRANSTAB_LO      0x00
#define AS_TRANSTAB_HI      0x04
#define AS_MEMATTR_LO       0x08
#define AS_MEMATTR_HI       0x0c
#define AS_COMMAND          0x18
#define AS_FAULTSTATUS      0x1c
#define AS_STATUS           0x28
#define AS_TRANSCFG_LO      0x30
#define AS_TRANSCFG_HI      0x34

/* ---- one job ---- */

/*
 * The smallest job there is, in a page of the kernel's own: a job header saying "write value", and
 * its payload -- where, what kind of value (a 32-bit immediate), and the value -- the "where"
 * being the same page 0x800 further on. `gpu` is the address the GPU knows the page by: its
 * physical address in identity mode, or wherever the page tables put it. The processor's caches
 * are flushed either side, since the GPU here does not look into them.
 */
static bool
run_write_job(vm_offset_t page, uint64_t gpu, const char *what)
{
	volatile uint32_t *job = (volatile uint32_t *)page, *target = (volatile uint32_t *)(page + 0x800);
	bool ok;

	bzero((void *)page, PAGE_SIZE);
	job[4] = (2u << 1) | 1u | (1u << 16);   /* write value; 64-bit pointers; job index 1 */
	job[8] = (uint32_t)(gpu + 0x800);
	job[9] = (uint32_t)((gpu + 0x800) >> 32);
	job[10] = 6;                            /* a 32-bit immediate */
	job[12] = 0xc0ffee01u;
	FlushPoC_DcacheRegion(page, PAGE_SIZE);

	wr(mali, JOB_INT_MASK, 0);
	wr(mali, JOB_INT_CLEAR, 0xffffffffu);
	wr(mali, JS1 + JS_HEAD_NEXT_LO, (uint32_t)gpu);
	wr(mali, JS1 + JS_HEAD_NEXT_HI, (uint32_t)(gpu >> 32));
	wr(mali, JS1 + JS_AFFINITY_NEXT_LO, shader_mask);
	wr(mali, JS1 + JS_AFFINITY_NEXT_HI, 0);
	wr(mali, JS1 + JS_CONFIG_NEXT, JS_CONFIG);
	wr(mali, JS1 + JS_COMMAND_NEXT, 1);     /* start */
	(void)wait_for(mali, JOB_INT_RAWSTAT, (1u << 1) | (1u << 17), 1u << 1, 100);

	FlushPoC_DcacheRegion(page, PAGE_SIZE);
	ok = *target == 0xc0ffee01u;
	printf("mali: %s: interrupts %#x, slot status %#x, MMU fault %#x, job status %#x, the word %#x%s\n", what,
	    rd(mali, JOB_INT_RAWSTAT), rd(mali, JS1 + JS_STATUS), rd(mali, AS0 + AS_FAULTSTATUS), job[0], *target,
	    ok ? " -- the GPU ran it" : " -- NOT WRITTEN");
	wr(mali, JOB_INT_CLEAR, 0xffffffffu);
	return ok;
}

static void
as0_update(uint64_t transtab, uint32_t transcfg)
{
	wr(mali, AS0 + AS_TRANSTAB_LO, (uint32_t)transtab);
	wr(mali, AS0 + AS_TRANSTAB_HI, (uint32_t)(transtab >> 32));
	wr(mali, AS0 + AS_TRANSCFG_LO, transcfg);
	wr(mali, AS0 + AS_TRANSCFG_HI, 0);
	wr(mali, AS0 + AS_MEMATTR_LO, 0x88888888u);     /* every attribute: write-back, the GPU's own caches */
	wr(mali, AS0 + AS_MEMATTR_HI, 0x88888888u);
	wr(mali, AS0 + AS_COMMAND, 1);                  /* update */
	(void)wait_for(mali, AS0 + AS_STATUS, 1, 0, 50);
}

/* ---- the GPU's own page tables ---- */

/*
 * The format Linux's panfrost gives this GPU: ordinary AArch64 stage-1 tables with 4 KB pages
 * (AS_TRANSCFG mode 6). How many levels they have comes from the GPU: GPU_MMU_FEATURES says how
 * many bits of address it translates (its low byte: 35 on the G52 this file was first written
 * for, possibly 48 on the G76 here), and AS_TRANSCFG's INA field is the bits above them ("not
 * address", 55 - that). A page's entry is its address, the access flag, inner shareable,
 * readable and writable (AP 01), memory attribute 0, and the low bits 11 ("page").
 */
#define PTE_TABLE           3ull
#define PTE_PAGE            3ull
#define PTE_AF              (1ull << 10)
#define PTE_SH_INNER        (3ull << 8)
#define PTE_AP_RW           (1ull << 6)
#define PTE_ADDRESS         0x0000fffffffff000ull
/*
 * Boot-arg mali_fastmap (1 unless =0): the GPU walks its tables without caching them, so an entry
 * the processor has written (and flushed to memory) is what the next walk reads -- and a buffer
 * newly entered needs no command to the MMU at all, an empty entry being one no TLB keeps. Each new
 * buffer used to be an UPDATE of address space 0 and a wait for it: 2.4 ms a buffer, 320 buffers
 * every five seconds in the window server (run 139, 26 October). Taking a buffer out still updates.
 */
static int mali_fastmap = 1;

static unsigned mmu_va_bits;            /* GPU_MMU_FEATURES' low byte: the bits of a GPU address */
static uint32_t mmu_transcfg;           /* the same, encoded in AS_TRANSCFG (set in pt_shape) */
static unsigned pt_levels;              /* 3 for up to 39 bits, 4 for more */
static unsigned pt_top_shift;           /* where the top table is indexed: 30 or 39 */
static uint32_t pt_top_index_mask;      /* how many entries it has, less one */

static uint64_t *pt_top;
static uint64_t pt_top_phys;

/*
 * What the GPU says about its MMU, once: how many address bits, and so how the tables are shaped.
 * 4 KB pages make every level nine bits below the top; the top starts at bit 30 (a 39-bit address)
 * when three levels are enough, at bit 39 (48 bits) when they are not. 0 if the register says
 * something these tables cannot do.
 */
static bool
pt_shape(void)
{
	uint32_t features = rd(mali, GPU_MMU_FEATURES), bits = features & 0xff;

	if (bits == 0) {
		bits = 32;                      /* the register's way of saying "32", as panfrost reads it */
	}
	if (bits < 32 || bits > 48) {
		printf("mali: GPU_MMU_FEATURES %#x says %u address bits, which these tables cannot do\n", features, bits);
		return false;
	}
	mmu_va_bits = bits;
	if (bits <= 39) {
		pt_levels = 3;
		pt_top_shift = 30;
		pt_top_index_mask = (1u << (bits - 30)) - 1;
	} else {
		pt_levels = 4;
		pt_top_shift = 39;
		pt_top_index_mask = (1u << (bits - 39)) - 1;
	}
	/* mode 6, the address bits the GPU does not translate, and walks either not cached or write-back */
	mmu_transcfg = 6u | ((55 - bits) << 6);
	mmu_transcfg |= mali_fastmap ? (1u << 24) : ((2u << 24) | (1u << 30));
	return true;
}

static uint64_t *
pt_page(uint64_t *phys)
{
	vm_offset_t page = 0;

	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return NULL;
	}
	*phys = kvtophys(page);
	FlushPoC_DcacheRegion(page, PAGE_SIZE);  /* its zeroes in memory, where the GPU's walk reads them */
	return (uint64_t *)page;
}

/* The table below `entry`, made if there is none yet. */
static uint64_t *
pt_below(uint64_t *entry)
{
	uint64_t phys;
	uint64_t *table;

	if (*entry & 1) {
		return (uint64_t *)phystokv(*entry & PTE_ADDRESS);
	}
	table = pt_page(&phys);
	if (table == NULL) {
		return NULL;
	}
	*entry = phys | PTE_TABLE;
	FlushPoC_DcacheRegion((vm_offset_t)entry, sizeof(*entry));
	return table;
}

/* One 4 KB page of physical memory at GPU address `gpu` (with the lock held, or before anyone else runs). */
static bool
map_page(uint64_t gpu, uint64_t phys)
{
	uint64_t *table, *entry;

	if (mmu_va_bits == 0 || (gpu >> mmu_va_bits) != 0) {
		return false;                   /* an address this GPU cannot say (or does not know yet) */
	}
	if (pt_top == NULL && (pt_top = pt_page(&pt_top_phys)) == NULL) {
		return false;
	}
	table = pt_top;
	for (unsigned shift = pt_top_shift; shift > 12; shift -= 9) {
		unsigned index = (gpu >> shift) & (shift == pt_top_shift ? pt_top_index_mask : 511);

		if ((table = pt_below(&table[index])) == NULL) {
			return false;
		}
	}
	entry = &table[(gpu >> 12) & 511];
	*entry = (phys & PTE_ADDRESS) | PTE_AF | PTE_SH_INNER | PTE_AP_RW | PTE_PAGE;
	FlushPoC_DcacheRegion((vm_offset_t)entry, sizeof(*entry));
	return true;
}

/*
 * Two jobs: first in identity mode, which needs no tables and so says whether the job manager works
 * at all; then the same job at a GPU address the tables give the page, which says whether they do.
 * Afterwards address space 0 stays on the tables, which is how anything that draws will need it.
 */
#define FIRST_JOB_GPU       0x00100000ull

static unsigned
first_jobs(void)
{
	vm_offset_t page = 0;
	unsigned done = 0;

	if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("mali: no page for the first jobs\n");
		return 0;
	}
	as0_update(0, 2);                       /* identity: a GPU address is the physical one */
	if (run_write_job(page, kvtophys(page), "first job, identity mode")) {
		done = 1;
		if (!pt_shape()) {
			/* its message says what the MMU reported; identity mode was all this GPU could take */
		} else if (map_page(FIRST_JOB_GPU, kvtophys(page))) {
			as0_update(pt_top_phys, mmu_transcfg);
			if (run_write_job(page, FIRST_JOB_GPU, "second job, through the GPU's page tables")) {
				done = 2;
			}
		} else {
			printf("mali: no memory for page tables\n");
		}
	}
	kmem_free(kernel_map, page, PAGE_SIZE);
	return done;
}

/* ---- the PMIC's word for VGPU, and the clock that word allows ---- */

/* The wrapper's own channel, as hakios.mtk6785_keys.c has it (measured on this SoC). */
static bool
mali_pwrap_wait_fsm(uint32_t state)
{
	for (uint32_t spin = 0; spin < 100000; spin++) {
		if (PWRAP_FSM(rd(pwrap, PWRAP_WACS2_RDATA)) == state) {
			return true;
		}
	}
	return false;
}

static bool
mali_pwrap_wait_idle(void)
{
	for (uint32_t spin = 0; spin < 100000; spin++) {
		uint32_t state = rd(pwrap, PWRAP_WACS2_RDATA);

		if (PWRAP_FSM(state) == PWRAP_FSM_IDLE && (state & PWRAP_SYS_IDLE2) != 0) {
			return true;
		}
	}
	return false;
}

static bool
mali_pmic_read(uint32_t reg, uint32_t *value)
{
	if (!mali_pwrap_wait_idle()) {
		return false;
	}
	wr(pwrap, PWRAP_WACS2_CMD, (reg >> 1) << 16);
	if (!mali_pwrap_wait_fsm(PWRAP_FSM_WFVLDCLR)) {
		return false;
	}
	*value = rd(pwrap, PWRAP_WACS2_RDATA) & 0xffff;
	wr(pwrap, PWRAP_WACS2_VLDCLR, 1);
	return true;
}

/*
 * What VGPU is now, in uV: the lower of what the buck reports (DA VOSEL, DBG0) and what was asked
 * for (RG VOSEL, ELR0), which is what the preloader left on. The DA is read twice: the wrapper is
 * shared with the keys driver, and a read that lands in somebody else's transaction is not a
 * voltage. Either read failing, or the two not agreeing, leaves the crystal in place.
 */
static bool
mali_vgpu_uv(uint32_t *uv)
{
	uint32_t dbg0, elr0, again, vsel;

	if (pwrap == 0 || !mali_pmic_read(MT6359_VGPU11_DBG0, &dbg0) ||
	    !mali_pmic_read(MT6359_VGPU11_ELR0, &elr0) ||
	    !mali_pmic_read(MT6359_VGPU11_DBG0, &again) || dbg0 != again) {
		return false;
	}
	vsel = (dbg0 & 0x7fu) < (elr0 & 0x7fu) ? (dbg0 & 0x7fu) : (elr0 & 0x7fu);
	*uv = VGPU_MIN_UV + vsel * VGPU_STEP_UV;
	return true;
}

/*
 * mfg_sel to one parent: parent 0 clk26m, 1 mfgpll_ck, 2 univpll_d3, 3 mainpll_d5
 * (clk-mt6785.c mfg_parents). CK_CFG_3 0x50, CLR 0x54? -- the write-1-to-clear is 0x58, the
 * write-1-to-set 0x54, the update bit 0x004 bit 14 (the sequence already in mali_up()).
 */
static void
mali_mfg_mux(uint32_t parent)
{
	wr(topckgen, 0x58, 3u << 16);           /* clear the parent field */
	wr(topckgen, 0x54, parent << 16);       /* set it */
	wr(topckgen, 0x004, 1u << 14);          /* latch */
	delay(10);
}

/*
 * Move the GPU from the crystal to mfgpll at the fastest OPP VGPU already allows. The rails are
 * not changed: the preloader leaves VGPU and VSRAM_GPU on, and this only reads VGPU. MediaTek's
 * driver parks the mux on mainpll_d5 while MFGPLL's output changes, then moves back
 * (mtk_gpufreq_core.c __mt_gpufreq_clock_switch); the PLL is brought out of reset the way
 * clk-pll.c mtk_pll_prepare() does it. No boot-arg mali_mhz: nothing here runs.
 */
static void
mali_raise_clock(void)
{
	uint32_t uv = 0, idx = GPU_OPP_COUNT, posdiv, dds, con1, cfg3;
	vm_offset_t apmixed;

	if (mali_max_mhz == 0) {
		printf("mali: mali_mhz not given; the GPU stays on the crystal (26 MHz)\n");
		return;
	}
	if (!mali_vgpu_uv(&uv)) {
		printf("mali: VGPU could not be read; the GPU stays on the crystal (26 MHz)\n");
		return;
	}
	for (uint32_t i = 0; i < GPU_OPP_COUNT; i++) {
		uint32_t volt_uv = (GPU_OPP_MV1000 - i * GPU_OPP_STEP) * 10u;

		if (gpu_freq_khz[i] <= mali_max_mhz * 1000u && volt_uv <= uv) {
			idx = i;
			break;                  /* the table runs from the fastest entry down */
		}
	}
	if (idx == GPU_OPP_COUNT) {
		printf("mali: VGPU %u mV is below every OPP; the GPU stays on the crystal (26 MHz)\n", uv / 1000);
		return;
	}
	apmixed = ml_io_map(APMIXED_PHYS, 0x1000);
	if (apmixed == 0) {
		printf("mali: apmixed did not map; the GPU stays on the crystal (26 MHz)\n");
		return;
	}
	/*
	 * Park first, then give MFGPLL its frequency and bring it up, then move the GPU to it:
	 * mainpll_d5 (218.4 MHz) is already running and is MediaTek's parking parent.
	 */
	mali_mfg_mux(3);
	posdiv = gpu_freq_khz[idx] < 375000u ? 3u : 2u;    /* /8 below 375 MHz, /4 above */
	dds = (((gpu_freq_khz[idx] / 100u * (1u << posdiv)) << 14) / 26u + 5u) / 10u;
	con1 = 0x80000000u | (posdiv << 24) | (dds & 0x3fffffu);
	wr(apmixed, MFGPLL_CON1, con1);
	wr(apmixed, MFGPLL_PWR_CON0, rd(apmixed, MFGPLL_PWR_CON0) | 1u);   /* PLL_PWR_ON */
	delay(1);
	wr(apmixed, MFGPLL_PWR_CON0, rd(apmixed, MFGPLL_PWR_CON0) & ~2u);  /* PLL_ISO_EN off */
	delay(1);
	wr(apmixed, MFGPLL_CON0, rd(apmixed, MFGPLL_CON0) | 1u);           /* PLL_EN */
	delay(20);
	mali_mfg_mux(1);
	cfg3 = rd(topckgen, 0x50);
	if (((cfg3 >> 16) & 3u) != 1u) {
		mali_mfg_mux(0);                /* the PLL is not what the GPU runs on: back to the crystal */
		printf("mali: mfg_sel did not take the PLL (CLK_CFG_3 %#x); back on the crystal (26 MHz)\n", cfg3);
		return;
	}
	printf("mali: mfgpll %u MHz (VGPU %u mV, OPP %u, MFGPLL_CON1 %#x), mfg_sel %u\n",
	    gpu_freq_khz[idx] / 1000, uv / 1000, idx, con1, (cfg3 >> 16) & 3u);
}

static void
mali_up(void)
{
	uint32_t shaders, tiler, l2, inherited = 0, cfg3;

	topckgen = ml_io_map(TOPCKGEN_PHYS, 0x1000);
	infracfg = ml_io_map(INFRACFG_PHYS, 0x1000);
	spm = ml_io_map(SPM_PHYS, 0x1000);
	pwrap = ml_io_map(PWRAP_PHYS, 0x1000);
	if (topckgen == 0 || infracfg == 0 || spm == 0) {
		printf("mali: topckgen/infracfg/SPM did not map\n");
		return;
	}

	/*
	 * If LK left any MFG domain powered, its state is not ours to reprogram: report it and
	 * leave the GPU exactly as found. begonia_mali_probe.c makes the same check on this SoC.
	 */
	for (unsigned i = 0; i < 6; i++) {
		inherited |= domains[i].status;
	}
	if ((rd(spm, PWR_STATUS) | rd(spm, PWR_STATUS_2ND)) & inherited) {
		printf("mali: MFG power inherited (%#x/%#x); leaving the GPU alone\n",
		    rd(spm, PWR_STATUS), rd(spm, PWR_STATUS_2ND));
		return;
	}

	/*
	 * LK leaves only part of the MFG bus protection asserted. Assert the MFG-only requests
	 * first so the release after MFG_TOP starts from a known state (begonia's normalisation;
	 * register names from clk-mt6785-pg.c). If the hardware will not acknowledge them, stop
	 * before anything is powered.
	 */
	wr(infracfg, INFRA_TOPAXI_PROTECTEN_1_SET, MFG_PROT_STEP1);
	if (!wait_for(infracfg, INFRA_TOPAXI_PROTECTEN_1_STA1, MFG_PROT_STEP1, MFG_PROT_STEP1, 20)) {
		printf("mali: protection step 1 did not assert (STA1 %#x)\n",
		    rd(infracfg, INFRA_TOPAXI_PROTECTEN_1_STA1));
		return;
	}
	wr(infracfg, INFRA_TOPAXI_PROTECTEN_SET, MFG_PROT_STEP2);
	if (!wait_for(infracfg, INFRA_TOPAXI_PROTECTEN_STA1, MFG_PROT_STEP2, MFG_PROT_STEP2, 20)) {
		printf("mali: protection step 2 did not assert (STA1 %#x)\n",
		    rd(infracfg, INFRA_TOPAXI_PROTECTEN_STA1));
		return;
	}

	/*
	 * 1: the clock. Clearing the mux field and writing 1 to the gate bit in CLR selects
	 * parent 0 (clk26m) and opens the mux gate; the update bit latches it. Verify the
	 * read-back before trusting the block with power. clk-mt6785.c: TOP_MUX_MFG, shift 16,
	 * width 2, gate bit 23 active low, update bit 14.
	 */
	wr(topckgen, 0x58, (3u << 16) | (1u << 23));    /* CLK_CFG_3_CLR: parent field and gate */
	wr(topckgen, 0x004, 1u << 14);                  /* CLK_CFG_UPDATE: latch clk26m */
	delay(10);
	cfg3 = rd(topckgen, 0x50);
	if (((cfg3 >> 16) & 3u) != 0 || (cfg3 & (1u << 23))) {
		printf("mali: mfg_sel did not take clk26m (CLK_CFG_3 %#x)\n", cfg3);
		return;
	}
	reached = 1;

	/* 2: power. The SPM needs its project key (0xb16) and BCLK_CG_EN before the domains. */
	wr(spm, POWERON_CONFIG_EN, SPM_POWER_ON_KEY);
	for (unsigned i = 0; i < 6; i++) {
		if (!domain_on(i)) {
			printf("mali: power domain %s did not come up (status %#x)\n", domains[i].name, rd(spm, PWR_STATUS));
			return;
		}
		if (i == 1) {
			bus_open();                     /* the top has power: the block may talk to the chip */
		}
	}
	reached = 2;

	/* 3: inside the block, which now has power and a bus */
	mfgcfg = ml_io_map(MFGCFG_PHYS, 0x1000);
	mali = ml_io_map(MALI_PHYS, 0x4000);
	wr(mfgcfg, 0x008, 1u);                  /* MFG_CG_CLR: BG3D runs */
	reached = 3;

	/* 4: the GPU itself */
	gpu_id = rd(mali, GPU_ID);
	shaders = shader_mask = rd(mali, SHADER_PRESENT);
	tiler = rd(mali, TILER_PRESENT);
	l2 = rd(mali, L2_PRESENT);
	wr(mali, GPU_INT_MASK, 0);
	wr(mali, GPU_INT_CLEAR, 0xffffffffu);
	wr(mali, GPU_CMD, 1);                   /* soft reset */
	if (!wait_for(mali, GPU_INT_RAWSTAT, IRQ_RESET_COMPLETED, IRQ_RESET_COMPLETED, 100)) {
		/* panfrost falls back to a hard reset; so does this. */
		wr(mali, GPU_CMD, 2);
		if (!wait_for(mali, GPU_INT_RAWSTAT, IRQ_RESET_COMPLETED, IRQ_RESET_COMPLETED, 100)) {
			printf("mali: GPU_ID %#x, but it did not finish its reset\n", gpu_id);
			return;
		}
	}
	wr(mali, GPU_INT_CLEAR, 0xffffffffu);

	/*
	 * panfrost_gpu_init_quirks() for the G76: HW_FEATURE_TLS_HASHING sets SC_TLS_HASH_ENABLE
	 * in GPU_SHADER_CONFIG, and HW_FEATURE_IDVS_GROUP_SIZE sets the default IDVS group size
	 * in GPU_JM_CONFIG. hw_issues_g76 is empty, so no SC_LS_* quirk applies.
	 */
	wr(mali, GPU_SHADER_CONFIG, SC_TLS_HASH_ENABLE);
	wr(mali, GPU_JM_CONFIG, JM_DEFAULT_IDVS_GROUP_SIZE << JM_IDVS_GROUP_SIZE_SHIFT);
	wr(mali, L2_PWRON, l2);
	wr(mali, TILER_PWRON, tiler);
	wr(mali, SHADER_PWRON, shaders);
	if (!wait_for(mali, L2_READY, l2, l2, 50) || !wait_for(mali, TILER_READY, tiler, tiler, 50) ||
	    !wait_for(mali, SHADER_READY, shaders, shaders, 50)) {
		printf("mali: GPU_ID %#x, but its cores did not all power up (shaders ready %#x)\n", gpu_id,
		    rd(mali, SHADER_READY));
		return;
	}
	reached = 4;
	printf("mali: GPU_ID %#x (Mali-G76 r%up%u), shader cores %#x, tiler %#x, L2 %#x: all powered\n", gpu_id,
	    (gpu_id >> 12) & 0xf, (gpu_id >> 4) & 0xff, shaders, tiler, l2);
	/* the clock above the crystal, at the fastest OPP VGPU already allows (boot-arg mali_mhz) */
	mali_raise_clock();

	/* 5: something for it to do */
	switch (first_jobs()) {
	case 2:
		reached = 6;
		break;
	case 1:
		reached = 5;
		break;
	default:
		break;
	}
}

/* ---- what the service that programs talk to uses (iokit/Kernel/hakios.mali.cpp) ---- */

/*
 * Linux's panfrost interface, as far as Mesa's panfrost needs it to draw, is answered by the IOKit
 * service HakiosMali; this is its half in the hardware: parameters, GPU addresses, pages entered
 * into and taken out of the tables, and jobs. One address space (0) for everyone, and one job at a
 * time, waited for before the call returns -- simple, and enough to see Mesa draw; overlapping
 * jobs and per-client address spaces come after.
 */
static LCK_GRP_DECLARE(mali_lock_group, "hakios-mali");
static LCK_MTX_DECLARE(mali_lock, &mali_lock_group);
/*
 * Held while a job runs, and by what must not change the address space under one (an UPDATE when
 * entries are taken out); taken before mali_lock, never after. mali_lock itself is no longer held
 * for the length of a job: making a buffer had to wait for the job running to finish (2.5 ms a
 * buffer, 26 October).
 */
static LCK_MTX_DECLARE(mali_job_lock, &mali_lock_group);

/*
 * Until a job is done, without keeping a core busy: a moment of polling for the short ones, then
 * asleep 200 us at a time. The wait used to spin (delay(10) in a loop) for as long as the GPU
 * worked -- a whole core of the four lost to every frame's rendering.
 */
static int mali_wait_event;
static LCK_MTX_DECLARE(mali_wait_lock, &mali_lock_group);

static bool
wait_job(uint32_t at, uint32_t mask, uint32_t want, uint32_t ms)
{
	uint64_t deadline;

	for (int i = 0; i < 20; i++) {
		if ((rd(mali, at) & mask) == want) {
			return true;
		}
		delay(10);
	}
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		if ((rd(mali, at) & mask) == want) {
			return true;
		}
		uint64_t nap;

		clock_interval_to_deadline(200, NSEC_PER_USEC, &nap);
		lck_mtx_lock(&mali_wait_lock);
		(void)lck_mtx_sleep_deadline(&mali_wait_lock, LCK_SLEEP_DEFAULT, (event_t)&mali_wait_event, THREAD_UNINT, nap);
		lck_mtx_unlock(&mali_wait_lock);
	}
	return (rd(mali, at) & mask) == want;
}

#define MMU_INT_RAWSTAT     0x2000
#define MMU_INT_CLEAR       0x2004
#define AS_LOCKADDR_LO      0x10
#define AS_LOCKADDR_HI      0x14
#define AS_COMMAND_LOCK     2
#define AS_COMMAND_FLUSH_PT 4
#define JS0                 0x1800      /* fragment jobs; everything else goes to slot 1 */
#define GPU_ADDRESS_FIRST   0x01000000ull

static uint64_t next_address = GPU_ADDRESS_FIRST;

/* The first GPU address no page table of ours reaches: the GPU's address bits, whatever they are. */
static uint64_t
gpu_address_end(void)
{
	return mmu_va_bits != 0 ? (1ull << mmu_va_bits) : 0;
}

/*
 * The last buffers handed GPU addresses, and whether they have been taken out of the tables
 * since: addresses are never given twice, so a translation fault is a job writing into a
 * buffer already freed or past the end of one, and this says which. With mali_lock held.
 */
#define MALI_RECENT 4096
static struct {
	uint64_t address, size;
	uint32_t freed, kind;                   /* kind: 0 not said, 1 a panfrost BO, 2 an IOSurface */
	uint32_t width, height, row_bytes, format, offset;
} mali_recent[MALI_RECENT];
static uint32_t mali_recent_next;

/* What a buffer just made is, for describe_address. */
void
hakios_mali_tag(uint64_t address, uint32_t kind, uint32_t width, uint32_t height, uint32_t row_bytes,
    uint32_t format, uint32_t offset)
{
	lck_mtx_lock(&mali_lock);
	for (int i = 0; i < MALI_RECENT; i++) {
		if (mali_recent[i].address == address && mali_recent[i].size != 0) {
			mali_recent[i].kind = kind;
			mali_recent[i].width = width;
			mali_recent[i].height = height;
			mali_recent[i].row_bytes = row_bytes;
			mali_recent[i].format = format;
			mali_recent[i].offset = offset;
		}
	}
	lck_mtx_unlock(&mali_lock);
}

static void
say_kind(int i)
{
	if (mali_recent[i].kind == 2) {
		printf("mali:     an IOSurface %ux%u, %u bytes a row, format %#x, from byte %u\n", mali_recent[i].width,
		    mali_recent[i].height, mali_recent[i].row_bytes, mali_recent[i].format, mali_recent[i].offset);
	} else {
		printf("mali:     %s\n", mali_recent[i].kind == 1 ? "a panfrost BO" : "made by nothing that said");
	}
}

static void
describe_address(uint64_t address)
{
	int below = -1;

	for (int i = 0; i < MALI_RECENT; i++) {
		if (mali_recent[i].size == 0) {
			continue;
		}
		if (address >= mali_recent[i].address && address < mali_recent[i].address + mali_recent[i].size) {
			printf("mali:   the fault is %#llx into a buffer of %#llx bytes at %#llx, %s\n",
			    address - mali_recent[i].address, mali_recent[i].size, mali_recent[i].address,
			    mali_recent[i].freed ? "FREED already" : "still there (a page not entered?)");
			say_kind(i);
			return;
		}
		if (mali_recent[i].address <= address && (below < 0 || mali_recent[i].address > mali_recent[below].address)) {
			below = i;
		}
	}
	if (below >= 0) {
		printf("mali:   the fault is %#llx past the end of a buffer of %#llx bytes at %#llx (%s)\n",
		    address - (mali_recent[below].address + mali_recent[below].size), mali_recent[below].size,
		    mali_recent[below].address, mali_recent[below].freed ? "freed" : "live");
		say_kind(below);
	} else {
		printf("mali:   the fault is in no buffer of the last %u\n", MALI_RECENT);
	}
}

/* The last job that did not finish, to be repeated where the end of the log keeps it. */
static struct {
	uint32_t count, slot, raw, status, mmu, fault, fault_address;
	uint64_t chain, transtab, walk[4];      /* the tables the GPU had, and their entries for the fault's address */
} last_failure;

bool
hakios_mali_map(uint64_t gpu, uint64_t phys)
{
	bool done;

	lck_mtx_lock(&mali_lock);
	done = map_page(gpu, phys);
	lck_mtx_unlock(&mali_lock);
	return done;
}

void hakios_mali_mapped(void);

bool
hakios_mali_ready(void)
{
	return reached >= 6;
}

/* Linux's DRM_PANFROST_PARAM_*, in its order, from the registers they come from. */
bool
hakios_mali_parameter(uint32_t which, uint64_t *value)
{
	static const uint16_t simple[] = {
		[5] = 0xe00,    /* STACK_PRESENT (none on Bifrost: reads 0) */
		[6] = 0x018, [7] = 0x01c, [8] = 0x004, [9] = 0x008, [10] = 0x00c, [11] = 0x010, [12] = 0x014,
		[13] = 0x0ac, [14] = 0x0a0, [15] = 0x0a4, [16] = 0x0a8, [17] = 0x300,
		[18] = 0x0b0, [19] = 0x0b4, [20] = 0x0b8, [21] = 0x0bc,
	};

	if (!hakios_mali_ready()) {
		return false;
	}
	switch (which) {
	case 0:
		*value = gpu_id >> 16;
		return true;
	case 1:
		*value = gpu_id & 0xffff;
		return true;
	case 2:
	case 3:
	case 4:
		*value = rd(mali, 0x100 + (which - 2) * 0x10) | ((uint64_t)rd(mali, 0x104 + (which - 2) * 0x10) << 32);
		return true;
	case 38:                                /* NR_CORE_GROUPS */
		*value = 1;
		return true;
	case 39:
		/*
		 * THREAD_TLS_ALLOC, which Bifrost has (0x310) and the G52 here needs: answered 0, panfrost
		 * sized the stack of a spilling shader by THREAD_MAX_THREADS instead, and the GPU, which
		 * gives each core more stacks than that, wrote past the end of it (25 October: every write
		 * fault of the uber shaders, up to 0x15870 past a 0x60000 buffer). Never less than that
		 * fallback, whatever the register says.
		 */
		*value = rd(mali, 0x310);
		if (*value < rd(mali, 0x0a0)) {
			*value = rd(mali, 0x0a0);
		}
		{
			static int said;
			if (!said++) {
				printf("mali: THREAD_TLS_ALLOC %#x, THREAD_MAX_THREADS %#x, SHADER_PRESENT %#x\n", rd(mali, 0x310),
				    rd(mali, 0x0a0), rd(mali, 0x100));
			}
		}
		return true;
	case 40:                                /* AFBC_FEATURES: not on this GPU */
		*value = 0;
		return true;
	default:
		if (which >= 22 && which <= 37) {
			*value = rd(mali, 0x0c0 + (which - 22) * 4);
			return true;
		}
		if (which < sizeof(simple) / sizeof(simple[0]) && simple[which] != 0) {
			*value = rd(mali, simple[which]);
			return true;
		}
		return false;
	}
}

/* `size` bytes of GPU addresses, never given out twice: there are 32 GB of them. 0: none left. */
uint64_t
hakios_mali_address(uint64_t size)
{
	uint64_t address;

	lck_mtx_lock(&mali_lock);
	address = next_address;
	if (address + size > gpu_address_end()) {
		address = 0;
	} else {
		next_address += (size + 0xffff) & ~0xffffull;   /* 64 KB between buffers: an overrun faults */
		mali_recent[mali_recent_next % MALI_RECENT].address = address;
		mali_recent[mali_recent_next % MALI_RECENT].size = size;
		mali_recent[mali_recent_next % MALI_RECENT].freed = 0;
		mali_recent[mali_recent_next % MALI_RECENT].kind = 0;
		mali_recent_next++;
	}
	lck_mtx_unlock(&mali_lock);
	return address;
}

void
hakios_mali_unmap(uint64_t gpu, uint64_t size)
{
	lck_mtx_lock(&mali_lock);
	for (int i = 0; i < MALI_RECENT; i++) {
		if (mali_recent[i].address == gpu && mali_recent[i].size != 0) {
			mali_recent[i].freed = 1;
		}
	}
	for (uint64_t at = gpu; at < gpu + size; at += 4096) {        /* the GPU's pages, not the kernel's 16 KB */
		uint64_t *table = pt_top, *entry;
		bool entered = true;

		if (table == NULL) {
			break;
		}
		for (unsigned shift = pt_top_shift; shift > 12; shift -= 9) {
			entry = &table[(at >> shift) & (shift == pt_top_shift ? pt_top_index_mask : 511)];
			if (!(*entry & 1)) {
				entered = false;
				break;
			}
			table = (uint64_t *)phystokv(*entry & PTE_ADDRESS);
		}
		if (!entered) {
			continue;
		}
		entry = &table[(at >> 12) & 511];
		*entry = 0;
		FlushPoC_DcacheRegion((vm_offset_t)entry, sizeof(*entry));
	}
	lck_mtx_unlock(&mali_lock);
	lck_mtx_lock(&mali_job_lock);                   /* an entry taken out: the TLB may hold it */
	lck_mtx_lock(&mali_lock);
	as0_update(pt_top_phys, mmu_transcfg);
	lck_mtx_unlock(&mali_lock);
	lck_mtx_unlock(&mali_job_lock);
}

/*
 * After entries change: the GPU's MMU forgets what it remembered of the tables. The address space is
 * set up again from the top -- an UPDATE drops everything the MMU had cached for it -- rather than a
 * region locked and its tables flushed: with the region flush a fragment job faulted on a page of a
 * buffer whose entry was there, written and pushed out to memory. Jobs are run one at a time and to
 * their end, so the GPU is idle whenever this runs.
 */
void
hakios_mali_mapped(void)
{
	if (mali_fastmap) {
		return;         /* the walks see memory, not a cache (see pt_shape) */
	}
	lck_mtx_lock(&mali_job_lock);
	lck_mtx_lock(&mali_lock);
	as0_update(pt_top_phys, mmu_transcfg);
	lck_mtx_unlock(&mali_lock);
	lck_mtx_unlock(&mali_job_lock);
}

/* The entries of each level for GPU address `gpu`, as far as there are tables (with the lock held). */
static void
walk_tables(uint64_t gpu, uint64_t walk[4])
{
	uint64_t *table = pt_top;

	walk[0] = walk[1] = walk[2] = walk[3] = 0;
	if (table == NULL || pt_levels == 0) {
		return;
	}
	for (unsigned level = 0; level < pt_levels; level++) {
		unsigned shift = pt_top_shift - level * 9;
		unsigned index = (gpu >> shift) & (level == 0 ? pt_top_index_mask : 511);

		walk[level] = table[index];
		table = (walk[level] & 1) && level + 1 < pt_levels ? (uint64_t *)phystokv(walk[level] & PTE_ADDRESS) : NULL;
	}
}

/*
 * One job chain, from GPU address `chain`, run to its end before this returns: fragment jobs
 * (`fragment`) on slot 0, the rest on slot 1. 0 when it finished; otherwise the slot's status, a
 * fault or 0xff for no answer within a second -- and then the GPU is reset, so the next one finds
 * it working.
 */
uint32_t
hakios_mali_submit(uint64_t chain, bool fragment)
{
	uint32_t slot = fragment ? 0 : 1, js = fragment ? JS0 : JS1, raw, status = 0;
	bool finished;

	lck_mtx_lock(&mali_job_lock);
	lck_mtx_lock(&mali_lock);
	wr(mali, JOB_INT_CLEAR, (1u << slot) | (1u << (slot + 16)));
	wr(mali, js + JS_HEAD_NEXT_LO, (uint32_t)chain);
	wr(mali, js + JS_HEAD_NEXT_HI, (uint32_t)(chain >> 32));
	wr(mali, js + JS_AFFINITY_NEXT_LO, shader_mask);
	wr(mali, js + JS_AFFINITY_NEXT_HI, 0);
	wr(mali, js + JS_CONFIG_NEXT, JS_CONFIG);
	wr(mali, js + JS_COMMAND_NEXT, 1);
	lck_mtx_unlock(&mali_lock);
	finished = wait_job(JOB_INT_RAWSTAT, (1u << slot) | (1u << (slot + 16)), 1u << slot, 1000);
	lck_mtx_lock(&mali_lock);
	if (!finished) {
		raw = rd(mali, JOB_INT_RAWSTAT);
		status = (raw & (1u << (slot + 16))) ? rd(mali, js + JS_STATUS) : 0xff;
		last_failure.count++;
		last_failure.slot = slot;
		last_failure.raw = raw;
		last_failure.status = rd(mali, js + JS_STATUS);
		last_failure.mmu = rd(mali, MMU_INT_RAWSTAT);
		last_failure.fault = rd(mali, AS0 + AS_FAULTSTATUS);
		last_failure.fault_address = rd(mali, AS0 + 0x20);
		last_failure.chain = chain;
		last_failure.transtab = rd(mali, AS0 + AS_TRANSTAB_LO) | ((uint64_t)rd(mali, AS0 + AS_TRANSTAB_HI) << 32);
		walk_tables(last_failure.fault_address | ((uint64_t)rd(mali, AS0 + 0x24) << 32), last_failure.walk);
		printf("mali: a job on slot %u did not finish: interrupts %#x, status %#x, MMU %#x fault %#x at %#x\n", slot, raw,
		    last_failure.status, last_failure.mmu, last_failure.fault, last_failure.fault_address);
		describe_address(last_failure.fault_address | ((uint64_t)rd(mali, AS0 + 0x24) << 32));
		wr(mali, GPU_INT_CLEAR, 0xffffffffu);
		wr(mali, GPU_CMD, 1);                   /* soft reset, then everything back as it was */
		(void)wait_for(mali, GPU_INT_RAWSTAT, IRQ_RESET_COMPLETED, IRQ_RESET_COMPLETED, 100);
		wr(mali, L2_PWRON, rd(mali, L2_PRESENT));
		wr(mali, TILER_PWRON, rd(mali, TILER_PRESENT));
		wr(mali, SHADER_PWRON, shader_mask);
		(void)wait_for(mali, SHADER_READY, shader_mask, shader_mask, 50);
		as0_update(pt_top_phys, mmu_transcfg);
		wr(mali, MMU_INT_CLEAR, 0xffffffffu);
	}
	wr(mali, JOB_INT_CLEAR, (1u << slot) | (1u << (slot + 16)));
	lck_mtx_unlock(&mali_lock);
	lck_mtx_unlock(&mali_job_lock);
	return status;
}

/*
 * The jobs in a queue, run by a thread of their own: a submission returns at once with the job's
 * number, and whoever needs a job done waits for that number (hakios_mali_wait). Run one by one
 * in the order given, which is the order panfrost needs -- a pass's vertex and tiler chain before
 * its fragment chain, one pass before the next that reads it. Before this every submission ran its
 * job to the end before returning: a frame of CoreAnimation's with its blur passes had the window
 * server waiting for the GPU at every one of them, the processor and the GPU taking turns (24
 * October, 11 to 17 ms a frame of the processor's).
 */
#define MALI_QUEUE      64
static struct {
	uint64_t chain, seq, queued;
	bool fragment;
} mali_queue[MALI_QUEUE];
/* boot-arg mali_trace=1: a line for every job, "tl: j SEQ f|v q QUEUED b BEGAN e ENDED" in us of
 * mach_absolute_time, beside touch_lat's lines of the display's and the Metal driver's */
static uint32_t mali_trace;
static unsigned mali_queue_head, mali_queue_count;
static uint64_t mali_queued_seq, mali_done_seq;
static bool mali_worker_started;
static LCK_MTX_DECLARE(mali_queue_lock, &mali_lock_group);

static void
mali_worker(__unused void *parameter, __unused wait_result_t result)
{
	for (;;) {
		uint64_t chain, seq;
		bool fragment;

		lck_mtx_lock(&mali_queue_lock);
		while (mali_queue_count == 0) {
			lck_mtx_sleep(&mali_queue_lock, LCK_SLEEP_DEFAULT, (event_t)&mali_queue_count, THREAD_UNINT);
		}
		chain = mali_queue[mali_queue_head].chain;
		seq = mali_queue[mali_queue_head].seq;
		uint64_t queued = mali_queue[mali_queue_head].queued;
		fragment = mali_queue[mali_queue_head].fragment;
		lck_mtx_unlock(&mali_queue_lock);

		{
			/* how busy the GPU is: every five seconds, its share of the time and by which slot */
			static uint64_t busy[2], since, jobs[2];
			uint64_t began = mach_absolute_time(), now, ns;

			if (hakios_mali_submit(chain, fragment) != 0) {
				gMaliFailed++;
			}
			now = mach_absolute_time();
			if (mali_trace) {
				uint64_t q, b, e;

				absolutetime_to_nanoseconds(queued, &q);
				absolutetime_to_nanoseconds(began, &b);
				absolutetime_to_nanoseconds(now, &e);
				printf("tl: j %llu %c q %llu b %llu e %llu\n", seq, fragment ? 'f' : 'v', q / 1000, b / 1000, e / 1000);
			}
			absolutetime_to_nanoseconds(now - began, &ns);
			busy[fragment] += ns;
			jobs[fragment]++;
			if (since == 0) {
				since = now;
			} else {
				absolutetime_to_nanoseconds(now - since, &ns);
				if (ns >= 5ull * NSEC_PER_SEC) {
					printf("mali: GPU busy %llu%% of %llu s: vertex and tiler %llu jobs %llu ms (%llu us each), "
					    "fragment %llu jobs %llu ms (%llu us each)\n", (busy[0] + busy[1]) * 100 / ns,
					    ns / NSEC_PER_SEC, jobs[0], busy[0] / 1000000, jobs[0] ? busy[0] / 1000 / jobs[0] : 0,
					    jobs[1], busy[1] / 1000000, jobs[1] ? busy[1] / 1000 / jobs[1] : 0);
					busy[0] = busy[1] = jobs[0] = jobs[1] = 0;
					since = now;
				}
			}
		}

		lck_mtx_lock(&mali_queue_lock);
		mali_queue_head = (mali_queue_head + 1) % MALI_QUEUE;
		mali_queue_count--;
		mali_done_seq = seq;
		lck_mtx_unlock(&mali_queue_lock);
		wakeup((caddr_t)&mali_done_seq);
		wakeup((caddr_t)&mali_queue_head);       /* (room in the queue) */
	}
}

/* A job chain into the queue: its number. */
uint64_t hakios_mali_enqueue(uint64_t chain, bool fragment);
uint64_t
hakios_mali_enqueue(uint64_t chain, bool fragment)
{
	uint64_t seq;

	lck_mtx_lock(&mali_queue_lock);
	if (!mali_worker_started) {
		thread_t thread;

		if (kernel_thread_start(mali_worker, NULL, &thread) == KERN_SUCCESS) {
			thread_set_thread_name(thread, "the Mali's jobs");
			thread_deallocate(thread);
			mali_worker_started = true;
		}
	}
	while (mali_queue_count == MALI_QUEUE) {
		lck_mtx_sleep(&mali_queue_lock, LCK_SLEEP_DEFAULT, (event_t)&mali_queue_head, THREAD_UNINT);
	}
	seq = ++mali_queued_seq;
	unsigned at = (mali_queue_head + mali_queue_count) % MALI_QUEUE;

	mali_queue[at].chain = chain;
	mali_queue[at].fragment = fragment;
	mali_queue[at].seq = seq;
	mali_queue[at].queued = mach_absolute_time();
	mali_queue_count++;
	lck_mtx_unlock(&mali_queue_lock);
	wakeup((caddr_t)&mali_queue_count);
	return seq;
}

/* Wait until job `seq` is done: true when it is; with timeout 0 only a look. */
bool hakios_mali_wait(uint64_t seq, uint64_t timeout_ns);
bool
hakios_mali_wait(uint64_t seq, uint64_t timeout_ns)
{
	uint64_t deadline;
	bool done;

	if (timeout_ns > 10ull * NSEC_PER_SEC) {
		timeout_ns = 10ull * NSEC_PER_SEC;     /* (an "infinite" one, INT64_MAX, would wrap) */
	}
	nanoseconds_to_absolutetime(timeout_ns, &deadline);
	deadline += mach_absolute_time();
	lck_mtx_lock(&mali_queue_lock);
	while (mali_done_seq < seq && timeout_ns != 0 && mach_absolute_time() < deadline) {
		lck_mtx_sleep_deadline(&mali_queue_lock, LCK_SLEEP_DEFAULT, (event_t)&mali_done_seq, THREAD_UNINT, deadline);
	}
	done = mali_done_seq >= seq;
	lck_mtx_unlock(&mali_queue_lock);
	return done;
}

static void
mali_thread(__unused void *parameter, __unused wait_result_t result)
{
	mali_up();
	printf("mali: came up to step %u of 6\n", reached);
	if (reached >= 6) {
		HakiosMaliStart();             /* programs can have it now (iokit/Kernel/hakios.mali.cpp) */
	}
	for (;;) {
		delay(60 * 1000 * 1000);
		printf("mali: step %u of 6; user space says %u%s; %u clients, %u buffers, %u job chains (%u failed), %u pictures shown\n",
		    reached, user_said, user_said == 1 ? " -- a program ran a job on the GPU" : "", gMaliClients, gMaliBuffers,
		    gMaliSubmits, gMaliFailed, gMaliShown);
		lck_mtx_lock(&kept_lock);
		for (uint32_t i = kept_next > KEPT_LINES ? kept_next - KEPT_LINES : 0; i < kept_next; i++) {
			printf("kept: %s\n", kept_lines[i % KEPT_LINES]);
		}
		lck_mtx_unlock(&kept_lock);
		if (gl_said != 0) {
			printf("mali: gl_test drew on %s; %u%% of the picture inside the triangle (26%% by geometry); "
			    "the middle pixel red %u green %u blue %u alpha %u\n", gl_said / 1000 == 1 ? "THE MALI" : "the processor",
			    gl_said % 1000, gl_middle & 0xff, (gl_middle >> 8) & 0xff, (gl_middle >> 16) & 0xff, gl_middle >> 24);
		}
		if (last_failure.count != 0) {
			printf("mali: the last of %u unfinished: slot %u, chain at %#llx, interrupts %#x, slot status %#x, "
			    "MMU interrupts %#x, fault status %#x at address %#x\n", last_failure.count, last_failure.slot,
			    last_failure.chain, last_failure.raw, last_failure.status, last_failure.mmu, last_failure.fault,
			    last_failure.fault_address);
			printf("mali: the GPU's tables at %#llx (ours at %#llx); for the fault's address: %#llx, %#llx, %#llx, %#llx\n",
			    last_failure.transtab, pt_top_phys, last_failure.walk[0], last_failure.walk[1], last_failure.walk[2],
			    last_failure.walk[3]);
			for (uint32_t i = 0; i < gMaliBuffers && i < 32; i++) {
				printf("mali:   buffer %u at %#llx..%#llx (asked %#x, flags %#x)%s\n", i, gMaliMade[i].address,
				    gMaliMade[i].address + gMaliMade[i].size, gMaliMade[i].asked, gMaliMade[i].flags,
				    last_failure.fault_address >= gMaliMade[i].address &&
				    last_failure.fault_address < gMaliMade[i].address + gMaliMade[i].size ? "  <- the fault" : "");
			}
		}
	}
}

void
hakios_mali_init(void)
{
	uint32_t on = 0;
	thread_t thread;

	(void)PE_parse_boot_argn("mali_fastmap", &mali_fastmap, sizeof(mali_fastmap));
	(void)PE_parse_boot_argn("mali_trace", &mali_trace, sizeof(mali_trace));
	/* mali_mhz=<N>: the most the GPU may run at (an entry of mtk_gpufreq_core.h's table); 0: the crystal */
	(void)PE_parse_boot_argn("mali_mhz", &mali_max_mhz, sizeof(mali_max_mhz));
	if (!PE_parse_boot_argn("mali", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (kernel_thread_start(mali_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

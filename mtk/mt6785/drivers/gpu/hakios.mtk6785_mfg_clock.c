/* MT6785 topckgen ABIST, following mt_get_abist_freq() in clk-mt6785.c. */
#include "hakios.mtk6785.h"

#define CLK_DBG_CFG      0x10c
#define CLK_MISC_CFG_0   0x110
#define CLK26CALI_0      0x220
#define CLK26CALI_1      0x224
#define ABIST_MFGPLL     25u           /* AD_MFGPLL_CK in clkdbg-mt6785.c */
#define CALI_ENABLE      0x1000u
#define CALI_START       0x0010u

/* Only used during Mali bring-up, with no other HakiOS frequency-meter user. */
uint32_t
mtk6785_mfgpll_measure_khz(const struct mtk6785_mfg_meter *io)
{
	void *ctx = io->context;
	uint32_t dbg, misc, khz = 0;

	/* Do not take over an inherited measurement. The vendor leaves the meter at 0. */
	if (io->read(ctx, CLK26CALI_0) != 0) {
		return 0;
	}
	dbg = io->read(ctx, CLK_DBG_CFG);
	misc = io->read(ctx, CLK_MISC_CFG_0);
	io->write(ctx, CLK_DBG_CFG, (dbg & 0xffc0fffcu) | (ABIST_MFGPLL << 16));
	io->write(ctx, CLK_MISC_CFG_0, (misc & 0x00ffffffu) | (1u << 24));
	io->write(ctx, CLK26CALI_0, CALI_ENABLE);
	io->write(ctx, CLK26CALI_0, CALI_ENABLE | CALI_START);
	for (unsigned i = 0; i <= 20; i++) {
		if (!(io->read(ctx, CLK26CALI_0) & CALI_START)) {
			uint32_t count = io->read(ctx, CLK26CALI_1) & 0xffffu;

			khz = ((count * 26000u) / 1024u) * 2u;
			break;
		}
		io->delay_us(10);
	}
	io->write(ctx, CLK26CALI_0, 0);
	io->write(ctx, CLK_DBG_CFG, dbg);
	io->write(ctx, CLK_MISC_CFG_0, misc);
	return khz;
}

bool
mtk6785_mfgpll_rate_matches(uint32_t measured, uint32_t target)
{
	uint32_t delta = measured > target ? measured - target : target - measured;

	/* A software acceptance window, not a claim about a hardware lock bit. */
	return measured != 0 && target != 0 && delta <= target / 100u;
}

/* The selector mt6359-regulator.c writes for this rail: 400 mV + 6.25 mV a step. */
bool
mtk6785_vgpu_vosel(uint32_t uv, uint16_t *vosel)
{
	if (uv < 400000u || uv > 400000u + 0x7fu * 6250u || (uv - 400000u) % 6250u) {
		return false;
	}
	*vosel = (uint16_t)((uv - 400000u) / 6250u);
	return true;
}

bool
mtk6785_vgpu_uv(const uint16_t samples[4], uint32_t *uv)
{
	/* MT6359: stable DA/RG VOSEL fields from two consecutive DBG0/ELR0 pairs. */
	uint32_t actual = samples[0] & 0x7fu, target = samples[1] & 0x7fu;

	if (actual != (samples[2] & 0x7fu) || target != (samples[3] & 0x7fu)) {
		return false;
	}
	/* MT6359 regulator range: 400 mV + 6.25 mV/step. Never assume the higher selector. */
	*uv = 400000u + (actual < target ? actual : target) * 6250u;
	return true;
}

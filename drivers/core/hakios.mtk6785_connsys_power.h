#ifndef _HAKIOS_MTK6785_CONNSYS_POWER_H_
#define _HAKIOS_MTK6785_CONNSYS_POWER_H_

#include <stdbool.h>
#include <stdint.h>

enum mtk6785_wifi_status {
	MTK6785_WIFI_OK,
	MTK6785_WIFI_PMIC,
	MTK6785_WIFI_DOMAIN_TIMEOUT,
	MTK6785_WIFI_CHIPID_TIMEOUT,
	MTK6785_WIFI_PATCH,
	MTK6785_WIFI_MCU_TIMEOUT,
};

struct mtk6785_wifi_io {
	void *context;
	uint32_t (*read)(void *, uint64_t pa);
	void (*write)(void *, uint64_t pa, uint32_t value); /* ordered before return */
	bool (*pmic_read)(void *, uint16_t reg, uint16_t *value);
	bool (*pmic_write)(void *, uint16_t reg, uint16_t value);
	void (*delay_us)(void *, unsigned us);
	void (*log)(void *, const char *what, uint32_t a, uint32_t b);
};

#define MTK6785_WIFI_NPMIC 10

struct mtk6785_wifi_snap {
	uint16_t pmic[MTK6785_WIFI_NPMIC];
	uint16_t pmic_valid;
	uint32_t pin430, pin440, drive, ctrl, prot0, prot1, pericfg, gate, rgu;
};

struct mtk6785_wifi_report {
	uint32_t ip_ver, hw, fw, conf, cpupcr, mcu_alive, mcu_16c;
};

typedef bool (*mtk6785_wifi_patch_fn)(void *context, const struct mtk6785_wifi_io *io);

void mtk6785_wifi_snapshot(const struct mtk6785_wifi_io *io, struct mtk6785_wifi_snap *snap);

/*
 * Vendor order up to the IP_VER poll. With patch == NULL it stops there and leaves the MCU in reset.
 * With a patch callback it runs it, releases reset and polls the MCU idle register.
 * The caller always runs mtk6785_wifi_off() afterwards, whatever this returned.
 */
enum mtk6785_wifi_status mtk6785_wifi_on(const struct mtk6785_wifi_io *io,
    mtk6785_wifi_patch_fn patch, void *patch_context, struct mtk6785_wifi_report *report);

void mtk6785_wifi_off(const struct mtk6785_wifi_io *io, const struct mtk6785_wifi_snap *snap);

#endif

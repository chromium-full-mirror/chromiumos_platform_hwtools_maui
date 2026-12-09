/* Copyright 2026 The ChromiumOS Authors
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "bootutil/boot_hooks.h"
#include "bootutil/bootutil.h"
#include "bootutil/bootutil_public.h"
#include "bootutil/fault_injection_hardening.h"
#include "bootutil/image.h"
#ifdef CONFIG_MCUBOOT_ACTION_HOOKS
#include "bootutil/mcuboot_status.h"
#endif
#include "flash_map_backend/flash_map_backend.h"
#include "sysflash/sysflash.h"
#ifdef CONFIG_MAUI_EARLY_HOSTMUX
#include "hmx_bbram.h"
#endif

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#ifdef CONFIG_MAUI_EARLY_HOSTMUX
#include <zephyr/drivers/adc.h>
#endif
#include <zephyr/drivers/bbram.h>
#include <zephyr/drivers/flash.h>
#if defined(CONFIG_MAUI_EARLY_HOSTMUX) || defined(CONFIG_MAUI_RO_BSL_RECOVERY)
#include <zephyr/drivers/gpio.h>
#endif
#include <zephyr/kernel.h>
#include <zephyr/kvss/nvs.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/sys_io.h>

#include <soc.h>

/* ITE IT82002 GCTRL Flash Protection, ETWD, & ILM Registers */
#ifndef IT83XX_GCTRL_BASE
#define IT83XX_GCTRL_BASE 0x00F02000UL
#endif
#define IT83XX_GCTRL_EPLR (*(volatile uint8_t *)(IT83XX_GCTRL_BASE + 0x37))
#define IT83XX_GCTRL_ETWDUARTCR \
	(*(volatile uint8_t *)(IT83XX_GCTRL_BASE + 0x4B))
#ifndef IT8XXX2_GCTRL_EPLR_ENABLE
#define IT8XXX2_GCTRL_EPLR_ENABLE BIT(0)
#endif
#ifndef IT8XXX2_GCTRL_ETWD_HW_RST_EN
#define IT8XXX2_GCTRL_ETWD_HW_RST_EN BIT(0)
#endif

/* On IT82xx2 (IT82002), twd0 is at 0x00F01F80 (unlike IT81xx2/IT83xx at
 * 0x00F01F00) */
#define IT83XX_WDT_BASE 0x00F01F80UL
#define IT83XX_WDT_ETWCFG (*(volatile uint8_t *)(IT83XX_WDT_BASE + 0x01))
#define IT83XX_WDT_ET1PSR (*(volatile uint8_t *)(IT83XX_WDT_BASE + 0x02))
#define IT83XX_WDT_ETWCTRL (*(volatile uint8_t *)(IT83XX_WDT_BASE + 0x05))
#define IT83XX_WDT_EWDCNTLR (*(volatile uint8_t *)(IT83XX_WDT_BASE + 0x06))
#define IT83XX_WDT_EWDKEYR (*(volatile uint8_t *)(IT83XX_WDT_BASE + 0x07))
#define IT83XX_WDT_EWDCNTHR (*(volatile uint8_t *)(IT83XX_WDT_BASE + 0x09))

#ifndef IT8XXX2_WDT_EWDKEYEN
#define IT8XXX2_WDT_EWDKEYEN BIT(5)
#define IT8XXX2_WDT_EWDSRC BIT(4)
#define IT8XXX2_WDT_LEWDCNTL BIT(3)
#define IT8XXX2_WDT_EWDSCEN BIT(5)
#define IT8XXX2_WDT_ETPS_1P024_KHZ 0x01
#endif

/* BBRAM Layout Offsets & Magic Constants */
#define BBRAM_OFFSET_BOOT_TARGET 0
#define BBRAM_OFFSET_CRASHLOOP_CNT 4
#define BBRAM_OFFSET_TEST_MAGIC 8
/* One-shot marker for the stale-EPLR recovery below. */
#define BBRAM_OFFSET_EPLR_RETRY 12
#define BBRAM_EPLR_RETRY_MAGIC 0x45504C52UL /* 'EPLR' */
/* Offsets 16..35 are owned by the RW early host-mux record (HMX_BBRAM_*). */
/* Last reason the RO Bootloader entered serial recovery (diagnostic only). */
#define BBRAM_OFFSET_RO_RECOVERY_REASON 36
#define RO_RECOVERY_REASON_FORCE 0x46524352UL /* 'FRCR' (BBRAM/NVS target) */
#define RO_RECOVERY_REASON_BSL 0x42534C49UL /* 'BSLI' (EC_BSL_INVOKE held) */
#define RO_RECOVERY_REASON_CRASH 0x43525348UL /* 'CRSH' (crashloop >= 4) */

#define BOOT_TARGET_NORMAL 0x00000000UL
#define BOOT_TARGET_FORCE_RO 0x524F4254UL /* 'ROBT' */
#define BOOT_TARGET_FORCE_RW_RECOVERY 0x52574254UL /* 'RWBT' */
#define RW_CRASHLOOP_THRESHOLD 3
#define RO_CRASHLOOP_THRESHOLD 4

/*
 * Magic prefix ('CRS\0') for crashloop counter in BBRAM so uninitialized BBRAM
 * on boards without a VBAT capacitor never falsely triggers recovery on cold
 * boot.
 */
#define BBRAM_CRASHLOOP_MAGIC_MASK 0xFFFFFF00UL
#define BBRAM_CRASHLOOP_MAGIC_VAL 0x43525300UL

static inline uint32_t bbram_decode_crashloop(uint32_t raw)
{
	if ((raw & BBRAM_CRASHLOOP_MAGIC_MASK) == BBRAM_CRASHLOOP_MAGIC_VAL) {
		return raw & 0xFFU;
	}
	return 0;
}

static inline uint32_t bbram_encode_crashloop(uint32_t cnt)
{
	return BBRAM_CRASHLOOP_MAGIC_VAL | (cnt & 0xFFU);
}

/* NVS Keys & Serial Number Constants */
#define NVS_KEY_SERIAL_NUMBER 0x0001
#define NVS_KEY_BOOT_TARGET 0x0002
#define NVS_DEFAULT_SERIAL "Uninitialized"
#define NVS_SERIAL_MAX_LEN 32

/*
 * Eflash write protection (GCTRL "Eflash Write Protect Region Control
 * Registers").
 *
 * There is one register set per bus initiator path:
 *   EWPRxPFH  (0x60 + x) - path from Host   (eSPI/LPC)
 *   EWPRxPFD  (0xA0 + x) - path from DBGR   (debugger)
 *   EWPRxPFEC (0xC0 + x) - path from EC     (this CPU, including the SMFI
 *                                            EC-indirect/follow-mode
 * programming path used by the Zephyr flash driver)
 *
 * Measured on silicon: each EWPR bit covers one 4 KB
 * flash sector, so each register covers 32 KB and the 16 registers span the
 * first 512 KB of flash. (The datasheet's register tables claim 2 KB per bit /
 * 256 KB total, which holds for 256 KB parts; on this 1 MB part the block size
 * scales with the flash size. Setting 14 registers protected 0x00000-0x6FFFF
 * and broke MCUboot serial recovery, which erases the App slot at 0x38000.)
 *
 * The registers are plain R/W until GCTRL_EPLR is set, after which they are
 * frozen. They live in the EC power domain, so any reset clears them to 0x00 -
 * and the ETWD hardware reset clears EPLR with them (measured; the datasheet
 * claims power-on reset only). Every boot path below therefore reprograms
 * them from scratch.
 *
 * Flash layout -> register count:
 *   RO Bootloader  0x00000 - 0x17FFF (96 KB)  -> EWPR0..EWPR2  (3 registers)
 *   RW Bootloader  0x18000 - 0x37FFF (128 KB) -> EWPR3..EWPR6  (4 registers)
 *   App slot       0x38000 - 0xF7FFF          -> never protected (serial
 * recovery must be able to erase it)
 */
#define IT8XXX2_EWPR_BLOCK_SIZE 0x1000U /* 4 KB per bit */
#define IT8XXX2_EWPR_REG_SPAN \
	(8U * IT8XXX2_EWPR_BLOCK_SIZE) /* 32 KB per register */

#define EWPR_REGS_RO_BOOTLOADER \
	(0x18000U / IT8XXX2_EWPR_REG_SPAN) /* 3: 0x00000-0x17FFF */
#define EWPR_REGS_BOTH_LOADERS \
	(0x38000U / IT8XXX2_EWPR_REG_SPAN) /* 7: 0x00000-0x37FFF */

BUILD_ASSERT((0x18000U % IT8XXX2_EWPR_REG_SPAN) == 0,
	     "RO Bootloader must end on an EWPR register boundary");
BUILD_ASSERT((0x38000U % IT8XXX2_EWPR_REG_SPAN) == 0,
	     "RW Bootloader must end on an EWPR register boundary");

/*
 * Protection policy.
 *
 * The RO Bootloader is the only stage that can be trusted, because it is the
 * only stage that cannot be reflashed over USB. It therefore owns the policy
 * and applies it before handing control anywhere:
 *
 *   RO -> chainload RW   EWPR0..6 (0x00000-0x37FFF) + EPLR freeze
 *   RO -> serial recovery EWPR0..2 (0x00000-0x17FFF) + EPLR freeze
 *   RW -> any path        re-applies the same registers; already frozen, so
 *                         every write is a no-op. Kept as a belt-and-braces
 *                         fallback for the case where RO could not arm them.
 *   App                   inherits; never touches these registers.
 *
 * Freezing before the chainload is what closes the escalation path: without
 * it, anything running as the RW Bootloader (which a USB-only attacker can
 * replace, since images are only hash-checked - see the board README's threat
 * model) could clear EWPR0..2 and overwrite the RO Bootloader.
 *
 * The RO recovery path deliberately arms only EWPR0..2 before freezing, so RO
 * serial recovery can still reflash the RW Bootloader at 0x18000. The App slot
 * is never protected on any path, because MCUboot's bs_upload() erases the
 * whole target slot on its first chunk.
 */
#if defined(MAUI_RO_BOOTLOADER)
#define EWPR_REGS_RECOVERY EWPR_REGS_RO_BOOTLOADER
#else
#define EWPR_REGS_RECOVERY EWPR_REGS_BOTH_LOADERS
#endif

/* Write-protect flash [0, reg_count * 32 KB) against EC writes.
 * Host (eSPI/LPC) and Debugger paths remain unlocked (0x00) so external
 * programmers and the host can always modify flash. */
static void it82002_flash_protect(unsigned int reg_count)
{
	for (unsigned int i = 0; i < reg_count; i++) {
		IT83XX_GCTRL_EWPR0PFEC(i) = 0xFF;
		IT83XX_GCTRL_EWPR0PFH(i) = 0x00;
		IT83XX_GCTRL_EWPR0PFD(i) = 0x00;
	}
}

/*
 * Freeze the EWPR registers via GCTRL_EPLR so no later stage can clear them
 * and rewrite an earlier one.
 *
 * Measured on silicon ('health lock_eplr' + 'health probe_eplr'): EPLR is a
 * hard freeze - once set, EWPR bits can be neither cleared nor set. The
 * datasheet states EPLR is "cleared only by power-on reset", but on this part
 * the ETWD hardware reset (what sys_reboot() performs - see sys_arch_reboot()
 * in src/health.c) clears it too, and the bootloaders then reprogram EWPR from
 * scratch. That is what makes freezing safe: any reset returns the chip to a
 * programmable state, so reflashing a bootloader never needs a power cycle.
 *
 * Fail-safe: only freeze after reading back the EC register file (EWPRxPFEC)
 * as fully set. Freezing a partially programmed register file would leave
 * flash unprotected AND unprotectable until the next reset, which is strictly
 * worse than not freezing at all.
 *
 * Idempotent: a second call from a later stage just re-ORs a bit that is
 * already set, and the read-back above still passes because the registers are
 * frozen in the armed state.
 */
static void it82002_flash_protect_lock(unsigned int reg_count)
{
	for (unsigned int i = 0; i < reg_count; i++) {
		if (IT83XX_GCTRL_EWPR0PFEC(i) != 0xFF) {
			return;
		}
	}

	IT83XX_GCTRL_EPLR |= IT8XXX2_GCTRL_EPLR_ENABLE;
}

/*
 * Arm and freeze in one step. Every exit from boot_go_hook() must do both, so
 * keep them together rather than risk a path that arms without freezing.
 */
static void it82002_flash_protect_and_lock(unsigned int reg_count)
{
	it82002_flash_protect(reg_count);
	it82002_flash_protect_lock(reg_count);
}

extern uint8_t *usb_get_device_descriptor(void);

/*
 * Clear the boot target and the crashloop counter. Used wherever we commit to a
 * known-good state: entering serial recovery, finishing an upload, or handling
 * an explicit 'os reset'.
 */
static void reset_bbram_boot_state(const struct device *bbram_dev)
{
	uint32_t zero = 0;
	uint32_t rst_cnt = bbram_encode_crashloop(0);

	(void)bbram_write(bbram_dev, BBRAM_OFFSET_BOOT_TARGET, sizeof(zero),
			  (const uint8_t *)&zero);
	(void)bbram_write(bbram_dev, BBRAM_OFFSET_CRASHLOOP_CNT,
			  sizeof(rst_cnt), (const uint8_t *)&rst_cnt);
}

static char boot_serial_str[NVS_SERIAL_MAX_LEN] = NVS_DEFAULT_SERIAL;

#if IS_ENABLED(CONFIG_NVS)
/*
 * Mount the storage partition. PARTITION_DEVICE() resolves to the flash
 * controller, so nvs_fs offsets are absolute flash addresses.
 */
static int mount_storage_nvs(struct nvs_fs *fs)
{
	struct flash_pages_info info;
	int rc;

	*fs = (struct nvs_fs){ 0 };
	fs->flash_device = PARTITION_DEVICE(storage_partition);
	if (!device_is_ready(fs->flash_device)) {
		return -ENODEV;
	}

	fs->offset = PARTITION_OFFSET(storage_partition);
	rc = flash_get_page_info_by_offs(fs->flash_device, fs->offset, &info);
	if (rc != 0) {
		return rc;
	}

	fs->sector_size = info.size;
	fs->sector_count = PARTITION_SIZE(storage_partition) / info.size;

	return nvs_mount(fs);
}
#endif /* CONFIG_NVS */

static void read_nvs_serial_number(void)
{
#if IS_ENABLED(CONFIG_NVS)
	struct nvs_fs fs;

	if (mount_storage_nvs(&fs) != 0) {
		return;
	}

	ssize_t len = nvs_read(&fs, NVS_KEY_SERIAL_NUMBER, boot_serial_str,
			       sizeof(boot_serial_str) - 1);
	if (len > 0) {
		boot_serial_str[len] = '\0';
	}
	/* On failure boot_serial_str keeps its NVS_DEFAULT_SERIAL initialiser.
	 */
#endif
}

uint8_t *usb_update_sn_string_descriptor(void)
{
	return (uint8_t *)boot_serial_str;
}

static void it82002_prepare_usb_serial_descriptor(void)
{
#if defined(MAUI_RW_BOOTLOADER)
	/* Called from several recovery entries; mount NVS only once. */
	static bool prepared;

	if (prepared) {
		return;
	}
	prepared = true;
#endif
	read_nvs_serial_number();
	uint8_t *p = usb_get_device_descriptor();
	if (!p) {
		return;
	}

	/* Walk descriptor table to find SerialNumber String Descriptor (index
	 * 3) and trim bLength to match the exact NVS serial number string
	 * length.
	 */
	uint32_t str_idx = 0;
	while (p[0] != 0U) {
		uint8_t len = p[0];
		uint8_t type = p[1];

		if (type == 0x03) { /* USB_DESC_STRING */
			if (str_idx == 3) { /* USB_DESC_SERIAL_NUMBER_IDX */
				size_t actual_len =
					2 + strlen(boot_serial_str) * 2;
				if (actual_len <= len) {
					p[0] = (uint8_t)actual_len;
					/* Place terminator (bLength=0) right
					 * after SN descriptor */
					p[actual_len] = 0U;
				}
				break;
			}
			str_idx++;
		}
		p += len;
	}
}

/* Disable all ILM SCAR mappings before jumping between XIP images */
#define IT8XXX2_SMFI_SCARH_DISABLE BIT(3)
#define DISABLE_ILM_MAPPING(idx, node_id)                          \
	do {                                                       \
		uintptr_t addr = DT_REG_ADDR_BY_IDX(node_id, idx); \
		sys_write8(IT8XXX2_SMFI_SCARH_DISABLE, addr + 2);  \
	} while (0)

static void it82002_disable_ilm_mappings(void)
{
#if DT_NODE_HAS_STATUS(DT_NODELABEL(ilm), okay)
	LISTIFY(DT_NUM_REGS(DT_NODELABEL(ilm)), DISABLE_ILM_MAPPING, (;),
		DT_NODELABEL(ilm));
#endif
}

static int it82002_early_clear_ilm(void)
{
	/* Clear any SCAR ILM mappings left over from previous bootloader stage
	 * before PRE_KERNEL_1 (it8xxx2_ilm_init) copies and maps this stage's
	 * ILM.
	 */
	it82002_disable_ilm_mappings();
	return 0;
}
SYS_INIT(it82002_early_clear_ilm, EARLY, 0);

#if defined(MAUI_RW_BOOTLOADER) && defined(CONFIG_MAUI_EARLY_HOSTMUX)
/*
 * Early host USB3 orientation (RW Bootloader only; the RO Bootloader is
 * unchanged).
 *
 * The host USB-C port feeds the TUSB8041 hub's SuperSpeed upstream through a
 * passive 2:1 mux (TMUXHS4212). At power-up the board pulls SEL low (CC2
 * leg, R56) and OEn low (mux enabled, R98), and the hub leaves reset by
 * itself about 10 ms after the rail (GRSTZ RC). With the host Rp on CC1 the
 * hub trains its upstream through the wrong mux leg and connects USB2-only,
 * and so does the PL27A1 H2H bridge behind it.
 *
 * The RW Bootloader reaches this hook after RO has validated it, so a CC1
 * boot still shows one hub re-enumeration, but ~2 s earlier than the App's
 * host_mux would do it, and the App then finds SEL already right.
 *
 * PL27A1 is held in reset from before the hub reset until the RW Bootloader
 * exits (mcuboot_status_change(): App found, serial recovery or failure),
 * and for at least HMX_H2H_HOLD_MS after the hub release, the same margin
 * the App's host_mux gives the hub to train its SuperSpeed upstream before
 * the PL27A1 attaches behind it. Its VBUS sense comes from the board 5 V,
 * so attaching while the hub is still training could leave it at
 * High-Speed until its next RESETB. Without a hub reset (CC2, or SEL
 * already right) PL27A1 is not touched.
 *
 * There is no MCU-visible SuperSpeed link status on this board: the hub's
 * SS_UP/HS_UP pins are tri-stated (TUSB8041 reg 0xF0 bit 4 stsOutputEn
 * resets to 0 and no hub EEPROM is fitted) and only show their 10k strap
 * pull-ups, so the decision is SEL versus CC only.
 *
 * Policy, fail-safe: anything unexpected leaves the pins as the board pulls
 * them, which is exactly the behaviour without this hook, so the hub and the
 * MCU's recovery USB (hub DN1) always come up.
 *  - No host (VBUS below 4 V), CC invalid (none or both active), ADC error
 *    or ADC timeout: do nothing.
 *  - Host Rp on CC2: the power-up SEL is already right, do nothing.
 *  - Host Rp on CC1 and SEL already driven for CC1 (earlier stage): nothing.
 *  - Host Rp on CC1 otherwise: hold PL27A1, assert HUB_RESET_L, drive SEL
 *    for CC1 and OE enabled, release the hub (driven high) after 5 ms; the
 *    PL27A1 is released at RW exit (see above).
 *
 * The decision is recorded in BBRAM (hmx_bbram.h) for the App ('hostmux
 * status'). The SEL polarity and pin names are those of maui_v1p2_it82002 and
 * maui_v2p0_it82002 (Kconfig restricts the hook to these boards).
 */

/* Same thresholds as the App's host_mux (VBUS is read through 1:2). */
#define HMX_CC_THRESH_MV 200
#define HMX_VBUS_THRESH_MV 2000
#define HMX_SAMPLES 3
/*
 * The ADC driver waits for its conversion interrupt without a timeout, so
 * the conversions run in a helper thread and are abandoned after this long
 * (9 conversions take well under 5 ms).
 */
#define HMX_ADC_TIMEOUT_MS 20
#define HMX_ADC_STACK_SIZE 1024
/*
 * TUSB8041 needs GRSTZ low for at least 3 ms. HUB_RESET_L drives GRSTZ through
 * 100 ohm against 1 uF (C45), ~0.1 ms time constant both ways while the pin is
 * driven, so 5 ms leaves margin. Scale this if C45 is ever enlarged (e.g.
 * 22 uF needs >= 15 ms).
 */
#define HMX_HUB_RESET_US 5000
/*
 * Minimum PL27A1 hold after the hub release, as the App's default
 * CONFIG_HOST_MUX_H2H_RELEASE_DELAY_MS. App validation normally takes longer,
 * so this only adds time when RW goes straight to serial recovery.
 */
#define HMX_H2H_HOLD_MS 200

/*
 * The App's devicetree packs its boot level (GPIO_OUTPUT_ACTIVE/INACTIVE, bits
 * above 15) into the flags cell, which does not fit gpio_dt_flags_t. Keep only
 * the polarity; the level is chosen explicitly below.
 */
#define HMX_GPIO(label)                                                      \
	{                                                                    \
		.port = DEVICE_DT_GET(                                       \
			DT_GPIO_CTLR(DT_NODELABEL(label), gpios)),           \
		.pin = DT_GPIO_PIN(DT_NODELABEL(label), gpios),              \
		.dt_flags =                                                  \
			(gpio_dt_flags_t)(DT_GPIO_FLAGS(DT_NODELABEL(label), \
							gpios) &             \
					  GPIO_ACTIVE_LOW),                  \
	}
#define HMX_ADC(label)                                     \
	ADC_DT_SPEC_STRUCT(DT_PARENT(DT_NODELABEL(label)), \
			   DT_PROP_BY_IDX(DT_NODELABEL(label), reg, 0))

static const struct gpio_dt_spec hmx_sel = HMX_GPIO(usb3_mux_host_sel);
static const struct gpio_dt_spec hmx_oe = HMX_GPIO(usb3_mux_host_oe);
static const struct gpio_dt_spec hmx_hub_reset = HMX_GPIO(hub_reset);
static const struct gpio_dt_spec hmx_h2h_reset = HMX_GPIO(h2h_reset);

static const struct adc_dt_spec hmx_adc_spec[] = {
	HMX_ADC(adc_pp5000_usb_host_vbus),
	HMX_ADC(adc_usb_host_cc1),
	HMX_ADC(adc_usb_host_cc2),
};
static int32_t hmx_adc_mv[ARRAY_SIZE(hmx_adc_spec)];
static int hmx_adc_rc;
static K_SEM_DEFINE(hmx_adc_done, 0, 1);
static K_THREAD_STACK_DEFINE(hmx_adc_stack, HMX_ADC_STACK_SIZE);
static struct k_thread hmx_adc_thread;

static uint32_t hmx_ro_ticks;
/* PL27A1 held by hmx_decide_and_apply(); uptime of the hub release. */
static bool hmx_h2h_held;
static uint32_t hmx_hub_release_ms;

static int hmx_capture_ro_time(void)
{
	/*
	 * The RO Bootloader started the 32.768 kHz free-run timer (a down
	 * counter, hence the inversion) during its PRE_KERNEL init and jumped
	 * here without a reset, so it is still running. Our own system timer
	 * driver restarts it at PRE_KERNEL_2.
	 */
	hmx_ro_ticks = ~IT8XXX2_EXT_CNTOX(EXT_TIMER_4);
	return 0;
}
SYS_INIT(hmx_capture_ro_time, EARLY, 1);

static int hmx_read_mv(const struct adc_dt_spec *spec, int32_t *mv)
{
	int32_t sum = 0;
	int rc;

	if (!adc_is_ready_dt(spec)) {
		return -ENODEV;
	}
	rc = adc_channel_setup_dt(spec);
	if (rc != 0) {
		return rc;
	}

	for (int i = 0; i < HMX_SAMPLES; i++) {
		uint16_t raw = 0;
		int32_t val;
		struct adc_sequence seq = {
			.buffer = &raw,
			.buffer_size = sizeof(raw),
		};

		rc = adc_sequence_init_dt(spec, &seq);
		if (rc != 0) {
			return rc;
		}
		rc = adc_read_dt(spec, &seq);
		if (rc != 0) {
			return rc;
		}
		val = raw;
		rc = adc_raw_to_millivolts_dt(spec, &val);
		if (rc != 0) {
			return rc;
		}
		sum += val;
	}

	*mv = sum / HMX_SAMPLES;
	return 0;
}

static void hmx_adc_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	hmx_adc_rc = 0;
	for (size_t i = 0; i < ARRAY_SIZE(hmx_adc_spec); i++) {
		hmx_adc_rc = hmx_read_mv(&hmx_adc_spec[i], &hmx_adc_mv[i]);
		if (hmx_adc_rc != 0) {
			break;
		}
	}
	k_sem_give(&hmx_adc_done);
}

static void hmx_record(const struct device *bbram_dev, uint8_t action,
		       uint32_t uptime_ms)
{
	uint32_t magic = HMX_BBRAM_MAGIC;
	uint32_t info = action;
	uint32_t cc = ((uint32_t)CLAMP(hmx_adc_mv[1], 0, 0xFFFF)) |
		      ((uint32_t)CLAMP(hmx_adc_mv[2], 0, 0xFFFF) << 16);
	uint32_t vb = ((uint32_t)CLAMP(hmx_adc_mv[0], 0, 0xFFFF)) |
		      ((uint32_t)MIN(uptime_ms, 0xFFFFU) << 16);

	(void)bbram_write(bbram_dev, HMX_BBRAM_OFFSET_INFO, sizeof(info),
			  (const uint8_t *)&info);
	(void)bbram_write(bbram_dev, HMX_BBRAM_OFFSET_CC, sizeof(cc),
			  (const uint8_t *)&cc);
	(void)bbram_write(bbram_dev, HMX_BBRAM_OFFSET_VBUS, sizeof(vb),
			  (const uint8_t *)&vb);
	(void)bbram_write(bbram_dev, HMX_BBRAM_OFFSET_RO_TICKS,
			  sizeof(hmx_ro_ticks), (const uint8_t *)&hmx_ro_ticks);
	/* Magic last, so the App never sees a half-written record. */
	(void)bbram_write(bbram_dev, HMX_BBRAM_OFFSET_MAGIC, sizeof(magic),
			  (const uint8_t *)&magic);
}

static uint8_t hmx_decide_and_apply(void)
{
	int32_t vbus, cc1, cc2;
	bool cc1_active, cc2_active;

	if (!gpio_is_ready_dt(&hmx_sel) || !gpio_is_ready_dt(&hmx_oe) ||
	    !gpio_is_ready_dt(&hmx_hub_reset) ||
	    !gpio_is_ready_dt(&hmx_h2h_reset)) {
		return HMX_ACT_GPIO_ERROR;
	}

	(void)k_thread_create(&hmx_adc_thread, hmx_adc_stack,
			      K_THREAD_STACK_SIZEOF(hmx_adc_stack),
			      hmx_adc_entry, NULL, NULL, NULL,
			      K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	if (k_sem_take(&hmx_adc_done, K_MSEC(HMX_ADC_TIMEOUT_MS)) != 0) {
		/* Leave the ADC alone; the next stage re-initialises it. */
		irq_disable(DT_IRQN(DT_NODELABEL(adc0)));
		k_thread_abort(&hmx_adc_thread);
		return HMX_ACT_ADC_TIMEOUT;
	}
	if (hmx_adc_rc != 0) {
		return HMX_ACT_ADC_ERROR;
	}

	vbus = hmx_adc_mv[0];
	cc1 = hmx_adc_mv[1];
	cc2 = hmx_adc_mv[2];
	cc1_active = cc1 > HMX_CC_THRESH_MV;
	cc2_active = cc2 > HMX_CC_THRESH_MV;

	if (vbus <= HMX_VBUS_THRESH_MV) {
		return HMX_ACT_NO_HOST;
	}
	if (cc1_active == cc2_active) {
		return HMX_ACT_CC_INVALID;
	}
	if (cc2_active) {
		/* SEL is pulled low at power-up, which is the CC2 leg. */
		return HMX_ACT_CC2_DEFAULT;
	}
	/*
	 * Raw read on purpose: the pin is not configured in this stage yet
	 * (configuring it would drop whatever an earlier stage drives), and
	 * SEL is active-high, so raw 1 = CC1 leg.
	 */
	if (gpio_pin_get_raw(hmx_sel.port, hmx_sel.pin) > 0) {
		/* An earlier stage already pointed the mux at CC1. */
		return HMX_ACT_CC1_ALREADY;
	}

	/*
	 * Host Rp on CC1: hold PL27A1 and reset the hub with the mux pointed
	 * at CC1.
	 * Logical levels: SEL active-high (1 = CC1 leg, see
	 * CONFIG_HOST_MUX_SEL_INVERTED in the App), OE/reset active-low.
	 */
	(void)gpio_pin_configure_dt(&hmx_h2h_reset, GPIO_OUTPUT_ACTIVE);
	hmx_h2h_held = true;
	(void)gpio_pin_configure_dt(&hmx_hub_reset, GPIO_OUTPUT_ACTIVE);
	(void)gpio_pin_configure_dt(&hmx_sel, GPIO_OUTPUT_ACTIVE);
	(void)gpio_pin_configure_dt(&hmx_oe, GPIO_OUTPUT_ACTIVE);
	k_busy_wait(HMX_HUB_RESET_US);
	/* Driven high (not released to input), so GRSTZ rises in ~0.1 ms. */
	(void)gpio_pin_set_dt(&hmx_hub_reset, 0);
	hmx_hub_release_ms = k_uptime_get_32();
	/* PL27A1 is released at RW exit, see hmx_release_h2h(). */
	return HMX_ACT_CC1_RESET;
}

/*
 * Called on every RW Bootloader exit (App found, serial recovery entered, no
 * image / boot failed), from the MCUboot main thread. The App's gpios_init()
 * drives h2h_reset_l inactive as well.
 */
static void hmx_release_h2h(void)
{
	uint32_t held_ms;

	if (!hmx_h2h_held) {
		return;
	}
	held_ms = k_uptime_get_32() - hmx_hub_release_ms;
	if (held_ms < HMX_H2H_HOLD_MS) {
		k_msleep(HMX_H2H_HOLD_MS - held_ms);
	}
	(void)gpio_pin_set_dt(&hmx_h2h_reset, 0);
	hmx_h2h_held = false;
}

static int hmx_early_host_mux(void)
{
	const struct device *const bbram_dev =
		DEVICE_DT_GET(DT_NODELABEL(bbram));
	uint32_t uptime_ms = k_uptime_get_32();
	uint8_t action;

	action = hmx_decide_and_apply();
	if (device_is_ready(bbram_dev)) {
		hmx_record(bbram_dev, action, uptime_ms);
	}
	return 0;
}
/* After the PRE_KERNEL_1 ADC/GPIO/BBRAM drivers; before MCUboot's main(). */
SYS_INIT(hmx_early_host_mux, POST_KERNEL, CONFIG_MAUI_EARLY_HOSTMUX_PRIO);
#endif /* MAUI_RW_BOOTLOADER && CONFIG_MAUI_EARLY_HOSTMUX */

void sys_arch_reboot(int type)
{
	ARG_UNUSED(type);
	irq_lock();

#if defined(CONFIG_SOC_IT82002AW) || defined(CONFIG_BOARD_MAUI_V1P2_IT82002)
	IT83XX_GCTRL_ETWDUARTCR |= IT8XXX2_GCTRL_ETWD_HW_RST_EN;
	IT83XX_WDT_ETWCFG = 0x00;
	IT83XX_WDT_ET1PSR = IT8XXX2_WDT_ETPS_1P024_KHZ;
	IT83XX_WDT_ETWCTRL &= ~IT8XXX2_WDT_EWDSCEN;
	IT83XX_WDT_EWDCNTHR = 0x00;
	IT83XX_WDT_EWDCNTLR = 0x01;
	IT83XX_WDT_ETWCFG = (IT8XXX2_WDT_EWDKEYEN | IT8XXX2_WDT_EWDSRC |
			     IT8XXX2_WDT_LEWDCNTL);
	IT83XX_WDT_EWDKEYR = 0x00;
#endif
	while (1) {
		;
	}
}

/*
 * Recover from a stale EPLR freeze.
 *
 * The EWPR registers live in the EC power domain and are cleared to 0x00 by
 * every reset, so at the top of a boot they must be writable. If a write does
 * not stick, GCTRL_EPLR survived the reset: flash is then simultaneously
 * UNPROTECTED (EWPR is all zeroes) and UNPROTECTABLE (EPLR ignores writes), and
 * every it82002_flash_protect() call below would silently do nothing.
 *
 * We measured that the ETWD hardware reset clears EPLR, so one reset fixes it.
 * That measurement contradicts the datasheet, which claims only a power-on
 * reset clears the bit - hence the one-shot marker in BBRAM: if we come back
 * still frozen, the reset did not help on this part, so give up and boot
 * unprotected rather than reset-loop forever.
 *
 * Only the RO Bootloader needs this: it runs first on every boot, and it
 * chainloads the RW Bootloader without an intervening reset.
 */
#if defined(MAUI_RO_BOOTLOADER)
static void it82002_recover_stale_eplr(const struct device *bbram_dev)
{
	uint32_t retry = 0;

	(void)bbram_read(bbram_dev, BBRAM_OFFSET_EPLR_RETRY, sizeof(retry),
			 (uint8_t *)&retry);

	/* This bit is set by every protect path anyway, so probing with it is
	 * free. */
	IT83XX_GCTRL_EWPR0PFEC(0) = 0xFF;

	if (IT83XX_GCTRL_EWPR0PFEC(0) == 0xFF) {
		if (retry != 0) {
			retry = 0;
			(void)bbram_write(bbram_dev, BBRAM_OFFSET_EPLR_RETRY,
					  sizeof(retry),
					  (const uint8_t *)&retry);
		}
		return;
	}

	if (retry == BBRAM_EPLR_RETRY_MAGIC) {
		/* Already reset once and still frozen - stop trying. */
		retry = 0;
		(void)bbram_write(bbram_dev, BBRAM_OFFSET_EPLR_RETRY,
				  sizeof(retry), (const uint8_t *)&retry);
		return;
	}

	retry = BBRAM_EPLR_RETRY_MAGIC;
	(void)bbram_write(bbram_dev, BBRAM_OFFSET_EPLR_RETRY, sizeof(retry),
			  (const uint8_t *)&retry);
	sys_arch_reboot(0);
}

static bool check_nvs_force_ro_fallback(void)
{
#if IS_ENABLED(CONFIG_NVS)
	struct nvs_fs fs;
	uint32_t nvs_target = 0;
	int rc;

	if (mount_storage_nvs(&fs) != 0) {
		return false;
	}

	rc = nvs_read(&fs, NVS_KEY_BOOT_TARGET, &nvs_target,
		      sizeof(nvs_target));
	if (rc == sizeof(nvs_target) && nvs_target == BOOT_TARGET_FORCE_RO) {
		(void)nvs_delete(&fs, NVS_KEY_BOOT_TARGET);
		return true;
	}
#endif
	return false;
}

#if defined(CONFIG_MAUI_RO_BSL_RECOVERY)
#if !DT_NODE_HAS_PROP(DT_NODELABEL(ec_bsl_invoke), gpios)
#error "CONFIG_MAUI_RO_BSL_RECOVERY requires the ec_bsl_invoke devicetree node"
#endif

/*
 * Debounce parameters for EC_BSL_INVOKE (GPJ6, active-high SW2).
 *
 * Maui v1.2 (proto & MP) and v2.0 fit an external 47 kOhm pull-down (R150)
 * and 10 nF capacitor (C134, tau ~0.5 ms), with SW2 pulling GPJ6 to
 * PP3300_EC through 100 Ohm (R147). The IT82002 eval board may leave GPJ6
 * floating, so enable the internal pull-down while sampling and wait
 * BSL_SETTLE_US for any stray charge to bleed off. Every sample must read
 * high to enter RO recovery; the first 0 exits immediately so a normal boot
 * pays only the settle delay (~1 ms).
 */
#define BSL_SETTLE_US 1000U
#define BSL_SAMPLE_INTERVAL_US 2000U
#define BSL_DEBOUNCE_SAMPLES 5

BUILD_ASSERT((DT_GPIO_FLAGS(DT_NODELABEL(ec_bsl_invoke), gpios) &
	      GPIO_ACTIVE_LOW) == 0,
	     "ec_bsl_invoke must be active-high (internal pull-down is used)");

static const struct gpio_dt_spec bsl_invoke = {
	.port = DEVICE_DT_GET(DT_GPIO_CTLR(DT_NODELABEL(ec_bsl_invoke), gpios)),
	.pin = DT_GPIO_PIN(DT_NODELABEL(ec_bsl_invoke), gpios),
	.dt_flags = (gpio_dt_flags_t)(DT_GPIO_FLAGS(DT_NODELABEL(ec_bsl_invoke),
						    gpios) &
				      GPIO_ACTIVE_LOW),
};

static bool ro_bsl_invoke_held(void)
{
	bool held = true;

	if (!gpio_is_ready_dt(&bsl_invoke)) {
		return false;
	}

	/*
	 * Enable the internal pull-down so a floating pin (e.g. eval board)
	 * never traps the unit in RO recovery. On Maui boards this sits in
	 * parallel with the external 47 kOhm pull-down; SW2's 100 Ohm pull-up
	 * overrides both when pressed.
	 */
	if (gpio_pin_configure_dt(&bsl_invoke, GPIO_INPUT | GPIO_PULL_DOWN) !=
	    0) {
		return false;
	}

	k_busy_wait(BSL_SETTLE_US);

	for (int i = 0; i < BSL_DEBOUNCE_SAMPLES; i++) {
		if (gpio_pin_get_dt(&bsl_invoke) <= 0) {
			held = false;
			break;
		}
		if (i + 1 < BSL_DEBOUNCE_SAMPLES) {
			k_busy_wait(BSL_SAMPLE_INTERVAL_US);
		}
	}

	/* Restore plain input (no internal pull) to match board DTS / reset. */
	(void)gpio_pin_configure_dt(&bsl_invoke, GPIO_INPUT);

	return held;
}
#else
static inline bool ro_bsl_invoke_held(void)
{
	return false;
}
#endif /* CONFIG_MAUI_RO_BSL_RECOVERY */
#endif

/* MCUboot Image Access Hooks (enabled via CONFIG_BOOT_IMAGE_ACCESS_HOOKS=y) */
int boot_read_image_header_hook(int img_index, int slot,
				struct image_header *img_head)
{
	ARG_UNUSED(img_index);
	ARG_UNUSED(slot);
	ARG_UNUSED(img_head);
	return BOOT_HOOK_REGULAR;
}

/*
 * Called before an image is validated, on the boot path and in serial
 * recovery (image list and image state). With
 * CONFIG_BOOT_IMG_HASH_DIRECTLY_ON_STORAGE the hash reads the memory-mapped
 * flash for the size in the header, without the bounds check
 * flash_area_read() would do, and serial recovery only checks the header
 * magic. Reject a header whose size does not fit its slot, in every slot
 * this stage knows (the RO Bootloader also lists the App slot).
 */
fih_ret boot_image_check_hook(int img_index, int slot)
{
	const struct flash_area *fa;
	struct image_header hdr;
	int fa_id;
	int rc;

	fa_id = flash_area_id_from_multi_image_slot(img_index, slot);
	if (fa_id < 0 || flash_area_open(fa_id, &fa) != 0) {
		FIH_RET(FIH_FAILURE);
	}
	rc = boot_image_load_header(fa, &hdr);
	flash_area_close(fa);
	if (rc != 0) {
		FIH_RET(FIH_FAILURE);
	}
	FIH_RET(FIH_BOOT_HOOK_REGULAR);
}

int boot_perform_update_hook(int img_index, struct image_header *img_head,
			     const struct flash_area *area)
{
	ARG_UNUSED(img_index);
	ARG_UNUSED(img_head);
	ARG_UNUSED(area);
	return BOOT_HOOK_REGULAR;
}

int boot_copy_region_post_hook(int img_index, const struct flash_area *area,
			       size_t size)
{
	ARG_UNUSED(img_index);
	ARG_UNUSED(area);
	ARG_UNUSED(size);
	return 0;
}

int boot_read_swap_state_primary_slot_hook(int image_index,
					   struct boot_swap_state *state)
{
	ARG_UNUSED(image_index);
	ARG_UNUSED(state);
	return BOOT_HOOK_REGULAR;
}

int boot_img_install_stat_hook(int image_index, int slot, int *img_install_stat)
{
	ARG_UNUSED(image_index);
	ARG_UNUSED(slot);
	ARG_UNUSED(img_install_stat);
	return BOOT_HOOK_REGULAR;
}

int boot_reset_request_hook(bool force)
{
	ARG_UNUSED(force);

	/* When an explicit 'os reset' command is received over SMP (e.g.
	 * 'smpmgr os reset'), clear crashloop counter and boot target so the
	 * device boots straight into Main App. (Hardware resets/crashes do NOT
	 * call this hook, preserving the 3 -> 4 RO escalation).
	 */
	const struct device *const bbram_dev =
		DEVICE_DT_GET(DT_NODELABEL(bbram));
	if (device_is_ready(bbram_dev)) {
		reset_bbram_boot_state(bbram_dev);
	}
	return 0;
}

int boot_serial_uploaded_hook(int img_index, const struct flash_area *area,
			      size_t size)
{
	ARG_UNUSED(img_index);
	ARG_UNUSED(area);
	ARG_UNUSED(size);

	/* When a new image upload completes over SMP, reset crashloop counter
	 * to 0 so that the subsequent 'os reset' boots cleanly into the newly
	 * flashed image.
	 */
	const struct device *const bbram_dev =
		DEVICE_DT_GET(DT_NODELABEL(bbram));
	if (device_is_ready(bbram_dev)) {
		reset_bbram_boot_state(bbram_dev);
	}
	return 0;
}

/*
 * Restrict MCUboot's direct-XIP slot selection to slot 0.
 *
 * The RO Bootloader declares two slots: slot 0 = RW Bootloader (0x18000) and
 * slot 1 = App (0x38000). Slot 1 exists only so that RO's flash map covers the
 * App region; it is not reachable over serial recovery (which can only write
 * slot 0) and it must never be *booted* from here. MCUboot's
 * default selection does not know that - find_slot_with_highest_version()
 * simply walks every available slot, so:
 *
 *   - If the RW Bootloader image is invalid (e.g. an upload interrupted
 * halfway), MCUboot falls through to slot 1 and XIP-boots the App directly,
 * skipping the RW Bootloader. The board then looks healthy, but 'reboot
 * bootloader' can never reach the missing RW Bootloader to repair it - RO just
 * lands on the App again.
 *   - Slot selection is otherwise decided by image version. Both images are
 *     currently signed '--version 1.0.0', and a tie keeps the first candidate
 *     (slot 0), so the intended order only holds by accident today.
 *
 * Always selecting slot 0 fixes both: an invalid RW Bootloader now fails
 * boot_go() and drops into RO serial recovery, which is where it can actually
 * be repaired.
 *
 * The hook is called once per attempt from the retry loop in
 * boot_load_and_validate_images(); returning BOOT_SLOT_NONE on the second call
 * terminates that loop instead of retrying slot 0 forever.
 */
int boot_find_next_slot_hook(struct boot_loader_state *state, uint8_t image,
			     enum boot_slot *active_slot)
{
	static bool primary_slot_tried;

	ARG_UNUSED(state);
	ARG_UNUSED(image);

	if (!primary_slot_tried) {
		primary_slot_tried = true;
		*active_slot = BOOT_SLOT_PRIMARY;
		return 0;
	}

	/*
	 * Slot 0 failed validation, so boot_go() is about to fail and MCUboot
	 * will start serial recovery.
	 *
	 * We cannot recover from here, though: boot_go_hook() took the normal
	 * chainload path, which armed EWPR0..6 and froze them, so the RW
	 * Bootloader region we would need to rewrite is write-protected and the
	 * freeze cannot be undone without a reset.
	 *
	 * Force the crashloop counter past the RO threshold and reset. The next
	 * boot takes RO's recovery branch instead, which freezes at EWPR0..2
	 * and leaves 0x18000 writable. That branch clears the counter again, so
	 * this cannot loop.
	 */
#if defined(MAUI_RO_BOOTLOADER)
	const struct device *const bbram_dev =
		DEVICE_DT_GET(DT_NODELABEL(bbram));

	if (device_is_ready(bbram_dev)) {
		uint32_t forced =
			bbram_encode_crashloop(RO_CRASHLOOP_THRESHOLD);

		(void)bbram_write(bbram_dev, BBRAM_OFFSET_CRASHLOOP_CNT,
				  sizeof(forced), (const uint8_t *)&forced);
		sys_arch_reboot(0);
	}
#endif

	/*
	 * No BBRAM to stage the reset through. Fall through to serial recovery
	 * so the App can at least still be reflashed.
	 */
	it82002_prepare_usb_serial_descriptor();
	*active_slot = BOOT_SLOT_NONE;
	return 0;
}

fih_ret boot_go_hook(struct boot_rsp *rsp)
{
	const struct device *const bbram_dev =
		DEVICE_DT_GET(DT_NODELABEL(bbram));
	uint32_t boot_target = 0;
	uint32_t raw_crashloop = 0;
	uint32_t crashloop_cnt = 0;

	ARG_UNUSED(rsp);
	/* NOTE: Do NOT disable ILM mappings here because boot_go() runs after
	 * this hook and relies on flash_it8xxx2_read() (__soc_ram_code in ILM).
	 * Lingering ILM mappings are cleared at EARLY init of the next stage.
	 */

	/*
	 * The whole crashloop escape depends on BBRAM: without it the counter
	 * reads 0 forever and is never written, so a permanently crashing image
	 * would reboot endlessly with no way out. Treat that as a fault and
	 * stop in serial recovery, which is the one state that is always
	 * repairable.
	 */
	if (!device_is_ready(bbram_dev)) {
		it82002_flash_protect_and_lock(EWPR_REGS_RECOVERY);
		it82002_prepare_usb_serial_descriptor();
		FIH_RET(FIH_FAILURE);
	}

#if defined(MAUI_RO_BOOTLOADER)
	/* Must run before any it82002_flash_protect() call can silently no-op.
	 */
	it82002_recover_stale_eplr(bbram_dev);
#endif

	(void)bbram_read(bbram_dev, BBRAM_OFFSET_BOOT_TARGET,
			 sizeof(boot_target), (uint8_t *)&boot_target);
	(void)bbram_read(bbram_dev, BBRAM_OFFSET_CRASHLOOP_CNT,
			 sizeof(raw_crashloop), (uint8_t *)&raw_crashloop);
	crashloop_cnt = bbram_decode_crashloop(raw_crashloop);

#if defined(MAUI_RO_BOOTLOADER)
	bool nvs_triggered = check_nvs_force_ro_fallback();
	bool force_ro = (boot_target == BOOT_TARGET_FORCE_RO) || nvs_triggered;
	bool bsl_triggered = !force_ro && ro_bsl_invoke_held();

	if (force_ro || bsl_triggered) {
		uint32_t reason = bsl_triggered ? RO_RECOVERY_REASON_BSL :
						  RO_RECOVERY_REASON_FORCE;

		reset_bbram_boot_state(bbram_dev);
		(void)bbram_write(bbram_dev, BBRAM_OFFSET_RO_RECOVERY_REASON,
				  sizeof(reason), (const uint8_t *)&reason);
		/*
		 * RO serial recovery may reflash the RW Bootloader and the App,
		 * but never the RO Bootloader itself. Freeze at EWPR0..2 so
		 * whatever gets uploaded cannot widen its own access.
		 */
		it82002_flash_protect_and_lock(EWPR_REGS_RO_BOOTLOADER);
		it82002_prepare_usb_serial_descriptor();
		FIH_RET(FIH_FAILURE);
	}

	/*
	 * BOOT_TARGET_FORCE_RW_RECOVERY is deliberately NOT special-cased here.
	 * It is consumed by the RW Bootloader, which clears both the target and
	 * the counter when it enters recovery, so the normal path below already
	 * does the right thing for an intentional 'reboot bootloader'.
	 *
	 * Short-circuiting it here used to reset the counter to 0 and return
	 * early, which meant a valid-but-crashing RW Bootloader restarted the
	 * count on every boot and could never escalate to RO recovery.
	 */

	/* Normal boot path: increment crashloop counter in RO Bootloader */
	uint32_t next_cnt = crashloop_cnt + 1;

	if (next_cnt >= RO_CRASHLOOP_THRESHOLD) {
		/* Reached 4 consecutive reboots without OS stabilization -> RO
		 * Recovery! */
		uint32_t reason = RO_RECOVERY_REASON_CRASH;

		reset_bbram_boot_state(bbram_dev);
		(void)bbram_write(bbram_dev, BBRAM_OFFSET_RO_RECOVERY_REASON,
				  sizeof(reason), (const uint8_t *)&reason);
		it82002_flash_protect_and_lock(EWPR_REGS_RO_BOOTLOADER);
		it82002_prepare_usb_serial_descriptor();
		FIH_RET(FIH_FAILURE);
	}

	uint32_t encoded_cnt = bbram_encode_crashloop(next_cnt);

	(void)bbram_write(bbram_dev, BBRAM_OFFSET_CRASHLOOP_CNT,
			  sizeof(encoded_cnt), (const uint8_t *)&encoded_cnt);

	/*
	 * Normal chainload. Protect BOTH bootloaders (0x00000 - 0x37FFF) and
	 * freeze, before handing control to the RW Bootloader.
	 *
	 * The RW Bootloader is field-updatable and only hash-checked, so it has
	 * to be treated as untrusted: if it could still reach these registers,
	 * it could clear EWPR0..2 and overwrite the RO Bootloader. Freezing
	 * here is the only point at which that is still under our control.
	 *
	 * The App slot (0x38000+) and the storage partition stay writable, so
	 * serial recovery of the App from either bootloader keeps working.
	 */
	it82002_flash_protect_and_lock(EWPR_REGS_BOTH_LOADERS);

#elif defined(MAUI_RW_BOOTLOADER)
	/*
	 * The RO Bootloader has already armed EWPR0..6 and set EPLR before
	 * chainloading us, so every it82002_flash_protect_and_lock() call below
	 * normally writes to frozen registers and does nothing. They are kept
	 * as a fallback for the one case where RO could not arm them (a stale
	 * EPLR it could not clear), so that protection is at least attempted
	 * again after the next reset.
	 */

	/* Check if explicit RW Serial Recovery was requested */
	if (boot_target == BOOT_TARGET_FORCE_RW_RECOVERY) {
		reset_bbram_boot_state(bbram_dev);
		/*
		 * Serial recovery in the RW Bootloader may only reflash the
		 * Application slot, so keep both bootloaders write-protected.
		 */
		it82002_flash_protect_and_lock(EWPR_REGS_BOTH_LOADERS);
		it82002_prepare_usb_serial_descriptor();
		FIH_RET(FIH_FAILURE);
	}

	/*
	 * Check if crashloop counter (already incremented by RO Bootloader on
	 * this boot) reached RW recovery threshold (3). Leave crashloop_cnt=3
	 * in BBRAM so that if RW Bootloader itself crashes or a 4th reboot
	 * occurs without uploading new firmware, RO Bootloader will increment
	 * 3 -> 4 and enter RO Recovery Bootloader.
	 */
	if (crashloop_cnt >= RW_CRASHLOOP_THRESHOLD) {
		it82002_flash_protect_and_lock(EWPR_REGS_BOTH_LOADERS);
		it82002_prepare_usb_serial_descriptor();
		FIH_RET(FIH_FAILURE);
	}

	it82002_flash_protect_and_lock(EWPR_REGS_BOTH_LOADERS);

#endif

	/* Follow regular boot_go() to validate & jump */
	FIH_RET(FIH_BOOT_HOOK_REGULAR);
}

#if IS_ENABLED(CONFIG_MCUBOOT_ACTION_HOOKS)
/*
 * MCUboot enters serial recovery on its own (not through boot_go_hook) when
 * no valid image is found. Prepare the serial number descriptor there too,
 * otherwise the legacy USB stack reports the unread NVS default pasted over
 * the CONFIG_USB_DEVICE_SN template ("UninitializedDEF0123456789ABCDE").
 */
void mcuboot_status_change(mcuboot_status_type_t status)
{
#if defined(MAUI_RW_BOOTLOADER)
#ifdef CONFIG_MAUI_EARLY_HOSTMUX
	switch (status) {
	case MCUBOOT_STATUS_BOOTABLE_IMAGE_FOUND:
	case MCUBOOT_STATUS_SERIAL_DFU_ENTERED:
	case MCUBOOT_STATUS_NO_BOOTABLE_IMAGE_FOUND:
	case MCUBOOT_STATUS_BOOT_FAILED:
		hmx_release_h2h();
		break;
	default:
		break;
	}
#endif
	if (status == MCUBOOT_STATUS_SERIAL_DFU_ENTERED) {
		it82002_prepare_usb_serial_descriptor();
	}
#else
	ARG_UNUSED(status);
#endif
}
#endif /* CONFIG_MCUBOOT_ACTION_HOOKS */

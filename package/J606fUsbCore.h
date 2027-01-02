/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef J606F_USB_CORE_H
#define J606F_USB_CORE_H

#include <stdint.h>

#define J606F_USB_ARG "j606f-usb"
/* Stage bits: 1 audit read-only, 2 GCC/BCR/QUSB2 PHY, 4 QSCRATCH/DWC3,
 * 8 EP0 CDC-ACM enumeration on the DWC3 device controller, 16 U4 native
 * IOUSBDeviceController stack. */
#define J606F_USB_STAGE_AUDIT 0x1u
#define J606F_USB_STAGE_PHY 0x2u
#define J606F_USB_STAGE_DWC3 0x4u
#define J606F_USB_STAGE_ENUM 0x8u
#define J606F_USB_STAGE_NATIVE 0x10u
#define J606F_USB_STAGE_ALL 0x1fu

#define J606F_USB_DSTS_SPEED_MASK 0x7u
#define J606F_USB_DSTS_LINK_SHIFT 18u
#define J606F_USB_DSTS_LINK_MASK 0xfu
#define J606F_USB_DSTS_HIGHSPEED 0u
#define J606F_USB_DSTS_U0 0u

/* PM6125/PMI632 board QUSB2 values from live.dts. */
#define J606F_USB_QUSB2_TUNE2_EFUSE_BIT_POS 25u
#define J606F_USB_QUSB2_TUNE2_EFUSE_BITS 4u
#define J606F_USB_QUSB2_TUNE2_EFUSE_CORRECTION (-8)

/* QUSB2 TUNE2 high-nibble update from the efuse value and correction.
 * Mirrors qusb_phy_get_tune2_param: unfused (0) leaves the register alone,
 * the correction is applied only when the raw value is nonzero and within
 * the driver's valid range (<= 5 and >= -10). */
uint8_t j606f_usb_qusb2_tune2(uint32_t efuse, int correction,
    uint8_t current);

/* GCC USB30 prim GDSC reports PWR_ON in bit 31 (e.g. f8222000). */
int j606f_usb_gdsc_on(uint32_t gdsc);

/* GCC branch CBCR: bit 0 enable, bit 31 clock off. */
int j606f_usb_clk_enabled(uint32_t cbcr);

/* DWC3 DSTS fields. */
uint32_t j606f_usb_dsts_speed(uint32_t dsts);
uint32_t j606f_usb_dsts_link(uint32_t dsts);
int j606f_usb_dsts_is_hs(uint32_t dsts);

/* U2a EP0 CDC-ACM device controller (pure C, host-tested against a fake
 * DWC3 register/memory model). */
#define J606F_USB_EVENT_SIZE 4096u
#define J606F_USB_CTRL_BUF_SIZE 512u
#define J606F_USB_TRB_STRIDE 16u
#define J606F_USB_TRB_NUM 2u
#define J606F_USB_DATA_SIZE 4096u
#define J606F_USB_LINE_MAX 64u

#define J606F_USB_STATE_OFF 0u
#define J606F_USB_STATE_SETUP 1u
#define J606F_USB_STATE_DATA_IN 2u
#define J606F_USB_STATE_DATA_OUT 3u
#define J606F_USB_STATE_WAIT_STATUS 4u

struct j606f_usb_bus {
	uint32_t (*read32)(void *ctx, uint32_t offset);
	void (*write32)(void *ctx, uint32_t offset, uint32_t value);
	void (*flush)(void *ctx, void *addr, uint32_t length);
	void (*delay)(void *ctx);
	void (*log)(void *ctx, const char *msg, uint32_t a, uint32_t b);
	unsigned (*state)(void *ctx, char *out, uint32_t cap);
	void *ctx;
};

struct j606f_usb_gadget {
	const struct j606f_usb_bus *bus;
	uint8_t *evbuf;
	uint64_t evphys;
	uint32_t evsize;
	uint32_t lpos;
	uint8_t *ctrl;
	uint64_t ctrl_phys;
	uint8_t *trb;
	uint64_t trb_phys;
	uint8_t *data;
	uint64_t data_phys;
	uint32_t state;
	uint32_t devaddr;
	uint32_t config;
	uint32_t three_stage;
	uint32_t expect_in;
	uint32_t ctrl_len;
	uint32_t events;
	uint32_t setups;
	uint32_t stalls;
	uint32_t line_len;
	uint8_t line[J606F_USB_LINE_MAX];
	uint32_t reboot_requested;
	uint32_t fastboot_requested;
	uint32_t pon_requested;
	uint32_t pon_read_requested;
	uint32_t bootinfo_requested;
	/* Streaming boot image upload: flash_state 0 idle, 1 receiving,
	 * 2 done, 3 error (flash_err = positive error code). */
	uint32_t flash_state;
	uint32_t flash_err;
	uint32_t flash_total;
	uint32_t flash_got;
	uint32_t flash_buf_len;
	uint8_t flash_buf[4096u];
	uint32_t rx_packets;
	uint32_t rx_bytes;
	uint32_t tx_done;
	uint32_t bulk_armed;
	uint32_t bulk_in_busy;
	uint32_t bulk_logs;
	uint32_t out_rsc;
	uint32_t in_rsc;
	uint32_t state_requested;
};

/* USB vendor/product IDs for the standalone CDC-ACM debug console. */
#define J606F_USB_VENDOR_ID 0x1209u
#define J606F_USB_PRODUCT_ID 0x0001u

void j606f_usb_gadget_init(struct j606f_usb_gadget *g,
    const struct j606f_usb_bus *bus, void *evbuf, uint64_t evphys,
    uint32_t evsize, void *ctrl, uint64_t ctrl_phys, void *trb,
    uint64_t trb_phys, void *data, uint64_t data_phys);
/* Configure EP0 OUT/IN, enable device events and arm the first SETUP TRB.
 * Call with the controller halted, before DCTL.RUN_STOP. */
int j606f_usb_gadget_start(struct j606f_usb_gadget *g);
/* Read and process all pending DWC3 event buffer entries. Returns the
 * number of event words consumed, or -1 if an endpoint command failed. */
int j606f_usb_gadget_poll(struct j606f_usb_gadget *g);
/* Queue a bulk IN text packet when the CDC data interface is configured. */
int j606f_usb_gadget_send(struct j606f_usb_gadget *g, const char *text,
    uint32_t length);

#endif

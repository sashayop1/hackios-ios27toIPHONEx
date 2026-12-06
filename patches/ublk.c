/*
 * Read-only USB Bulk Block Device (/dev/ublk0, /dev/rublk0) over Synopsys DWC2 OTG
 * (/arm-io/usb-complex/usb-device on Apple T8015 / iPhone X).
 *
 * Activated when boot-args contain root_apfs=ublk0 or ublk=1.
 * Streams sectors from the host's image (e.g. system27-prune.apfs) over USB 2.0
 * High-Speed Bulk IN (0x81) / Bulk OUT (0x02) in DWC2 Slave/PIO mode so that
 * >4 GB images work without fitting into 3 GB RAM or touching internal NAND.
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm/protos.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/board/input.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "kernel.h"

#define UBLK_SECTOR_SIZE        512u
#define UBLK_MAX_XFER           (64u * 1024u)
#define UBLK_RING_CAP           32u

#define UBLK_MAGIC              0x55424C4Bu /* "UBLK" */
#define UBLK_OP_INFO            1u
#define UBLK_OP_READ            2u

/* DWC2 Core Global Registers */
#define DWC2_GAHBCFG            0x008u
#define DWC2_GUSBCFG            0x00Cu
#define DWC2_GRSTCTL            0x010u
#define DWC2_GINTSTS            0x014u
#define DWC2_GINTMSK            0x018u
#define DWC2_GRXSTSP            0x020u
#define DWC2_GRXFSIZ            0x024u
#define DWC2_GNPTXFSIZ          0x028u
#define DWC2_GSNPSID            0x040u
#define DWC2_GHWCFG2            0x048u
#define DWC2_GHWCFG3            0x04Cu
#define DWC2_GHWCFG4            0x050u
#define DWC2_DIEPTXF(n)         (0x104u + 4u * ((n) - 1u))

/* DWC2 Device Registers */
#define DWC2_DCFG               0x800u
#define DWC2_DCTL               0x804u
#define DWC2_DSTS               0x808u
#define DWC2_DIEPMSK            0x810u
#define DWC2_DOEPMSK            0x814u
#define DWC2_DAINT              0x818u
#define DWC2_DAINTMSK           0x81Cu

#define DWC2_DIEPCTL(n)         (0x900u + 0x20u * (n))
#define DWC2_DIEPINT(n)         (0x908u + 0x20u * (n))
#define DWC2_DIEPTSIZ(n)        (0x910u + 0x20u * (n))
#define DWC2_DTXFSTS(n)         (0x918u + 0x20u * (n))

#define DWC2_DOEPCTL(n)         (0xB00u + 0x20u * (n))
#define DWC2_DOEPINT(n)         (0xB08u + 0x20u * (n))
#define DWC2_DOEPTSIZ(n)        (0xB10u + 0x20u * (n))

#define DWC2_EP_FIFO(n)         (0x1000u + 0x1000u * (n))

/* Register bits */
#define GUSBCFG_FORCE_HST       (1u << 29)
#define GUSBCFG_FORCE_DEV       (1u << 30)

#define GRSTCTL_CSFTRST         (1u << 0)
#define GRSTCTL_RXFFLSH         (1u << 4)
#define GRSTCTL_TXFFLSH         (1u << 5)
#define GRSTCTL_TXFNUM_ALL      (0x10u << 6)
#define GRSTCTL_AHBIDLE         (1u << 31)

#define GINTSTS_RXFLVL          (1u << 4)
#define GINTSTS_ERLYSUSP        (1u << 10)
#define GINTSTS_USBSUSP         (1u << 11)
#define GINTSTS_USBRST          (1u << 12)
#define GINTSTS_ENUMDONE        (1u << 13)
#define GINTSTS_IEPINT          (1u << 18)
#define GINTSTS_OEPINT          (1u << 19)
#define GINTSTS_WKUPINT         (1u << 31)

#define DCTL_SFTDISCON          (1u << 1)

#define EPCTL_USBACTEP          (1u << 15)
#define EPCTL_EPTYPE_BULK       (2u << 18)
#define EPCTL_STALL             (1u << 21)
#define EPCTL_CNAK              (1u << 26)
#define EPCTL_SNAK              (1u << 27)
#define EPCTL_SETD0PID          (1u << 28)
#define EPCTL_EPDIS             (1u << 30)
#define EPCTL_EPENA             (1u << 31)

#define DIEPINT_XFERCOMPL       (1u << 0)

struct ublk_req_wire {
	uint32_t magic;
	uint32_t op;
	uint64_t lba;
	uint32_t nbytes;
	uint32_t reserved;
} __attribute__((packed));

struct ublk_info_wire {
	uint32_t magic;
	uint32_t blksize;
	uint64_t nblks;
} __attribute__((packed));

struct ublk_sync_req {
	uint64_t offset;
	void *dst;
	size_t len;
	int error;
	boolean_t done;
};

static LCK_GRP_DECLARE(ublk_lck_grp, "hakios-ublk");
static lck_mtx_t ublk_lock;

static vm_offset_t dwc2_base = 0;
static volatile boolean_t usb_configured = false;
static volatile boolean_t usb_reset_seen = false;
static uint32_t usb_generation = 0;
static boolean_t ded_fifo = true;
static struct ublk_req_wire ep0_req;
static volatile boolean_t ep0_req_ready = false;

static uint8_t setup_pkt[8];
static boolean_t setup_ready = false;

static uint8_t *rx_buf = NULL;
static uint32_t rx_want = 0;
static uint32_t rx_got = 0;

static uint64_t ublk_capacity = 0;
static volatile boolean_t ublk_ready = false;
static int ublk_bmajor = -1;
static int ublk_cmajor = -1;

static buf_t bp_ring[UBLK_RING_CAP];
static uint32_t bp_head = 0;
static uint32_t bp_tail = 0;
static struct ublk_sync_req *pending_sync = NULL;
static int ublk_wakeup_token = 0;

static const uint8_t dev_desc[18] = {
	18, 1,                  /* bLength, bDescriptorType (Device) */
	0x00, 0x02,             /* bcdUSB 2.00 */
	0xFF, 0x00, 0x00,       /* Vendor-specific */
	64,                     /* bMaxPacketSize0 */
	0x09, 0x12,             /* idVendor 0x1209 */
	0x80, 0x75,             /* idProduct 0x7580 */
	0x00, 0x01,             /* bcdDevice 1.00 */
	1, 2, 0,                /* iManufacturer, iProduct, iSerialNumber */
	1                       /* bNumConfigurations */
};

static char dt_probe_buf[8192];
static uint32_t dt_probe_len;
static vm_offset_t gpio_base;
static uint8_t gpio_snap[256];
static boolean_t gpio_snap_init;
static vm_offset_t aop_gpio_base;
static int32_t btn_hold_pin = -1, btn_volup_pin = -1, btn_voldown_pin = -1;
static uint8_t btn_init_state[3];
static uint8_t btn_cur_state[3];
static boolean_t btn_inited;

static const uint8_t cfg_desc[32] = {
	/* Configuration Descriptor */
	9, 2, 32, 0, 1, 1, 0, 0x80, 250,
	/* Interface Descriptor */
	9, 4, 0, 0, 2, 0xFF, 0x00, 0x00, 0,
	/* Endpoint 1 IN (Bulk, MPS 512) */
	7, 5, 0x81, 0x02, 0x00, 0x02, 0,
	/* Endpoint 2 OUT (Bulk, MPS 512) */
	7, 5, 0x02, 0x02, 0x00, 0x02, 0
};

static const uint8_t dev_qual_desc[10] = {
	10, 6, 0x00, 0x02, 0xFF, 0x00, 0x00, 64, 1, 0
};

static const uint8_t str0_desc[4] = { 4, 3, 0x09, 0x04 };
static const uint8_t str1_desc[14] = { 14, 3, 'H', 0, 'a', 0, 'k', 0, 'i', 0, 'O', 0, 'S', 0 };
static const uint8_t str2_desc[10] = { 10, 3, 'U', 0, 'B', 0, 'L', 0, 'K', 0 };

static inline uint32_t
dwc2_rd(uint32_t off)
{
	return rd(dwc2_base + off);
}

static inline void
dwc2_wr(uint32_t off, uint32_t val)
{
	wr(dwc2_base + off, val);
}

static void
dwc2_flush_fifos(void)
{
	int t;

	dwc2_wr(DWC2_GRSTCTL, GRSTCTL_TXFFLSH | GRSTCTL_TXFNUM_ALL);
	for (t = 0; t < 10000; t++) {
		if ((dwc2_rd(DWC2_GRSTCTL) & GRSTCTL_TXFFLSH) == 0) {
			break;
		}
		delay(1);
	}
	dwc2_wr(DWC2_GRSTCTL, GRSTCTL_RXFFLSH);
	for (t = 0; t < 10000; t++) {
		if ((dwc2_rd(DWC2_GRSTCTL) & GRSTCTL_RXFFLSH) == 0) {
			break;
		}
		delay(1);
	}
}

static void
dwc2_arm_ep0_out(void)
{
	dwc2_wr(DWC2_DOEPTSIZ(0), (3u << 29) | (1u << 19) | 64u);
	dwc2_wr(DWC2_DOEPCTL(0), EPCTL_EPENA | EPCTL_CNAK);
}

static void
dwc2_write_fifo(uint32_t ep, const void *src, uint32_t len)
{
	const uint8_t *p = (const uint8_t *)src;
	uint32_t words = (len + 3u) / 4u;
	uint32_t i;

	for (i = 0; i < words; i++) {
		uint32_t w = 0;
		uint32_t rem = len - i * 4u;
		uint32_t copy = rem < 4u ? rem : 4u;
		uint32_t t;

		uint32_t sts_reg = ded_fifo ? DWC2_DTXFSTS(ep) : 0x02Cu;
		uint32_t fifo_ep = ded_fifo ? ep : 0u;

		for (t = 0; t < 100000; t++) {
			if ((dwc2_rd(sts_reg) & 0xFFFFu) >= 1u) {
				break;
			}
			delay(1);
		}
		memcpy(&w, p + i * 4u, copy);
		dwc2_wr(DWC2_EP_FIFO(fifo_ep), w);
	}
}

static void
dwc2_read_fifo_bytes(void *dst, uint32_t len, uint32_t cap)
{
	uint8_t *p = (uint8_t *)dst;
	uint32_t words = (len + 3u) / 4u;
	uint32_t off = 0;
	uint32_t i;

	for (i = 0; i < words; i++) {
		uint32_t w = dwc2_rd(DWC2_EP_FIFO(0));
		uint32_t rem = len - off;
		uint32_t copy = rem < 4u ? rem : 4u;

		if (p != NULL && off < cap) {
			uint32_t room = cap - off;
			memcpy(p + off, &w, copy < room ? copy : room);
		}
		off += copy;
	}
}

static void
dwc2_abort_ep0_in(void)
{
	uint32_t t;

	if (dwc2_rd(DWC2_DIEPCTL(0)) & EPCTL_EPENA) {
		dwc2_wr(DWC2_DIEPCTL(0), EPCTL_EPDIS | EPCTL_SNAK);
		for (t = 0; t < 10000; t++) {
			if ((dwc2_rd(DWC2_DIEPCTL(0)) & EPCTL_EPENA) == 0) {
				break;
			}
			delay(1);
		}
	}
	dwc2_wr(DWC2_GRSTCTL, GRSTCTL_TXFFLSH);
	for (t = 0; t < 10000; t++) {
		if ((dwc2_rd(DWC2_GRSTCTL) & GRSTCTL_TXFFLSH) == 0) {
			break;
		}
		delay(1);
	}
	dwc2_wr(DWC2_DIEPINT(0), 0xFFFFFFFFu);
}

static void
dwc2_ep0_send(const void *data, uint32_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t off = 0;

	do {
		uint32_t chunk = len - off;
		uint32_t t;
		boolean_t done = false;

		if (chunk > 64u) {
			chunk = 64u;
		}
		for (t = 0; t < 50000; t++) {
			if ((dwc2_rd(DWC2_DIEPCTL(0)) & EPCTL_EPENA) == 0) {
				break;
			}
			delay(1);
		}
		if (dwc2_rd(DWC2_DIEPCTL(0)) & EPCTL_EPENA) {
			dwc2_abort_ep0_in();
		}
		dwc2_wr(DWC2_DIEPINT(0), 0xFFFFFFFFu);
		dwc2_wr(DWC2_DIEPTSIZ(0), (1u << 19) | chunk);
		dwc2_wr(DWC2_DIEPCTL(0), (dwc2_rd(DWC2_DIEPCTL(0)) & ~EPCTL_STALL) |
		    EPCTL_EPENA | EPCTL_CNAK);
		if (chunk > 0) {
			dwc2_write_fifo(0, p + off, chunk);
		}
		for (t = 0; t < 200000; t++) {
			if (dwc2_rd(DWC2_DIEPINT(0)) & DIEPINT_XFERCOMPL) {
				dwc2_wr(DWC2_DIEPINT(0), DIEPINT_XFERCOMPL);
				done = true;
				break;
			}
			if (dwc2_rd(DWC2_GINTSTS) & GINTSTS_USBRST) {
				return;
			}
			delay(1);
		}
		if (!done) {
			dwc2_abort_ep0_in();
			return;
		}
		off += chunk;
	} while (off < len);
}

static void
dwc2_handle_setup(void)
{
	uint8_t bmReq = setup_pkt[0];
	uint8_t bReq = setup_pkt[1];
	uint16_t wVal = (uint16_t)setup_pkt[2] | ((uint16_t)setup_pkt[3] << 8);
	uint16_t wIdx = (uint16_t)setup_pkt[4] | ((uint16_t)setup_pkt[5] << 8);
	uint16_t wLen = (uint16_t)setup_pkt[6] | ((uint16_t)setup_pkt[7] << 8);
	uint8_t status[2] = { 0, 0 };

	(void)wIdx;
	if (bmReq == 0x80u && bReq == 0x06u) {
		const uint8_t *desc = NULL;
		uint32_t dlen = 0;

		switch (wVal) {
		case 0x0100u:
			desc = dev_desc;
			dlen = sizeof(dev_desc);
			break;
		case 0x0200u:
			desc = cfg_desc;
			dlen = sizeof(cfg_desc);
			break;
		case 0x0600u:
			desc = dev_qual_desc;
			dlen = sizeof(dev_qual_desc);
			break;
		case 0x0300u:
			desc = str0_desc;
			dlen = sizeof(str0_desc);
			break;
		case 0x0301u:
			desc = str1_desc;
			dlen = sizeof(str1_desc);
			break;
		case 0x0302u:
			desc = str2_desc;
			dlen = sizeof(str2_desc);
			break;
		default:
			break;
		}
		if (desc != NULL) {
			dwc2_ep0_send(desc, dlen < wLen ? dlen : wLen);
			dwc2_arm_ep0_out();
			return;
		}
	} else if (bmReq == 0x00u && bReq == 0x05u) {
		dwc2_wr(DWC2_DCFG, (dwc2_rd(DWC2_DCFG) & ~(0x7Fu << 4)) |
		    (((uint32_t)(wVal & 0x7Fu)) << 4));
		dwc2_ep0_send(NULL, 0);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0x00u && bReq == 0x09u) {
		uint32_t txf = ded_fifo ? (1u << 22) : 0u;
		dwc2_wr(DWC2_DIEPCTL(1), 512u | EPCTL_USBACTEP | EPCTL_EPTYPE_BULK |
		    txf | EPCTL_SETD0PID | EPCTL_SNAK);
		dwc2_wr(DWC2_DOEPCTL(2), 512u | EPCTL_USBACTEP | EPCTL_EPTYPE_BULK |
		    EPCTL_SETD0PID | EPCTL_CNAK);
		usb_configured = (wVal != 0);
		dwc2_ep0_send(NULL, 0);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0xC0u && bReq == 0x55u) {
		uint32_t dbg[12] = {
			dwc2_rd(DWC2_GSNPSID),
			dwc2_rd(DWC2_GHWCFG2),
			dwc2_rd(DWC2_GHWCFG3),
			dwc2_rd(DWC2_GHWCFG4),
			dwc2_rd(DWC2_DIEPCTL(1)),
			dwc2_rd(DWC2_DIEPINT(1)),
			dwc2_rd(DWC2_DTXFSTS(1)),
			dwc2_rd(DWC2_GINTSTS),
			dwc2_rd(0x044u), /* GHWCFG1 */
			dwc2_rd(DWC2_DSTS),
			dwc2_rd(DWC2_DIEPTSIZ(1)),
			dwc2_rd(DWC2_DOEPCTL(2))
		};
		dwc2_ep0_send(dbg, wLen < sizeof(dbg) ? wLen : sizeof(dbg));
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0xC0u && bReq == 0x56u) {
		struct ublk_req_wire zero_req = { 0 };
		const void *src = ep0_req_ready ? (const void *)&ep0_req : (const void *)&zero_req;
		uint32_t sz = sizeof(ep0_req);

		ep0_req_ready = false;
		dwc2_ep0_send(src, wLen < sz ? wLen : sz);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0xC0u && bReq == 0x57u) {
		extern uint32_t ublk_log_drain(uint8_t *dst, uint32_t max_len);
		static uint8_t log_chunk[512];
		uint32_t want = wLen < sizeof(log_chunk) ? wLen : (uint32_t)sizeof(log_chunk);
		uint32_t got = ublk_log_drain(log_chunk, want);

		dwc2_ep0_send(log_chunk, got);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0xC0u && bReq == 0x5Cu) {
		uint32_t off = wVal;
		uint32_t avail = (off < dt_probe_len) ? (dt_probe_len - off) : 0;
		uint32_t send = (wLen < avail) ? wLen : avail;

		dwc2_ep0_send(send ? (const void *)(dt_probe_buf + off) : NULL, send);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0x40u && bReq == 0x58u) {
		hakios_touch_post(HAKIOS_TOUCH_DOWN, 0, wVal, wIdx);
		dwc2_ep0_send(NULL, 0);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0x40u && bReq == 0x59u) {
		hakios_touch_post(HAKIOS_TOUCH_MOVE, 0, wVal, wIdx);
		dwc2_ep0_send(NULL, 0);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0x40u && bReq == 0x5Au) {
		hakios_touch_post(HAKIOS_TOUCH_UP, 0, wVal, wIdx);
		dwc2_ep0_send(NULL, 0);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0x40u && bReq == 0x5Bu) {
		hakios_touch_post(wIdx ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, wVal, 0, 0);
		dwc2_ep0_send(NULL, 0);
		dwc2_arm_ep0_out();
		return;
	} else if ((bmReq & 0x80u) != 0 && bReq == 0x00u) {
		dwc2_ep0_send(status, wLen < 2u ? wLen : 2u);
		dwc2_arm_ep0_out();
		return;
	} else if (bmReq == 0x02u && bReq == 0x01u && wVal == 0x0000u) {
		if (wIdx == 0x81u) {
			dwc2_wr(DWC2_DIEPCTL(1), (dwc2_rd(DWC2_DIEPCTL(1)) & ~EPCTL_STALL) |
			    EPCTL_SETD0PID);
		} else if (wIdx == 0x02u) {
			dwc2_wr(DWC2_DOEPCTL(2), (dwc2_rd(DWC2_DOEPCTL(2)) & ~EPCTL_STALL) |
			    EPCTL_SETD0PID | EPCTL_CNAK);
		}
		dwc2_ep0_send(NULL, 0);
		dwc2_arm_ep0_out();
		return;
	}

	dwc2_wr(DWC2_DIEPCTL(0), dwc2_rd(DWC2_DIEPCTL(0)) | EPCTL_STALL);
	dwc2_wr(DWC2_DOEPCTL(0), dwc2_rd(DWC2_DOEPCTL(0)) | EPCTL_STALL);
	dwc2_arm_ep0_out();
}

static void
dwc2_poll_events(void)
{
	uint32_t gint = dwc2_rd(DWC2_GINTSTS);

	if (gint & (GINTSTS_ERLYSUSP | GINTSTS_USBSUSP | GINTSTS_WKUPINT)) {
		uint32_t clr = gint & (GINTSTS_ERLYSUSP | GINTSTS_USBSUSP | GINTSTS_WKUPINT);
		dwc2_wr(DWC2_GINTSTS, clr);
		if (gint & GINTSTS_USBSUSP) {
			printf("ublk: usb suspend gint=0x%08x dsts=0x%08x\n",
			    gint, dwc2_rd(DWC2_DSTS));
		}
	}

	if (gint & GINTSTS_USBRST) {
		dwc2_wr(DWC2_GINTSTS, GINTSTS_USBRST);
		printf("ublk: usb reset gen=%u\n", usb_generation + 1);
		usb_configured = false;
		usb_reset_seen = true;
		usb_generation++;
		setup_ready = false;
		ep0_req_ready = false;
		rx_buf = NULL;
		rx_want = 0;
		rx_got = 0;
		dwc2_wr(DWC2_DCFG, dwc2_rd(DWC2_DCFG) & ~(0x7Fu << 4));
		dwc2_wr(DWC2_DOEPCTL(0), EPCTL_SNAK);
		dwc2_wr(DWC2_DOEPCTL(2), EPCTL_SNAK);
		dwc2_flush_fifos();
		dwc2_arm_ep0_out();
	}

	if (gint & GINTSTS_ENUMDONE) {
		dwc2_wr(DWC2_GINTSTS, GINTSTS_ENUMDONE);
		dwc2_wr(DWC2_DIEPCTL(0), dwc2_rd(DWC2_DIEPCTL(0)) & ~0x3u);
		dwc2_arm_ep0_out();
	}

	while (dwc2_rd(DWC2_GINTSTS) & GINTSTS_RXFLVL) {
		uint32_t st = dwc2_rd(DWC2_GRXSTSP);
		uint32_t ep = st & 0xFu;
		uint32_t bcnt = (st >> 4) & 0x7FFu;
		uint32_t pktsts = (st >> 17) & 0xFu;

		if (pktsts == 6u && ep == 0u) {
			dwc2_read_fifo_bytes(setup_pkt, bcnt, sizeof(setup_pkt));
			setup_ready = (bcnt == 8u);
		} else if (pktsts == 2u) {
			if (ep == 2u && rx_buf != NULL && rx_got < rx_want) {
				uint32_t room = rx_want - rx_got;
				dwc2_read_fifo_bytes(rx_buf + rx_got, bcnt, room);
				rx_got += (bcnt < room) ? bcnt : room;
			} else if (bcnt > 0) {
				dwc2_read_fifo_bytes(NULL, bcnt, 0);
			}
		} else if (pktsts == 4u && ep == 0u) {
			dwc2_wr(DWC2_DOEPINT(0), (1u << 3));
			if (setup_ready) {
				setup_ready = false;
				dwc2_handle_setup();
			}
		} else if (pktsts == 3u && ep == 0u) {
			dwc2_arm_ep0_out();
		}
	}

	if (setup_ready && (dwc2_rd(DWC2_DOEPINT(0)) & (1u << 3))) {
		dwc2_wr(DWC2_DOEPINT(0), (1u << 3));
		setup_ready = false;
		dwc2_handle_setup();
	}
}

static boolean_t
dwc2_hw_init(void)
{
	DTEntry complex_entry = NULL, dev_entry = NULL;
	void const *prop = NULL;
	unsigned int prop_size = 0;
	uint64_t complex_off = 0, dev_off = 0, dev_sz = 0, phys = 0;
	uint32_t saved_gusbcfg = 0, dfifo_depth = 0;
	int t;

	if (SecureDTLookupEntry(NULL, "/arm-io/usb-complex", &complex_entry) != kSuccess ||
	    SecureDTGetProperty(complex_entry, "reg", &prop, &prop_size) != kSuccess ||
	    prop_size < 2 * sizeof(uint64_t)) {
		printf("ublk: no /arm-io/usb-complex reg in DT\n");
		return false;
	}
	complex_off = ((const uint64_t *)prop)[0];

	if (SecureDTLookupEntry(NULL, "/arm-io/usb-complex/usb-device", &dev_entry) != kSuccess ||
	    SecureDTGetProperty(dev_entry, "reg", &prop, &prop_size) != kSuccess ||
	    prop_size < 2 * sizeof(uint64_t)) {
		printf("ublk: no /arm-io/usb-complex/usb-device reg in DT\n");
		return false;
	}
	dev_off = ((const uint64_t *)prop)[0];
	dev_sz = ((const uint64_t *)prop)[1];
	phys = pe_arm_get_soc_base_phys() + complex_off + dev_off;

	dwc2_base = ml_io_map((vm_offset_t)phys, (vm_size_t)dev_sz);
	if (dwc2_base == 0) {
		printf("ublk: ml_io_map(0x%llx) failed\n", phys);
		return false;
	}

	saved_gusbcfg = dwc2_rd(DWC2_GUSBCFG);
	dfifo_depth = dwc2_rd(DWC2_GHWCFG3) >> 16;
	printf("ublk: DWC2 @ 0x%llx GSNPSID=0x%08x GUSBCFG=0x%08x DFIFO=%u\n",
	    phys, dwc2_rd(DWC2_GSNPSID), saved_gusbcfg, dfifo_depth);

	dwc2_wr(DWC2_DCTL, dwc2_rd(DWC2_DCTL) | DCTL_SFTDISCON);
	IOSleep(25);

	dwc2_wr(DWC2_GRSTCTL, GRSTCTL_CSFTRST);
	for (t = 0; t < 100000; t++) {
		if ((dwc2_rd(DWC2_GRSTCTL) & GRSTCTL_CSFTRST) == 0 &&
		    (dwc2_rd(DWC2_GRSTCTL) & GRSTCTL_AHBIDLE) != 0) {
			break;
		}
		delay(1);
	}

	dwc2_wr(DWC2_GUSBCFG, (saved_gusbcfg & ~GUSBCFG_FORCE_HST) | GUSBCFG_FORCE_DEV);
	IOSleep(25);

	dwc2_wr(DWC2_GAHBCFG, 0);
	dwc2_wr(DWC2_DCFG, 0);
	dwc2_wr(DWC2_GINTMSK, 0);
	dwc2_wr(DWC2_DIEPMSK, 0);
	dwc2_wr(DWC2_DOEPMSK, 0);
	dwc2_wr(DWC2_DAINTMSK, 0);

	ded_fifo = ((dwc2_rd(DWC2_GHWCFG4) >> 25) & 1u) != 0;
	dwc2_wr(DWC2_GRXFSIZ, 512u);
	if (ded_fifo) {
		dwc2_wr(DWC2_GNPTXFSIZ, (256u << 16) | 512u);
		dwc2_wr(DWC2_DIEPTXF(1), (512u << 16) | 768u);
	} else {
		dwc2_wr(DWC2_GNPTXFSIZ, (512u << 16) | 512u);
	}
	dwc2_flush_fifos();

	dwc2_wr(DWC2_GINTSTS, 0xFFFFFFFFu);
	dwc2_arm_ep0_out();
	dwc2_wr(DWC2_DCTL, dwc2_rd(DWC2_DCTL) & ~DCTL_SFTDISCON);
	return true;
}

static int
dwc2_send_req_wait_out(const struct ublk_req_wire *req, void *out_buf, uint32_t out_len)
{
	uint32_t pktcnt = out_len == 0 ? 1u : (out_len + 511u) / 512u;
	uint32_t gen = usb_generation;
	uint32_t t;

	/* Arm EP2 OUT before advertising the request over EP0 */
	rx_buf = (uint8_t *)out_buf;
	rx_want = out_len;
	rx_got = 0;

	dwc2_wr(DWC2_DOEPINT(2), 0xFFFFFFFFu);
	dwc2_wr(DWC2_DOEPTSIZ(2), (pktcnt << 19) | out_len);
	dwc2_wr(DWC2_DOEPCTL(2), (dwc2_rd(DWC2_DOEPCTL(2)) & ~EPCTL_STALL) |
	    EPCTL_EPENA | EPCTL_CNAK);

	ep0_req = *req;
	__asm__ volatile ("dmb ishst" ::: "memory");
	ep0_req_ready = true;

	for (t = 0; t < 5000000; t++) {
		dwc2_poll_events();
		if (rx_got >= out_len) {
			rx_buf = NULL;
			return 0;
		}
		if (!usb_configured || usb_generation != gen) {
			ep0_req_ready = false;
			rx_buf = NULL;
			return EIO;
		}
		delay(1);
	}
	ep0_req_ready = false;
	rx_buf = NULL;
	return EIO;
}

static int
ublk_usb_probe_info(void)
{
	struct ublk_req_wire req = {
		.magic = UBLK_MAGIC,
		.op = UBLK_OP_INFO,
		.lba = 0,
		.nbytes = 0,
		.reserved = 0
	};
	struct ublk_info_wire info;

	if (dwc2_send_req_wait_out(&req, &info, sizeof(info)) != 0) {
		return EIO;
	}
	if (info.magic != UBLK_MAGIC || info.blksize != UBLK_SECTOR_SIZE || info.nblks == 0) {
		return EINVAL;
	}
	ublk_capacity = info.nblks;
	return 0;
}

static int
ublk_usb_read_range(uint64_t offset, void *dst, size_t len)
{
	uint8_t *p = (uint8_t *)dst;
	size_t done = 0;

	while (done < len) {
		size_t chunk = len - done;
		struct ublk_req_wire req;
		int err = EIO;

		if (chunk > UBLK_MAX_XFER) {
			chunk = UBLK_MAX_XFER;
		}
		req.magic = UBLK_MAGIC;
		req.op = UBLK_OP_READ;
		req.lba = (offset + done) / UBLK_SECTOR_SIZE;
		req.nbytes = (uint32_t)chunk;
		req.reserved = 0;

		for (uint32_t attempt = 0; attempt < 4; attempt++) {
			for (uint32_t wait_ms = 0; !usb_configured && wait_ms < 5000; wait_ms++) {
				dwc2_poll_events();
				IOSleep(1);
			}
			if (usb_configured &&
			    dwc2_send_req_wait_out(&req, p + done, (uint32_t)chunk) == 0) {
				err = 0;
				break;
			}
			printf("ublk: retry read lba=%llu try=%u usb=%d gen=%u\n",
			    (unsigned long long)req.lba, attempt + 1u,
			    (int)usb_configured, usb_generation);
			IOSleep(10);
		}
		if (err != 0) {
			return err;
		}
		done += chunk;
	}
	return 0;
}

static void
ublk_service_bp(buf_t bp)
{
	uint64_t offset;
	size_t len;
	caddr_t vaddr = NULL;
	int error = 0;

	if (!(buf_flags(bp) & B_READ)) {
		buf_seterror(bp, EROFS);
		buf_biodone(bp);
		return;
	}
	if (buf_blkno(bp) < 0 || (uint64_t)buf_blkno(bp) > UINT64_MAX / UBLK_SECTOR_SIZE) {
		buf_seterror(bp, EINVAL);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	offset = (uint64_t)buf_blkno(bp) * UBLK_SECTOR_SIZE;
	len = buf_count(bp);
	if (offset >= ublk_capacity * UBLK_SECTOR_SIZE) {
		buf_seterror(bp, offset == ublk_capacity * UBLK_SECTOR_SIZE ? 0 : EINVAL);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	if (offset + len > ublk_capacity * UBLK_SECTOR_SIZE) {
		len = (size_t)(ublk_capacity * UBLK_SECTOR_SIZE - offset);
	}
	if (buf_map(bp, &vaddr) != 0 || vaddr == NULL) {
		buf_seterror(bp, EIO);
		buf_setresid(bp, buf_count(bp));
		buf_biodone(bp);
		return;
	}
	error = ublk_usb_read_range(offset, vaddr, len);
	buf_unmap(bp);
	buf_setresid(bp, (uint32_t)(buf_count(bp) - (error == 0 ? len : 0)));
	if (error != 0) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static void
ublk_thread(__unused void *arg, __unused wait_result_t wr_res)
{
	thread_set_thread_name(current_thread(), "hakios_ublk");

	for (uint32_t loop_cnt = 0; ; loop_cnt++) {
		buf_t bp = NULL;
		struct ublk_sync_req *sreq = NULL;

		dwc2_poll_events();

		if (aop_gpio_base != 0 && (loop_cnt % 2048u) == 0u) {
			for (uint32_t p = 0; p < 128u; p++) {
				uint32_t v = *(volatile uint32_t *)(aop_gpio_base + p * 4u);
				uint8_t b = (uint8_t)(v & 1u);
				if (!gpio_snap_init) {
					gpio_snap[p] = b;
				} else if (gpio_snap[p] != b) {
					gpio_snap[p] = b;
					printf("aop-gpio-chg: pin=%u bit=%u val=0x%08x\n", p, b, v);
				}
			}
			gpio_snap_init = true;
		}

		if (usb_configured && ublk_capacity == 0) {
			if (ublk_usb_probe_info() == 0) {
				ublk_ready = true;
				wakeup(&ublk_ready);
			}
		}

		lck_mtx_lock(&ublk_lock);
		if (pending_sync != NULL) {
			sreq = pending_sync;
			pending_sync = NULL;
			wakeup(&ublk_wakeup_token);
		} else if (bp_head != bp_tail) {
			bp = bp_ring[bp_head];
			bp_head = (bp_head + 1u) % UBLK_RING_CAP;
		}
		lck_mtx_unlock(&ublk_lock);

		if (sreq != NULL) {
			sreq->error = ublk_usb_read_range(sreq->offset, sreq->dst, sreq->len);
			lck_mtx_lock(&ublk_lock);
			sreq->done = true;
			wakeup(sreq);
			lck_mtx_unlock(&ublk_lock);
			continue;
		}
		if (bp != NULL) {
			ublk_service_bp(bp);
			continue;
		}

		IOSleep(1);
	}
}

static int
ublk_dev_open(__unused dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	if (!ublk_ready) {
		return ENXIO;
	}
	if (flags & FWRITE) {
		return EROFS;
	}
	return 0;
}

static int
ublk_dev_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static void
ublk_dev_strategy(buf_t bp)
{
	uint32_t next;

	if (!ublk_ready) {
		buf_seterror(bp, ENXIO);
		buf_biodone(bp);
		return;
	}
	lck_mtx_lock(&ublk_lock);
	next = (bp_tail + 1u) % UBLK_RING_CAP;
	if (next == bp_head) {
		lck_mtx_unlock(&ublk_lock);
		buf_seterror(bp, EBUSY);
		buf_biodone(bp);
		return;
	}
	bp_ring[bp_tail] = bp;
	bp_tail = next;
	wakeup(&ublk_wakeup_token);
	lck_mtx_unlock(&ublk_lock);
}

static int
ublk_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag,
    __unused proc_t p)
{
	if (!ublk_ready) {
		return ENXIO;
	}
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = UBLK_SECTOR_SIZE;
		return 0;
	case DKIOCSETBLOCKSIZE:
		if (*(uint32_t *)data != UBLK_SECTOR_SIZE) {
			return EINVAL;
		}
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = ublk_capacity;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
		*(uint64_t *)data = UBLK_MAX_XFER / UBLK_SECTOR_SIZE;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
ublk_dev_size(__unused dev_t dev)
{
	return ublk_ready ? (int)UBLK_SECTOR_SIZE : -1;
}

static int
ublk_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	vm_offset_t bounce = 0;
	int error = 0;

	if (!ublk_ready) {
		return ENXIO;
	}
	if (uio_offset(uio) < 0 || uio_offset(uio) % UBLK_SECTOR_SIZE != 0 ||
	    uio_resid(uio) % UBLK_SECTOR_SIZE != 0) {
		return EINVAL;
	}
	if (kmem_alloc(kernel_map, &bounce, UBLK_MAX_XFER,
	    KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_FILE) != KERN_SUCCESS) {
		return ENOMEM;
	}
	while (uio_resid(uio) > 0 && error == 0) {
		uint64_t offset = (uint64_t)uio_offset(uio);
		uint64_t end = ublk_capacity * UBLK_SECTOR_SIZE;
		size_t chunk = (size_t)MIN((uint64_t)uio_resid(uio), (uint64_t)UBLK_MAX_XFER);
		struct ublk_sync_req sreq;

		if (offset >= end) {
			break;
		}
		chunk = (size_t)MIN((uint64_t)chunk, end - offset);
		sreq.offset = offset;
		sreq.dst = (void *)bounce;
		sreq.len = chunk;
		sreq.error = 0;
		sreq.done = false;

		lck_mtx_lock(&ublk_lock);
		while (pending_sync != NULL) {
			msleep(&ublk_wakeup_token, &ublk_lock, PRIBIO, "ublk_q", NULL);
		}
		pending_sync = &sreq;
		while (!sreq.done) {
			msleep(&sreq, &ublk_lock, PRIBIO, "ublk_rd", NULL);
		}
		lck_mtx_unlock(&ublk_lock);

		error = sreq.error;
		if (error == 0) {
			error = uiomove((caddr_t)bounce, (int)chunk, uio);
		}
	}
	kmem_free(kernel_map, bounce, UBLK_MAX_XFER);
	return error;
}

static const struct bdevsw ublk_bdevsw = {
	.d_open     = ublk_dev_open,
	.d_close    = ublk_dev_close,
	.d_strategy = ublk_dev_strategy,
	.d_ioctl    = ublk_dev_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = ublk_dev_size,
	.d_type     = D_DISK,
};

static const struct cdevsw ublk_cdevsw = {
	.d_open       = ublk_dev_open,
	.d_close      = ublk_dev_close,
	.d_read       = ublk_dev_read,
	.d_write      = eno_rdwrt,
	.d_ioctl      = ublk_dev_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

void
hakios_ublk_init(void)
{
	char root_arg[32] = { 0 };
	uint32_t enabled = 0;
	thread_t th = THREAD_NULL;
	int wait_ms;

	if (!((PE_parse_boot_argn("ublk", &enabled, sizeof(enabled)) && enabled != 0) ||
	    (PE_parse_boot_argn("root_apfs", root_arg, sizeof(root_arg)) &&
	    strncmp(root_arg, "ublk0", sizeof(root_arg)) == 0))) {
		return;
	}

	lck_mtx_init(&ublk_lock, &ublk_lck_grp, LCK_ATTR_NULL);
	if (!dwc2_hw_init()) {
		return;
	}
	{
		static const char * const dt_paths[] = {
			"/buttons", "/arm-io/aop-gpio",
			"/arm-io/spi0", "/arm-io/spi1", "/arm-io/spi2", "/arm-io/spi3",
			"/arm-io/spi0/multi-touch", "/arm-io/spi1/multi-touch",
			"/arm-io/spi2/multi-touch", "/arm-io/spi3/multi-touch",
			"/arm-io/i2c0", "/arm-io/i2c1", "/arm-io/i2c2", "/arm-io/i2c3",
			"/arm-io/gpio", "/arm-io/aop", "/arm-io/pmgr"
		};
		uint32_t pos = 0;
		for (size_t i = 0; i < sizeof(dt_paths) / sizeof(dt_paths[0]) && pos + 128 < sizeof(dt_probe_buf); i++) {
			DTEntry ent = NULL;
			void const *prop = NULL;
			unsigned int psz = 0;
			if (SecureDTLookupEntry(NULL, dt_paths[i], &ent) != kSuccess || ent == NULL) {
				continue;
			}
			pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos, "%s", dt_paths[i]);
			if (SecureDTGetProperty(ent, "compatible", &prop, &psz) == kSuccess && prop && psz > 0) {
				pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos,
				    " compat=%.*s", (int)(psz > 64 ? 64 : psz), (const char *)prop);
			}
			if (SecureDTGetProperty(ent, "reg", &prop, &psz) == kSuccess && prop && psz >= 8) {
				const uint64_t *r = (const uint64_t *)prop;
				pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos,
				    " reg=[0x%llx,0x%llx]", (unsigned long long)r[0],
				    psz >= 16 ? (unsigned long long)r[1] : 0ULL);
				if (strcmp(dt_paths[i], "/arm-io/gpio") == 0 && psz >= 16) {
					gpio_base = ml_io_map((vm_offset_t)(pe_arm_get_soc_base_phys() + r[0]),
					    (vm_size_t)r[1]);
					if (gpio_base != 0) {
						pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos,
						    " gpio[33]=0x%x gpio[138]=0x%x",
						    *(volatile uint32_t *)(gpio_base + 33u * 4u),
						    *(volatile uint32_t *)(gpio_base + 138u * 4u));
					}
				} else if (strcmp(dt_paths[i], "/arm-io/aop-gpio") == 0 && psz >= 16) {
					aop_gpio_base = ml_io_map((vm_offset_t)(pe_arm_get_soc_base_phys() + r[0]),
					    (vm_size_t)r[1]);
					if (aop_gpio_base != 0) {
						pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos,
						    " aop[21]=0x%x",
						    *(volatile uint32_t *)(aop_gpio_base + 21u * 4u));
					}
				} else if (strcmp(dt_paths[i], "/arm-io/spi1") == 0 && psz >= 16) {
					vm_offset_t spi1 = ml_io_map((vm_offset_t)(pe_arm_get_soc_base_phys() + r[0]),
					    (vm_size_t)r[1]);
					if (spi1 != 0) {
						pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos,
						    " spi1=[0x%x,0x%x,0x%x,0x%x]",
						    *(volatile uint32_t *)(spi1 + 0x00u),
						    *(volatile uint32_t *)(spi1 + 0x04u),
						    *(volatile uint32_t *)(spi1 + 0x08u),
						    *(volatile uint32_t *)(spi1 + 0x0cu));
					}
				}
			}
			if (SecureDTGetProperty(ent, "interrupts", &prop, &psz) == kSuccess && prop && psz >= 4) {
				const uint32_t *ir = (const uint32_t *)prop;
				pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos, " irq=%u", ir[0]);
			}
			pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos, "\n");
			if (strcmp(dt_paths[i], "/buttons") == 0) {
				if (SecureDTGetProperty(ent, "function-button_hold", &prop, &psz) == kSuccess && prop && psz >= 12) {
					btn_hold_pin = (int32_t)(((const uint32_t *)prop)[2] & 0xffu);
				}
				if (SecureDTGetProperty(ent, "function-button_volup", &prop, &psz) == kSuccess && prop && psz >= 12) {
					btn_volup_pin = (int32_t)(((const uint32_t *)prop)[2] & 0xffu);
				}
				if (SecureDTGetProperty(ent, "function-button_voldown", &prop, &psz) == kSuccess && prop && psz >= 12) {
					btn_voldown_pin = (int32_t)(((const uint32_t *)prop)[2] & 0xffu);
				}
				pos += (uint32_t)snprintf(dt_probe_buf + pos, sizeof(dt_probe_buf) - pos,
				    "  buttons-pins: hold=%d volup=%d voldown=%d\n",
				    btn_hold_pin, btn_volup_pin, btn_voldown_pin);
			}
			if (strcmp(dt_paths[i], "/arm-io/spi1/multi-touch") == 0 ||
			    strcmp(dt_paths[i], "/buttons") == 0 ||
			    strcmp(dt_paths[i], "/arm-io/aop-gpio") == 0) {
				OpaqueDTPropertyIterator piter;
				char const *pname = NULL;
				if (SecureDTInitPropertyIterator(ent, &piter) == kSuccess) {
					while (SecureDTIterateProperties(&piter, &pname) == kSuccess &&
					    pname != NULL && pos + 96 < sizeof(dt_probe_buf)) {
						if (SecureDTGetProperty(ent, pname, &prop, &psz) == kSuccess && prop) {
							uint32_t v0 = psz >= 4 ? *(const uint32_t *)prop : 0;
							uint32_t v1 = psz >= 8 ? *((const uint32_t *)prop + 1) : 0;
							uint32_t v2 = psz >= 12 ? *((const uint32_t *)prop + 2) : 0;
							pos += (uint32_t)snprintf(dt_probe_buf + pos,
							    sizeof(dt_probe_buf) - pos,
							    "  .%s (%uB): 0x%x 0x%x 0x%x\n", pname, psz, v0, v1, v2);
						}
					}
				}
			}
		}
		dt_probe_len = pos;
	}
	{
		DTEntry root = NULL;
		if (SecureDTLookupEntry(NULL, "/", &root) == kSuccess && root != NULL) {
			/* Walk up to depth 4 using an explicit small stack (no recursion) */
			struct { DTEntry ent; int depth; } stk[4];
			OpaqueDTEntryIterator iters[4];
			int sp = 0;
			if (SecureDTInitEntryIterator(root, &iters[0]) == kSuccess) {
				stk[0].ent = root;
				stk[0].depth = 0;
				while (sp >= 0 && dt_probe_len + 192 < sizeof(dt_probe_buf)) {
					DTEntry child = NULL;
					if (SecureDTIterateEntries(&iters[sp], &child) != kSuccess || child == NULL) {
						sp--;
						continue;
					}
					void const *p = NULL;
					unsigned int ps = 0;
					const char *nm = "?";
					if (SecureDTGetProperty(child, "name", &p, &ps) == kSuccess && p && ps > 0) {
						nm = (const char *)p;
					}
					uint32_t ph = 0;
					if (SecureDTGetProperty(child, "AAPL,phandle", &p, &ps) == kSuccess && p && ps >= 4) {
						ph = *(const uint32_t *)p;
					}
					boolean_t match = (ph == 0x20u || ph == 0x26u || ph == 0x50u || ph == 0x70u ||
					    strncmp(nm, "cpu", 3) == 0 || strncmp(nm, "spmi", 4) == 0 ||
					    strncmp(nm, "smc-", 4) == 0 || strcmp(nm, "pmu") == 0);
					if (match) {
						dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
						    sizeof(dt_probe_buf) - dt_probe_len,
						    "walk[d%d]: %s ph=0x%x", stk[sp].depth, nm, ph);
						if (SecureDTGetProperty(child, "compatible", &p, &ps) == kSuccess && p && ps > 0) {
							dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
							    sizeof(dt_probe_buf) - dt_probe_len,
							    " compat=%.*s", (int)(ps > 40 ? 40 : ps), (const char *)p);
						}
						if (SecureDTGetProperty(child, "reg", &p, &ps) == kSuccess && p && ps >= 8) {
							const uint64_t *r = (const uint64_t *)p;
							dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
							    sizeof(dt_probe_buf) - dt_probe_len,
							    " reg=[0x%llx,0x%llx]", (unsigned long long)r[0],
							    ps >= 16 ? (unsigned long long)r[1] : 0ULL);
						} else if (SecureDTGetProperty(child, "reg", &p, &ps) == kSuccess && p && ps >= 4) {
							dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
							    sizeof(dt_probe_buf) - dt_probe_len,
							    " reg=0x%x", *(const uint32_t *)p);
						}
						if (SecureDTGetProperty(child, "cpu-impl-reg", &p, &ps) == kSuccess && p && ps >= 8) {
							const uint64_t *r = (const uint64_t *)p;
							dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
							    sizeof(dt_probe_buf) - dt_probe_len,
							    " impl=[0x%llx,0x%llx]", (unsigned long long)r[0],
							    ps >= 16 ? (unsigned long long)r[1] : 0ULL);
						}
						if (SecureDTGetProperty(child, "cpu-id", &p, &ps) == kSuccess && p && ps >= 4) {
							dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
							    sizeof(dt_probe_buf) - dt_probe_len,
							    " cpuid=%u", *(const uint32_t *)p);
						}
						if (SecureDTGetProperty(child, "cluster-type", &p, &ps) == kSuccess && p && ps >= 1) {
							dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
							    sizeof(dt_probe_buf) - dt_probe_len,
							    " ctype=%.*s", (int)(ps > 8 ? 8 : ps), (const char *)p);
						}
						if (SecureDTGetProperty(child, "state", &p, &ps) == kSuccess && p && ps >= 1) {
							dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
							    sizeof(dt_probe_buf) - dt_probe_len,
							    " st=%.*s", (int)(ps > 16 ? 16 : ps), (const char *)p);
						}
						dt_probe_len += (uint32_t)snprintf(dt_probe_buf + dt_probe_len,
						    sizeof(dt_probe_buf) - dt_probe_len, "\n");
					}
					if (sp + 1 < 4 && SecureDTInitEntryIterator(child, &iters[sp + 1]) == kSuccess) {
						sp++;
						stk[sp].ent = child;
						stk[sp].depth = stk[sp - 1].depth + 1;
					}
				}
			}
		}
	}
	if (kernel_thread_start(ublk_thread, NULL, &th) != KERN_SUCCESS) {
		printf("ublk: kernel_thread_start failed\n");
		return;
	}
	thread_deallocate(th);

	printf("ublk: waiting for Mac host block server (0x1209:0x7580)...\n");
	for (wait_ms = 0; wait_ms < 20000 && !ublk_ready; wait_ms += 50) {
		IOSleep(50);
	}
	if (!ublk_ready) {
		printf("ublk: timed out waiting for host (usb_configured=%d)\n", usb_configured);
		return;
	}

	ublk_bmajor = bdevsw_add(-1, &ublk_bdevsw);
	if (ublk_bmajor < 0) {
		printf("ublk: bdevsw_add failed\n");
		return;
	}
	ublk_cmajor = cdevsw_add_with_bdev(-1, &ublk_cdevsw, ublk_bmajor);
	if (ublk_cmajor < 0) {
		printf("ublk: cdevsw_add failed\n");
		return;
	}
	if (devfs_make_node(makedev(ublk_bmajor, 0), DEVFS_BLOCK, UID_ROOT,
	    GID_OPERATOR, 0600, "ublk0") == NULL ||
	    devfs_make_node(makedev(ublk_cmajor, 0), DEVFS_CHAR, UID_ROOT,
	    GID_OPERATOR, 0600, "rublk0") == NULL) {
		printf("ublk: devfs_make_node failed\n");
		return;
	}
	printf("ublk: /dev/ublk0 ready, %llu sectors of %u (%llu MB)\n",
	    ublk_capacity, UBLK_SECTOR_SIZE,
	    ublk_capacity * UBLK_SECTOR_SIZE / (1024ULL * 1024ULL));
}

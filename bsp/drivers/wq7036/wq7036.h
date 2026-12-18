/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wq7036.h — WQ7036AX companion-SoC driver shared definitions.
 *
 * The WQ7036AX (Wuqi) is the glasses' audio/power/BT SoC, tied to the V881
 * over one UART running the "RG" framed protocol plus the I2S0 TDM link.
 * This driver owns the UART (serdev) and exposes every WQ capability as a
 * standard Linux interface:
 *
 *   keys        -> input device      (wq_keys.c,  single/double/long judged here)
 *   white LED   -> leds class        (wq_led.c)
 *   record/play -> ASoC virtual codec(wq_codec.c, UART 0x0D gates PCM open/close)
 *   BT tunnel   -> /dev/wq_bt        (wq_chardev.c, payload-level JSON)
 *   OTA         -> /dev/wq_ota       (wq_chardev.c, frame-level relay)
 *
 * Wire protocol (authoritative: wq7036ax rg_proto_frame.c / rg_proto_def.h;
 * byte-verified on the bench 2026-10-24):
 *
 *   52 47 | CHK | FLAGS | SEQ | RSV | LEN le16 | SVC | CMD | PLEN le16 |
 *   payload[PLEN] | CRC16-CCITT-FALSE le16
 *
 *   CHK    = sum of header bytes 3..7, truncated to u8
 *   LEN    = 4 + PLEN (msg header + payload); ACK frames carry LEN=0 and a
 *            fixed 0xFFFF CRC — total frame size is always 8 + LEN + 2
 *   FLAGS  = type << 5 | need_ack(0x10); type REQ=1 RSP=2 IND=3 ACK=4
 *   CRC    = CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) over the LEN body
 */

#ifndef _WQ7036_H_
#define _WQ7036_H_

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/serdev.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

/* ---- link layer ---- */
#define WQ_SYNC0			0x52
#define WQ_SYNC1			0x47
#define WQ_HDR_SIZE			8
#define WQ_MSGHDR_SIZE			4
#define WQ_CRC_SIZE			2
#define WQ_MAX_PAYLOAD			512
#define WQ_MAX_FRAME			(WQ_HDR_SIZE + WQ_MSGHDR_SIZE + \
					 WQ_MAX_PAYLOAD + WQ_CRC_SIZE)

#define WQ_FRAME_REQ			1
#define WQ_FRAME_RSP			2
#define WQ_FRAME_IND			3
#define WQ_FRAME_ACK			4
#define WQ_FLAG_NEED_ACK		0x10

/* Retransmit budget must EXCEED the WQ's answer latency: this board's
 * companion takes ~540 ms per reply (rv64 bench 2026-11-09: retransmit
 * gave up at 3x200=600ms->complete(0xFE) while the reply landed at 536ms
 * - every request "timed out" with the answer on the wire; the WQ
 * dedups by seq so resends are harmless). 500ms x 6 = 3s budget, tuned
 * to the 3000ms HELLO wait. */
#define WQ_RETRAN_MS			500
#define WQ_RETRAN_MAX			6

/* ---- services ---- */
#define WQ_SVC_SYS			0x01
#define WQ_SVC_POWER			0x02
#define WQ_SVC_KEY			0x03	/* legacy, ignored by WQ */
#define WQ_SVC_BT			0x04
#define WQ_SVC_AUDIO_LEGACY		0x05
#define WQ_SVC_OTA_LEGACY		0x06
#define WQ_SVC_CTRL			0x10
#define WQ_SVC_REPLY			0x11
#define WQ_SVC_TUNNEL			0x12
#define WQ_SVC_OTA_DATA			0x13
#define WQ_SVC_EVENT			0x14
#define WQ_SVC_ANY			0xFF	/* handler wildcard */

/* SYS commands */
#define WQ_SYS_HELLO			0x01
#define WQ_SYS_POWER_OFF		0x04

/* CTRL commands */
#define WQ_CTRL_LED_CTL			0x01
#define WQ_CTRL_LED_GET			0x02
#define WQ_CTRL_VOLUME_SET		0x07
#define WQ_CTRL_VOLUME_GET		0x08
#define WQ_CTRL_AUDIO_ALGO_SET		0x09
#define WQ_CTRL_AUDIO_ALGO_GET		0x0A
#define WQ_CTRL_STATUS_QUERY		0x0B
#define WQ_CTRL_AUDIO_STREAM_CTL	0x0D
#define WQ_CTRL_AUDIO_ALGO_PARAM_SET	0x10	/* {param_id, flags, value:i16 LE} */
#define WQ_CTRL_CAP_QUERY		0x14	/* -> 30 B: proto, fw, caps, heap, fault, uptime, enc, audio, bt */
#define WQ_CTRL_OTA_ENTER		0x03	/* new-line OTA rides CTRL */
#define WQ_CTRL_OTA_QUERY		0x04
#define WQ_CTRL_OTA_COMMIT		0x05
#define WQ_CTRL_OTA_ABORT		0x06
#define WQ_CTRL_EXT_MODULE_QUERY	0x0F	/* -> {count, slot_id, status, flags} x2 */
#define WQ_CTRL_EXT_MODULE_POWER_SET	0x15	/* {slot_id, action} -> {slot_id, status, flags} */

/* EVENT commands (SVC 0x14) */
#define WQ_EVENT_KEY			0x01
#define WQ_EVENT_SYSTEM			0x02
#define WQ_SYS_EVT_BT			2	/* SYSTEM_EVENT data[0]=connected */
#define WQ_SYS_EVT_MODULE		5	/* data = {slot_id, status, flags} */
#define WQ_SYS_EVT_AUDIO		6	/* data = {source, state} (phone music vs V881 playback) */

/* ---- REPLY results (rg_err_t) ---- */
#define WQ_OK				0x00
#define WQ_ERR_PARAM			0x01
#define WQ_ERR_NOT_SUPPORT		0x02
#define WQ_ERR_BUSY			0x03
#define WQ_ERR_TIMEOUT			0x04
#define WQ_ERR_STATE			0x05
#define WQ_ERR_NOMEM			0x06
#define WQ_ERR_IO			0x07
#define WQ_ERR_UNKNOWN			0x7F

/* ---- audio stream ctl payload (0x0D, 8 bytes) ---- */
#define WQ_AUD_ACTION_OPEN		1
#define WQ_AUD_ACTION_CLOSE		2
#define WQ_AUD_MODE_PLAYBACK		1
#define WQ_AUD_MODE_RECORD		2
#define WQ_AUD_FMT_S16LE		1

/* CAP_QUERY cap_mask bits */
#define WQ_CAP_MIC_MASK			(1UL << 12)	/* mic_mask selects any one mic or pair */
#define WQ_CAP_REC_GAIN			(1UL << 13)	/* algo param 0x60: record gain */
#define WQ_CAP_RAW_MIC3			(1UL << 14)	/* mic_mask 0x07: all three mics raw */

/* AUDIO_ALGO_PARAM_SET param_id of the record gain (-30..30 dB, RAM only) */
#define WQ_ALGO_PARAM_REC_GAIN_DB	0x60

/* ---- frame view handed to handlers (payload points into a stable copy) ---- */
struct wq7036;

struct wq_frame {
	u8 type;			/* WQ_FRAME_* */
	u8 seq;
	u8 svc;
	u8 cmd;
	const u8 *payload;		/* PLEN bytes */
	u16 plen;
};

/**
 * struct wq_handler — child registration for one service.
 * @rx is called from a workqueue context for every inbound frame whose SVC
 * matches (REPLY frames are consumed by the core and never reach handlers).
 * May sleep.
 */
struct wq_handler {
	u8 svc;
	void (*rx)(struct wq7036 *wq, const struct wq_frame *f);
	struct list_head node;
};

int wq_core_register_handler(struct wq7036 *wq, struct wq_handler *h);

/* One synchronous request/reply exchange. Builds and sends a REQ frame,
 * retransmits until the peer ACKs, and waits for the REPLY (svc 0x11).
 * Returns 0 when the REPLY carried result=WQ_OK (result holds it otherwise)
 * and fills body/body_len with the REPLY body (may be NULL). -ETIMEDOUT
 * when no REPLY arrived, -EBUSY when all request slots are taken. */
int wq_send_req_sync(struct wq7036 *wq, u8 svc, u8 cmd,
		     const void *payload, u16 plen,
		     u8 *result, void *body, u16 *body_len,
		     unsigned long timeout_ms);
int wq_send_req_sync_once(struct wq7036 *wq, u8 svc, u8 cmd,
			  const void *payload, u16 plen,
			  u8 *result, void *body, u16 *body_len,
			  unsigned long timeout_ms);

/* Fire-and-forget payload frames: RSP (a reply) and IND (an unsolicited
 * notification) — no ACK, no retransmit. */
int wq_send_rsp(struct wq7036 *wq, u8 svc, u8 cmd,
		const u8 *payload, u16 plen);
int wq_send_ind(struct wq7036 *wq, u8 svc, u8 cmd,
		const u8 *payload, u16 plen);
int wq_send_raw(struct wq7036 *wq, const u8 *frame, u16 len);

struct wq7036 {
	struct serdev_device	*serdev;
	struct device		*dev;
	u32			baud;

	bool			link_up;
	bool			bt_phone;		/* a central is connected (WQ BT system event, cached) */
	u8			mod_status[2];		/* extension slots 1..2: last MODULE event / query */
	u8			mod_flags[2];
	u32			mod_events;		/* MODULE events seen since probe */
	u8			arb_src, arb_state;	/* last AUDIO arbitration event */
	u32			arb_events;

	/* last BT_PAIR_CTL reply {status, window_s, flags, remaining_s:u16} */
	u8			pair_rsp[5];
	u8			pair_rsp_len;
	struct mutex		pair_lock;

	/* companion firmware number "YYYYMMDDNN" from the HELLO reply (e.g.
	 * 2026120201), filled once per link-up; empty until the WQ answers */
	char			fw_stamp[48];

	/* TX serialization + our REQ sequence number */
	struct mutex		tx_lock;
	u8			tx_seq;

	/* RX frame assembly state machine */
	spinlock_t		rx_lock;
	u8			rx_buf[WQ_MAX_FRAME];
	u16			rx_len;

	/* pending request slots, indexed by seq % WQ_REQ_SLOTS */
#define WQ_REQ_SLOTS			8
	struct wq_req {
		struct wq7036	*wq;
		struct completion done;
		struct timer_list timer;
		struct work_struct work;	/* retransmit executor */
		u8		seq;
		u8		frame[WQ_MAX_FRAME];
		u16		frame_len;
		int		tries;
		bool		in_use;
		bool		acked;			/* peer ACKed; stop resending */
		u8		result;			/* WQ_* or 0xFF */
		u16		body_len;
		u8		body[WQ_MAX_PAYLOAD];
	} reqs[WQ_REQ_SLOTS];

	/* inbound frames (non-REPLY) awaiting dispatch */
	spinlock_t		disp_lock;
	struct list_head	disp_queue;
	struct work_struct	disp_work;

	/* SYS HELLO retry */
	struct delayed_work	hello_work;
	int			hello_tries;

	/* registered children */
	struct list_head	handlers;

	/* per-child context pointers (set by the child's init) */
	void			*keys;
	void			*led;
	void			*codec;
	void			*chardev;
};

/* helpers shared with children */
static inline struct device *wq_dev(struct wq7036 *wq)
{
	return wq->dev;
}

/* child bring-up, wired in the child sources as phases land (P0: weak no-op) */
int wq_children_init(struct wq7036 *wq);
void wq_children_exit(struct wq7036 *wq);

/* per-child init (strong in their own .c once the phase lands) */
int wq_keys_init(struct wq7036 *wq);
int wq_led_init(struct wq7036 *wq);
int wq_codec_init(struct wq7036 *wq);

#endif /* _WQ7036_H_ */

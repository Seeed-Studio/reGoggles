// SPDX-License-Identifier: GPL-2.0
/*
 * wq_core.c — WQ7036AX companion-SoC core: serdev client, unified frame
 * engine, request/reply matching and event dispatch.
 *
 * The only place that touches the UART. Every child (keys/led/codec/chardev)
 * registers a wq_handler for the services it owns and talks through
 * wq_send_req_sync(); nobody else serializes with the wire.
 */

#include <linux/atomic.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <asm/unaligned.h>

#include "wq7036.h"

#define WQ_DRV_NAME	"wq7036"

static atomic_t wq_poweroff_started = ATOMIC_INIT(0);

/* ---------- CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) ---------- */
static u16 wq_crc16(const u8 *p, size_t n)
{
	u16 crc = 0xFFFF;

	while (n--) {
		crc ^= (u16)(*p++) << 8;
		for (int i = 0; i < 8; i++)
			crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : (crc << 1);
	}
	return crc;
}

/* ---------- frame build ---------- */
/* header(8) | svc cmd plen_le16 | payload | crc_le16 */
static u16 wq_frame_build(u8 *o, u8 type, bool need_ack, u8 seq,
			  u8 svc, u8 cmd, const u8 *pl, u16 plen)
{
	u16 len = WQ_MSGHDR_SIZE + plen, k = 0, crc;

	o[k++] = WQ_SYNC0; o[k++] = WQ_SYNC1; o[k++] = 0;
	o[k++] = (type << 5) | (need_ack ? WQ_FLAG_NEED_ACK : 0);
	o[k++] = seq; o[k++] = 0;
	o[k++] = len & 0xFF; o[k++] = len >> 8;
	o[2] = (o[3] + o[4] + o[5] + o[6] + o[7]) & 0xFF;
	o[k++] = svc; o[k++] = cmd;
	o[k++] = plen & 0xFF; o[k++] = plen >> 8;
	if (plen) {
		memcpy(o + k, pl, plen);
		k += plen;
	}
	crc = wq_crc16(o + WQ_HDR_SIZE, len);
	o[k++] = crc & 0xFF; o[k++] = crc >> 8;
	return k;
}

/* ---------- raw TX (caller holds tx_lock) ---------- */
/* serdev_device_write_buf is asynchronous: it accepts what fits the UART
 * TX buffer and returns the count. A partial accept TRUNCATES the frame
 * on the wire (WQ sees CRC garbage, never answers) — the OTA burst of 12
 * frames back-to-back filled the buffer and lost ~5 responses per window
 * (bench 2026-10-28). Push the remainder until the whole frame is out. */
static int wq_write(struct wq7036 *wq, const u8 *buf, u16 len)
{
	int off = 0;

	while (off < len) {
		int n = serdev_device_write_buf(wq->serdev, buf + off,
						len - off);

		/* SUCCESS RETURNS 0, not the byte count: the original
		 * `return len` made every `if (ret)` caller treat a
		 * successful write as an error - the request aborted
		 * immediately after the frame hit the wire, the WQ
		 * answered into a freed slot, and the link read "down"
		 * forever (board-verified 2026-11-09). The chardev's
		 * `wq_send_rsp(...) ?: count` also relies on 0 ==
		 * success. */
		if (n < 0)
			return n;
		if (n == 0) {
			usleep_range(1000, 2000);
			continue;
		}
		off += n;
	}
	return 0;
}

static void wq_send_ack(struct wq7036 *wq, u8 seq)
{
	u8 ack[WQ_HDR_SIZE + WQ_CRC_SIZE];
	u16 k = 0;

	ack[k++] = WQ_SYNC0; ack[k++] = WQ_SYNC1; ack[k++] = 0;
	ack[k++] = WQ_FRAME_ACK << 5;
	ack[k++] = seq; ack[k++] = 0;
	ack[k++] = 0; ack[k++] = 0;			/* LEN = 0 */
	ack[2] = (ack[3] + ack[4] + ack[5] + ack[6] + ack[7]) & 0xFF;
	ack[k++] = 0xFF; ack[k++] = 0xFF;		/* CRC over empty body */

	mutex_lock(&wq->tx_lock);
	wq_write(wq, ack, k);
	mutex_unlock(&wq->tx_lock);
}

/* ---------- RX dispatch ---------- */
struct wq_disp_item {
	struct list_head	node;
	u16			len;
	u8			data[];
};

static void wq_disp_work(struct work_struct *work)
{
	struct wq7036 *wq = container_of(work, struct wq7036, disp_work);
	struct wq_disp_item *it;
	struct wq_frame f;
	u16 len;
	LIST_HEAD(local);

	spin_lock(&wq->disp_lock);
	list_splice_init(&wq->disp_queue, &local);
	spin_unlock(&wq->disp_lock);

	while (!list_empty(&local)) {
		it = list_first_entry(&local, struct wq_disp_item, node);
		list_del(&it->node);

		len = it->data[6] | (it->data[7] << 8);
		f.type = (it->data[3] >> 5) & 7;
		f.seq = it->data[4];
		f.svc = it->data[WQ_HDR_SIZE];
		f.cmd = it->data[WQ_HDR_SIZE + 1];
		f.plen = it->data[WQ_HDR_SIZE + 2] |
			 (it->data[WQ_HDR_SIZE + 3] << 8);
		f.payload = it->data + WQ_HDR_SIZE + WQ_MSGHDR_SIZE;

		/* peer expects an immediate ACK for every need_ack frame */
		if (it->data[3] & WQ_FLAG_NEED_ACK)
			wq_send_ack(wq, f.seq);

		if (f.type == WQ_FRAME_ACK) {
			/* ACK for one of our REQs: stop retransmitting, the
			 * answer (RSP/REPLY) is still pending */
			struct wq_req *r = &wq->reqs[f.seq % WQ_REQ_SLOTS];

			if (r->in_use && r->seq == f.seq) {
				r->acked = true;
				del_timer(&r->timer);
			} else {
				struct wq_handler *h;

				list_for_each_entry(h, &wq->handlers, node)
					if (h->svc == WQ_SVC_ANY)
						h->rx(wq, &f);
			}
		} else if (f.svc == WQ_SVC_REPLY && f.cmd == 0 && f.plen >= 4) {
			/* unified REPLY: {req_svc, req_cmd, req_seq, result, len:2, body} */
			struct wq_req *r = &wq->reqs[f.payload[2] % WQ_REQ_SLOTS];

			if (r->in_use && r->seq == f.payload[2]) {
				r->result = f.payload[3];
				r->body_len = 0;
				if (f.plen >= 6) {
					r->body_len = f.payload[4] | (f.payload[5] << 8);
					if (f.plen - 6 < r->body_len)
						r->body_len = f.plen - 6;
				}
				if (r->body_len)
					memcpy(r->body, f.payload + 6, r->body_len);
				complete(&r->done);
			} else {
				dev_dbg(wq->dev, "stale REPLY seq=%u dropped\n",
					f.payload[2]);
			}
		} else if (f.type == WQ_FRAME_RSP && f.plen >= 2) {

			/* legacy RSP: payload starts with the req_seq (u16 LE),
			 * followed by the reply body (no result field). SYS
			 * HELLO, BT_CMD_RSP and the OTA RSPs all use this. If
			 * the seq is not one of ours it belongs to userspace
			 * (chardev) — route it to the service handler. */
			u16 rseq = f.payload[0] | (f.payload[1] << 8);
			struct wq_req *r = &wq->reqs[rseq % WQ_REQ_SLOTS];

			if (r->in_use && r->seq == (u8)rseq) {
				r->result = WQ_OK;
				r->body_len = f.plen - 2;
				if (r->body_len > WQ_MAX_PAYLOAD)
					r->body_len = WQ_MAX_PAYLOAD;
				if (r->body_len)
					memcpy(r->body, f.payload + 2, r->body_len);
				complete(&r->done);
			} else {
				struct wq_handler *h;

				list_for_each_entry(h, &wq->handlers, node)
					if (h->svc == f.svc || h->svc == WQ_SVC_ANY)
						h->rx(wq, &f);
			}
		} else {
			struct wq_handler *h;
			bool served = false;

			/* surface every EVENT-service frame under debug so a
			 * silent WQ (unwired buttons, pin profile mismatch)
			 * stays distinguishable from a dispatch bug */
			if (f.svc == WQ_SVC_EVENT) {
				char hex[3 * 9 + 1];
				u8 n = min_t(u16, f.plen, 9);

				for (u8 j = 0; j < n; j++)
					sprintf(hex + 3 * j, "%02x ",
						f.payload[j]);
				hex[3 * n] = 0;
				dev_dbg(wq->dev,
					"EVENT cmd=0x%02x type=%u payload: %s\n",
					f.cmd, f.type, hex);
				/* SYSTEM_EVENT {type, seq, ts:4, data[]}: the BT one
				 * starts with connected:u8 — cache it for bt_link (the
				 * bridge sends the phone nothing while nobody is
				 * connected) */
				if (f.cmd == WQ_EVENT_SYSTEM && f.plen >= 7 &&
				    f.payload[0] == WQ_SYS_EVT_BT)
					wq->bt_phone = f.payload[6] != 0;
				/* MODULE {slot_id, status, flags}: cache + wake the sysfs
				 * poller (sys.modules / sys.module.N events in sysd) */
				if (f.cmd == WQ_EVENT_SYSTEM && f.plen >= 9 &&
				    f.payload[0] == WQ_SYS_EVT_MODULE &&
				    f.payload[6] >= 1 && f.payload[6] <= 2) {
					wq->mod_status[f.payload[6] - 1] = f.payload[7];
					wq->mod_flags[f.payload[6] - 1] = f.payload[8];
					wq->mod_events++;
					sysfs_notify(&wq->dev->kobj, NULL, "modules");
				}
				/* AUDIO arbitration {source, state} */
				if (f.cmd == WQ_EVENT_SYSTEM && f.plen >= 8 &&
				    f.payload[0] == WQ_SYS_EVT_AUDIO) {
					wq->arb_src = f.payload[6];
					wq->arb_state = f.payload[7];
					wq->arb_events++;
					sysfs_notify(&wq->dev->kobj, NULL, "audio_arb");
				}
			}

			if (f.svc == WQ_SVC_SYS && f.cmd == WQ_SYS_POWER_OFF) {
				if (!atomic_xchg(&wq_poweroff_started, 1)) {
					dev_info(wq->dev,
						 "companion requested poweroff, invoking orderly_poweroff\n");
					orderly_poweroff(true);
				}
				served = true;
			}

			list_for_each_entry(h, &wq->handlers, node) {
				if (h->svc == f.svc || h->svc == WQ_SVC_ANY) {
					h->rx(wq, &f);
					served = true;
				}
			}
			if (!served)
				dev_dbg(wq->dev,
					"unhandled frame svc=0x%02x cmd=0x%02x type=%u\n",
					f.svc, f.cmd, f.type);
		}

		kfree(it);
	}
}

/* ---------- RX state machine ----------
 * HUNT for SYNC pair -> collect 8-byte header (verify CHK, sane LEN) ->
 * collect body+CRC -> verify CRC -> queue for dispatch.
 * On any validation failure the buffer is rescanned for the next SYNC pair.
 */
static void wq_rx_resync(struct wq7036 *wq)
{
	u16 keep = wq->rx_len, start = 0;

	memmove(wq->rx_buf, wq->rx_buf + 1, keep - 1);
	keep--;

	while (start + 1 < keep &&
	       !(wq->rx_buf[start] == WQ_SYNC0 && wq->rx_buf[start + 1] == WQ_SYNC1))
		start++;
	if (start + 1 >= keep) {
		/* no SYNC pair left; keep a trailing SYNC0 as a hunt seed */
		wq->rx_len = (keep && wq->rx_buf[keep - 1] == WQ_SYNC0) ? 1 : 0;
		if (wq->rx_len)
			wq->rx_buf[0] = WQ_SYNC0;
	} else {
		memmove(wq->rx_buf, wq->rx_buf + start, keep - start);
		wq->rx_len = keep - start;
	}
}

static int wq_receive(struct serdev_device *serdev,
		      const unsigned char *data, size_t count)
{
	struct wq7036 *wq = serdev_device_get_drvdata(serdev);
	struct wq_disp_item *it;
	u16 len, need, crc, wcrc;



	for (size_t i = 0; i < count; i++) {
		u8 b = data[i];

		if (wq->rx_len == 0) {
			if (b == WQ_SYNC0)
				wq->rx_buf[wq->rx_len++] = b;
			continue;
		}
		if (wq->rx_len == 1) {
			if (b == WQ_SYNC1) {
				wq->rx_buf[wq->rx_len++] = b;
			} else {
				wq->rx_buf[0] = WQ_SYNC0;
				wq->rx_len = (b == WQ_SYNC0) ? 1 : 0;
			}
			continue;
		}
		wq->rx_buf[wq->rx_len++] = b;

		if (wq->rx_len == WQ_HDR_SIZE) {
			u8 chk = (wq->rx_buf[3] + wq->rx_buf[4] + wq->rx_buf[5] +
				  wq->rx_buf[6] + wq->rx_buf[7]) & 0xFF;

			len = wq->rx_buf[6] | (wq->rx_buf[7] << 8);
			if (wq->rx_buf[2] != chk ||
			    len > WQ_MSGHDR_SIZE + WQ_MAX_PAYLOAD) {
				wq_rx_resync(wq);
				continue;
			}
		}

		len = wq->rx_buf[6] | (wq->rx_buf[7] << 8);
		need = WQ_HDR_SIZE + len + WQ_CRC_SIZE;
		if (wq->rx_len < need)
			continue;

		crc = wq_crc16(wq->rx_buf + WQ_HDR_SIZE, len);
		wcrc = wq->rx_buf[WQ_HDR_SIZE + len] |
		       (wq->rx_buf[WQ_HDR_SIZE + len + 1] << 8);
		if (crc == wcrc) {
			it = kmalloc(struct_size(it, data, need), GFP_ATOMIC);
			if (it) {
				it->len = need;
				memcpy(it->data, wq->rx_buf, need);
				spin_lock(&wq->disp_lock);
				list_add_tail(&it->node, &wq->disp_queue);
				spin_unlock(&wq->disp_lock);
				schedule_work(&wq->disp_work);
			}
		} else {
			dev_dbg(wq->dev, "crc mismatch, dropping frame\n");
		}
		wq->rx_len = 0;
	}

	return count;
}

static void wq_write_wakeup(struct serdev_device *serdev)
{
	/* nothing to do: writes are fire-and-forget into the tty buffers */
}

static const struct serdev_device_ops wq_serdev_ops = {
	.receive_buf	= wq_receive,
	.write_wakeup	= wq_write_wakeup,
};

/* ---------- request/reply with retransmit ----------
 * The retransmit timer fires in softirq context, where sleeping is illegal,
 * so it only schedules a work item that does the actual re-send.
 */
static void wq_retrans_work(struct work_struct *work)
{
	struct wq_req *r = container_of(work, struct wq_req, work);
	struct wq7036 *wq = r->wq;

	/* answered (REPLY/RSP arrived) or ACKed (answer pending): no resend */
	if (!r->in_use || r->acked || r->result != 0xFF)
		return;
	if (r->tries < WQ_RETRAN_MAX) {
		r->tries++;
		mutex_lock(&wq->tx_lock);
		wq_write(wq, r->frame, r->frame_len);
		mutex_unlock(&wq->tx_lock);
		mod_timer(&r->timer, jiffies + msecs_to_jiffies(WQ_RETRAN_MS));
	} else {
		r->result = 0xFE;			/* gave up: no reply */
		complete(&r->done);
	}
}

static void wq_retrans_timer(struct timer_list *t)
{
	struct wq_req *r = container_of(t, struct wq_req, timer);

	schedule_work(&r->work);
}

static int __wq_send_req_sync(struct wq7036 *wq, u8 svc, u8 cmd,
			      const void *payload, u16 plen,
			      u8 *result, void *body, u16 *body_len,
			      unsigned long timeout_ms, bool retry)
{
	struct wq_req *r = NULL;
	u8 seq;
	int i, ret;

	if (plen > WQ_MAX_PAYLOAD)
		return -EINVAL;

	mutex_lock(&wq->tx_lock);
	seq = wq->tx_seq++;
	for (i = 0; i < WQ_REQ_SLOTS; i++) {
		if (!wq->reqs[seq % WQ_REQ_SLOTS].in_use) {
			r = &wq->reqs[seq % WQ_REQ_SLOTS];
			break;
		}
		seq++;
	}
	if (!r) {
		mutex_unlock(&wq->tx_lock);
		return -EBUSY;
	}

	r->wq = wq;
	r->seq = seq;
	r->tries = 1;
	r->acked = false;
	r->result = 0xFF;
	r->body_len = 0;
	r->frame_len = wq_frame_build(r->frame, WQ_FRAME_REQ, true, seq,
				       svc, cmd, payload, plen);
	reinit_completion(&r->done);
	r->in_use = true;
	ret = wq_write(wq, r->frame, r->frame_len);
	mutex_unlock(&wq->tx_lock);
	if (ret)
		goto out_fail;

	/* state-changing gates (audio OPEN/CLOSE) must NOT be retransmitted:
	 * a duplicate OPEN while the WQ audio engine spins up latches it
	 * busy until reboot (bench 2026-11-17). retry=false sends once. */
	if (retry)
		mod_timer(&r->timer, jiffies + msecs_to_jiffies(WQ_RETRAN_MS));

	if (!wait_for_completion_timeout(&r->done,
					 msecs_to_jiffies(timeout_ms)) ||
	    r->result == 0xFE) {

		ret = -ETIMEDOUT;
		goto out_fail;
	}
	if (result)
		*result = r->result;
	if (body && body_len) {
		u16 n = min_t(u16, *body_len, r->body_len);

		if (n)
			memcpy(body, r->body, n);
		*body_len = n;
	}
	ret = (r->result == WQ_OK) ? 0 : -EIO;
out_fail:
	cancel_work_sync(&r->work);
	del_timer_sync(&r->timer);
	r->in_use = false;

	return ret;
}

int wq_send_req_sync(struct wq7036 *wq, u8 svc, u8 cmd,
		     const void *payload, u16 plen,
		     u8 *result, void *body, u16 *body_len,
		     unsigned long timeout_ms)
{
	return __wq_send_req_sync(wq, svc, cmd, payload, plen, result,
				  body, body_len, timeout_ms, true);
}

/* single-shot variant for state-changing control gates */
int wq_send_req_sync_once(struct wq7036 *wq, u8 svc, u8 cmd,
			  const void *payload, u16 plen,
			  u8 *result, void *body, u16 *body_len,
			  unsigned long timeout_ms)
{
	return __wq_send_req_sync(wq, svc, cmd, payload, plen, result,
				  body, body_len, timeout_ms, false);
}

/* Fire-and-forget RSP/IND frame (no retransmit, no ACK wait): the BT
 * reply path uses it — BT_CMD_RSP goes to the PHONE via GATT notify, so
 * there is nothing on this UART to wait for (bench 2026-10-28). IND is
 * the unsolicited twin (events the bridge pushes to the phone). */
static int __wq_send_payload(struct wq7036 *wq, u8 type, u8 svc, u8 cmd,
			     const u8 *payload, u16 plen)
{
	u8 frame[WQ_MAX_FRAME];
	u16 len;
	int ret;

	if (plen + 2 > WQ_MAX_PAYLOAD)
		return -EINVAL;
	len = wq_frame_build(frame, type, false, 0, svc, cmd,
			     payload, plen);
	mutex_lock(&wq->tx_lock);
	ret = wq_write(wq, frame, len);
	mutex_unlock(&wq->tx_lock);
	return ret;
}

int wq_send_rsp(struct wq7036 *wq, u8 svc, u8 cmd,
		const u8 *payload, u16 plen)
{
	return __wq_send_payload(wq, WQ_FRAME_RSP, svc, cmd, payload, plen);
}
EXPORT_SYMBOL_GPL(wq_send_rsp);

int wq_send_ind(struct wq7036 *wq, u8 svc, u8 cmd,
		const u8 *payload, u16 plen)
{
	return __wq_send_payload(wq, WQ_FRAME_IND, svc, cmd, payload, plen);
}
EXPORT_SYMBOL_GPL(wq_send_ind);

int wq_send_raw(struct wq7036 *wq, const u8 *frame, u16 len)
{
	u8 chk, type;
	u16 flen, crc, wcrc;
	int ret;

	if (len < WQ_HDR_SIZE + WQ_CRC_SIZE || len > WQ_MAX_FRAME)
		return -EINVAL;

	chk = (frame[3] + frame[4] + frame[5] + frame[6] + frame[7]) & 0xFF;
	if (frame[2] != chk)
		return -EINVAL;
	flen = frame[6] | (frame[7] << 8);
	if (flen < WQ_MSGHDR_SIZE || WQ_HDR_SIZE + flen + WQ_CRC_SIZE != len)
		return -EINVAL;
	crc = wq_crc16(frame + WQ_HDR_SIZE, flen);
	wcrc = frame[WQ_HDR_SIZE + flen] | (frame[WQ_HDR_SIZE + flen + 1] << 8);
	if (crc != wcrc)
		return -EINVAL;

	type = (frame[3] >> 5) & 7;
	(void)type;				/* ACK frames pass through too */

	mutex_lock(&wq->tx_lock);
	ret = wq_write(wq, frame, len);
	mutex_unlock(&wq->tx_lock);
	return ret;
}

int wq_core_register_handler(struct wq7036 *wq, struct wq_handler *h)
{
	unsigned long flags;

	spin_lock_irqsave(&wq->disp_lock, flags);
	list_add_tail(&h->node, &wq->handlers);
	spin_unlock_irqrestore(&wq->disp_lock, flags);
	return 0;
}

/* ---------- SYS HELLO / link state ---------- */
static ssize_t link_state_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct wq7036 *wq = dev_get_drvdata(dev);

	return sprintf(buf, "%s\n", wq->link_up ? "up" : "down");
}
static DEVICE_ATTR_RO(link_state);

/* bench diagnostic: echo <baud> > retest_baud to switch the link speed
 * and re-run one HELLO (the rv64 uart-ng divider may not land exactly
 * on 1.5M; sweep common rates until the WQ answers). */
static ssize_t retest_baud_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct wq7036 *wq = dev_get_drvdata(dev);
	unsigned long b;
	if (kstrtoul(buf, 0, &b) || b < 300 || b > 4000000)
		return -EINVAL;
	serdev_device_set_baudrate(wq->serdev, b);
	dev_info(dev, "link speed -> %lu, kicking HELLO\n", b);
	wq->hello_tries = 0;
	schedule_delayed_work(&wq->hello_work, 0);
	return count;
}
static DEVICE_ATTR_WO(retest_baud);

/* ---------- BT pairing window (WQ BT 0x04/0x06 BT_PAIR_CTL) ----------
 * REQ {op:u8[, window_s:u8]} -> RSP body {status:u8, window_s:u8, flags:u8,
 * remaining_s:u16}; flags bit0 = accepting new pairings, bit1 = open because
 * no device is paired. status is the WQ's RG_ERR_* verdict.
 * sysfs bt_pair_window: write "<seconds>" opens (refreshes) the window,
 * "0" closes it, "clear" forgets every paired device; a read queries the state. */
#define WQ_BT_PAIR_CTL		0x06
#define WQ_BT_PAIR_CANCEL	0x00
#define WQ_BT_PAIR_ENTER	0x01
#define WQ_BT_PAIR_QUERY	0x02
#define WQ_BT_PAIR_CLEAR	0x03
#define WQ_BT_PAIR_TIMEOUT_MS	800
#define WQ_BT_PAIR_RSP_LEN	5

/* RG_ERR_OK / PARAM / NOT_SUPPORT / STATE (BT not ready or refused) */
static int wq_bt_pair_errno(u8 status)
{
	switch (status) {
	case 0x00:
		return 0;
	case 0x01:
		return -EINVAL;
	case 0x02:
		return -EOPNOTSUPP;
	default:
		return -EPERM;
	}
}

/* returns the RSP verdict as an errno; the reply body is in wq->pair_rsp */
static int wq_bt_pair_req(struct wq7036 *wq, const u8 *req, u16 len)
{
	u8 result = 0xFF;
	u16 body = sizeof(wq->pair_rsp);
	int ret;

	mutex_lock(&wq->pair_lock);
	memset(wq->pair_rsp, 0, sizeof(wq->pair_rsp));
	wq->pair_rsp_len = 0;
	ret = wq_send_req_sync_once(wq, WQ_SVC_BT, WQ_BT_PAIR_CTL, req, len,
				   &result, wq->pair_rsp, &body,
				   WQ_BT_PAIR_TIMEOUT_MS);
	if (ret) {
		goto out;
	}
	if (body < WQ_BT_PAIR_RSP_LEN) {
		ret = -EIO;
		goto out;
	}
	wq->pair_rsp_len = (u8)body;
	ret = wq_bt_pair_errno(wq->pair_rsp[0]);
out:
	mutex_unlock(&wq->pair_lock);

	return ret;
}

static ssize_t bt_pair_window_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct wq7036 *wq = dev_get_drvdata(dev);
	u8 req[2] = { WQ_BT_PAIR_ENTER, 0 };
	u16 len = sizeof(req);
	unsigned long sec;
	int ret;

	if (sysfs_streq(buf, "clear")) {
		req[0] = WQ_BT_PAIR_CLEAR;
		len = 1;
	} else {
		if (kstrtoul(buf, 0, &sec) || sec > 255)
			return -EINVAL;
		if (sec == 0) {
			req[0] = WQ_BT_PAIR_CANCEL;
			len = 1;
		} else {
			req[1] = (u8)sec;
		}
	}
	ret = wq_bt_pair_req(wq, req, len);

	return ret ?: count;
}

static ssize_t bt_pair_window_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct wq7036 *wq = dev_get_drvdata(dev);
	u8 req = WQ_BT_PAIR_QUERY;
	u16 remaining;
	int ret;

	ret = wq_bt_pair_req(wq, &req, 1);
	if (ret)
		return ret;
	remaining = get_unaligned_le16(&wq->pair_rsp[3]);
	return sprintf(buf, "open=%u auto=%u window_s=%u remaining=%u\n",
		      !!(wq->pair_rsp[2] & 0x01), !!(wq->pair_rsp[2] & 0x02),
		      wq->pair_rsp[1], remaining);
}
static DEVICE_ATTR_RW(bt_pair_window);

/* ---------- WQ reset (SYS 0x01/0x05 SYS_RESET) ----------
 * The WQ is the board's power authority: its reset takes the V881 down
 * with it. A committed firmware install only stages and verifies the
 * image; the WQ switches to it on its next reset, which nothing on the
 * WQ side triggers. sysfs wq_reset: write "1". The write returns once
 * the WQ has answered, with an errno if it has not (sent once, never
 * retried: the answer is followed by the power cut). */
#define WQ_SYS_RESET		0x05
#define WQ_SYS_RESET_TIMEOUT_MS	1000

static ssize_t wq_reset_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct wq7036 *wq = dev_get_drvdata(dev);
	bool on;
	u8 result;
	int ret;

	if (kstrtobool(buf, &on) || !on)
		return -EINVAL;
	ret = wq_send_req_sync_once(wq, WQ_SVC_SYS, WQ_SYS_RESET, NULL, 0,
				    &result, NULL, NULL, WQ_SYS_RESET_TIMEOUT_MS);
	return ret ?: count;
}
static DEVICE_ATTR_WO(wq_reset);

static ssize_t wq_poweroff_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct wq7036 *wq = dev_get_drvdata(dev);
	bool on;
	int ret;

	if (kstrtobool(buf, &on) || !on)
		return -EINVAL;
	ret = wq_send_ind(wq, WQ_SVC_SYS, WQ_SYS_POWER_OFF, NULL, 0);
	return ret ?: count;
}
static DEVICE_ATTR_WO(wq_poweroff);

/* ---------- WQ firmware version (carried by the SYS HELLO reply) ----------
 * HELLO RSP body (after the 2-byte seq the core strips) = {wq_state:1,
 * proto_major:1, proto_minor:1, fw_ver:4 LE, cached_evt_start:1,
 * cached_evt_count:1, rsv:2}; fw_ver is the companion's date-serial build
 * number YYYYMMDDNN (e.g. 2026120201), the same value its CAP_QUERY reports.
 * Taken at link-up from the HELLO exchange: no extra request (an on-demand
 * query once injected a SYS_VERSION request into a running OTA transfer and
 * the WQ's single-slot OTA staging wedged on the interleaved frame,
 * board-verified 11-26). Reading the sysfs only reports the cache; it drops
 * when the link goes down so a WQ swap is reflected after the power-cycle. */

static void wq_take_fw_stamp(struct wq7036 *wq, const u8 *body, u16 body_len)
{
	u32 fw_ver;

	if (body_len < 7)
		return;
	fw_ver = get_unaligned_le32(body + 3);
	if (fw_ver == 0)
		return;
	snprintf(wq->fw_stamp, sizeof(wq->fw_stamp), "%u", fw_ver);
}

static ssize_t fw_version_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct wq7036 *wq = dev_get_drvdata(dev);

	return sprintf(buf, "%s\n", wq->fw_stamp[0] ? wq->fw_stamp : "unknown");
}
static DEVICE_ATTR_RO(fw_version);

/* ---------- BT link status (CTRL 0x0B STATUS_QUERY) ----------
 * REQ {query_mask}, REPLY body {flags:1, state:1, connected:1, paired:1,
 * peer[6], profile:1, mtu:2, rssi:1, name_len:1, name[]}[, adv:1, ...].
 * On-demand only: a read is one WQ round trip (bt.status callers are user
 * actions, never a poll). state: 0 idle / 1 connecting / 2 connected. */
#define WQ_BT_Q_ALL			0xBF	/* SUMMARY..RSSI + LOCAL, not PAIRED */
#define WQ_BT_STATUS_TIMEOUT_MS		2000

static ssize_t bt_status_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct wq7036 *wq = dev_get_drvdata(dev);
	u8 query = WQ_BT_Q_ALL;
	u8 body[15 + 64];
	u16 body_len = sizeof(body);
	u8 result;
	int n;

	if (!wq->link_up)
		return -ENOLINK;
	if (wq_send_req_sync(wq, WQ_SVC_CTRL, WQ_CTRL_STATUS_QUERY,
			     &query, 1, &result, body, &body_len,
			     WQ_BT_STATUS_TIMEOUT_MS) || body_len < 15)
		return -EIO;
	if (!(body[0] & 0x01))			/* SUMMARY missing */
		return sprintf(buf, "state=unknown\n");
	{
		const u8 *p = body + 15;
		u8 name_len = body[14];
		char name[33];

		if (name_len > 32 || 15 + name_len > body_len)
			name_len = 0;
		memcpy(name, p, name_len);
		name[name_len] = 0;
		n = sprintf(buf, "state=%u connected=%u peer=%02X:%02X:%02X:%02X:%02X:%02X",
			    body[1], body[2],
			    body[4], body[5], body[6], body[7], body[8], body[9]);
		if (body[0] & 0x08)
			n += sprintf(buf + n, " profile=0x%02x", body[10]);
		if (body[0] & 0x10)
			n += sprintf(buf + n, " mtu=%u",
				     body[11] | (body[12] << 8));
		if (body[0] & 0x20)
			n += sprintf(buf + n, " rssi=%d", (s8)body[13]);
		if (name_len)
			n += sprintf(buf + n, " name=%s", name);
		if ((body[0] & 0x80) && 15 + name_len + 1 <= body_len) {
			const u8 *tail = body + 15 + name_len;
			u8 llen = tail[1];
			char lname[33];

			n += sprintf(buf + n, " adv=%u", tail[0]);
			if (llen > 32 || 2 + llen > body_len - (15 + name_len))
				llen = 0;
			memcpy(lname, tail + 2, llen);
			lname[llen] = 0;
			if (llen)
				n += sprintf(buf + n, " local_name=%s", lname);
		}
		n += sprintf(buf + n, "\n");
	}
	return n;
}
static DEVICE_ATTR_RO(bt_status);

/* Cached "is a central connected": the companion's own BT system event
 * maintains it — reading it costs nothing on the UART (bt_status is the
 * live query). */
static ssize_t bt_link_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct wq7036 *wq = dev_get_drvdata(dev);

	return sprintf(buf, "%s\n", wq->bt_phone ? "connected" : "disconnected");
}
static DEVICE_ATTR_RO(bt_link);

/* Extension slots (the WQ powers them): a read is the live EXT_MODULE_QUERY
 * (7 B: count, then {slot_id, status, flags} for slots 1 and 2); a MODULE
 * event only sysfs_notify()s so a poller re-reads. status 0=absent
 * 1=present_off 2=present_on 3=gpio_fault; flags bit0 power_requested
 * bit1 v881_gate_ready bit2 manual_override. */
static ssize_t modules_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct wq7036 *wq = dev_get_drvdata(dev);
	u8 body[7];
	u16 body_len = sizeof(body);
	u8 result;
	int ret;

	if (!wq->link_up)
		return -ENOLINK;
	ret = wq_send_req_sync(wq, WQ_SVC_CTRL, WQ_CTRL_EXT_MODULE_QUERY,
			       NULL, 0, &result, body, &body_len, 1000);
	if (ret || body_len < 7)
		return -EIO;
	wq->mod_status[0] = body[2];
	wq->mod_flags[0] = body[3];
	wq->mod_status[1] = body[5];
	wq->mod_flags[1] = body[6];
	return sprintf(buf, "count=%u slot1=%u flags1=0x%02x slot2=%u flags2=0x%02x events=%u\n",
		       body[0], body[2], body[3], body[5], body[6], wq->mod_events);
}
static DEVICE_ATTR_RO(modules);

/* the last AUDIO arbitration event {source 1=a2dp 2=bridge, state
 * 0=stopped 1=playing 2=paused} and how many arrived */
static ssize_t audio_arb_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct wq7036 *wq = dev_get_drvdata(dev);

	return sprintf(buf, "src=%u state=%u events=%u\n", wq->arb_src, wq->arb_state,
		       wq->arb_events);
}
static DEVICE_ATTR_RO(audio_arb);

static void wq_hello_work(struct work_struct *work)
{
	struct wq7036 *wq = container_of(work, struct wq7036, hello_work.work);
	u8 body[16];
	u16 body_len = sizeof(body);
	u8 result;
	int ret;

	ret = wq_send_req_sync(wq, WQ_SVC_SYS, WQ_SYS_HELLO, NULL, 0,
			       &result, body, &body_len, 3000);  /* WQ replies
			       at ~1.0 s on this board — 1000 ms raced it
			       (board-verified 2026-11-09: frames arrived on the
			       wire but every HELLO "timed out") */
	if (!ret) {
		if (!wq->link_up)
			dev_info(wq->dev, "link up (HELLO ok, proto v%u.%u)\n",
				 body_len >= 3 ? body[1] : 0,
				 body_len >= 3 ? body[2] : 0);
		wq->link_up = true;
		if (!wq->fw_stamp[0]) {
			wq_take_fw_stamp(wq, body, body_len);
			if (wq->fw_stamp[0])
				dev_info(wq->dev, "WQ fw %s\n", wq->fw_stamp);
		}
		return;
	}
	wq->link_up = false;
	wq->bt_phone = false;
	wq->fw_stamp[0] = 0;
	if (++wq->hello_tries < 5)
		schedule_delayed_work(&wq->hello_work,
				      msecs_to_jiffies(2000));
	else
		dev_warn(wq->dev, "WQ not answering HELLO (link down)\n");
}

/* ---------- children (added phase by phase; P0 ships the core alone) ---------- */
int __weak wq_children_init(struct wq7036 *wq) { return 0; }
void __weak wq_children_exit(struct wq7036 *wq) { }

/* ---------- probe / remove ---------- */
/* BENCH LAW (2026-11-18): runtime `echo serial0-0 > .../wq7036/unbind`
 * followed by `bind` HANGS in the kernel — the uart-ng port does not
 * survive a second serdev attach and the binding task (and anything
 * sharing its locks, including sshd) wedges. Only the boot-time insmod
 * path is proven safe; there is no hot re-attach. A V881 reboot does
 * NOT reset the WQ (no reset GPIO, no firmware download, the WQ7036AX
 * has no RST pin; power authority runs WQ->V881 via AP-RESET) — only
 * cold power cycles the WQ. */
static int wq_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	struct wq7036 *wq;
	u32 speed = 1500000;
	int ret, i;

	wq = devm_kzalloc(dev, sizeof(*wq), GFP_KERNEL);
	if (!wq)
		return -ENOMEM;

	wq->serdev = serdev;
	wq->dev = dev;
	of_property_read_u32(dev->of_node, "current-speed", &speed);
	wq->baud = speed;

	mutex_init(&wq->tx_lock);
	mutex_init(&wq->pair_lock);
	spin_lock_init(&wq->rx_lock);
	spin_lock_init(&wq->disp_lock);
	INIT_LIST_HEAD(&wq->disp_queue);
	INIT_LIST_HEAD(&wq->handlers);
	INIT_WORK(&wq->disp_work, wq_disp_work);
	INIT_DELAYED_WORK(&wq->hello_work, wq_hello_work);
	wq->hello_tries = 0;
	atomic_set(&wq_poweroff_started, 0);

	for (i = 0; i < WQ_REQ_SLOTS; i++) {
		init_completion(&wq->reqs[i].done);
		INIT_WORK(&wq->reqs[i].work, wq_retrans_work);
		timer_setup(&wq->reqs[i].timer, wq_retrans_timer, 0);
	}

	serdev_device_set_drvdata(serdev, wq);
	serdev_device_set_client_ops(serdev, &wq_serdev_ops);

	ret = serdev_device_open(serdev);
	if (ret) {
		dev_err(dev, "serdev open failed: %d\n", ret);
		return ret;
	}
	serdev_device_set_baudrate(serdev, wq->baud);
	serdev_device_set_flow_control(serdev, false);

	ret = device_create_file(dev, &dev_attr_link_state);
	if (ret)
		dev_warn(dev, "link_state sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_retest_baud);
	if (ret)
		dev_warn(dev, "retest_baud sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_bt_pair_window);
	if (ret)
		dev_warn(dev, "bt_pair_window sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_wq_reset);
	if (ret)
		dev_warn(dev, "wq_reset sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_wq_poweroff);
	if (ret)
		dev_warn(dev, "wq_poweroff sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_fw_version);
	if (ret)
		dev_warn(dev, "fw_version sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_bt_status);
	if (ret)
		dev_warn(dev, "bt_status sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_bt_link);
	if (ret)
		dev_warn(dev, "bt_link sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_modules);
	if (ret)
		dev_warn(dev, "modules sysfs failed: %d\n", ret);
	ret = device_create_file(dev, &dev_attr_audio_arb);
	if (ret)
		dev_warn(dev, "audio_arb sysfs failed: %d\n", ret);

	ret = wq_children_init(wq);
	if (ret)
		dev_err(dev, "child init failed: %d (continuing with core only)\n",
			ret);

	schedule_delayed_work(&wq->hello_work, msecs_to_jiffies(500));
	dev_info(dev, "probed @ %u baud\n", wq->baud);
	return 0;
}

static void wq_remove(struct serdev_device *serdev)
{
	struct wq7036 *wq = serdev_device_get_drvdata(serdev);
	int i;

	cancel_delayed_work_sync(&wq->hello_work);
	wq_children_exit(wq);
	cancel_work_sync(&wq->disp_work);
	for (i = 0; i < WQ_REQ_SLOTS; i++) {
		cancel_work_sync(&wq->reqs[i].work);
		del_timer_sync(&wq->reqs[i].timer);
		wq->reqs[i].in_use = false;
	}
	device_remove_file(wq->dev, &dev_attr_link_state);
	device_remove_file(wq->dev, &dev_attr_retest_baud);
	device_remove_file(wq->dev, &dev_attr_bt_pair_window);
	device_remove_file(wq->dev, &dev_attr_wq_reset);
	device_remove_file(wq->dev, &dev_attr_wq_poweroff);
	device_remove_file(wq->dev, &dev_attr_fw_version);
	device_remove_file(wq->dev, &dev_attr_bt_status);
	device_remove_file(wq->dev, &dev_attr_bt_link);
	device_remove_file(wq->dev, &dev_attr_modules);
	device_remove_file(wq->dev, &dev_attr_audio_arb);
	serdev_device_close(serdev);
}

static const struct of_device_id wq_of_match[] = {
	{ .compatible = "regoogles,wq7036" },
	{ }
};
MODULE_DEVICE_TABLE(of, wq_of_match);

static struct serdev_device_driver wq_driver = {
	.probe		= wq_probe,
	.remove		= wq_remove,
	.driver		= {
		.name		= WQ_DRV_NAME,
		.of_match_table	= wq_of_match,
	},
};
module_serdev_device_driver(wq_driver);

MODULE_DESCRIPTION("reGoggles WQ7036AX companion-SoC driver (keys/LED/audio/passthrough)");
MODULE_AUTHOR("reGoggles");
MODULE_LICENSE("GPL");

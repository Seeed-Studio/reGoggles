// SPDX-License-Identifier: GPL-2.0
/*
 * wq_chardev.c — WQ7036AX passthrough devices.
 *
 * Four devices, deliberately different interfaces:
 *
 *   /dev/wq_bt  (payload-level, SVC 0x04 BT_CMD family) — applications
 *               write raw JSON bytes and read raw JSON bytes; the driver
 *               builds the BT_CMD_REQ wrapper {bt_cmd=0x10, seq,
 *               param_len, data}, drives the UART-level ACK/retransmit and
 *               unwraps BT_CMD_RSP (strips the 2-byte req_seq). Consumers
 *               never see a frame.
 *
 *   /dev/wq_ota (frame-level, SVC 0x06 legacy OTA + 0x13 OTA_DATA) —
 *               whole wire frames in and out, verbatim. Fragment batching,
 *               sequence and durable-resume belong to the userspace OTA
 *               tool (rg_ota_cli keeps them when moving from ttyS2).
 *
 *   /dev/wq_evt (payload-level, write-only) — one JSON line per write
 *               leaves as a BT_CMD_IND (0x04/0x03): the companion notifies
 *               the PHONE with it verbatim, no request behind it. The
 *               bridge paces it with the same credits as reply fragments.
 *
 *   /dev/wq_ctl (payload-level, SVC 0x10 CTRL) — the daemons' generic
 *               control path for the commands the driver does not own:
 *               a write is {cmd:u8, payload...} and is the synchronous
 *               UART round trip itself; the REPLY {result:u8, body...}
 *               waits for the next read. A WQ error result is data
 *               (result = WQ_ERR_*); only a transport failure fails the
 *               write (-ETIMEDOUT, -EBUSY). One request slot per open file.
 */

#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "wq7036.h"

#define WQ_BT_TIMEOUT_MS	1500
#define WQ_BT_CMD_JSON_LINE	0x10

struct wq_msg {
	struct list_head	node;
	u16			len;
	u8			data[];
};

struct wq_chardev {
	struct miscdevice	mdev;
	bool			frame_level;	/* ota=true, bt=false */
	struct wq_handler	h;		/* per-device service claim */
	u8			bt_seq;		/* inner BT_CMD seq */
	u8			last_req_seq;	/* SEQ of the last phone REQ frame */
	u32			dup_reqs;	/* retransmitted REQ frames dropped */
	spinlock_t		qlock;
	struct list_head	q;
	wait_queue_head_t	waitq;
};

static struct wq7036 *g_wq;
static struct wq_chardev wq_bt;
static struct wq_chardev wq_ota;
static struct wq_chardev wq_evt;

/* ---------- rx queue ---------- */
static int wq_q_push(struct wq_chardev *c, const void *data, u16 len)
{
	struct wq_msg *m = kmalloc(struct_size(m, data, len), GFP_KERNEL);
	unsigned long flags;

	if (!m)
		return -ENOMEM;
	m->len = len;
	memcpy(m->data, data, len);
	spin_lock_irqsave(&c->qlock, flags);
	list_add_tail(&m->node, &c->q);
	spin_unlock_irqrestore(&c->qlock, flags);
	wake_up_interruptible(&c->waitq);
	return 0;
}

static struct wq_msg *wq_q_pop(struct wq_chardev *c)
{
	struct wq_msg *m = NULL;
	unsigned long flags;

	spin_lock_irqsave(&c->qlock, flags);
	if (!list_empty(&c->q)) {
		m = list_first_entry(&c->q, struct wq_msg, node);
		list_del(&m->node);
	}
	spin_unlock_irqrestore(&c->qlock, flags);
	return m;
}

/* Rebuild the full wire frame from a parsed view (payload pointer is only
 * valid during the handler call). */
static void wq_q_push_frame(struct wq_chardev *c, const struct wq_frame *f)
{
	u8 buf[WQ_MAX_FRAME];
	u16 len = WQ_MSGHDR_SIZE + f->plen, k = 0, crc;

	buf[k++] = WQ_SYNC0; buf[k++] = WQ_SYNC1; buf[k++] = 0;
	buf[k++] = f->type << 5;				/* no need_ack */
	buf[k++] = f->seq; buf[k++] = 0;
	buf[k++] = len & 0xFF; buf[k++] = len >> 8;
	buf[2] = (buf[3] + buf[4] + buf[5] + buf[6] + buf[7]) & 0xFF;
	buf[k++] = f->svc; buf[k++] = f->cmd;
	buf[k++] = f->plen & 0xFF; buf[k++] = f->plen >> 8;
	memcpy(buf + k, f->payload, f->plen);
	k += f->plen;
	/* CRC over the body */
	crc = 0xFFFF;
	for (u16 i = WQ_HDR_SIZE; i < WQ_HDR_SIZE + len; i++) {
		crc ^= (u16)buf[i] << 8;
		for (int b = 0; b < 8; b++)
			crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
	}
	buf[k++] = crc & 0xFF; buf[k++] = crc >> 8;
	wq_q_push(c, buf, k);
}

/* ---------- frame handlers (dispatch work context, may sleep) ---------- */
static void wq_bt_rx(struct wq7036 *wq, const struct wq_frame *f)
{
	/* BT_CMD_RSP (0x04/0x02): payload = req_seq u16 LE + JSON — strip it.
	 * BT_CMD_IND (0x04/0x03): plain JSON — pass as-is.
	 * BT_CMD_REQ (0x04/0x01): PHONE-initiated (GATT FF12 write -> WQ ->
	 *   us; vendor rg-btd.c: payload = {bt_cmd, seq u8, param_len u16
	 *   LE, param=JSON {"m","p"}}). Main bench direction — was silently
	 *   DROPPED (bench 2026-10-28: phone connected, cat /dev/wq_bt
	 *   empty, writes timed out). Strip the 4-byte BT wrapper, queue
	 *   the JSON, remember the frame SEQ for the reply write. */
	if (f->cmd == 0x01) {
		/* the companion retransmits a REQ (T_ack 200 ms) when our ACK is
		 * late; the retransmission carries the same SEQ — a second copy
		 * would make the bridge answer twice (bench 2026-11-30: every
		 * big reply arrived doubled). The ACK itself is sent above for
		 * every copy, so the retransmissions stop. */
		if (f->seq == wq_bt.last_req_seq) {
			wq_bt.dup_reqs++;
			return;
		}
		wq_bt.last_req_seq = f->seq;
		if (f->plen >= 4 && f->payload[0] == WQ_BT_CMD_JSON_LINE)
			wq_q_push(&wq_bt, f->payload + 4, f->plen - 4);
		else
			wq_q_push(&wq_bt, f->payload, f->plen);
	} else if (f->cmd == 0x02 && f->plen >= 2) {
		wq_q_push(&wq_bt, f->payload + 2, f->plen - 2);
	} else if (f->cmd == 0x03) {
		wq_q_push(&wq_bt, f->payload, f->plen);
	}
}

static void wq_ota_rx(struct wq7036 *wq, const struct wq_frame *f)
{
	wq_q_push_frame(&wq_ota, f);
}

static struct wq_handler wq_ota_h6 = { .svc = WQ_SVC_OTA_LEGACY, .rx = wq_ota_rx };
static struct wq_handler wq_ota_h13 = { .svc = WQ_SVC_OTA_DATA, .rx = wq_ota_rx };

/* ---------- file ops ---------- */
static int wq_cdev_open(struct inode *inode, struct file *file)
{
	struct wq_chardev *c = container_of(file->private_data,
					    struct wq_chardev, mdev);

	if (!g_wq)
		return -ENODEV;
	file->private_data = c;
	return 0;
}

static ssize_t wq_cdev_read(struct file *file, char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct wq_chardev *c = file->private_data;
	struct wq_msg *m;
	ssize_t n;

	if (count == 0)
		return 0;
	m = wq_q_pop(c);
	if (!m) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(c->waitq, (m = wq_q_pop(c))))
			return -ERESTARTSYS;
	}
	n = min_t(size_t, count, m->len);
	if (copy_to_user(ubuf, m->data, n))
		n = -EFAULT;
	kfree(m);
	return n;
}

static ssize_t wq_bt_write(struct file *file, const char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	u8 payload[2 + 508];
	u16 rsp_seq;

	if (count == 0 || count > 508)
		return -EINVAL;
	if (copy_from_user(payload + 2, ubuf, count))
		return -EFAULT;

	/* Reply path: BT_CMD_RSP payload = {req_seq u16 LE (= the REQ frame
	 * SEQ the phone's request arrived on), JSON}. The WQ strips the 2
	 * bytes and notifies the phone via GATT FF12 — a V881-initiated
	 * BT_CMD_REQ gets its RSP notified to the PHONE, never back to us,
	 * so the old request-style write always timed out (bench
	 * 2026-10-28). Writes here END at the phone; they do not
	 * round-trip back to this device. */
	rsp_seq = wq_bt.last_req_seq;
	payload[0] = rsp_seq & 0xFF;
	payload[1] = rsp_seq >> 8;

	return wq_send_rsp(g_wq, WQ_SVC_BT, 0x02, payload, 2 + count) ?: count;
}

static ssize_t wq_evt_write(struct file *file, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	u8 payload[508];

	if (count == 0 || count > sizeof(payload))
		return -EINVAL;
	if (copy_from_user(payload, ubuf, count))
		return -EFAULT;
	return wq_send_ind(g_wq, WQ_SVC_BT, 0x03, payload, count) ?: count;
}

/* ---------- /dev/wq_ctl: synchronous CTRL passthrough ---------- */
#define WQ_CTL_MAX 64			/* cmd + payload; result + body */

struct wq_ctl_file {
	struct mutex	lock;		/* one request per open file at a time */
	u8		reply[WQ_CTL_MAX];
	u16		reply_len;
};

static int wq_ctl_open(struct inode *inode, struct file *file)
{
	struct wq_ctl_file *f;

	if (!g_wq)
		return -ENODEV;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	mutex_init(&f->lock);
	file->private_data = f;
	return 0;
}

static int wq_ctl_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static ssize_t wq_ctl_read(struct file *file, char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	struct wq_ctl_file *f = file->private_data;
	ssize_t n;

	mutex_lock(&f->lock);
	n = f->reply_len;
	if (n > 0) {
		n = min_t(ssize_t, n, count);
		if (copy_to_user(ubuf, f->reply, n))
			n = -EFAULT;
		else
			f->reply_len = 0;
	}
	mutex_unlock(&f->lock);
	return n;
}

static ssize_t wq_ctl_write(struct file *file, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct wq_ctl_file *f = file->private_data;
	u8 req[WQ_CTL_MAX], body[WQ_CTL_MAX - 1];
	u16 body_len = sizeof(body);
	u8 result = WQ_ERR_UNKNOWN;
	ssize_t ret;

	if (count == 0 || count > sizeof(req))
		return -EINVAL;
	if (copy_from_user(req, ubuf, count))
		return -EFAULT;
	mutex_lock(&f->lock);
	ret = wq_send_req_sync_once(g_wq, WQ_SVC_CTRL, req[0], req + 1,
				    count - 1, &result, body, &body_len, 1000);
	if (ret == -ETIMEDOUT || ret == -EBUSY) {
		mutex_unlock(&f->lock);
		return ret;
	}
	/* ret == 0 or -EIO (WQ answered with an error result): both are data */
	f->reply[0] = result;
	memcpy(f->reply + 1, body, body_len);
	f->reply_len = 1 + body_len;
	mutex_unlock(&f->lock);
	return count;
}

static ssize_t wq_ota_write(struct file *file, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	u8 frame[WQ_MAX_FRAME];
	u8 type, svc;
	u16 flen;

	if (count < WQ_HDR_SIZE + WQ_CRC_SIZE || count > WQ_MAX_FRAME)
		return -EINVAL;
	if (copy_from_user(frame, ubuf, count))
		return -EFAULT;

	type = (frame[3] >> 5) & 7;
	flen = frame[6] | (frame[7] << 8);
	svc = flen >= WQ_MSGHDR_SIZE ? frame[WQ_HDR_SIZE] : 0;

	/* this device carries ONLY the OTA services */
	if (type != WQ_FRAME_ACK && svc != WQ_SVC_OTA_LEGACY &&
	    svc != WQ_SVC_OTA_DATA)
		return -EINVAL;

	return wq_send_raw(g_wq, frame, count) ?: count;
}

static __poll_t wq_cdev_poll(struct file *file, poll_table *wait)
{
	struct wq_chardev *c = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &c->waitq, wait);
	if (!list_empty(&c->q))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static const struct file_operations wq_bt_fops = {
	.owner		= THIS_MODULE,
	.open		= wq_cdev_open,
	.read		= wq_cdev_read,
	.write		= wq_bt_write,
	.poll		= wq_cdev_poll,
};

static const struct file_operations wq_ota_fops = {
	.owner		= THIS_MODULE,
	.open		= wq_cdev_open,
	.read		= wq_cdev_read,
	.write		= wq_ota_write,
	.poll		= wq_cdev_poll,
};

static const struct file_operations wq_evt_fops = {
	.owner		= THIS_MODULE,
	.open		= wq_cdev_open,
	.write		= wq_evt_write,
};

static const struct file_operations wq_ctl_fops = {
	.owner		= THIS_MODULE,
	.open		= wq_ctl_open,
	.release	= wq_ctl_release,
	.read		= wq_ctl_read,
	.write		= wq_ctl_write,
	.llseek		= no_llseek,
};

static struct miscdevice wq_ctl_mdev = {
	.minor		= MISC_DYNAMIC_MINOR,
	.name		= "wq_ctl",
	.fops		= &wq_ctl_fops,
};

/* ---------- init/exit (strong symbols over the weak core stubs) ---------- */
static void wq_cdev_setup(struct wq_chardev *c, const char *name,
			  const struct file_operations *fops, u8 svc,
			  void (*rx)(struct wq7036 *, const struct wq_frame *),
			  bool frame_level)
{
	spin_lock_init(&c->qlock);
	INIT_LIST_HEAD(&c->q);
	init_waitqueue_head(&c->waitq);
	c->frame_level = frame_level;
	c->h.svc = svc;
	c->h.rx = rx;
	c->mdev.name = name;
	c->mdev.fops = fops;
	c->mdev.minor = MISC_DYNAMIC_MINOR;
}

int wq_children_init(struct wq7036 *wq)
{
	int ret;

	g_wq = wq;

	wq_cdev_setup(&wq_bt, "wq_bt", &wq_bt_fops, WQ_SVC_BT, wq_bt_rx, false);
	wq_cdev_setup(&wq_ota, "wq_ota", &wq_ota_fops, WQ_SVC_OTA_LEGACY,
		      wq_ota_rx, true);

	ret = misc_register(&wq_bt.mdev);
	if (ret) {
		dev_err(wq->dev, "wq_bt register failed: %d\n", ret);
		return ret;
	}
	ret = misc_register(&wq_ota.mdev);
	if (ret) {
		dev_err(wq->dev, "wq_ota register failed: %d\n", ret);
		misc_deregister(&wq_bt.mdev);
		return ret;
	}
	wq_cdev_setup(&wq_evt, "wq_evt", &wq_evt_fops, WQ_SVC_BT, NULL, false);
	ret = misc_register(&wq_evt.mdev);
	if (ret) {
		dev_err(wq->dev, "wq_evt register failed: %d\n", ret);
		misc_deregister(&wq_ota.mdev);
		misc_deregister(&wq_bt.mdev);
		return ret;
	}

	wq_core_register_handler(wq, &wq_bt.h);
	wq_core_register_handler(wq, &wq_ota_h6);
	wq_core_register_handler(wq, &wq_ota_h13);

	ret = misc_register(&wq_ctl_mdev);
	if (ret) {
		dev_err(wq->dev, "wq_ctl register failed: %d\n", ret);
		return ret;
	}

	/* keys + LED phases (P2) — tolerate absence while landing */
	ret = wq_keys_init(wq);
	if (ret)
		dev_err(wq->dev, "keys init failed: %d\n", ret);
	ret = wq_led_init(wq);
	if (ret)
		dev_err(wq->dev, "led init failed: %d\n", ret);

	ret = wq_codec_init(wq);
	if (ret)
		dev_err(wq->dev, "codec init failed: %d\n", ret);

	dev_info(wq->dev, "passthrough devices up: /dev/wq_bt /dev/wq_ota /dev/wq_evt /dev/wq_ctl\n");
	return 0;
}

void wq_children_exit(struct wq7036 *wq)
{
	struct wq_msg *m;

	/* handlers die with the module; the core list is per-probe anyway */
	misc_deregister(&wq_ctl_mdev);
	misc_deregister(&wq_bt.mdev);
	misc_deregister(&wq_ota.mdev);
	misc_deregister(&wq_evt.mdev);
	while ((m = wq_q_pop(&wq_bt)))
		kfree(m);
	while ((m = wq_q_pop(&wq_ota)))
		kfree(m);
	g_wq = NULL;
}

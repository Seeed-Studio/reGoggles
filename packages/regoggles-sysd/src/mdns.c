/* mdns.c — _regoggles._tcp.local responder + peer browse, C port of the
 * python regoggles-mdns package (2026-11-16), folded into sysd to drop
 * the ~8 MB python process. Also fixes the TXT parse: DNS TXT rdata is
 * a sequence of LENGTH-PREFIXED strings, not NUL-separated (the python
 * browse's split-on-NUL is why model/fw/slot always came back empty).
 *
 * Responder: answers PTR/ANY questions for the service with
 * PTR(answer) + SRV/TXT/A(additional), echoing the question section;
 * replies unicast to legacy queriers (source port != 5353) and to the
 * group otherwise (one send per interface: no route leads to the group).
 * One unsolicited announce burst at init and on the 15 s refresh
 * (rejoins groups for late interfaces).
 *
 * Browse: legacy-unicast querier — ephemeral port, QU bit, question sent
 * to the multicast group AND the subnet-directed broadcast (IGMP-
 * snooping APs filter the group across the WiFi-wired bridge while
 * unicast/broadcast always pass); replies arrive unicast, SRV.target is
 * joined against the A records. Runs inline in discovery.list.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <stdint.h>
#include <unistd.h>
#include <time.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <libubox/uloop.h>

#include "sysd.h"

#define MDNS_GROUP "224.0.0.251"
#define MDNS_PORT 5353
#define SVC "_regoggles._tcp.local"

static int resp_fd = -1;
static struct uloop_fd resp_ufd;
static struct uloop_timeout refresh_timer;

/* ── wire format ─────────────────────────────────────────────── */

static int dn_encode(const char *name, unsigned char *out, int max)
{
	int used = 0;
	const char *p = name;
	while (*p) {
		const char *dot = strchr(p, '.');
		int len = dot ? (int)(dot - p) : (int)strlen(p);
		if (len < 1 || len > 63 || used + 1 + len + 1 > max)
			return -1;
		out[used++] = (unsigned char)len;
		memcpy(out + used, p, len);
		used += len;
		if (!dot)
			break;
		p = dot + 1;
	}
	out[used++] = 0;
	return used;
}

/* Parse a (possibly compressed) name into `out` WITHOUT the trailing
 * dot. 0 on success, -1 malformed. `end_out` gets the offset just past
 * the name at its ORIGINAL location. */
static int dn_parse(const unsigned char *pkt, int plen, int off,
		    char *out, int outmax, int *end_out)
{
	int jumps = 0, saved_end = -1, o = off, w = 0;
	if (out && outmax > 0)
		out[0] = '\0';
	while (1) {
		if (o >= plen || jumps > 16)
			return -1;
		int l = pkt[o];
		if (l == 0) {
			if (saved_end < 0)
				saved_end = o + 1;
			if (end_out)
				*end_out = saved_end;
			if (out && w > 0 && out[w - 1] == '.')
				w--;
			if (out)
				out[w] = '\0';
			return 0;
		}
		if ((l & 0xC0) == 0xC0) {
			if (o + 1 >= plen)
				return -1;
			if (saved_end < 0)
				saved_end = o + 2;
			o = ((l & 0x3F) << 8) | pkt[o + 1];
			jumps++;
			continue;
		}
		if (o + 1 + l > plen)
			return -1;
		if (out) {
			if (w + l + 1 >= outmax)
				return -1;
			memcpy(out + w, pkt + o + 1, l);
			w += l;
			out[w++] = '.';
		}
		o += 1 + l;
	}
}

/* ── identity (same sources the python responder read) ───────── */

static void mdns_identity_refresh(char *label, int llen, char *fw, int flen,
				  char *slot, int slen);

static void mdns_identity(char *label, int llen, char *fw, int flen,
			  char *slot, int slen)
{
	/* stable for one boot and read with a fork (fw_printenv): once */
	static char s_label[64], s_fw[64], s_slot[8];
	static int done;
	if (!done) {
		done = 1;
		mdns_identity_refresh(s_label, sizeof(s_label), s_fw,
				      sizeof(s_fw), s_slot, sizeof(s_slot));
	}
	snprintf(label, llen, "%s", s_label);
	snprintf(fw, flen, "%s", s_fw);
	snprintf(slot, slen, "%s", s_slot);
}

static void mdns_identity_refresh(char *label, int llen, char *fw, int flen,
				  char *slot, int slen)
{
	/* the label is the first 8 characters of the serial (same serial as
	 * sys.info / the manifest); the instance name is the device name */
	char serial[64];
	sysd_device_serial(serial, sizeof(serial));
	snprintf(label, llen, "%.8s", serial);
	if (!label[0])
		snprintf(label, llen, "regoggles");

	env_key("/etc/regoggles_version", "REGOOGLES_VERSION", fw, flen, "");

	char out[64];
	if (sysd_run_cmd("fw_printenv -n boot_partition 2>/dev/null",
			 out, sizeof(out), 3) == 0 && out[0])
		snprintf(slot, slen, "%s", strstr(out, "bootB") ? "B" : "A");
	else
		slot[0] = '\0';
}

/* ── responder ───────────────────────────────────────────────── */

static int local_addrs(char addrs[][INET_ADDRSTRLEN], int max)
{
	struct ifaddrs *ifa = NULL;
	int n = 0;
	if (getifaddrs(&ifa) != 0)
		return 0;
	for (struct ifaddrs *i = ifa; i && n < max; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
			continue;
		if (i->ifa_flags & IFF_LOOPBACK || !(i->ifa_flags & IFF_UP))
			continue;
		struct sockaddr_in *sin = (struct sockaddr_in *)i->ifa_addr;
		inet_ntop(AF_INET, &sin->sin_addr, addrs[n++], INET_ADDRSTRLEN);
	}
	freeifaddrs(ifa);
	return n;
}

static int mdns_socket(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a = {
		.sin_family = AF_INET,
		.sin_port = htons(MDNS_PORT),
		.sin_addr.s_addr = INADDR_ANY,
	};
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

/* The interfaces the group goes out on, by index: the USB and hotspot
 * links share one address here, so an address would name one of them. */
static int mc_ifaces(int idx[], int max)
{
	struct ifaddrs *ifa = NULL;
	int n = 0;

	if (getifaddrs(&ifa) != 0)
		return 0;
	for (struct ifaddrs *i = ifa; i && n < max; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET ||
		    (i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_UP))
			continue;
		int ifindex = (int)if_nametoindex(i->ifa_name);
		int seen = 0;

		for (int k = 0; k < n; k++)
			seen |= idx[k] == ifindex;
		if (ifindex && !seen)
			idx[n++] = ifindex;
	}
	freeifaddrs(ifa);
	return n;
}

static void group_join_all(int fd)
{
	int idx[8];
	int n = mc_ifaces(idx, 8);

	for (int k = 0; k < n; k++) {
		struct ip_mreqn mreq;
		memset(&mreq, 0, sizeof(mreq));
		inet_pton(AF_INET, MDNS_GROUP, &mreq.imr_multiaddr);
		mreq.imr_ifindex = idx[k];
		setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
			   &mreq, sizeof(mreq));   /* EADDRINUSE == fine */
	}
}

/* No route leads to the group on this board (the hotspot and USB links
 * carry no default route), so an unnamed send fails with ENETUNREACH:
 * one send per interface with the interface named. */
static void mc_send(int fd, const unsigned char *buf, int len)
{
	struct sockaddr_in dst = {
		.sin_family = AF_INET,
		.sin_port = htons(MDNS_PORT),
	};
	inet_pton(AF_INET, MDNS_GROUP, &dst.sin_addr);
	int idx[8];
	int n = mc_ifaces(idx, 8);

	for (int k = 0; k < n; k++) {
		struct ip_mreqn mreq;
		memset(&mreq, 0, sizeof(mreq));
		mreq.imr_ifindex = idx[k];
		if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF,
			       &mreq, sizeof(mreq)) == 0)
			sendto(fd, buf, len, 0, (struct sockaddr *)&dst,
			       sizeof(dst));
	}
}

/* One reply burst: PTR in answer, SRV/TXT/A in additional. `qsec` (may
 * be NULL) is a raw question section to echo; qd its question count. */
static int build_reply(unsigned char *out, const unsigned char *qsec,
		       int qsec_len, int qd)
{
	char label[64], fw[64], slot[8];
	mdns_identity(label, sizeof(label), fw, sizeof(fw), slot, sizeof(slot));
	/* the device name is the instance and the host record (sys.name) */
	char host[96], instance[96];
	snprintf(host, sizeof(host), "%s.local", sysd_device_name());
	snprintf(instance, sizeof(instance), "%s", sysd_device_name());
	char svc_inst[160];
	snprintf(svc_inst, sizeof(svc_inst), "%s.%s", instance, SVC);

	char addrs[8][INET_ADDRSTRLEN];
	int naddrs = local_addrs(addrs, 8);
	if (!naddrs)
		return 0;

	unsigned char *p = out;
	p[2] = 0x84; p[3] = 0x00;			/* QR|AA */
	p[4] = 0; p[5] = qd;
	p[6] = 0; p[7] = 1;				/* an: PTR */
	p[8] = 0; p[9] = 0;				/* ns */
	p[10] = 0; p[11] = (unsigned char)(2 + naddrs);	/* ar: SRV,TXT,A.. */
	p += 12;
	if (qsec && qsec_len > 0) {
		memcpy(p, qsec, qsec_len);
		p += qsec_len;
	}

	unsigned char *rd = p + 600;	/* scratch well inside the buffer */
	int rl = dn_encode(svc_inst, rd, 200);
	int n = dn_encode(SVC, p, 512);
	p += n;
	p[0] = 0; p[1] = 12;				/* PTR */
	p[2] = 0; p[3] = 0;				/* class IN */
	p[4] = 0; p[5] = 0; p[6] = 0x11; p[7] = 0x94;	/* ttl 4500 */
	p[8] = rl >> 8; p[9] = rl & 0xFF;
	memcpy(p + 10, rd, rl);
	p += 10 + rl;

	/* SRV: prio 0 weight 0 port 80 (the gateway's port) target host */
	unsigned char sv[220];
	sv[0] = sv[1] = sv[2] = sv[3] = 0;
	sv[4] = 0x00; sv[5] = 0x50;			/* 80 */
	int sl = dn_encode(host, sv + 6, sizeof(sv) - 6);
	n = dn_encode(svc_inst, p, 512);
	p += n;
	p[0] = 0; p[1] = 33;
	p[2] = 0; p[3] = 0;
	p[4] = 0; p[5] = 0; p[6] = 0; p[7] = 120;
	p[8] = (6 + sl) >> 8; p[9] = (6 + sl) & 0xFF;
	memcpy(p + 10, sv, 6 + sl);
	p += 10 + 6 + sl;

	/* TXT: length-prefixed chunks */
	unsigned char txt[512];
	int tl = 0;
	const char *kv[4];
	char bufs[4][96];
	snprintf(bufs[0], sizeof(bufs[0]), "model=reGoggles");
	snprintf(bufs[1], sizeof(bufs[1]), "fw=%s", fw);
	snprintf(bufs[2], sizeof(bufs[2]), "slot=%s", slot);
	/* owner's fast-path rule: the TXT also carries the device IP, so a
	 * TXT-only listener finds the address without the SRV/A join */
	snprintf(bufs[3], sizeof(bufs[3]), "ip=%s", addrs[0]);
	for (int i = 0; i < 4; i++) {
		kv[i] = bufs[i];
		int kl = strlen(kv[i]);
		if (tl + 1 + kl < (int)sizeof(txt)) {
			txt[tl++] = (unsigned char)kl;
			memcpy(txt + tl, kv[i], kl);
			tl += kl;
		}
	}
	n = dn_encode(svc_inst, p, 512);
	p += n;
	p[0] = 0; p[1] = 16;
	p[2] = 0; p[3] = 0;
	p[4] = 0; p[5] = 0; p[6] = 0; p[7] = 120;
	p[8] = tl >> 8; p[9] = tl & 0xFF;
	memcpy(p + 10, txt, tl);
	p += 10 + tl;

	/* A per interface */
	for (int i = 0; i < naddrs; i++) {
		struct in_addr ia;
		inet_pton(AF_INET, addrs[i], &ia);
		n = dn_encode(host, p, 512);
		p += n;
		p[0] = 0; p[1] = 1;
		p[2] = 0; p[3] = 0;
		p[4] = 0; p[5] = 0; p[6] = 0; p[7] = 120;
		p[8] = 0; p[9] = 4;
		memcpy(p + 10, &ia, 4);
		p += 10 + 4;
	}
	return (int)(p - out);
}

static void resp_handle(struct uloop_fd *u, unsigned int events)
{
	(void)u; (void)events;
	unsigned char buf[1500];
	struct sockaddr_in from;
	socklen_t flen = sizeof(from);
	int r = recvfrom(resp_fd, buf, sizeof(buf), 0,
			 (struct sockaddr *)&from, &flen);
	if (r < 12)
		return;
	if (buf[2] & 0x80)
		return;			/* a response: our own, looped back */
	buf[0] = buf[1] = 0;
	int qd = (buf[4] << 8) | buf[5];
	int off = 12;
	char qname[160];
	int want = 0;
	for (int i = 0; i < qd; i++) {
		int end;
		if (dn_parse(buf, r, off, qname, sizeof(qname), &end) != 0)
			return;
		int qtype = (buf[end] << 8) | buf[end + 1];
		if (!strcasecmp(qname, SVC) && (qtype == 12 || qtype == 255))
			want = 1;
		off = end + 4;
	}
	if (!want)
		return;

	unsigned char out[1400];
	int olen = build_reply(out, buf + 12, off - 12, qd);
	if (olen <= 0)
		return;

	if (ntohs(from.sin_port) == MDNS_PORT) {
		mc_send(resp_fd, out, olen);
		return;
	}
	sendto(resp_fd, out, olen, 0, (struct sockaddr *)&from, sizeof(from));
}

static void announce(void)
{
	unsigned char out[1400];
	int olen = build_reply(out, NULL, 0, 0);   /* unsolicited */
	if (olen > 0)
		mc_send(resp_fd, out, olen);
}

static void refresh_tick(struct uloop_timeout *t)
{
	uloop_timeout_set(t, 15000);
	if (resp_fd < 0) {
		resp_fd = mdns_socket();
		if (resp_fd < 0)
			return;
		resp_ufd.fd = resp_fd;
		resp_ufd.cb = resp_handle;
		uloop_fd_add(&resp_ufd, ULOOP_READ);
	}
	group_join_all(resp_fd);
	announce();
}

void mdns_announce(void)
{
	if (resp_fd >= 0)
		announce();
}

void mdns_init(void)
{
	resp_fd = mdns_socket();
	if (resp_fd >= 0) {
		group_join_all(resp_fd);
		resp_ufd.fd = resp_fd;
		resp_ufd.cb = resp_handle;
		uloop_fd_add(&resp_ufd, ULOOP_READ);
		announce();
	}
	refresh_timer.cb = refresh_tick;
	uloop_timeout_set(&refresh_timer, 15000);
}

/* ── browse (legacy-unicast querier, inline for discovery.list) ── */
/* struct browse_row lives in sysd.h (single definition) */

static int row_by_instance(struct browse_row *rows, int n, const char *iname)
{
	for (int k = 0; k < n; k++) {
		char key[160];
		snprintf(key, sizeof(key), "%s.%s", rows[k].instance, SVC);
		if (!strcasecmp(key, iname))
			return k;
	}
	return -1;
}

static int ip_same_subnet(const char *a, uint32_t qip, uint32_t qmask)
{
	struct in_addr ia;
	if (!qmask || !inet_pton(AF_INET, a, &ia))
		return 0;
	return (ntohl(ia.s_addr) & qmask) == (qip & qmask);
}

/* qip/qmask: the querying interface's address — a multi-homed responder
 * answers with one A per interface (board-verified: a sim host answered
 * with its docker0 address last); prefer the A on OUR subnet so the
 * peer row points at a reachable address, not a random other NIC. */
static void browse_collect(int fd, int seconds, struct browse_row *rows,
			   int *n, int max, uint32_t qip, uint32_t qmask)
{
	time_t deadline = time(NULL) + seconds;
	while (*n < max) {
		fd_set rf;
		struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
		FD_ZERO(&rf);
		FD_SET(fd, &rf);
		if (select(fd + 1, &rf, NULL, NULL, &tv) <= 0) {
			if (time(NULL) >= deadline)
				return;
			continue;
		}
		unsigned char buf[1500];
		int r = recv(fd, buf, sizeof(buf), 0);
		if (r < 12)
			continue;
		if (time(NULL) >= deadline && *n)
			return;
		int qd = (buf[4] << 8) | buf[5];
		int counts = ((buf[6] << 8) | buf[7]) +
			     ((buf[8] << 8) | buf[9]) +
			     ((buf[10] << 8) | buf[11]);
		int off = 12;
		char scratch[160];
		for (int i = 0; i < qd; i++) {
			int end;
			if (dn_parse(buf, r, off, scratch, sizeof(scratch),
				     &end) != 0)
				break;
			off = end + 4;
		}
		for (int i = 0; i < counts; i++) {
			char name[160];
			int end;
			if (off + 10 > r ||
			    dn_parse(buf, r, off, name, sizeof(name), &end) != 0)
				break;
			off = end;
			int rtype = (buf[off] << 8) | buf[off + 1];
			int rlen = (buf[off + 8] << 8) | buf[off + 9];
			const unsigned char *rd = buf + off + 10;
			off += 10 + rlen;

			if (rtype == 12) {			/* PTR */
				char target[160];
				if (dn_parse(rd, rlen, 0, target, sizeof(target),
					     NULL) != 0)
					continue;
				/* suffix compare with a length guard: a short
				 * name would push target+len-SVC before the
				 * buffer start (pointer underflow on a
				 * malformed peer's answer) */
				size_t tlen = strlen(target);
				if (tlen > strlen("." SVC) &&
				    !strcasecmp(target + tlen - strlen("." SVC),
						"." SVC) &&
				    *n < max) {
					snprintf(rows[*n].instance,
						 sizeof(rows[*n].instance),
						 "%s", target);
					rows[*n].instance[strcspn(
						rows[*n].instance, ".")] = '\0';
					/* our own responder answers the
					 * browse's broadcast too */
					if (!strcasecmp(rows[*n].instance,
							sysd_device_name()))
						continue;
					rows[*n].ip[0] = rows[*n].host[0] = '\0';
					rows[*n].port = 0;
					(*n)++;
				}
			} else if (rtype == 33) {		/* SRV */
				int port = (rd[4] << 8) | rd[5];
				char tgt[128];
				if (dn_parse(rd, rlen, 6, tgt, sizeof(tgt),
					     NULL) != 0)
					continue;
				int k = row_by_instance(rows, *n, name);
				if (k >= 0) {
					rows[k].port = port;
					snprintf(rows[k].host,
						 sizeof(rows[k].host), "%s", tgt);
				}
			} else if (rtype == 1) {		/* A */
				char ip[INET_ADDRSTRLEN];
				inet_ntop(AF_INET, rd, ip, sizeof(ip));
				int same = ip_same_subnet(ip, qip, qmask);
				for (int k = 0; k < *n; k++) {
					if (!rows[k].host[0] ||
					    strcasecmp(rows[k].host, name))
						continue;
					if (same)
						snprintf(rows[k].ip,
							 sizeof(rows[k].ip),
							 "%s", ip);
					else if (!rows[k].ip[0])
						snprintf(rows[k].ip,
							 sizeof(rows[k].ip),
							 "%s", ip);
					/* else: keep the on-subnet address */
				}
			} else if (rtype == 16) {		/* TXT chunks */
				int to = 0, k = row_by_instance(rows, *n, name);
				if (k < 0)
					continue;
				while (to < rlen) {
					int cl = rd[to++];
					if (to + cl > rlen)
						break;
					char kv[96];
					int cpy = cl < (int)sizeof(kv) - 1
						  ? cl : (int)sizeof(kv) - 1;
					memcpy(kv, rd + to, cpy);
					kv[cpy] = '\0';
					to += cl;
					/* wire values are untrusted: keep only
					 * printable bytes, so a peer's malformed
					 * TXT chunk can't smuggle garbage into
					 * the discovery rows (the 2026-11-16
					 * "slot shows one garbage byte" class) */
					for (int w = 0; w < cpy; w++)
						if ((unsigned char)kv[w] < ' ' ||
						    (unsigned char)kv[w] > '~')
							kv[w] = '.';
					char *eq = strchr(kv, '=');
					if (!eq)
						continue;
					*eq = '\0';
					if (!strcasecmp(kv, "model"))
						snprintf(rows[k].model,
							 sizeof(rows[k].model),
							 "%s", eq + 1);
					else if (!strcasecmp(kv, "fw"))
						snprintf(rows[k].fw,
							 sizeof(rows[k].fw),
							 "%s", eq + 1);
					else if (!strcasecmp(kv, "slot"))
						snprintf(rows[k].slot,
							 sizeof(rows[k].slot),
							 "%s", eq + 1);
				}
			}
		}
	}
}

int mdns_browse(const char *iface, int timeout_s,
		struct browse_row *rows, int max)
{
	int n = 0;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return 0;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
	struct sockaddr_in b = { .sin_family = AF_INET };
	bind(fd, (struct sockaddr *)&b, sizeof(b));

	/* iface addr + netmask -> directed broadcast */
	char bcaddr[INET_ADDRSTRLEN] = "";
	struct ifreq ifr;
	int probe = socket(AF_INET, SOCK_DGRAM, 0);
	memset(&ifr, 0, sizeof(ifr));
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface);
	uint32_t ipn = 0, maskn = 0;
	if (ioctl(probe, SIOCGIFADDR, &ifr) == 0)
		ipn = ntohl(((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr);
	if (ioctl(probe, SIOCGIFNETMASK, &ifr) == 0)
		maskn = ntohl(((struct sockaddr_in *)&ifr.ifr_netmask)->sin_addr.s_addr);
	close(probe);
	if (ipn && maskn) {
		struct in_addr bcn = { .s_addr = htonl(ipn | ~maskn) };
		inet_ntop(AF_INET, &bcn, bcaddr, sizeof(bcaddr));
	}

	unsigned char q[200];
	int ql = 12;
	q[2] = 0; q[3] = 0x01;			/* RD */
	q[4] = 0; q[5] = 1;
	ql += dn_encode(SVC, q + ql, sizeof(q) - ql - 4);
	q[ql++] = 0; q[ql++] = 12;		/* PTR */
	q[ql++] = 0x80; q[ql++] = 0x01;		/* QU + IN */

	struct sockaddr_in dst = { .sin_family = AF_INET,
				   .sin_port = htons(MDNS_PORT) };
	inet_pton(AF_INET, MDNS_GROUP, &dst.sin_addr);
	sendto(fd, q, ql, 0, (struct sockaddr *)&dst, sizeof(dst));
	if (bcaddr[0]) {
		inet_pton(AF_INET, bcaddr, &dst.sin_addr);
		sendto(fd, q, ql, 0, (struct sockaddr *)&dst, sizeof(dst));
	}

	browse_collect(fd, timeout_s, rows, &n, max, ipn, maskn);
	close(fd);
	return n;
}

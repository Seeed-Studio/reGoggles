/* webrtc.c — libpeer sink for media-pipeline (see webrtc.h).
 * Ported from regoggles-webrtcd's webrtcd.c (bench shim): same local
 * HTTP signaling (POST /offer), same SDP surgery (mdns rewrite,
 * m-section alignment, H264 payload-type fix, packetization-mode and
 * msid injection) — those were hard-won interop fixes, keep them
 * byte-identical where possible. Differences from the shim:
 *  - frames arrive via webrtc_feed() from the media pipeline's feeder
 *    thread (the /tmp/h264.fifo tap is dead);
 *  - on_request_keyframe (PLI) is wired to the caller's force-IDR
 *    callback instead of being impossible;
 *  - single video media, no audio sender yet (real AENC lands with the
 *    C5 recording work).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#include "peer.h"
#include "peer_connection.h"
#include "webrtc.h"

#define WRTC_MAX_PEERS 4
#define WRTC_HANDSHAKE_TIMEOUT_S 25

struct wrtc_inst;
struct wrtc_peer {
	PeerConnection *pc;
	volatile PeerConnectionState state;
	volatile int stopping;
	int in_use;
	const char *answer;
	pthread_mutex_t lock;
	struct wrtc_inst *inst;
	time_t created_at;
};

struct wrtc_inst {
	volatile int running;
	int cam;
	pthread_mutex_t peers_lock;
	pthread_cond_t peers_cv;
	struct wrtc_peer *peers[WRTC_MAX_PEERS];
	void (*force_idr)(void);
};
static struct wrtc_inst WI[RG_WEBRTC_MAX];
static int peer_inited;

static void peer_destroy(struct wrtc_peer *p)
{
	if (!p)
		return;
	pthread_mutex_lock(&p->lock);
	if (p->pc)
		peer_connection_destroy(p->pc);
	p->pc = NULL;
	free((void *)p->answer);
	p->answer = NULL;
	pthread_mutex_unlock(&p->lock);
	pthread_mutex_destroy(&p->lock);
	free(p);
}

/* ── player page (served at GET /) ──────────────────────────────── */

static const char PAGE[] =
"<!doctype html><html><head><meta charset=\"utf-8\">"
"<meta name=viewport content=\"width=device-width,initial-scale=1\"></head>"
"<body style=background:#111;color:#eee;margin:2em;font-family:sans-serif>"
"<h2 style=margin-top:0>reGoggles</h2>"
"<video id=v autoplay playsinline controls style=max-width:640px;width:100%;background:#000></video>"
"<pre id=s style=color:#8f8></pre>"
"<button id=btn style=padding:12px 32px;font-size:18px;background:#3fae49;color:#fff;border:none;border-radius:6px;cursor:pointer>Start</button>"
"<script>"
"var pc;var vt=null;"
"document.getElementById('btn').onclick=function(){"
"this.remove();s.textContent='negotiating...';"
"pc=new RTCPeerConnection();"
/* libpeer only answers m=video when the offer carries a video SSRC
 * (its sdp_video gate: remote_vssrc>0) — so the page must SEND a
 * token track. A 160x90 canvas at 1fps is negligible. */
"var cv=document.createElement('canvas');cv.width=160;cv.height=90;"
"var cs=cv.captureStream(1);"
"pc.addTrack(cs.getVideoTracks()[0],cs);"
"pc.createDataChannel('ctl');"
"pc.ontrack=function(e){if(e.track.kind==='video')vt=e.track;"
"if(vt){v.srcObject=new MediaStream([vt]);v.play().catch(function(err){s.textContent+=' play:'+err.name;});}};"
"pc.oniceconnectionstatechange=function(){s.textContent+='\\nice: '+pc.iceConnectionState;};"
"pc.createOffer().then(function(o){return pc.setLocalDescription(o)})"
".then(function(){return new Promise(function(r){"
"if(pc.iceGatheringState=='complete')return r();"
"pc.addEventListener('icegatheringstatechange',function(){"
"if(pc.iceGatheringState=='complete')r();});"
"setTimeout(r,2000);})})"
".then(function(){return fetch('/offer',{method:'POST',body:pc.localDescription.sdp})})"
".then(function(r){return r.text()})"
".then(function(a){return pc.setRemoteDescription({type:'answer',sdp:a});})"
".catch(function(e){s.textContent+='\\nERR: '+e;});};"
"<\/script></body></html>";

/* ── libpeer wiring ─────────────────────────────────────────────── */

static void on_candidate_ready(char *description, void *ud)
{
	struct wrtc_peer *p = ud;
	pthread_mutex_lock(&p->lock);
	free((void *)p->answer);
	p->answer = strdup(description);              /* full SDP + candidates */
	pthread_mutex_unlock(&p->lock);
	fprintf(stderr, "webrtc: answer ready (%zu bytes)\n", strlen(description));
}

static void on_state(PeerConnectionState state, void *ud)
{
	struct wrtc_peer *p = ud;
	p->state = state;
	if (state == PEER_CONNECTION_CONNECTED && p->inst && p->inst->force_idr)
		p->inst->force_idr();
}

static void on_keyframe(void *ud)
{
	struct wrtc_peer *p = ud;
	struct wrtc_inst *w = p->inst;
	if (w->force_idr)
		w->force_idr();
}

static void *peer_task(void *arg)
{
	struct wrtc_peer *p = arg;
	struct wrtc_inst *w = p->inst;
	while (w->running && !p->stopping) {
		peer_connection_loop(p->pc);
		PeerConnectionState st = p->state;
		if (st == PEER_CONNECTION_CLOSED || st == PEER_CONNECTION_FAILED ||
		    st == PEER_CONNECTION_DISCONNECTED)
			break;
		if (st != PEER_CONNECTION_CONNECTED &&
		    time(NULL) - p->created_at > WRTC_HANDSHAKE_TIMEOUT_S) {
			fprintf(stderr, "webrtc[%d]: peer handshake timeout\n", w->cam);
			break;
		}
		usleep(1000);
	}
	pthread_mutex_lock(&w->peers_lock);
	for (int i = 0; i < WRTC_MAX_PEERS; i++)
		if (w->peers[i] == p)
			w->peers[i] = NULL;
	while (p->in_use > 0)
		pthread_cond_wait(&w->peers_cv, &w->peers_lock);
	int active = 0;
	for (int i = 0; i < WRTC_MAX_PEERS; i++)
		if (w->peers[i])
			active++;
	pthread_mutex_unlock(&w->peers_lock);
	fprintf(stderr, "webrtc[%d]: peer closed (%d active)\n", w->cam, active);
	peer_destroy(p);
	return NULL;
}

static PeerConnection *make_pc(struct wrtc_peer *p)
{
	PeerConfiguration config = {
		.ice_servers = {{0}},
		.datachannel = DATA_CHANNEL_STRING,
		.video_codec = CODEC_H264,
		.audio_codec = CODEC_PCMA,
		.on_request_keyframe = on_keyframe,
	};
	config.user_data = p;
	PeerConnection *pc = peer_connection_create(&config);
	peer_connection_oniceconnectionstatechange(pc, on_state);
	peer_connection_onicecandidate(pc, on_candidate_ready);
	return pc;
}

/* ── SDP surgery (ported verbatim from the bench shim) ──────────── */

/* Chrome obfuscates host candidates as mDNS "<uuid>.local" names;
 * libpeer must resolve a real address to form a pair. */
static void offer_rewrite_mdns(char *offer)
{
	char *line = offer;
	while ((line = strstr(line, "a=candidate:")) != NULL) {
		char *eol = strchr(line, '\n');
		if (!eol)
			break;
		char *tok = line;
		for (int i = 0; i < 4; i++) {              /* skip to token 5 */
			tok = strchr(tok, ' ');
			if (!tok)
				break;
			tok++;
		}
		if (tok) {
			char *sp = strchr(tok, ' ');
			size_t hl = sp ? (size_t)(sp - tok) : 0;
			if (hl > 6 && !strcmp(tok + hl - 6, ".local")) {
				char host[128];
				memcpy(host, tok, hl < sizeof host ? hl : sizeof host - 1);
				host[hl < sizeof host ? hl : sizeof host - 1] = 0;
				struct addrinfo hints = {.ai_family = AF_INET}, *res;
				if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
					char ip[INET_ADDRSTRLEN] = "";
					getnameinfo(res->ai_addr, res->ai_addrlen,
						    ip, sizeof ip, NULL, 0, NI_NUMERICHOST);
					freeaddrinfo(res);
					if (ip[0]) {
						size_t il = strlen(ip);
						if (il <= hl) {
							memmove(tok, ip, il);
							memmove(tok + il, sp, strlen(sp) + 1);
							eol = strchr(line, '\n');
						}
					}
				}
			}
		}
		line = eol + 1;
	}
}

/* Reorder/rename the answer's m-sections to match the offer's order —
 * libpeer emits application(0)/video(1)/audio(2) unconditionally, but
 * the browser's offer may order them differently (BUNDLE mids must
 * align). Pure text surgery; this adapter's responsibility. */
static void sdp_align_answer(const char *offer, const char *answer,
			     char *out, size_t cap)
{
	const char *kinds[8];
	int nkind = 0;
	for (const char *p = offer; (p = strstr(p, "\nm=")) && nkind < 8; ) {
		p += 3;
		const char *e = strchr(p, ' ');
		size_t kl = e ? (size_t)(e - p) : 0;
		if (!kl)
			break;
		char *k = malloc(kl + 1);
		memcpy(k, p, kl);
		k[kl] = 0;
		kinds[nkind++] = k;
	}
	char *ac = strdup(answer);
	char *secs[8] = {0};
	int nsec = 0;
	for (char *p = ac; (p = strstr(p, "\nm=")) && nsec < 8; ) {
		*p = 0;
		p += 1;
		secs[nsec++] = p;
	}
	size_t olen = 0;
	for (const char *p = ac; *p && olen < cap - 1; p++) {
		if (!strncmp(p, "a=group:BUNDLE", 14)) {
			while (*p && *p != '\n')
				p++;
			olen += snprintf(out + olen, cap - olen, "a=group:BUNDLE");
			for (int i = 0; i < nkind; i++)
				olen += snprintf(out + olen, cap - olen, " %d", i);
			olen += snprintf(out + olen, cap - olen, "\r\n");
			if (!*p)
				break;
			continue;
		}
		out[olen++] = *p;
	}
	out[olen] = 0;
	char rescued[1024];
	size_t rlen = 0;
	rescued[0] = 0;
	for (int s = 0; s < nsec; s++) {
		for (char *p = secs[s]; p && *p; ) {
			char *nl = strchr(p, '\n');
			if (!nl)
				nl = p + strlen(p);
			if (!strncmp(p, "a=candidate:", 12)) {
				size_t ll = (size_t)(nl - p);
				if (ll && p[ll - 1] == '\r')
					ll--;
				if (rlen + ll + 2 < sizeof rescued) {
					memcpy(rescued + rlen, p, ll);
					rlen += ll;
					rescued[rlen++] = '\r';
					rescued[rlen++] = '\n';
					rescued[rlen] = 0;
				}
			}
			p = *nl ? nl + 1 : NULL;
		}
	}
	for (int i = 0; i < nkind; i++) {
		const char *sec = NULL;
		for (int s = 0; s < nsec; s++)
			if (secs[s] && !strncmp(secs[s] + 2, kinds[i], strlen(kinds[i]))) {
				sec = secs[s];
				break;
			}
		while (olen && (out[olen - 1] == '\r' || out[olen - 1] == '\n'))
			olen--;
		olen += snprintf(out + olen, cap - olen, "\r\n");
		if (!sec) {
			olen += snprintf(out + olen, cap - olen,
					 "m=%s 0 UDP/TLS/RTP/SAVPF 0\r\n", kinds[i]);
			continue;
		}
		olen += snprintf(out + olen, cap - olen, "m=%s", kinds[i]);
		for (const char *p = sec + 2 + strlen(kinds[i]);
		     *p && olen < cap - 2; p++) {
			if (!strncmp(p, "a=ssrc:", 7) &&
			    !strncmp(sec, "m=video", 7) && olen + 60 < cap) {
				olen += snprintf(out + olen, cap - olen,
						 "a=msid:rgstream rgvideo\r\n");
			}
			if (!strncmp(p, "a=mid:", 6)) {
				while (*p && *p != '\n')
					p++;
				olen += snprintf(out + olen, cap - olen,
						 "a=mid:%d\r\n", i);
				if (!*p)
					break;
				continue;
			}
			out[olen++] = *p;
		}
		out[olen] = 0;
	}
	if (rlen && olen + rlen < cap - 1) {
		char *first_m = strstr(out, "\nm=");
		char *second_m = first_m ? strstr(first_m + 1, "\nm=") : NULL;
		if (second_m) {
			size_t head_len = (size_t)(second_m - out) + 1;
			memmove(out + head_len + rlen, out + head_len,
				olen - head_len + 1);
			memcpy(out + head_len, rescued, rlen);
			olen += rlen;
		} else {
			memcpy(out + olen, rescued, rlen);
			out[olen + rlen] = 0;
		}
	}
	free(ac);
	for (int i = 0; i < nkind; i++)
		free((void *)kinds[i]);
}

/* ── HTTP signaling ──────────────────────────────────────────────── */

static void handle(int cfd, struct wrtc_inst *w)
{
	char req[16384];
	size_t got = 0;
	while (got < sizeof req - 1) {
		ssize_t n = read(cfd, req + got, sizeof req - 1 - got);
		if (n <= 0) { close(cfd); return; }
		got += (size_t)n;
		req[got] = 0;
		char *cl = strcasestr(req, "content-length:");
		if (strstr(req, "\r\n\r\n") && cl) {
			size_t want = (size_t)atoi(cl + 15);
			char *body = strstr(req, "\r\n\r\n") + 4;
			while ((size_t)(got - (body - req)) < want) {
				ssize_t m = read(cfd, req + got, sizeof req - 1 - got);
				if (m <= 0) break;
				got += (size_t)m;
				req[got] = 0;
			}
			break;
		}
		if (strstr(req, "\r\n\r\n"))
			break;
	}
	char head[512];
	if (!strncmp(req, "GET /", 5)) {
		snprintf(head, sizeof head,
			 "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n"
			 "Access-Control-Allow-Origin: *\r\n"
			 "Content-Length: %zu\r\nConnection: close\r\n\r\n",
			 strlen(PAGE));
		write(cfd, head, strlen(head));
		write(cfd, PAGE, strlen(PAGE));
	} else if (!strncmp(req, "POST /offer", 11)) {
		char *body = strstr(req, "\r\n\r\n") + 4;
		offer_rewrite_mdns(body);
		struct wrtc_peer *peer = calloc(1, sizeof(*peer));
		if (!peer) {
			const char *e = "HTTP/1.1 500 oom\r\nContent-Length: 0\r\n\r\n";
			write(cfd, e, strlen(e));
			close(cfd);
			return;
		}
		pthread_mutex_init(&peer->lock, NULL);
		peer->state = PEER_CONNECTION_NEW;
		peer->inst = w;
		peer->created_at = time(NULL);
		peer->pc = make_pc(peer);
		if (!peer->pc) {
			peer_destroy(peer);
			const char *e = "HTTP/1.1 500 no pc\r\nContent-Length: 0\r\n\r\n";
			write(cfd, e, strlen(e));
			close(cfd);
			return;
		}
		peer_connection_set_remote_description(peer->pc, body, SDP_TYPE_OFFER);
		/* the browser's H264 payload type (libpeer hardcodes 96 which
		 * often collides with the browser's VP8 at 96) */
		int h264_pt = 96;
		for (const char *p = body; p && *p; ) {
			const char *eol = strchr(p, '\n');
			if (!eol) break;
			if (strncmp(p, "a=rtpmap:", 9) == 0 &&
			    strstr(p, " H264/90000") != NULL &&
			    strstr(p, " H264/") < eol) {
				sscanf(p, "a=rtpmap:%d", &h264_pt);
				break;
			}
			p = eol + 1;
		}
		peer_connection_set_video_payload_type(peer->pc, (uint8_t)h264_pt);
		const char *ans = peer_connection_create_answer(peer->pc);
		if (peer->state == PEER_CONNECTION_FAILED) {
			/* DTLS init failed: the answer has no fingerprint */
			peer_destroy(peer);
			const char *e = "HTTP/1.1 500 no dtls\r\nContent-Length: 0\r\n\r\n";
			write(cfd, e, strlen(e));
			close(cfd);
			return;
		}
		pthread_mutex_lock(&peer->lock);
		if (!peer->answer)
			peer->answer = strdup(ans ? ans : "");
		ans = peer->answer;
		pthread_mutex_unlock(&peer->lock);
		if (!ans || !*ans) {
			peer_destroy(peer);
			const char *e = "HTTP/1.1 500 no answer\r\nContent-Length: 0\r\n\r\n";
			write(cfd, e, strlen(e));
			close(cfd);
			return;
		}
		char aligned[4096];
		sdp_align_answer(body, ans, aligned, sizeof aligned);
		/* inject a=msid after each a=ssrc (groups the track into a
		 * MediaStream) */
		{
			char out[4096];
			size_t ol = 0;
			char *line = aligned;
			while (line && *line && ol < sizeof out - 100) {
				char *eol = strstr(line, "\r\n");
				if (!eol) break;
				*eol = 0;
				ol += snprintf(out + ol, sizeof out - ol, "%s\r\n", line);
				if (strncmp(line, "a=ssrc:", 7) == 0)
					ol += snprintf(out + ol, sizeof out - ol,
						       "a=msid:rgstream rgvideo\r\n");
				*eol = '\r';
				line = eol + 2;
			}
			if (ol && ol < sizeof aligned - 1)
				memcpy(aligned, out, ol + 1);
		}
		if (h264_pt != 96) {
			/* substitute ONLY inside the video m-section (a global
			 * replace corrupts audio-section PTs like opus/CN) */
			char *vsec = strstr(aligned, "m=video");
			char *vend = vsec ? strstr(vsec, "\nm=") : NULL;
			if (vsec) {
				if (!vend)
					vend = vsec + strlen(vsec);
				char sub[4096];
				size_t sl = 0;
				char ptstr[8];
				snprintf(ptstr, sizeof ptstr, "%d", h264_pt);
				size_t ptlen = strlen(ptstr);
				sl += (size_t)(vsec - aligned);
				memcpy(sub, aligned, sl);
				for (const char *p = vsec; *p && p < vend && sl < sizeof sub - 8; p++) {
					if (p[0] == ':' && p[1] == '9' && p[2] == '6' && p[3] == ' ') {
						sub[sl++] = ':';
						memcpy(sub + sl, ptstr, ptlen); sl += ptlen;
						sub[sl++] = ' ';
						p += 3;
					} else if (p[0] == ' ' && p[1] == '9' && p[2] == '6' &&
						   (p[3] == '\r' || p[3] == '\n')) {
						sub[sl++] = ' ';
						memcpy(sub + sl, ptstr, ptlen); sl += ptlen;
						p += 2;
					} else {
						sub[sl++] = *p;
					}
				}
				size_t vlen = sl;
				size_t rem = strlen(vend);
				if (vlen + rem < sizeof sub - 1) {
					memcpy(sub + vlen, vend, rem + 1);
					sl = vlen + rem;
					sub[sl] = 0;
					memcpy(aligned, sub, sl + 1);
				}
			}
		}
		/* browsers tolerate a missing packetization-mode, aiortc
		 * matches strictly — libpeer emits FU-A (mode 1) */
		char *fmtp = aligned;
		while ((fmtp = strstr(fmtp, "level-asymmetry-allowed=1")) != NULL) {
			char *after = fmtp + strlen("level-asymmetry-allowed=1");
			if (strncmp(after, ";packetization-mode", 19) != 0) {
				memmove(after + strlen(";packetization-mode=1"), after,
					strlen(after) + 1);
				memcpy(after, ";packetization-mode=1", 21);
			}
			fmtp = after + 21;
		}
		size_t al = strlen(aligned);
		int slot = -1;
		pthread_mutex_lock(&w->peers_lock);
		for (int i = 0; i < WRTC_MAX_PEERS; i++)
			if (!w->peers[i]) { slot = i; break; }
		if (slot < 0) {
			slot = 0;
			for (int i = 1; i < WRTC_MAX_PEERS; i++)
				if (w->peers[i]->created_at < w->peers[slot]->created_at)
					slot = i;
			w->peers[slot]->stopping = 1;
		}
		w->peers[slot] = peer;
		int active = 0;
		for (int i = 0; i < WRTC_MAX_PEERS; i++)
			if (w->peers[i]) active++;
		pthread_mutex_unlock(&w->peers_lock);

		pthread_t pt;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&pt, &attr, peer_task, peer) != 0) {
			pthread_attr_destroy(&attr);
			pthread_mutex_lock(&w->peers_lock);
			if (w->peers[slot] == peer)
				w->peers[slot] = NULL;
			pthread_mutex_unlock(&w->peers_lock);
			peer_destroy(peer);
			const char *e = "HTTP/1.1 500 thread\r\nContent-Length: 0\r\n\r\n";
			write(cfd, e, strlen(e));
			close(cfd);
			return;
		}
		pthread_attr_destroy(&attr);

		snprintf(head, sizeof head,
			 "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
			 "Access-Control-Allow-Origin: *\r\n"
			 "Content-Length: %zu\r\nConnection: close\r\n\r\n", al);
		write(cfd, head, strlen(head));
		write(cfd, aligned, al);
		fprintf(stderr, "webrtc[%d]: answer sent (%zu bytes, %d peer(s))\n", w->cam, al, active);
	} else {
		const char *nf = "HTTP/1.1 404\r\nContent-Length: 0\r\n\r\n";
		write(cfd, nf, strlen(nf));
	}
	close(cfd);
}

struct http_arg { int fd; struct wrtc_inst *w; };
static void *http_task(void *arg)
{
	struct http_arg *ha = arg;
	while (ha->w->running) {
		int cfd = accept(ha->fd, NULL, NULL);
		if (cfd >= 0)
			handle(cfd, ha->w);
	}
	return NULL;
}

/* ── public API ──────────────────────────────────────────────────── */

int webrtc_start(int cam, int http_port, void (*force_idr)(void))
{
	struct wrtc_inst *w;
	if (cam < 0 || cam >= RG_WEBRTC_MAX)
		return -1;
	w = &WI[cam];
	if (w->running)
		return 0;
	w->cam = cam;
	w->force_idr = force_idr;
	pthread_mutex_init(&w->peers_lock, NULL);
	pthread_cond_init(&w->peers_cv, NULL);
	memset(w->peers, 0, sizeof(w->peers));
	if (!peer_inited) { peer_init(); peer_inited = 1; }
	w->running = 1;

	int hfd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(hfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = INADDR_ANY;
	a.sin_port = htons((uint16_t)http_port);
	if (bind(hfd, (struct sockaddr *)&a, sizeof a) < 0) {
		perror("webrtc bind");
		close(hfd);
		w->running = 0;
		return -1;
	}
	listen(hfd, 8);

	pthread_t t;
	struct http_arg *ha = malloc(sizeof(*ha));
	ha->fd = hfd; ha->w = w;
	pthread_create(&t, NULL, http_task, ha);
	pthread_detach(t);
	fprintf(stderr, "webrtc[%d]: signaling on :%d (max %d peers)\n", cam, http_port, WRTC_MAX_PEERS);
	return 0;
}

void webrtc_stop(int cam)
{
	if (cam >= 0 && cam < RG_WEBRTC_MAX)
		WI[cam].running = 0;
}

void webrtc_feed(int cam, const unsigned char *frame, unsigned len)
{
	struct wrtc_inst *w;
	if (cam < 0 || cam >= RG_WEBRTC_MAX)
		return;
	w = &WI[cam];
	if (!w->running || !frame || len < 5)
		return;
	struct wrtc_peer *targets[WRTC_MAX_PEERS];
	int nt = 0;
	pthread_mutex_lock(&w->peers_lock);
	for (int i = 0; i < WRTC_MAX_PEERS; i++) {
		struct wrtc_peer *p = w->peers[i];
		if (p && !p->stopping && p->state == PEER_CONNECTION_CONNECTED && p->pc) {
			p->in_use++;
			targets[nt++] = p;
		}
	}
	pthread_mutex_unlock(&w->peers_lock);
	if (nt == 0)
		return;

	const unsigned char *p = frame, *end = frame + len;
	while (p + 4 <= end) {
		const unsigned char *q;
		const unsigned char *sc = NULL;
		for (q = p + 4; q + 3 < end; q++)
			if (q[0] == 0 && q[1] == 0 && q[2] == 1) { sc = q - 1; break; }
		const unsigned char *nal_end = sc ? sc : end;
		if (nal_end > p) {
			size_t nlen = (size_t)(nal_end - p);
			for (int i = 0; i < nt; i++)
				peer_connection_send_video(targets[i]->pc, p, nlen);
		}
		p = sc ? sc : end;
	}

	pthread_mutex_lock(&w->peers_lock);
	for (int i = 0; i < nt; i++) {
		if (--targets[i]->in_use == 0)
			pthread_cond_broadcast(&w->peers_cv);
	}
	pthread_mutex_unlock(&w->peers_lock);
}

int webrtc_connected(int cam)
{
	if (cam < 0 || cam >= RG_WEBRTC_MAX)
		return 0;
	struct wrtc_inst *w = &WI[cam];
	if (!w->running)
		return 0;
	int n = 0;
	pthread_mutex_lock(&w->peers_lock);
	for (int i = 0; i < WRTC_MAX_PEERS; i++)
		if (w->peers[i] && w->peers[i]->state == PEER_CONNECTION_CONNECTED)
			n++;
	pthread_mutex_unlock(&w->peers_lock);
	return n;
}

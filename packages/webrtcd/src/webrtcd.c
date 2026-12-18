/* local_shim.c — libpeer with LOCAL signaling: browser offer -> POST /offer
 * -> libpeer answer -> fake H.264 pushed at 25 NAL/s. No cloud broker.
 *
 * Build (host L1):
 *   gcc -O2 -o local_shim local_shim.c \
 *     -I/tmp/libpeer/include -I/tmp/libpeer/src \
 *     -I/tmp/libpeer/build/dist/include \
 *     /tmp/libpeer/build/dist/lib/libpeer.a \
 *     /tmp/libpeer/build/dist/lib/libusrsctp.a \
 *     /tmp/libpeer/build/dist/lib/libsrtp2.a \
 *     /tmp/libpeer/build/dist/lib/libmbedtls.a \
 *     /tmp/libpeer/build/dist/lib/libmbedx509.a \
 *     /tmp/libpeer/build/dist/lib/libmbedcrypto.a \
 *     /tmp/libpeer/build/dist/lib/libtfpsacrypto.a \
 *     /tmp/libpeer/build/dist/lib/libcjson.a \
 *     -lpthread -lm -ldl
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
#include <sys/stat.h>
#include <regoggles_version.h>

#include "peer.h"
#include "peer_connection.h"

static PeerConnection *g_pc;
static volatile PeerConnectionState g_state = PEER_CONNECTION_NEW;
static const char *g_answer;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* ── fake H.264: whole file in memory, hand out one NAL (start code in) ── */
static uint8_t *g_vbuf;
static long g_vsize;
static uint8_t *g_abuf;
static long g_asize;
static uint64_t g_connected_at;  /* shared sync base for A/V */
static uint8_t *g_sps; static int g_sps_len;
static uint8_t *g_pps; static int g_pps_len;

static void load_video(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror("open h264"); exit(1); }
	fseek(f, 0, SEEK_END);
	g_vsize = ftell(f);
	fseek(f, 0, SEEK_SET);
	g_vbuf = malloc(g_vsize);
	if (fread(g_vbuf, 1, g_vsize, f) != (size_t)g_vsize) exit(1);
	fclose(f);
}

static uint8_t *find_nalu(uint8_t *start, uint8_t *end)
{
	for (uint8_t *p = start; p + 3 < end; p++)
		if ((p[0] == 0 && p[1] == 0 && p[2] == 1) ||
		    (p + 1 < end && p[-1] == 0 && p[0] == 0 && p[1] == 0 && p[2] == 1 && 0))
			return p;
	return end;
}

/* one call = one NAL (IDR prepends cached SPS/PPS); caller frees */
static uint8_t *next_frame(int *size)
{
	static uint8_t *p = NULL;
	if (!p)
		p = g_vbuf;
	uint8_t *end = g_vbuf + g_vsize;

	/* advance p to a start code */
	while (p + 3 < end && !(p[0] == 0 && p[1] == 0 && p[2] == 1))
		p++;
	if (p + 3 >= end) { p = NULL; return NULL; }

	/* find NEXT start code strictly after this NAL's header */
	uint8_t *q = p + 3;
	while (q + 3 < end && !(q[0] == 0 && q[1] == 0 && q[2] == 1))
		q++;
	uint8_t *nal_end = q;
	/* trim trailing zeros belonging to the next start code */
	while (nal_end > p + 3 && nal_end[-1] == 0)
		nal_end--;

	int sc = 3;
	if (p > g_vbuf && p[-1] == 0)
		sc = 4;
	int type = p[sc] & 0x1F;
	size_t len = nal_end - p;

	uint8_t *out;
	if (type == 7) {
		g_sps = realloc(g_sps, len); memcpy(g_sps, p, len); g_sps_len = len;
		p = q; return next_frame(size);            /* SPS rides with IDR */
	}
	if (type == 8) {
		g_pps = realloc(g_pps, len); memcpy(g_pps, p, len); g_pps_len = len;
		p = q; return next_frame(size);
	}
	if (type == 5 && g_sps && g_pps) {
		*size = g_sps_len + g_pps_len + len;
		out = malloc(*size);
		memcpy(out, g_sps, g_sps_len);
		memcpy(out + g_sps_len, g_pps, g_pps_len);
		memcpy(out + g_sps_len + g_pps_len, p, len);
		p = q;
		return out;
	}
	*size = len;
	out = malloc(len);
	memcpy(out, p, len);
	p = q;
	return out;
}


/* ── live source: [u32 len][frame] from a fifo written by rtsp_stream ── */
static uint64_t now_ms(void);

static int g_live;
static const char *g_fifo_path;

static void *live_stream_task(void *arg)
{
    (void)arg;
    uint8_t *buf = NULL;
    unsigned cap = 0;
    for (;;) {
        int fd = open(g_fifo_path, O_RDONLY);   /* blocks until a writer */
        if (fd < 0) { sleep(1); continue; }
        fprintf(stderr, "live: fifo opened\n");
        for (;;) {
            uint32_t len;
            if (read(fd, &len, 4) != 4)
                break;
            if (len == 0 || len > 4u * 1024 * 1024)
                continue;
            if (len > cap) { buf = realloc(buf, len); cap = len; }
            size_t got = 0;
            while (got < len) {
                ssize_t r = read(fd, buf + got, len - got);
                if (r <= 0) break;
                got += r;
            }
            /* always drain; send NAL-by-NAL (send_video takes ONE NAL,
             * start code included — whole-frame buffers garble RTP) */
            if (got != len)
                continue;
            static uint64_t nals_sent; static uint64_t bytes_sent;
            static uint8_t type_hist[32]; static uint64_t last_log;
            uint8_t *p = buf, *end = buf + len;
            while (p + 4 <= end) {
                uint8_t *q;
                uint8_t *sc = NULL;
                for (q = p + 4; q + 3 < end; q++)
                    if (q[0] == 0 && q[1] == 0 && q[2] == 1) { sc = q - 1; break; }
                uint8_t *nal_end = sc ? sc : end;
                if (nal_end > p && g_state == PEER_CONNECTION_CONNECTED) {
                    peer_connection_send_video(g_pc, p, nal_end - p);
                    nals_sent++; bytes_sent += nal_end - p;
                    type_hist[p[4] & 0x1f]++;
                    uint64_t now = now_ms();
                    if (!last_log) last_log = now;
                    if (now - last_log >= 5000) {
                        fprintf(stderr, "live: %llu NALs %.1f KB types I=%llu P=%llu SPS=%llu PPS=%llu other=%llu\n",
                            (unsigned long long)nals_sent, bytes_sent / 1024.0,
                            type_hist[5], type_hist[1], type_hist[7], type_hist[8],
                            (unsigned long long)(nals_sent - type_hist[5] - type_hist[1] - type_hist[7] - type_hist[8]));
                        last_log = now;
                    }
                }
                p = sc ? sc : end;
            }
        }
        close(fd);
        fprintf(stderr, "live: fifo writer gone, rewaiting\n");
    }
    return NULL;
}

/* ── libpeer wiring ──────────────────────────────────────────────── */
static void on_candidate_ready(char *description, void *ud)
{
	(void)ud;
	pthread_mutex_lock(&g_lock);
	free((void *)g_answer);
	g_answer = strdup(description);              /* full SDP + candidates */
	pthread_mutex_unlock(&g_lock);
	fprintf(stderr, "signaling: answer ready (%zu bytes)\n", strlen(description));
}

static void on_state(PeerConnectionState state, void *ud)
{
	(void)ud;
	fprintf(stderr, "peer: %s\n", peer_connection_state_to_string(state));
	g_state = state;
}

static void *pc_loop_task(void *arg)
{
	(void)arg;
	for (;;)
	{
		peer_connection_loop(g_pc);
		usleep(1000);
	}
	return NULL;
}

static uint64_t now_ms(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void *audio_task(void *arg)
{
	(void)arg;
	uint64_t t_next = 0;
	uint64_t sent = 0, bytes = 0;
	uint64_t last_log = 0;
	for (;;) {
		if (g_state != PEER_CONNECTION_CONNECTED || !g_abuf) {
			usleep(20000);
			continue;
		}
		if (!g_connected_at)
			g_connected_at = now_ms();
		uint64_t now = now_ms();
		if (now < t_next) {
			struct timespec ts = { 0, (long)((t_next - now) * 1000000) };
			nanosleep(&ts, NULL);
			continue;
		}
		t_next = now + 20;
		/* position from elapsed time since connection (synced with video) */
		uint64_t elapsed_ms = now - g_connected_at;
		long apos = (long)((elapsed_ms * 8000 / 1000) % g_asize);
		apos -= apos % 160;                       /* align to frame boundary */
		if (apos + 160 > g_asize)
			apos = 0;
		peer_connection_send_audio(g_pc, g_abuf + apos, 160);
		sent++; bytes += 160;
		if (!last_log)
			last_log = now;
		if (now - last_log >= 5000) {
			fprintf(stderr, "audio: %llu pkts / %llu B sent (%.1f p/s avg)\n",
				(unsigned long long)sent, (unsigned long long)bytes,
				sent * 1000.0 / (now - last_log ? now - g_connected_at : 1));
			last_log = now;
		}
	}
	return NULL;
}

static void *stream_task(void *arg)
{
	(void)arg;
	uint64_t t_next = 0;
	for (;;) {
		if (g_state != PEER_CONNECTION_CONNECTED) {
			usleep(20000);
			continue;
		}
		if (!g_connected_at)
			g_connected_at = now_ms();
		uint64_t now = now_ms();
		if (now < t_next) {
			struct timespec ts = { 0, (long)((t_next - now) * 1000000) };
			nanosleep(&ts, NULL);
			continue;
		}
		t_next = now + 40;                          /* 25 NAL/s */
		int size;
		uint8_t *nal = next_frame(&size);
		if (!nal) {
			/* video looped — reset sync base so audio restarts too */
			g_connected_at = now_ms();
			continue;
		}
		peer_connection_send_video(g_pc, nal, size);
		free(nal);
	}
	return NULL;
}

/* ── local HTTP signaling ────────────────────────────────────────── */
static const char PAGE[] =
"<!doctype html><html><head><meta charset=\"utf-8\"></head>"
"<body style=background:#111;color:#eee;margin:2em>"
"<h2>reGoggles WebRTC</h2>"
"<video id=v autoplay playsinline controls style=max-width:640px;background:#000></video>"
"<pre id=s>negotiating...</pre>"
"<button id=btn style=padding:12px 32px;font-size:18px;background:#4CAF50;color:#fff;border:none;border-radius:6px;cursor:pointer>Start</button>"
"<script>"
"var pc;"
"var vt=null,at=null;"
"function bindav(){"
"if(!vt)return;"
"var ms=new MediaStream(at?[vt,at]:[vt]);"
"v.srcObject=ms;"
"v.muted=false;"
"v.play().then(function(){s.textContent+=' playing(A/V)';})"
".catch(function(e){s.textContent+=' play-blocked:'+e.name;});"
"}"
"document.getElementById('btn').onclick=function(){"
"this.remove();"
"pc=new RTCPeerConnection();"
"var ac=new AudioContext();"
"var ad=ac.createMediaStreamDestination();"
"var os=ac.createOscillator();"
"var gn=ac.createGain();gn.gain.value=0;"
"os.connect(gn);gn.connect(ad);os.start();"
"pc.addTrack(ad.stream.getAudioTracks()[0],ad.stream);"
"pc.createDataChannel('ctl');"
"var cv=document.createElement('canvas');cv.width=320;cv.height=180;"
"var cs=cv.captureStream(1);"
"pc.addTrack(cs.getVideoTracks()[0],cs);"
"pc.ontrack=function(e){"
"if(e.track.kind==='video')vt=e.track;else at=e.track;"
"s.textContent+=' +'+e.track.kind+'(recv:'+pc.getReceivers().length+')';"
"bindav();"
"};"
"pc.oniceconnectionstatechange=function(){"
"s.textContent+='\\nice: '+pc.iceConnectionState;"
"};"
"pc.createOffer().then(function(o){return pc.setLocalDescription(o)})"
".then(function(){return new Promise(function(r){"
"if(pc.iceGatheringState=='complete')return r();"
"pc.addEventListener('icegatheringstatechange',function(){"
"if(pc.iceGatheringState=='complete')r();"
"});"
"setTimeout(r,2000);"
"})})"
".then(function(){return fetch('/offer',{method:'POST',body:pc.localDescription.sdp})})"
".then(function(r){return r.text()})"
".then(function(a){"
"s.textContent+='\\nanswer set';"
"return pc.setRemoteDescription({type:'answer',sdp:a});"
"})"
".catch(function(e){s.textContent+='\\nERR: '+e;});"
"};"
"<\/script></body></html>";


/* Chrome obfuscates host candidates as mDNS "<uuid>.local" names; libpeer
 * must resolve a real address to form a pair. The offer passes through us
 * anyway, so rewrite .local candidate hosts to their avahi-resolved IPs. */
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
					fprintf(stderr, "mdns: %s -> resolving\n", host);
					getnameinfo(res->ai_addr, res->ai_addrlen,
						    ip, sizeof ip, NULL, 0, NI_NUMERICHOST);
					freeaddrinfo(res);
					if (ip[0]) {
						fprintf(stderr, "mdns: %s -> %s\n", host, ip);
						size_t il = strlen(ip);
						if (il <= hl) {
							memmove(tok, ip, il);
							memmove(tok + il, sp, strlen(sp) + 1);
							eol = strchr(line, '\n');
						}
					}
				} else {
					fprintf(stderr, "mdns: cannot resolve %s\n", host);
				}
			}
		}
		line = eol + 1;
	}
}

static PeerConnection *make_pc(void);

/* Reorder/rename the answer's m-sections to match the offer's order —
 * libpeer emits application(0)/video(1)/audio(2) unconditionally, but
 * the browser's offer may order them differently (BUNDLE mids must
 * align). Pure text surgery; the shim's adapter responsibility. */
/* Reorder/rename the answer's m-sections to match the offer's order —
 * libpeer emits application(0)/video(1)/audio(2) unconditionally, but
 * the browser's offer may order them differently (BUNDLE mids must
 * align). Pure text surgery; the shim's adapter responsibility. */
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
		*p = 0;                      /* terminate the previous chunk */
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
	/* libpeer appends its candidate line to the END of the LAST section;
	 * sections dropped by the alignment must not take it to the grave —
	 * rescue every a=candidate from all sections, emit survivors at the end
	 * (BUNDLE shares one transport across sections anyway). */
	char rescued[1024];
	size_t rlen = 0;
	rescued[0] = 0;
	for (int s = 0; s < nsec; s++) {
		for (char *p = secs[s]; p && *p; ) {
			char *nl = strchr(p, '\n');
			if (!nl)
				nl = p + strlen(p);
			if (!strncmp(p, "a=candidate:", 12) &&
			    rlen + (nl - p) + 2 < sizeof rescued) {
				memcpy(rescued + rlen, p, nl - p);
				rlen += nl - p;
				rescued[rlen++] = '\r';
				rescued[rlen++] = '\n';
				rescued[rlen] = 0;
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
			olen--;                          /* strip the dangling CR */
		olen += snprintf(out + olen, cap - olen, "\r\n");
		if (!sec) {                   /* kind not in the answer: reject it */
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
		/* insert candidates INTO the first m-section: find its end (next
		 * m= after the first) and splice there — candidates after the
		 * LAST m-line section get attributed to the wrong transport */
		char *first_m = strstr(out, "\nm=");
		char *second_m = first_m ? strstr(first_m + 1, "\nm=") : NULL;
		if (second_m) {
			size_t head_len = second_m - out + 1;  /* incl the \n */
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

static void handle(int cfd)
{
	char req[16384];
	size_t got = 0;
	while (got < sizeof req - 1) {
		ssize_t n = read(cfd, req + got, sizeof req - 1 - got);
		if (n <= 0) { close(cfd); return; }
		got += n;
		req[got] = 0;
		char *cl = strcasestr(req, "content-length:");
		if (strstr(req, "\r\n\r\n") && cl) {
			size_t want = atoi(cl + 15);
			char *body = strstr(req, "\r\n\r\n") + 4;
			while ((size_t)(got - (body - req)) < want) {
				ssize_t m = read(cfd, req + got, sizeof req - 1 - got);
				if (m <= 0) break;
				got += m;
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
			 "Content-Length: %zu\r\nConnection: close\r\n\r\n",
			 strlen(PAGE));
		write(cfd, head, strlen(head));
		write(cfd, PAGE, strlen(PAGE));
	} else if (!strncmp(req, "POST /offer", 11)) {
		char *body = strstr(req, "\r\n\r\n") + 4;
		offer_rewrite_mdns(body);
		/* fresh PeerConnection per offer: agent state from a previous
		 * browser session would poison the new one (single-shot shim) */
		pthread_mutex_lock(&g_lock);
		free((void *)g_answer);
		g_answer = NULL;
		g_state = PEER_CONNECTION_NEW;
		g_pc = make_pc();
		pthread_mutex_unlock(&g_lock);
		fprintf(stderr, "---- offer received (fresh pc) ----\n%s\n------------------------\n", body);
		/* do NOT hold g_lock here: create_answer fires on_candidate_ready
		 * synchronously, and that callback takes the same (non-recursive)
		 * lock — holding it self-deadlocks */
		peer_connection_set_remote_description(g_pc, body, SDP_TYPE_OFFER);
		/* find the browser's H264 payload type from the offer (libpeer
		 * hardcodes 96 which collides with the browser's VP8 at 96) */
		int h264_pt = 96;
		for (const char *p = body; p && *p; ) {
			const char *eol = strchr(p, '\n');
			if (!eol) break;
			/* sscanf with "a=rtpmap:%d H264/90000" returns 1 even for
			 * VP8 lines (the %d assigns, the literal match is ignored);
			 * use explicit string matching instead */
			if (strncmp(p, "a=rtpmap:", 9) == 0 &&
			    strstr(p, " H264/90000") != NULL &&
			    strstr(p, " H264/") < eol) {
				sscanf(p, "a=rtpmap:%d", &h264_pt);
				fprintf(stderr, "PT fix: browser H264 PT=%d\n", h264_pt);
				break;
			}
			p = eol + 1;
		}
		if (h264_pt != 96)
			fprintf(stderr, "PT fix: browser H264 PT=%d (was 96)\n", h264_pt);
		peer_connection_set_video_payload_type(g_pc, (uint8_t)h264_pt);
		const char *ans = peer_connection_create_answer(g_pc);
		pthread_mutex_lock(&g_lock);
		if (!g_answer)
			g_answer = strdup(ans ? ans : "");
		ans = g_answer;
		pthread_mutex_unlock(&g_lock);
		fprintf(stderr, "---- answer (%s) ----\n%s\n---------------------\n",
			ans ? "ok" : "NULL", ans ? ans : "");
		if (!ans || !*ans) {
			const char *e = "HTTP/1.1 500 no answer\r\nContent-Length: 0\r\n\r\n";
			write(cfd, e, strlen(e));
			close(cfd);
			return;
		}
		char aligned[4096];
		sdp_align_answer(body, ans, aligned, sizeof aligned);
		/* Inject a=msid after each a=ssrc to group A/V into ONE MediaStream */
		{
			char out[4096];
			size_t ol = 0;
			char *line = aligned;
			const char *cur_kind = "";
			while (line && *line && ol < sizeof out - 100) {
				char *eol = strstr(line, "\r\n");
				if (!eol) break;
				*eol = 0;
				if (strncmp(line, "m=", 2) == 0) {
					cur_kind = strncmp(line, "m=video", 7) == 0 ? "video" :
					           strncmp(line, "m=audio", 7) == 0 ? "audio" : "other";
				}
				ol += snprintf(out + ol, sizeof out - ol, "%s\r\n", line);
				if (strncmp(line, "a=ssrc:", 7) == 0) {
					ol += snprintf(out + ol, sizeof out - ol,
					               "a=msid:rgstream rg%s\r\n", cur_kind);
				}
				*eol = '\r';
				line = eol + 2;
			}
			if (ol && ol < sizeof aligned - 1)
				memcpy(aligned, out, ol + 1);
		}
		if (h264_pt != 96) {
			/* Substitute ONLY inside the video m-section. The old
			 * global ":96 "/" 96\r\n" replace also rewrote payload
			 * types in the AUDIO m-line whenever 96 appeared there
			 * (browsers use 9x PTs for CN/telephone-event/opus) —
			 * corrupting audio negotiation into silence. */
			char *vsec = strstr(aligned, "m=video");
			char *vend = vsec ? strstr(vsec, "\nm=") : NULL;
			if (!vsec) {
				fprintf(stderr, "PT fix: no video m-section?!\n");
			} else {
				if (!vend)
					vend = vsec + strlen(vsec);
				char sub[4096];
				size_t sl = 0;
				char ptstr[8];
				snprintf(ptstr, sizeof ptstr, "%d", h264_pt);
				size_t ptlen = strlen(ptstr);
				/* head before the video section */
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
				size_t vlen = sl;      /* end of substituted video section */
				/* tail after the video section, untouched */
				size_t rem = strlen(vend);
				if (vlen + rem < sizeof sub - 1) {
					memcpy(sub + vlen, vend, rem + 1);
					sl = vlen + rem;
					sub[sl] = 0;
					memcpy(aligned, sub, sl + 1);
				} else {
					fprintf(stderr, "PT fix: overflow, skipped\n");
				}
			}
		}
		/* adapter: browsers tolerate a missing packetization-mode, aiortc
		 * matches codecs strictly — libpeer emits FU-A (mode 1) */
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
		ans = aligned;
		if (!ans) {
			const char *e = "HTTP/1.1 500 no answer\r\nContent-Length: 0\r\n\r\n";
			write(cfd, e, strlen(e));
		} else {
			size_t al = strlen(ans);
			snprintf(head, sizeof head,
				 "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
				 "Content-Length: %zu\r\nConnection: close\r\n\r\n", al);
			write(cfd, head, strlen(head));
			write(cfd, ans, al);
			fprintf(stderr, "signaling: answer sent (%zu bytes):\n%s\n", al, ans);
		}
	} else {
		const char *nf = "HTTP/1.1 404\r\nContent-Length: 0\r\n\r\n";
		write(cfd, nf, strlen(nf));
	}
	close(cfd);
}

int main(int argc, char **argv)
{
	regoggles_version_publish("regoggles-webrtcd");
	signal(SIGPIPE, SIG_IGN);
	const char *file = argc > 1 ? argv[1] : "/tmp/fake.h264";
	g_live = strstr(file, "fifo") != NULL;
	g_fifo_path = file;
	int http_port = argc > 2 ? atoi(argv[2]) : 8090;
	const char *afile = argc > 3 ? argv[3] : NULL;
	if (g_live) {
		fprintf(stderr, "live mode: frames from %s\n", file);
	} else {
		load_video(file);
	}
	if (afile) {
		FILE *af = fopen(afile, "rb");
		if (af) {
			fseek(af, 0, SEEK_END);
			g_asize = ftell(af);
			fseek(af, 0, SEEK_SET);
			g_abuf = malloc(g_asize);
			if (fread(g_abuf, 1, g_asize, af) == (size_t)g_asize)
				fprintf(stderr, "audio: %s (%ld B, %.1fs)\n",
					afile, g_asize, g_asize / 8000.0);
			else
				g_abuf = NULL;
			fclose(af);
		}
	}

	PeerConfiguration config = {
		.ice_servers = {{0}},
		.datachannel = DATA_CHANNEL_STRING,
		.video_codec = CODEC_H264,
		.audio_codec = CODEC_PCMA,
	};
	peer_init();
	(void)config;
	g_pc = make_pc();
	peer_connection_oniceconnectionstatechange(g_pc, on_state);
	peer_connection_onicecandidate(g_pc, on_candidate_ready);

	pthread_t t1, t2, t3;
	pthread_create(&t1, NULL, pc_loop_task, NULL);
	pthread_create(&t2, NULL, g_live ? live_stream_task : stream_task, NULL);
	if (g_abuf)
		pthread_create(&t3, NULL, audio_task, NULL);

	int hfd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(hfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = INADDR_ANY;
	a.sin_port = htons(http_port);
	if (bind(hfd, (struct sockaddr *)&a, sizeof a) < 0) { perror("bind"); return 1; }
	listen(hfd, 8);
	fprintf(stderr, "local_shim: http://127.0.0.1:%d/  (video: %s)\n",
		http_port, file);
	for (;;) {
		int cfd = accept(hfd, NULL, NULL);
		if (cfd >= 0)
			handle(cfd);
	}
	return 0;
}

static PeerConnection *make_pc(void)
{
	PeerConfiguration config = {
		.ice_servers = {{0}},
		.datachannel = DATA_CHANNEL_STRING,
		.video_codec = CODEC_H264,
		.audio_codec = CODEC_PCMA,
	};
	PeerConnection *pc = peer_connection_create(&config);
	peer_connection_oniceconnectionstatechange(pc, on_state);
	peer_connection_onicecandidate(pc, on_candidate_ready);
	return pc;
}

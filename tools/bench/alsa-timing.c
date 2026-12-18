/* alsa-timing — how exact the microphone capture's wall-clock stamps are.
 *
 *   alsa-timing [seconds=20] [period=1024] [periods=8] [rows=40] [stall_at_s=-1] [lag_ms=0] [stall_ms=1500]
 *
 * Opens the capture the way media-pipeline does (hw:0,0, four TDM slots,
 * 16 kHz, nonblocking reads of one period after poll) and estimates, for every
 * period read, when its first sample was captured, two ways:
 *   t0  = time after the read - (delay + frames) / rate   (media-pipeline)
 *   tw  = wake time - frames buffered at that wake / rate
 * A continuous stream gives 0 between consecutive periods; the spread is the
 * jitter the "capture gap" logic has to live with. Also prints the audio
 * clock's rate against CLOCK_BOOTTIME and the overruns. stall_at_s stops
 * reading for stall_ms once, then lists every later jump over 1 ms.
 * lag_ms delays every read after its wake (a loaded capture thread). The
 * capture device is exclusive: it only runs while nothing records.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <errno.h>
#include <alsa/asoundlib.h>

#define RATE 16000
#define SLOTS 4
#define NS_FRAME (1000000000LL / RATE)
#define MAXREADS (RATE * 600 / 64)

static long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int cmp_ll(const void *a, const void *b)
{
	long long x = *(const long long *)a, y = *(const long long *)b;

	return x < y ? -1 : x > y;
}

static void stats(const char *name, long long *d, int n, long long frames, long long span)
{
	long long sum = 0, sum2 = 0;
	int over[4] = { 0, 0, 0, 0 };
	double mean, sd;
	long long *s = malloc(sizeof(long long) * n);

	memcpy(s, d, sizeof(long long) * n);
	qsort(s, n, sizeof(long long), cmp_ll);
	for (int i = 0; i < n; i++) {
		sum += d[i];
		sum2 += d[i] / 1000 * (d[i] / 1000);
	}
	mean = n ? (double)sum / n : 0;
	sd = n ? sqrt(fabs((double)sum2 / n - mean * mean / 1e6) * 1e6) : 0;
	for (int i = 0; i < n; i++) {
		if (d[i] > 20000000LL || d[i] < -20000000LL)
			over[0]++;
		if (d[i] > 32000000LL || d[i] < -32000000LL)
			over[1]++;
		if (d[i] > 64000000LL || d[i] < -64000000LL)
			over[2]++;
		if (d[i] > 100000000LL || d[i] < -100000000LL)
			over[3]++;
	}
	printf("%s: n %d, jump min %lld us, median %lld, max %lld us, mean %.0f us, sd %.0f us; |jump| over 20/32/64/100 ms: %d/%d/%d/%d\n",
	       name, n, n ? s[0] / 1000 : 0LL, n ? s[n / 2] / 1000 : 0LL, n ? s[n - 1] / 1000 : 0LL,
	       mean / 1000, sd / 1000, over[0], over[1], over[2], over[3]);
	free(s);
	(void)frames;
	(void)span;
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 20;
	snd_pcm_uframes_t period = argc > 2 ? strtoul(argv[2], NULL, 0) : 1024;
	int periods = argc > 3 ? atoi(argv[3]) : 8;
	int rows = argc > 4 ? atoi(argv[4]) : 40;
	double stall_at = argc > 5 ? atof(argv[5]) : -1;
	int lag_ms = argc > 6 ? atoi(argv[6]) : 0;
	int stall_ms = argc > 7 ? atoi(argv[7]) : 1500;
	snd_pcm_t *pcm = NULL;
	snd_pcm_hw_params_t *p;
	struct pollfd pfd[4];
	unsigned char *buf;
	snd_pcm_sframes_t rc, avail = 0, delay = 0, buffered = 0;
	long long *t0 = calloc(MAXREADS, sizeof(long long)), *tw = calloc(MAXREADS, sizeof(long long));
	long long *n = calloc(MAXREADS, sizeof(long long)), *ta_r = calloc(MAXREADS, sizeof(long long));
	long long *wk = calloc(MAXREADS, sizeof(long long)), *d0, *dw;
	long long start, wake = 0, ta;
	int npfd, r, nread = 0, overruns = 0, latepolls = 0;

	if ((r = snd_pcm_open(&pcm, "hw:0,0", SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK)) < 0) {
		fprintf(stderr, "open: %s\n", strerror(-r));
		return 1;
	}
	snd_pcm_hw_params_alloca(&p);
	if ((r = snd_pcm_hw_params_any(pcm, p)) < 0 ||
	    (r = snd_pcm_hw_params_set_access(pcm, p, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (r = snd_pcm_hw_params_set_format(pcm, p, SND_PCM_FORMAT_S16_LE)) < 0 ||
	    (r = snd_pcm_hw_params_set_channels(pcm, p, SLOTS)) < 0 ||
	    (r = snd_pcm_hw_params_set_rate(pcm, p, RATE, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_period_size(pcm, p, period, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_buffer_size(pcm, p, period * periods)) < 0 ||
	    (r = snd_pcm_hw_params(pcm, p)) < 0) {
		fprintf(stderr, "hw params: %s\n", strerror(-r));
		return 1;
	}
	snd_pcm_prepare(pcm);
	npfd = snd_pcm_poll_descriptors(pcm, pfd, 4);
	buf = malloc(period * SLOTS * 2);
	start = now_ns();
	while (now_ns() - start < (long long)(secs * 1e9) && nread < MAXREADS - 1) {
		if (stall_at > 0 && now_ns() - start >= (long long)(stall_at * 1e9)) {
			stall_at = -1;
			usleep(stall_ms * 1000);
		}
		rc = snd_pcm_readi(pcm, buf, period);
		if (rc == -EAGAIN) {
			long long before = now_ns();

			poll(pfd, npfd, 100);
			wake = now_ns();
			if (wake - before > 70000000LL)
				latepolls++;
			buffered = snd_pcm_avail(pcm);
			if (buffered < 0)
				buffered = 0;
			if (lag_ms > 0)
				usleep(lag_ms * 1000);
			continue;
		}
		if (rc == -EPIPE) {
			overruns++;
			snd_pcm_prepare(pcm);
			continue;
		}
		if (rc < 0) {
			fprintf(stderr, "read: %s\n", strerror(-rc));
			break;
		}
		ta = now_ns();
		if (snd_pcm_avail_delay(pcm, &avail, &delay) < 0)
			delay = 0;
		t0[nread] = ta - (delay + rc) * NS_FRAME;
		tw[nread] = wake - buffered * NS_FRAME;
		ta_r[nread] = ta;
		wk[nread] = wake;
		n[nread] = rc;
		buffered -= rc;
		nread++;
	}
	snd_pcm_close(pcm);

	d0 = calloc(nread, sizeof(long long));
	dw = calloc(nread, sizeof(long long));
	for (int i = 1; i < nread; i++) {
		d0[i] = t0[i] - t0[i - 1] - n[i - 1] * NS_FRAME;
		dw[i] = tw[i] - tw[i - 1] - n[i - 1] * NS_FRAME;
	}
	printf("reads %d in %.1f s, overruns %d, polls late by over 70 ms %d, read sizes other than %lu: ",
	       nread, (now_ns() - start) / 1e9, overruns, latepolls, (unsigned long)period);
	for (int i = 0, shown = 0; i < nread; i++)
		if (n[i] != (long long)period && shown++ < 8)
			printf("%ld%s", (long)n[i], shown < 8 ? " " : "");
	printf("\n");
	if (nread > 2) {
		long long frames = 0, span;

		for (int i = 0; i < nread; i++)
			frames += n[i];
		span = t0[nread - 1] + n[nread - 1] * NS_FRAME - t0[0];
		printf("clock: %lld frames over %.3f s by the read stamps = %.2f ppm against BOOTTIME (%.3f s by wake times, %.2f ppm)\n",
		       frames, span / 1e9, (frames * NS_FRAME - span) * 1e6 / span,
		       (tw[nread - 1] + n[nread - 1] * NS_FRAME - tw[0]) / 1e9,
		       (frames * NS_FRAME - (tw[nread - 1] + n[nread - 1] * NS_FRAME - tw[0])) * 1e6 /
		       (tw[nread - 1] + n[nread - 1] * NS_FRAME - tw[0]));
	}
	stats("read-stamp  t0", d0 + 1, nread - 1, 0, 0);
	stats("wake-stamp  tw", dw + 1, nread - 1, 0, 0);
	if (rows > 0) {
		printf("rows (first %d, then every later one with a jump over 1 ms): t0 ms since start | read after wake ms | frames | jump t0 ms | jump tw ms\n", rows);
		for (int i = 0; i < nread; i++) {
			if (i >= rows && (i == 0 || (d0[i] < 1000000LL && d0[i] > -1000000LL && dw[i] < 1000000LL && dw[i] > -1000000LL)))
				continue;
			printf(" %8.1f  %6.1f  %5ld  %7.1f  %7.1f\n", (t0[i] - start) / 1e6,
			       (ta_r[i] - wk[i]) / 1e6, (long)n[i], i ? d0[i] / 1e6 : 0.0, i ? dw[i] / 1e6 : 0.0);
		}
	}
	free(buf);
	free(t0);
	free(tw);
	free(n);
	free(ta_r);
	free(wk);
	free(d0);
	free(dw);
	return 0;
}

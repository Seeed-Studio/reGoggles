/* mic-rec — record a selection of the glasses' microphones into a WAV,
 * outside audiod and the capture sessions. Bench tool, runs on the V881.
 *
 *   mic-rec <mics> [seconds] [file.wav] [--gain db]
 *
 * mics  left, right, middle, or any combination joined with "+" (left+right)
 *       The link is opened for those microphones only ("Mic Mask"): each
 *       one stays in its own TDM slot (left 0, right 1, middle 2), the other
 *       slots are digital zero. --gain (-30..30) is the record gain of the
 *       companion ("Record Gain"), 0 when not given. Both controls go
 *       back to the values they had afterwards.
 * Companion firmware before 2026121005 can start the TDM group
 * rotated; the first live frames name the layout and the file keeps the
 * microphones whatever their slot index.
 * Default file /mnt/UDISK/mic-<time>.wav, default length 5 s, 0 = until
 * Ctrl-C.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <math.h>
#include <time.h>
#include <alsa/asoundlib.h>

#define DEV     "hw:0,0"
#define RATE    16000
#define SLOTS   4
#define PERIOD  1024
#define LIVE    2048      /* live frames that name the slot layout */
#define HOLD    16384     /* frames held at most before the layout is fixed */
#define WARM    1600      /* frames not counted for the level (100 ms) */

static const char *const mic_name[3] = { "left", "right", "middle" };

static volatile sig_atomic_t stopped;

static void on_sig(int sig)
{
	(void)sig;
	stopped = 1;
}

static void put16(unsigned char *p, unsigned v)
{
	p[0] = v;
	p[1] = v >> 8;
}

static void put32(unsigned char *p, unsigned v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

static void wav_header(unsigned char *h, int chans, unsigned bytes)
{
	memset(h, 0, 44);
	memcpy(h, "RIFF", 4);
	put32(h + 4, 36 + bytes);
	memcpy(h + 8, "WAVEfmt ", 8);
	put32(h + 16, 16);
	put16(h + 20, 1);
	put16(h + 22, chans);
	put32(h + 24, RATE);
	put32(h + 28, RATE * chans * 2);
	put16(h + 32, chans * 2);
	put16(h + 34, 16);
	memcpy(h + 36, "data", 4);
	put32(h + 40, bytes);
}

/* microphones named on the command line -> the link's mic bitmask */
static int mic_mask(const char *s)
{
	char tmp[32], *tok;
	int mask = 0;

	if (!s || strlen(s) >= sizeof(tmp))
		return 0;
	strcpy(tmp, s);
	for (tok = strtok(tmp, "+,"); tok; tok = strtok(NULL, "+,")) {
		int k;

		for (k = 0; k < 3 && strcmp(tok, mic_name[k]); k++)
			;
		if (k == 3)
			return 0;
		mask |= 1 << k;
	}
	return mask;
}

/* the k-th microphone of the mask (ascending) */
static int mic_of(int mask, int k)
{
	for (int m = 0; m < 3; m++)
		if ((mask >> m) & 1) {
			if (k == 0)
				return m;
			k--;
		}
	return 0;
}

static const char *mic_name_of(int mask, int k)
{
	return mic_name[mic_of(mask, k)];
}

/* a codec mixer control; the driver reads it at the next capture open */
static int mixer_set(const char *name, const char *value)
{
	snd_ctl_t *ctl = NULL;
	snd_ctl_elem_id_t *id;
	snd_ctl_elem_info_t *info;
	snd_ctl_elem_value_t *val;
	char what[64];
	int r;

	if ((r = snd_ctl_open(&ctl, "hw:0", 0)) < 0)
		return r;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_info_alloca(&info);
	snd_ctl_elem_value_alloca(&val);
	snprintf(what, sizeof(what), "iface=MIXER,name='%s'", name);
	if ((r = snd_ctl_ascii_elem_id_parse(id, what)) < 0)
		goto out;
	snd_ctl_elem_info_set_id(info, id);
	if ((r = snd_ctl_elem_info(ctl, info)) < 0)
		goto out;                          /* -ENOENT: no such control */
	snd_ctl_elem_value_set_id(val, id);
	if ((r = snd_ctl_ascii_value_parse(ctl, val, info, value)) < 0)
		goto out;
	r = snd_ctl_elem_write(ctl, val);
out:
	snd_ctl_close(ctl);
	return r;
}

/* integer value of a codec mixer control, `def` when it cannot be read */
static int mixer_get(const char *name, int def)
{
	snd_ctl_t *ctl = NULL;
	snd_ctl_elem_id_t *id;
	snd_ctl_elem_info_t *info;
	snd_ctl_elem_value_t *val;
	char what[64];
	int r = def;

	if (snd_ctl_open(&ctl, "hw:0", 0) < 0)
		return def;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_info_alloca(&info);
	snd_ctl_elem_value_alloca(&val);
	snprintf(what, sizeof(what), "iface=MIXER,name='%s'", name);
	if (snd_ctl_ascii_elem_id_parse(id, what) >= 0) {
		snd_ctl_elem_info_set_id(info, id);
		snd_ctl_elem_value_set_id(val, id);
		if (snd_ctl_elem_info(ctl, info) >= 0 && snd_ctl_elem_read(ctl, val) >= 0)
			r = snd_ctl_elem_value_get_integer(val, 0);
	}
	snd_ctl_close(ctl);
	return r;
}

static long live_frames(const unsigned char *buf, long n)
{
	const short *f = (const short *)buf;
	long live = 0;

	for (long i = 0; i < n; i++) {
		int any = 0;

		for (int c = 0; c < SLOTS; c++)
			any |= f[i * SLOTS + c] != 0;
		live += any;
	}
	return live;
}

/* rotation of the TDM group over the first live frames (the slots can
 * come up rotated): the live slots must be exactly the mask's bits, shifted
 * by the rotation. idx[m] = the slot of microphone m. Returns the rotation,
 * -1 when no rotation fits (an asked-for mic is silent) or two do (the
 * pattern is symmetric): then nothing is rotated. */
static int layout(const short *f, long frames, int mask, int idx[3])
{
	long live[SLOTS] = { 0 }, n = 0;
	int found = -1, cnt = 0;

	for (long i = 0; i < frames; i++) {
		int any = 0;

		for (int c = 0; c < SLOTS; c++)
			any |= f[i * SLOTS + c] != 0;
		if (!any)
			continue;
		n++;
		for (int c = 0; c < SLOTS; c++)
			live[c] += f[i * SLOTS + c] != 0;
	}
	for (int m = 0; m < 3; m++)
		idx[m] = m;
	for (int r = 0; n && r < SLOTS; r++) {
		int ok = 1;

		for (int s = 0; s < SLOTS; s++)
			ok &= (live[s] != 0) == (((mask >> ((s - r) & 3)) & 1) != 0);
		if (ok) {
			found = r;
			cnt++;
		}
	}
	if (cnt != 1)
		return -1;
	for (int m = 0; m < 3; m++)
		idx[m] = (m + found) & 3;
	return found;
}

static int pcm_open(snd_pcm_t **out)
{
	snd_pcm_t *pcm = NULL;
	snd_pcm_hw_params_t *p;
	int r;

	if ((r = snd_pcm_open(&pcm, DEV, SND_PCM_STREAM_CAPTURE, 0)) < 0)
		return r;
	snd_pcm_hw_params_alloca(&p);
	if ((r = snd_pcm_hw_params_any(pcm, p)) < 0 ||
	    (r = snd_pcm_hw_params_set_access(pcm, p, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (r = snd_pcm_hw_params_set_format(pcm, p, SND_PCM_FORMAT_S16_LE)) < 0 ||
	    (r = snd_pcm_hw_params_set_channels(pcm, p, SLOTS)) < 0 ||
	    (r = snd_pcm_hw_params_set_rate(pcm, p, RATE, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_period_size(pcm, p, PERIOD, 0)) < 0 ||
	    (r = snd_pcm_hw_params_set_buffer_size(pcm, p, PERIOD * 4)) < 0 ||
	    (r = snd_pcm_hw_params(pcm, p)) < 0) {
		snd_pcm_close(pcm);
		return r;
	}
	*out = pcm;
	return 0;
}

static long frames, counted[3], slot_n;
static double sumsq[3], slot_sumsq[SLOTS];

/* the wanted microphones of n captured frames, into the file */
static int emit(FILE *fp, const unsigned char *buf, long n, const int idx[3],
		int mask)
{
	const short *f = (const short *)buf;
	unsigned char out[PERIOD * 3 * 2];
	int nwant = 0;

	for (int m = 0; m < 3; m++)
		nwant += (mask >> m) & 1;
	for (long i = 0; i < n; i++) {
		for (int k = 0, m = 0; m < 3; m++) {
			short s;

			if (!((mask >> m) & 1))
				continue;
			s = f[i * SLOTS + idx[m]];

			put16(out + (i * nwant + k) * 2, (unsigned short)s);
			if (frames + i >= WARM) {
				sumsq[k] += (double)s * s;
				counted[k]++;
			}
			k++;
		}
		if (frames + i >= WARM) {
			slot_n++;
			for (int c = 0; c < SLOTS; c++)
				slot_sumsq[c] += (double)f[i * SLOTS + c] * f[i * SLOTS + c];
		}
	}
	frames += n;
	return fwrite(out, 2, (size_t)n * nwant, fp) == (size_t)n * nwant ? 0 : -1;
}

int main(int argc, char **argv)
{
	const char *pos[3] = { NULL, NULL, NULL };
	const char *which, *file;
	char def[64], num[8];
	int np = 0, mask, nwant, gain = 0;
	int secs, mask0, gain0;
	time_t now = time(NULL);
	static unsigned char hold[HOLD * SLOTS * 2], buf[PERIOD * SLOTS * 2], hdr[44];
	long held = 0, live = 0;
	int idx[3] = { 0, 1, 2 };
	int known = 0, r, fail = 0;
	snd_pcm_t *pcm = NULL;
	FILE *fp = NULL;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--gain") && i + 1 < argc) {
			gain = atoi(argv[++i]);
			continue;
		}
		if (np < 3)
			pos[np++] = argv[i];
	}
	which = pos[0];
	mask = mic_mask(which);
	if (!mask || gain < -30 || gain > 30) {
		fprintf(stderr, "usage: mic-rec left|right|middle[+...] [seconds] [file.wav] "
			"[--gain -30..30]\n");
		return 2;
	}
	nwant = !! (mask & 1) + !! (mask & 2) + !! (mask & 4);
	secs = pos[1] ? atoi(pos[1]) : 5;
	file = pos[2] ? pos[2] : def;
	if (secs < 0)
		secs = 5;
	strftime(def, sizeof(def), "/mnt/UDISK/mic-%Y%m%d-%H%M%S.wav", localtime(&now));
	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	/* raw microphones whatever audiod used last */
	mask0 = mixer_get("Mic Mask", 7);
	gain0 = mixer_get("Record Gain", 0);
	mixer_set("Mic ENC", "Off");
	snprintf(num, sizeof(num), "%d", mask);
	r = mixer_set("Mic Mask", num);
	if (r == -EOPNOTSUPP)
		fprintf(stderr, "mic-rec: Mic Mask 0x%x: the companion firmware takes the first "
			"microphones only\n", mask);
	if (r >= 0) {
		snprintf(num, sizeof(num), "%d", gain);
		r = mixer_set("Record Gain", num);
		if (r == -EOPNOTSUPP && gain)
			fprintf(stderr, "mic-rec: --gain: the companion firmware has no record gain\n");
	}
	if (r < 0) {
		fprintf(stderr, "mic-rec: codec control: %s\n", snd_strerror(r));
		return 1;
	}
	r = pcm_open(&pcm);
	if (r < 0) {
		fprintf(stderr, "mic-rec: cannot open the capture (%s): is something else recording?\n",
			snd_strerror(r));
		goto restore;
	}
	fp = fopen(file, "wb");
	if (!fp) {
		fprintf(stderr, "mic-rec: cannot write %s\n", file);
		snd_pcm_close(pcm);
		goto restore;
	}
	wav_header(hdr, nwant, 0);
	fwrite(hdr, 1, 44, fp);

	while (!stopped && !fail && (secs == 0 || frames < (long)secs * RATE)) {
		r = snd_pcm_readi(pcm, buf, PERIOD);
		if (r < 0) {
			r = snd_pcm_recover(pcm, r, 1);
			if (r < 0) {
				fprintf(stderr, "mic-rec: capture error: %s\n", snd_strerror(r));
				fail = 1;
				break;
			}
			continue;
		}
		if (!known) {
			/* nothing is written until the slot layout is known */
			memcpy(hold + held * SLOTS * 2, buf, (size_t)r * SLOTS * 2);
			held += r;
			live += live_frames(buf, r);
			if (live < LIVE && held < HOLD)
				continue;
			if (layout((const short *)hold, held, mask, idx) < 0)
				fprintf(stderr, "mic-rec: WARN: slot rotation unclear, taking none\n");
			else
				for (int m = 0; m < 3; m++)
					if (((mask >> m) & 1) && idx[m] != m)
						fprintf(stderr, "mic-rec: TDM slots rotated: %s in slot %d\n",
							mic_name[m], idx[m]);
			known = 1;
			for (long off = 0; off < held && !fail; off += PERIOD)
				fail = emit(fp, hold + off * SLOTS * 2,
					     off + PERIOD <= held ? PERIOD : held - off,
					     idx, mask) != 0;
			continue;
		}
		fail = emit(fp, buf, r, idx, mask) != 0;
	}
	snd_pcm_close(pcm);
	snprintf(num, sizeof(num), "%d", mask0);
	mixer_set("Mic Mask", num);
	snprintf(num, sizeof(num), "%d", gain0);
	mixer_set("Record Gain", num);

	wav_header(hdr, nwant, (unsigned)(frames * nwant * 2));
	fseek(fp, 0, SEEK_SET);
	fwrite(hdr, 1, 44, fp);
	fclose(fp);
	for (int k = 0; k < nwant; k++)
		printf("%s (slot %d): %.1f dBFS\n", mic_name_of(mask, k), idx[mic_of(mask, k)],
		       counted[k] && sumsq[k] > 0.0 ?
		       10.0 * log10(sumsq[k] / (counted[k] * 32768.0 * 32768.0)) : -999.0);
	printf("slots dBFS:");
	for (int c = 0; c < SLOTS; c++)
		printf(" %d=%.1f", c, slot_n && slot_sumsq[c] > 0.0 ?
		       10.0 * log10(slot_sumsq[c] / (slot_n * 32768.0 * 32768.0)) : -999.0);
	putchar('\n');
	printf("%s: %s, %.1f s, %d channel(s), gain %d dB\n", file, which,
	       (double)frames / RATE, nwant, gain);
	return fail;

restore:
	snprintf(num, sizeof(num), "%d", mask0);
	mixer_set("Mic Mask", num);
	snprintf(num, sizeof(num), "%d", gain0);
	mixer_set("Record Gain", num);
	return 1;
}

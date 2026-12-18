// SPDX-License-Identifier: GPL-2.0
/*
 * wq_codec.c — WQ7036AX ASoC virtual codec: self-gating record/playback.
 *
 * Attaches to the existing &i2s0_mach link as its codec DAI (the wq7036
 * serdev node carries #sound-dai-cells=0 and is referenced from the
 * soundcard-mach,codec subnode). The codec DAI has no hardware of its
 * own on the I2S side — V881 is the clock master — but it OWNS the WQ's
 * audio-stream gate (AUDIO_STREAM_CTL 0x10/0x0D over UART):
 *
 *   .startup  (PCM open)   -> 0x0D OPEN (play: ch=2 mask=0; rec: ch =
 *                              bits in the mic mask, flags bit0 = raw) and
 *                              waits for the REPLY before any ALSA/I2S
 *                              parameter is touched (protocol rule). The
 *                              record gain goes to the WQ first (it is
 *                              refused while recording).
 *                              Full-duplex: the WQ firmware carries both
 *                              directions at once.
 *   .shutdown (PCM close)  -> 0x0D CLOSE with the MATCHING mode — a
 *                              play-mode close does not tear down a
 *                              RECORD stream (bench-verified trap).
 *   .hw_params             -> only 16 kHz / S16_LE / 4 ch pass (the WQ
 *                              link is fixed: 4-slot TDM dsp_a).
 *
 * Mixer controls: "Mic Mask" (bit0 middle, bit1 left, bit2 right mic,
 * 1..7, default 7 = all three; read at capture startup; the WQ puts the
 * selected microphones into slots 0.., the other slots stay digital zero),
 * "Record Gain" (-30..30
 * dB on the record stream, 0 = off), "Mic ENC" (Off = the mic_mask mics pass through
 * unprocessed, the default; On = the coprocessor's ENC outputs one
 * processed channel in slot 0 — the WQ record stream picks one of the
 * two paths per stream from the flags byte) and Music/Voice/Tone volume
 * (-12..0 dB, the board clamps to -12; VOLUME_SET is a 2-byte payload).
 *
 * The companion's CAP_QUERY is read once, when a control first needs it:
 * without the MIC_MASK bit only 0x01/0x03/0x07 are accepted (older
 * firmware takes the first n microphones), without RAW_MIC3 the third mic
 * never leaves the link and "all three" falls back to the first two,
 * without REC_GAIN the gain control refuses.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <asm/unaligned.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "wq7036.h"

#define WQ_CODEC_DAI_NAME	"wq7036-hifi"

/* AUDIO_STREAM_CTL OPEN flags byte (pl[7]) */
#define WQ_AUD_FLAG_RAW		0x01	/* record: mics bypass the ENC */

struct wq_codec {
	struct wq7036		*wq;
	u8			mic_mask;	/* bit i = mic i, 1..7 */
	s8			rec_gain_db;	/* -30..30, 0 = off */
	bool			mic_enc;	/* mixer "Mic ENC" = On */
	bool			play_open;
	bool			rec_open;
	bool			caps_known;
	u32			caps;		/* CAP_QUERY cap_mask */
};

static struct wq_codec *g_codec;

/* can the companion record this mask as asked? Firmware without the
 * MIC_MASK bit takes the first n mics only; without RAW_MIC3 the third mic
 * never leaves the link (legacy firmware takes 0x07 as "the first three") */
static bool wq_mask_ok(u32 caps, u8 mask)
{
	if (!(caps & WQ_CAP_MIC_MASK))
		return mask == 0x01 || mask == 0x03 || mask == 0x07;
	if (mask == 0x07 && !(caps & WQ_CAP_RAW_MIC3))
		return false;
	return true;
}

/* ---------- 0x0D helpers ---------- */
static int wq_audio_stream(struct wq7036 *wq, u8 action, u8 mode,
			   u8 ch, u8 mic_mask, u8 flags)
{
	u8 pl[8] = { action, mode, 16000 & 0xFF, 16000 >> 8,
		     ch, WQ_AUD_FMT_S16LE, mic_mask, flags };
	u8 body[4];
	u16 body_len = sizeof(body);
	u8 result;
	int ret;

	ret = wq_send_req_sync_once(wq, WQ_SVC_CTRL, WQ_CTRL_AUDIO_STREAM_CTL,
				    pl, sizeof(pl), &result, body, &body_len,
				    3000);
	if (ret == -EIO && result == WQ_ERR_BUSY)
		return -EBUSY;
	return ret;
}

/* CAP_QUERY's cap_mask, asked once; 0 while the companion does not answer */
static u32 wq_codec_caps(struct wq_codec *c)
{
	static const u8 none;
	u8 body[30];
	u16 body_len = sizeof(body);
	u8 result;
	int ret;

	if (!c->caps_known) {
		ret = wq_send_req_sync(c->wq, WQ_SVC_CTRL, WQ_CTRL_CAP_QUERY,
				       &none, 0, &result, body, &body_len, 500);
		if (ret || body_len < 10)
			return 0;
		c->caps = get_unaligned_le32(body + 6);
		c->caps_known = true;
	}
	return c->caps;
}

/* 0x0D for the record direction with the mixer's microphone selection:
 * channels is the number of bits in the mask */
static int wq_record_stream(struct wq_codec *c, u8 action)
{
	u8 flags = (action == WQ_AUD_ACTION_OPEN && !c->mic_enc) ?
		   WQ_AUD_FLAG_RAW : 0;
	u8 mask = c->mic_mask;

	if (c->caps_known) {
		if (!wq_mask_ok(c->caps, mask))
			mask = 0x03;		/* what the firmware can record */
		c->mic_mask = mask;
	}
	return wq_audio_stream(c->wq, action, WQ_AUD_MODE_RECORD,
			       (u8)hweight8(mask), mask, flags);
}

static int wq_rec_gain_send(struct wq_codec *c)
{
	s16 db = c->rec_gain_db;
	u8 pl[4] = { WQ_ALGO_PARAM_REC_GAIN_DB, 0, (u8)db, (u8)(db >> 8) };
	u8 body[4];
	u16 body_len = sizeof(body);
	u8 result;

	return wq_send_req_sync(c->wq, WQ_SVC_CTRL, WQ_CTRL_AUDIO_ALGO_PARAM_SET,
				pl, sizeof(pl), &result, body, &body_len, 500);
}

/* ---------- DAI ops: the gate ---------- */
static int wq_codec_startup(struct snd_pcm_substream *substream,
			    struct snd_soc_dai *dai)
{
	/* dai drvdata = the wq7036 core (dev drvdata); codec hangs off it */
	struct wq7036 *wq = snd_soc_dai_get_drvdata(dai);
	struct wq_codec *c = wq->codec;
	int ret;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		if (c->play_open)
			return 0;		/* idempotent open */
		ret = wq_audio_stream(c->wq, WQ_AUD_ACTION_OPEN,
				      WQ_AUD_MODE_PLAYBACK, 2, 0, 0);
		if (ret == -ETIMEDOUT) {
			/* WQ gate may be latched from a previous session:
			 * reset with a matching CLOSE, then try once more */
			wq_audio_stream(c->wq, WQ_AUD_ACTION_CLOSE,
					WQ_AUD_MODE_PLAYBACK, 2, 0, 0);
			ret = wq_audio_stream(c->wq, WQ_AUD_ACTION_OPEN,
					      WQ_AUD_MODE_PLAYBACK, 2, 0, 0);
		}
		if (ret)
			return ret;
		c->play_open = true;
	} else {
		if (c->rec_open)
			return 0;
		/* the WQ keeps the gain in RAM only: every open carries it, so a
		 * companion that restarted never keeps a stale value */
		if (wq_codec_caps(c) & WQ_CAP_REC_GAIN) {
			ret = wq_rec_gain_send(c);
			if (ret)
				return ret;
		}
		ret = wq_record_stream(c, WQ_AUD_ACTION_OPEN);
		if (ret == -ETIMEDOUT) {
			wq_record_stream(c, WQ_AUD_ACTION_CLOSE);
			ret = wq_record_stream(c, WQ_AUD_ACTION_OPEN);
		}
		if (ret)
			return ret;
		c->rec_open = true;
	}
	return 0;
}

static void wq_codec_shutdown(struct snd_pcm_substream *substream,
			      struct snd_soc_dai *dai)
{
	struct wq7036 *wq = snd_soc_dai_get_drvdata(dai);
	struct wq_codec *c = wq->codec;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		if (!c->play_open)
			return;
		/* mode must match the open direction */
		wq_audio_stream(c->wq, WQ_AUD_ACTION_CLOSE,
				WQ_AUD_MODE_PLAYBACK, 2, 0, 0);
		c->play_open = false;
	} else {
		if (!c->rec_open)
			return;
		wq_record_stream(c, WQ_AUD_ACTION_CLOSE);
		c->rec_open = false;
	}
}

static int wq_codec_hw_params(struct snd_pcm_substream *substream,
			      struct snd_pcm_hw_params *params,
			      struct snd_soc_dai *dai)
{
	if (params_rate(params) != 16000)
		return -EINVAL;			/* WQ link is fixed 16 kHz */
	if (params_format(params) != SNDRV_PCM_FORMAT_S16_LE)
		return -EINVAL;
	/* the I2S link is 4-slot TDM dsp_a in BOTH directions. The WQ
	 * playback path is 16 kHz stereo in slots 0 and 1 and ignores
	 * slots 2 and 3 (bench 2026-11-30: a tone in slot 2 or 3 alone
	 * is silent; slot 0 plus an inverted slot 2 plays) — so a 16 kHz
	 * stereo file goes in one sample pair per frame, [L,R,0,0];
	 * packing two pairs per frame plays 2x fast. A 2-ch pipe
	 * misaligns the sunxi TX slots (noise) and disturbs the WQ
	 * full-duplex clocking (mic zeros). Bench 2026-11-17. */
	if (params_channels(params) != 4)
		return -EINVAL;			/* 4-slot TDM dsp_a */
	return 0;
}

static const struct snd_soc_dai_ops wq_codec_dai_ops = {
	.startup	= wq_codec_startup,
	.shutdown	= wq_codec_shutdown,
	.hw_params	= wq_codec_hw_params,
};

static struct snd_soc_dai_driver wq_codec_dai = {
	.name		= WQ_CODEC_DAI_NAME,
	.playback	= {
		.stream_name	= "Playback",
		.channels_min	= 4,
		.channels_max	= 4,
		.rates		= SNDRV_PCM_RATE_16000,
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
	},
	.capture	= {
		.stream_name	= "Capture",
		.channels_min	= 4,
		.channels_max	= 4,
		.rates		= SNDRV_PCM_RATE_16000,
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
	},
	.ops		= &wq_codec_dai_ops,
};

/* ---------- mixer controls ---------- */
static int wq_mask_info(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 1;
	uinfo->value.integer.max = 7;
	return 0;
}

static int wq_mask_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = g_codec ? g_codec->mic_mask : 0x07;
	return 0;
}

static int wq_mask_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	unsigned int mask = ucontrol->value.integer.value[0];

	if (mask < 1 || mask > 7)
		return -EINVAL;
	if (!g_codec)
		return -ENODEV;
	if (g_codec->rec_open)
		return -EBUSY;		/* mic set before opening the stream */
	if (!wq_mask_ok(wq_codec_caps(g_codec), mask))
		return -EOPNOTSUPP;
	g_codec->mic_mask = mask;
	return 1;
}

static int wq_gain_info(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -30;
	uinfo->value.integer.max = 30;
	return 0;
}

static int wq_gain_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.integer.value[0] = g_codec ? g_codec->rec_gain_db : 0;
	return 0;
}

/* the gain is sent with the record open, not here: the WQ refuses the
 * parameter while a record stream is up */
static int wq_gain_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	int db = ucontrol->value.integer.value[0];

	if (db < -30 || db > 30)
		return -EINVAL;
	if (!g_codec)
		return -ENODEV;
	if (g_codec->rec_open)
		return -EBUSY;		/* gain set before opening the stream */
	if (!(wq_codec_caps(g_codec) & WQ_CAP_REC_GAIN))
		return -EOPNOTSUPP;
	g_codec->rec_gain_db = db;
	return 1;
}

static const char * const wq_enc_texts[] = { "Off", "On" };

static int wq_enc_info(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 2, wq_enc_texts);
}

static int wq_enc_get(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	ucontrol->value.enumerated.item[0] = g_codec ? g_codec->mic_enc : 0;
	return 0;
}

static int wq_enc_put(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	unsigned int item = ucontrol->value.enumerated.item[0];

	if (item > 1)
		return -EINVAL;
	if (!g_codec)
		return -ENODEV;
	if (g_codec->rec_open)
		return -EBUSY;		/* set before opening the stream */
	g_codec->mic_enc = item != 0;
	return 1;
}

static int wq_vol_info(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -96;		/* RG range; board clamps at -12 */
	uinfo->value.integer.max = 0;
	return 0;
}

static int wq_vol_put(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	/* private_value = stream id (1=MUSIC 2=VOICE 3=TONE) */
	u8 stream = (unsigned long)kctl->private_value & 0xFF;
	s32 db = ucontrol->value.integer.value[0];
	u8 pl[2] = { stream, (u8)db };
	u8 body[2];
	u16 body_len = sizeof(body);
	u8 result;

	if (db < -96 || db > 0)
		return -EINVAL;
	if (!g_codec)
		return -ENODEV;
	if (wq_send_req_sync(g_codec->wq, WQ_SVC_CTRL, WQ_CTRL_VOLUME_SET,
			     pl, 2, &result, body, &body_len, 500))
		return -EIO;
	return 1;
}

static int wq_vol_get(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	u8 stream = (unsigned long)kctl->private_value & 0xFF;
	u8 pl[1] = { stream };
	u8 body[2];
	u16 body_len = sizeof(body);
	u8 result;
	s8 db = 0;

	if (!g_codec)
		return -ENODEV;
	if (!wq_send_req_sync(g_codec->wq, WQ_SVC_CTRL, WQ_CTRL_VOLUME_GET,
			      pl, 1, &result, body, &body_len, 500) &&
	    body_len >= 2)
		db = (s8)body[1];
	ucontrol->value.integer.value[0] = db;
	return 0;
}

static struct snd_kcontrol_new wq_controls[] = {
	{ .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "Mic Mask",
	  .info = wq_mask_info, .get = wq_mask_get, .put = wq_mask_put },
	{ .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "Record Gain",
	  .info = wq_gain_info, .get = wq_gain_get, .put = wq_gain_put },
	{ .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "Mic ENC",
	  .info = wq_enc_info, .get = wq_enc_get, .put = wq_enc_put },
	{ .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "Music Volume",
	  .info = wq_vol_info, .get = wq_vol_get, .put = wq_vol_put,
	  .private_value = 1 },
	{ .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "Voice Volume",
	  .info = wq_vol_info, .get = wq_vol_get, .put = wq_vol_put,
	  .private_value = 2 },
	{ .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = "Tone Volume",
	  .info = wq_vol_info, .get = wq_vol_get, .put = wq_vol_put,
	  .private_value = 3 },
};

static struct snd_soc_component_driver wq_codec_component = {
	.name		= "wq7036-codec",
	.controls	= wq_controls,
	.num_controls	= ARRAY_SIZE(wq_controls),
};

int wq_codec_init(struct wq7036 *wq)
{
	struct wq_codec *c;
	int ret;

	c = devm_kzalloc(wq->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->wq = wq;
	c->mic_mask = 0x07;			/* middle + left + right */
	wq->codec = c;
	g_codec = c;

	/* register against the serdev device's own of_node — the same node
	 * the i2s0_mach codec link references via sound-dai = <&wq> */
	ret = snd_soc_register_component(wq->dev, &wq_codec_component,
					 &wq_codec_dai, 1);
	if (ret) {
		dev_err(wq->dev, "codec component register failed: %d\n", ret);
		g_codec = NULL;
		return ret;
	}
	return 0;
}

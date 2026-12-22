// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Driver for MZ0380 based capture cards.
 *
 *  ALSA capture of the HDMI audio the card extracts (M246).
 *
 *  The card DMAs PCM into the audio window - four 4 KiB slots registered with
 *  op 0x03 - and reports each filled slot with its own EVENT bit and a token in
 *  BAR0+0x4c (see MZ0380_AUDIO_NR_SLOTS in mz0380-reg.h). mz0380-dma.c measures
 *  how much of the slot was written and hands those bytes here; this file is
 *  only a ring that copies them into the ALSA buffer and reports periods.
 *
 *  The format is whatever SET_AIC asked for at stream start - aic_channels,
 *  aic_bits and aic_freq, 2 x 16-bit at 48 kHz by default - so that is the one
 *  format offered. Audio only flows while the card's pipeline is running, i.e.
 *  while something is (or, with the persistent pipeline, has been) capturing
 *  video: a capture opened on its own waits for the first slot.
 *
 *  On by default since M257 verified it on hardware; enable_audio=0 turns it
 *  off.
 */

#include "mz0380.h"

#if IS_ENABLED(CONFIG_SND)

#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>

struct mz0380_pcm {
	struct snd_card *card;
	struct snd_pcm *pcm;
	/*
	 * Cleared under @lock by unregister, which no longer waits for open
	 * captures: a callback may run after the device is gone, so callbacks
	 * reach it only through here, under the lock (M259).
	 */
	struct mz0380_dev *dev;
	/* Protects everything below against the push from the drain worker. */
	spinlock_t lock;
	struct snd_pcm_substream *substream;
	bool running;
	unsigned int period_bytes;
	unsigned int buffer_bytes;
	unsigned int hw_ptr;		/* next byte ALSA will be given    */
	unsigned int period_pos;	/* bytes since the last period      */
	/* M262 audio_rate_match: frames given since match_t0 (host clock) */
	u64 match_t0;
	u64 match_frames;
};

/*
 * M262: how far delivery may run from the host clock before audio_rate_match
 * corrects, and past which it starts over instead (a stall, a source change).
 * Slots arrive 1024 frames apart, so less than that would chase arrival jitter.
 */
#define MZ0380_MATCH_DEADBAND_FRAMES	1536
#define MZ0380_MATCH_RESET_FRAMES	(1536 * 16)

/*
 * The ring is the card's private data, so it lives exactly as long as the
 * card. dev->snd_pcm is only how the drain worker finds it, and unregister
 * clears it before disconnecting the card, which stops a running capture
 * through .trigger - so the callbacks must never go through dev->snd_pcm
 * (M259).
 */
static struct mz0380_pcm *to_pcm(struct snd_pcm_substream *ss)
{
	return ss->pcm->card->private_data;
}

static int mz0380_pcm_open(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	struct snd_pcm_runtime *rt = ss->runtime;
	unsigned int rate = mz0380_audio_rate;
	unsigned int chans = mz0380_aic_channels;
	unsigned long flags;

	/* M262: audio_rate=0 offers what the source was measured sending */
	if (!rate) {
		spin_lock_irqsave(&pcm->lock, flags);
		rate = pcm->dev ? pcm->dev->audio_detected_rate : 0;
		spin_unlock_irqrestore(&pcm->lock, flags);
	}
	if (!rate)
		rate = mz0380_aic_freq;

	/*
	 * One format: the one the card was told to produce. Anything the
	 * rest of this file cannot label honestly is refused rather than
	 * delivered as something it is not.
	 */
	if (mz0380_aic_bits != 16 || chans < 1 || chans > 2 ||
	    rate < 8000 || rate > 192000) {
		dev_warn(pcm->card->dev,
			 "audio: SET_AIC is %u ch x %u bit at %u Hz; only 1-2 ch x 16 bit is offered\n",
			 chans, mz0380_aic_bits, rate);
		return -EINVAL;
	}

	rt->hw.info = SNDRV_PCM_INFO_INTERLEAVED |
		      SNDRV_PCM_INFO_BLOCK_TRANSFER |
		      SNDRV_PCM_INFO_MMAP |
		      SNDRV_PCM_INFO_MMAP_VALID;
	rt->hw.formats = SNDRV_PCM_FMTBIT_S16_LE;
	rt->hw.rates = snd_pcm_rate_to_rate_bit(rate);
	if (rt->hw.rates == SNDRV_PCM_RATE_KNOT)
		rt->hw.rates = SNDRV_PCM_RATE_CONTINUOUS;
	rt->hw.rate_min = rate;
	rt->hw.rate_max = rate;
	rt->hw.channels_min = chans;
	rt->hw.channels_max = chans;
	rt->hw.buffer_bytes_max = 256 * 1024;
	rt->hw.period_bytes_min = 1024;
	rt->hw.period_bytes_max = 64 * 1024;
	rt->hw.periods_min = 2;
	rt->hw.periods_max = 64;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->substream = ss;
	pcm->running = false;
	if (pcm->dev)
		pcm->dev->audio_alsa_opens++;
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_close(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	unsigned long flags;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->running = false;
	pcm->substream = NULL;
	if (pcm->dev)
		pcm->dev->audio_alsa_closes++;
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_hw_params(struct snd_pcm_substream *ss,
				struct snd_pcm_hw_params *p)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	unsigned long flags;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->period_bytes = params_period_bytes(p);
	pcm->buffer_bytes = params_buffer_bytes(p);
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_prepare(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);
	unsigned long flags;

	spin_lock_irqsave(&pcm->lock, flags);
	pcm->hw_ptr = 0;
	pcm->period_pos = 0;
	pcm->match_t0 = 0;
	if (pcm->dev)
		pcm->dev->audio_alsa_prepares++;
	spin_unlock_irqrestore(&pcm->lock, flags);
	return 0;
}

static int mz0380_pcm_trigger(struct snd_pcm_substream *ss, int cmd)
{
	struct mz0380_pcm *pcm = to_pcm(ss);

	/* Called with the stream lock held, so no irqsave needed on top. */
	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		spin_lock(&pcm->lock);
		pcm->running = true;
		pcm->match_t0 = 0;
		if (pcm->dev)
			pcm->dev->audio_alsa_starts++;
		spin_unlock(&pcm->lock);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		spin_lock(&pcm->lock);
		pcm->running = false;
		if (pcm->dev)
			pcm->dev->audio_alsa_stops++;
		spin_unlock(&pcm->lock);
		return 0;
	}
	return -EINVAL;
}

/*
 * M264: a push reports its period after dropping pcm->lock, so one may still
 * be in snd_pcm_period_elapsed() when the stream has stopped. Wait it out
 * before ALSA frees the runtime. Not a flush_work(): the device may be gone.
 */
static int mz0380_pcm_sync_stop(struct snd_pcm_substream *ss)
{
	synchronize_rcu();
	return 0;
}

static snd_pcm_uframes_t mz0380_pcm_pointer(struct snd_pcm_substream *ss)
{
	struct mz0380_pcm *pcm = to_pcm(ss);

	return bytes_to_frames(ss->runtime, READ_ONCE(pcm->hw_ptr));
}

static const struct snd_pcm_ops mz0380_pcm_ops = {
	.open      = mz0380_pcm_open,
	.close     = mz0380_pcm_close,
	.hw_params = mz0380_pcm_hw_params,
	.prepare   = mz0380_pcm_prepare,
	.trigger   = mz0380_pcm_trigger,
	.sync_stop = mz0380_pcm_sync_stop,
	.pointer   = mz0380_pcm_pointer,
};

/*
 * M246: one slot's worth of PCM from the drain worker. Copied into the ALSA
 * buffer at the hardware pointer, wrapping, with a period reported each time
 * enough bytes have arrived - the slot size (4 KiB) and the period size the
 * application chose need not match.
 */
static void mz0380_pcm_copy(struct mz0380_pcm *pcm, u8 *dst, const u8 *src,
			    size_t len)
{
	while (len) {
		size_t chunk = min_t(size_t, len,
				     pcm->buffer_bytes - pcm->hw_ptr);

		memcpy(dst + pcm->hw_ptr, src, chunk);
		src += chunk;
		len -= chunk;
		pcm->hw_ptr = (pcm->hw_ptr + chunk) % pcm->buffer_bytes;
		pcm->period_pos += chunk;
	}
}

/*
 * M262 audio_rate_match: the card delivers on the source's clock, video is
 * stamped on the host's, and an application that trusts the declared rate
 * drifts by the difference (issue #32). Hold delivery to declared rate x host
 * time instead: past the deadband, drop or repeat one frame per slot - at most
 * 1/1024, ~1000 ppm, one sample at a time. Returns the frames to add (+1),
 * drop (-1) or 0. Called with pcm->lock held.
 */
static int mz0380_pcm_match(struct mz0380_pcm *pcm, struct mz0380_dev *dev,
			    struct snd_pcm_runtime *rt, size_t frames)
{
	u64 now = ktime_get_ns();
	s64 err;

	if (!mz0380_audio_rate_match) {
		pcm->match_t0 = 0;
		return 0;
	}
	/* anchored at the END of the first slot, so that slot is not counted */
	if (!pcm->match_t0) {
		pcm->match_t0 = now;
		pcm->match_frames = 0;
		return 0;
	}
	/* now is this slot's arrival, so its frames count: else err sits at -1 slot */
	pcm->match_frames += frames;
	err = (s64)pcm->match_frames -
	      (s64)div_u64((now - pcm->match_t0) * rt->rate, NSEC_PER_SEC);
	if (abs(err) > MZ0380_MATCH_RESET_FRAMES) {
		pcm->match_t0 = 0;
		return 0;
	}
	if (err > MZ0380_MATCH_DEADBAND_FRAMES && frames > 1) {
		pcm->match_frames--;
		dev->audio_match_dropped++;
		return -1;
	}
	if (err < -MZ0380_MATCH_DEADBAND_FRAMES) {
		pcm->match_frames++;
		dev->audio_match_repeated++;
		return 1;
	}
	return 0;
}

void mz0380_audio_push(struct mz0380_dev *dev, const void *data, size_t len)
{
	struct mz0380_pcm *pcm = READ_ONCE(dev->snd_pcm);
	struct snd_pcm_substream *ss;
	unsigned long flags;
	bool elapsed = false;
	const u8 *src = data;
	size_t frame;
	int adj;
	u8 *dst;

	guard(rcu)();	/* see mz0380_pcm_sync_stop() */
	if (!pcm) {
		dev->audio_alsa_bails++;
		dev->audio_alsa_bail_why |= 1;
		return;
	}

	spin_lock_irqsave(&pcm->lock, flags);
	ss = pcm->substream;
	if (!ss || !pcm->running || !pcm->buffer_bytes || !pcm->period_bytes ||
	    !ss->runtime || !ss->runtime->dma_area) {
		dev->audio_alsa_bails++;
		if (!ss)
			dev->audio_alsa_bail_closed++;
		else if (!pcm->running)
			dev->audio_alsa_bail_idle++;
		dev->audio_alsa_bail_why |= (!ss ? 2 : 0) |
			(!pcm->running ? 4 : 0) |
			(!pcm->buffer_bytes || !pcm->period_bytes ? 8 : 0) |
			(ss && (!ss->runtime || !ss->runtime->dma_area) ? 16 : 0);
		spin_unlock_irqrestore(&pcm->lock, flags);
		return;
	}
	dst = ss->runtime->dma_area;
	frame = frames_to_bytes(ss->runtime, 1);
	len -= len % frame;		/* whole frames only */
	adj = mz0380_pcm_match(pcm, dev, ss->runtime, len / frame);
	if (adj < 0)
		len -= frame;
	dev->audio_alsa_bytes += len;
	mz0380_pcm_copy(pcm, dst, src, len);
	if (adj > 0 && len)
		mz0380_pcm_copy(pcm, dst, src + len - frame, frame);
	if (pcm->period_pos >= pcm->period_bytes) {
		pcm->period_pos %= pcm->period_bytes;
		elapsed = true;
	}
	spin_unlock_irqrestore(&pcm->lock, flags);

	if (elapsed) {
		dev->audio_alsa_periods++;
		snd_pcm_period_elapsed(ss);
	}
}

int mz0380_audio_register(struct mz0380_dev *dev)
{
	struct snd_card *card;
	struct snd_pcm *pcm_dev;
	struct mz0380_pcm *pcm;
	int ret;

	if (dev->audio_registered)
		return 0;
	/* No audio window, nothing to capture from: do not offer a device. */
	if (!dev->audio_capable)
		return -ENODEV;

	ret = snd_card_new(&dev->pci->dev, SNDRV_DEFAULT_IDX1, "mz0380",
			   THIS_MODULE, sizeof(*pcm), &card);
	if (ret)
		return ret;

	pcm = card->private_data;
	pcm->card = card;
	pcm->dev = dev;
	spin_lock_init(&pcm->lock);

	strscpy(card->driver, "mz0380", sizeof(card->driver));
	strscpy(card->shortname, "HD60 Pro HDMI", sizeof(card->shortname));
	snprintf(card->longname, sizeof(card->longname),
		 "%s on %s", mz0380_boards[dev->board].name,
		 pci_name(dev->pci));

	ret = snd_pcm_new(card, "HD60 Pro HDMI", 0, 0, 1, &pcm_dev);
	if (ret)
		goto fail_card;
	pcm->pcm = pcm_dev;
	pcm_dev->private_data = dev;
	pcm_dev->info_flags = 0;
	strscpy(pcm_dev->name, "HD60 Pro HDMI", sizeof(pcm_dev->name));
	snd_pcm_set_ops(pcm_dev, SNDRV_PCM_STREAM_CAPTURE, &mz0380_pcm_ops);
	snd_pcm_set_managed_buffer_all(pcm_dev, SNDRV_DMA_TYPE_VMALLOC, NULL,
				       0, 256 * 1024);

	/* Published before registration so the first open finds it. */
	dev->snd_pcm = pcm;
	ret = snd_card_register(card);
	if (ret)
		goto fail_card;

	dev->snd_card = card;
	dev->audio_registered = true;
	pr_info("%s: ALSA card '%s' registered\n", dev->name, card->shortname);
	return 0;

fail_card:
	dev->snd_pcm = NULL;
	snd_card_free(card);
	return ret;
}

void mz0380_audio_unregister(struct mz0380_dev *dev)
{
	if (!dev->audio_registered)
		return;

	/*
	 * The card's private data - the ring the drain worker pushes into - is
	 * freed with the card. Remove unregisters ALSA before it stops DMA, so
	 * unpublish the ring and wait out any push already in flight first.
	 */
	WRITE_ONCE(dev->snd_pcm, NULL);
	if (dev->irq_requested)
		flush_work(&dev->audio_work);

	/*
	 * Disconnect now and free the card when its last handle closes: removal
	 * must not wait on an application that never closes the device, which
	 * would hang unbind and rmmod (M259). Open handles see -ENODEV from here
	 * on, and their callbacks run without the device: cut pcm->dev first.
	 */
	if (dev->snd_card) {
		struct mz0380_pcm *pcm = dev->snd_card->private_data;
		unsigned long flags;

		spin_lock_irqsave(&pcm->lock, flags);
		pcm->dev = NULL;
		spin_unlock_irqrestore(&pcm->lock, flags);
		snd_card_free_when_closed(dev->snd_card);
		dev->snd_card = NULL;
	}
	dev->audio_registered = false;
}

#endif /* CONFIG_SND */

// SPDX-License-Identifier: GPL-2.0
/* Samsung Galaxy A73 speaker link. */

#include <linux/clk.h>
#include <linux/interrupt.h>
#include <sound/cs35l41.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "a73xq.h"

#define A73_SPEAKER_RATE	48000
#define A73_SPEAKER_SLOTS	4
#define A73_SPEAKER_SLOT_WIDTH	32
#define A73_SPEAKER_BCLK	(A73_SPEAKER_RATE * A73_SPEAKER_SLOTS * A73_SPEAKER_SLOT_WIDTH)

static int a73_speaker_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	const unsigned int cpu_offsets[] = { 0, A73_SPEAKER_SLOT_WIDTH / 8 };
	const unsigned int codec_slots[][2] = { { 0, 1 }, { 1, 0 } };
	struct snd_soc_dai *codec_dai;
	int i, ret;

	if (rtd->dai_link->num_codecs != ARRAY_SIZE(codec_slots))
		return -EINVAL;

	ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, GENMASK(1, 0),
				       A73_SPEAKER_SLOTS, A73_SPEAKER_SLOT_WIDTH);
	if (ret)
		return ret;

	ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL, ARRAY_SIZE(cpu_offsets), cpu_offsets);
	if (ret)
		return ret;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		ret = snd_soc_dai_set_fmt(codec_dai, SND_SOC_DAIFMT_DSP_A |
					 SND_SOC_DAIFMT_IB_NF | SND_SOC_DAIFMT_CBC_CFC);
		if (ret)
			return ret;

		ret = snd_soc_dai_set_tdm_slot(codec_dai, 0, GENMASK(1, 0),
					       A73_SPEAKER_SLOTS, A73_SPEAKER_SLOT_WIDTH);
		if (ret)
			return ret;

		ret = snd_soc_dai_set_channel_map(codec_dai, 0, NULL,
						  ARRAY_SIZE(codec_slots[i]), codec_slots[i]);
		if (ret)
			return ret;

		ret = snd_soc_dai_set_sysclk(codec_dai, CS35L41_CLKID_SCLK,
					    A73_SPEAKER_BCLK, SND_SOC_CLOCK_IN);
		if (ret)
			return ret;

		ret = snd_soc_component_set_sysclk(codec_dai->component, CS35L41_CLKID_SCLK,
						    0, A73_SPEAKER_BCLK, SND_SOC_CLOCK_IN);
		if (ret)
			return ret;
	}

	return clk_set_rate(sm8250_speaker_bclk(rtd->card), A73_SPEAKER_BCLK);
}

static int a73_speaker_fixup(struct snd_soc_pcm_runtime *rtd, struct snd_pcm_hw_params *params)
{
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);

	rate->min = rate->max = A73_SPEAKER_RATE;
	channels->min = channels->max = 2;
	snd_mask_none(fmt);
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S24_LE);

	return 0;
}

static int a73_speaker_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	return clk_prepare_enable(sm8250_speaker_bclk(rtd->card));
}

static void a73_speaker_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);

	clk_disable_unprepare(sm8250_speaker_bclk(rtd->card));
}

static const struct snd_soc_ops a73_speaker_ops = {
	.startup = a73_speaker_startup,
	.shutdown = a73_speaker_shutdown,
};

void samsung_a73_speaker_link(struct snd_soc_dai_link *link)
{
	link->init = a73_speaker_init;
	link->be_hw_params_fixup = a73_speaker_fixup;
	link->ops = &a73_speaker_ops;
}

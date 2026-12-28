/* SPDX-License-Identifier: GPL-2.0 */
#ifndef SAMSUNG_A73XQ_AUDIO_H
#define SAMSUNG_A73XQ_AUDIO_H

struct clk;
struct snd_soc_card;
struct snd_soc_dai_link;

struct clk *sm8250_speaker_bclk(struct snd_soc_card *card);
void samsung_a73_speaker_link(struct snd_soc_dai_link *link);

#endif

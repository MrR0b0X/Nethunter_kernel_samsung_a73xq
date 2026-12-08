#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
Applies Galaxy A73 5G (SM-A736B, a73xq) Cirrus Logic CS35L41 stereo smart-amp
(QUATERNARY TDM, i2c18 @ 0x40 right + 0x41 left, no WCD938x/937x) support onto
the prepared drivers612/audio/audio-kernel tree without altering A52s files in git.
"""
import os
import re
import shutil
import sys

if len(sys.argv) != 2:
    sys.exit(f"usage: {sys.argv[0]} <path/to/drivers612/audio>")

audio_dir = os.path.abspath(sys.argv[1])
ak = os.path.join(audio_dir, "audio-kernel")
cirrus_src = os.path.join(audio_dir, "samsung", "cirrus-a73")
cirrus_dst = os.path.join(ak, "asoc", "codecs", "cirrus_a73")

assert os.path.isdir(ak), f"missing prepared audio-kernel: {ak}"
assert os.path.isdir(cirrus_src), f"missing cirrus-a73 source: {cirrus_src}"


def patch_file(relpath, fn):
    p = os.path.join(ak, relpath)
    with open(p, "r", encoding="utf-8") as f:
        old = f.read()
    new = fn(old)
    assert new != old, f"no change made to {relpath}"
    with open(p, "w", encoding="utf-8") as f:
        f.write(new)
    print(f"  patched {relpath}")


def replace_once(text, old, new, label):
    n = text.count(old)
    assert n == 1, f"expected 1 match for {label}, found {n}"
    return text.replace(old, new, 1)


def regex_replace_once(text, pattern, repl, label, flags=0):
    new, n = re.subn(pattern, repl, text, count=0, flags=flags)
    assert n == 1, f"expected 1 regex match for {label}, found {n}"
    return new


# 1. Stage cirrus_a73 inside audio-kernel/asoc/codecs/ so Kbuild resolves all symbols in one MODPOST
if os.path.exists(cirrus_dst):
    shutil.rmtree(cirrus_dst)
shutil.copytree(cirrus_src, cirrus_dst)
print(f"  staged {cirrus_dst}")

# 2. audio-kernel/Kbuild: build cirrus_a73 instead of A52s's tas256x
patch_file("Kbuild", lambda s: replace_once(
    s,
    "obj-y += asoc/codecs/sec_audio/ asoc/codecs/tas256x/",
    "obj-y += asoc/codecs/sec_audio/ asoc/codecs/cirrus_a73/",
    "Kbuild cirrus_a73",
))

# 3. config/lahainaauto.conf: switch TAS256x -> Cirrus CS35L41 + WM_ADSP
def patch_conf(s):
    s = replace_once(s, "export CONFIG_SND_SOC_TAS256x=m\n", "", "conf TAS256x")
    s = replace_once(s, "export CONFIG_TAS25XX_ALGO=m\n", "", "conf TAS25XX_ALGO")
    s += (
        "\n# a73xq (Samsung): Cirrus Logic CS35L41 stereo smart amps on QUAT TDM\n"
        "export CONFIG_SND_SOC_WM_ADSP=m\n"
        "export CONFIG_SND_SOC_CIRRUS_AMP=m\n"
        "export CONFIG_SND_SOC_CS35L41=m\n"
        "export CONFIG_SND_SOC_CS35L41_I2C=m\n"
    )
    return s

patch_file("config/lahainaauto.conf", patch_conf)

# 4. config/lahainaautoconf.h: switch TAS256x -> Cirrus CS35L41 + USB-headset-only
def patch_autoconf_h(s):
    s = replace_once(s, "#define CONFIG_SND_SOC_TAS256x 1\n", "", "autoconf TAS256x")
    s = replace_once(s, "#define CONFIG_TAS25XX_ALGO 1\n", "", "autoconf TAS25XX_ALGO")
    s += (
        "\n/* a73xq (Samsung): Cirrus Logic CS35L41 stereo smart amps on QUAT TDM */\n"
        "#define CONFIG_SND_SOC_WM_ADSP 1\n"
        "#define CONFIG_SND_SOC_CIRRUS_AMP 1\n"
        "#define CONFIG_SND_SOC_CS35L41 1\n"
        "#define CONFIG_SND_SOC_CS35L41_I2C 1\n"
        "#define CONFIG_SEC_SND_USB_HEADSET_ONLY 1\n"
    )
    return s

patch_file("config/lahainaautoconf.h", patch_autoconf_h)

# 5. asoc/Kbuild: add cirrus_a73/include to lahaina.o flags
patch_file("asoc/Kbuild", lambda s: replace_once(
    s,
    "MACHINE_OBJS += lahaina.o",
    "MACHINE_OBJS += lahaina.o\n"
    "\tCFLAGS_lahaina.o += -I$(AUDIO_ROOT)/asoc/codecs/cirrus_a73/include",
    "asoc/Kbuild CFLAGS_lahaina.o",
))

# 6. asoc/msm_dailink.h: bind quat_tdm_rx_0 & quat_tdm_tx_0 to cs35l41.18-0040 & 18-0041
def patch_dailink(s):
    s = regex_replace_once(
        s,
        r'SND_SOC_DAILINK_DEFS\(quat_tdm_rx_0,\s*'
        r'DAILINK_COMP_ARRAY\(COMP_CPU\("msm-dai-q6-tdm\.36912"\)\),\s*'
        r'DAILINK_COMP_ARRAY\(COMP_CODEC\("msm-stub-codec\.1",\s*"msm-stub-rx"\)\),\s*'
        r'DAILINK_COMP_ARRAY\(COMP_PLATFORM\("msm-pcm-routing"\)\)\);',
        '#if IS_ENABLED(CONFIG_SND_SOC_CS35L41)\n'
        'SND_SOC_DAILINK_DEFS(quat_tdm_rx_0,\n'
        '\tDAILINK_COMP_ARRAY(COMP_CPU("msm-dai-q6-tdm.36912")),\n'
        '\tDAILINK_COMP_ARRAY(\n'
        '\t\tCOMP_CODEC("cs35l41.18-0040", "cs35l41-pcm"),\n'
        '\t\tCOMP_CODEC("cs35l41.18-0041", "cs35l41-pcm")),\n'
        '\tDAILINK_COMP_ARRAY(COMP_PLATFORM("msm-pcm-routing")));\n'
        '#else\n'
        'SND_SOC_DAILINK_DEFS(quat_tdm_rx_0,\n'
        '\tDAILINK_COMP_ARRAY(COMP_CPU("msm-dai-q6-tdm.36912")),\n'
        '\tDAILINK_COMP_ARRAY(COMP_CODEC("msm-stub-codec.1", "msm-stub-rx")),\n'
        '\tDAILINK_COMP_ARRAY(COMP_PLATFORM("msm-pcm-routing")));\n'
        '#endif',
        "msm_dailink quat_tdm_rx_0",
    )
    s = regex_replace_once(
        s,
        r'SND_SOC_DAILINK_DEFS\(quat_tdm_tx_0,\s*'
        r'DAILINK_COMP_ARRAY\(COMP_CPU\("msm-dai-q6-tdm\.36913"\)\),\s*'
        r'DAILINK_COMP_ARRAY\(COMP_CODEC\("msm-stub-codec\.1",\s*"msm-stub-tx"\)\),\s*'
        r'DAILINK_COMP_ARRAY\(COMP_PLATFORM\("msm-pcm-routing"\)\)\);',
        '#if IS_ENABLED(CONFIG_SND_SOC_CS35L41)\n'
        'SND_SOC_DAILINK_DEFS(quat_tdm_tx_0,\n'
        '\tDAILINK_COMP_ARRAY(COMP_CPU("msm-dai-q6-tdm.36913")),\n'
        '\tDAILINK_COMP_ARRAY(\n'
        '\t\tCOMP_CODEC("cs35l41.18-0040", "cs35l41-pcm"),\n'
        '\t\tCOMP_CODEC("cs35l41.18-0041", "cs35l41-pcm")),\n'
        '\tDAILINK_COMP_ARRAY(COMP_PLATFORM("msm-pcm-routing")));\n'
        '#else\n'
        'SND_SOC_DAILINK_DEFS(quat_tdm_tx_0,\n'
        '\tDAILINK_COMP_ARRAY(COMP_CPU("msm-dai-q6-tdm.36913")),\n'
        '\tDAILINK_COMP_ARRAY(COMP_CODEC("msm-stub-codec.1", "msm-stub-tx")),\n'
        '\tDAILINK_COMP_ARRAY(COMP_PLATFORM("msm-pcm-routing")));\n'
        '#endif',
        "msm_dailink quat_tdm_tx_0",
    )
    return s

patch_file("asoc/msm_dailink.h", patch_dailink)

# 7. asoc/lahaina.c: wire Cirrus CS35L41 stereo amps on QUAT TDM
def patch_lahaina(s):
    # 7a. Headers & constants
    s = replace_once(
        s,
        '#include "sec_wcd_sysfs_cb.h"\n',
        '#include "sec_wcd_sysfs_cb.h"\n'
        '#if IS_ENABLED(CONFIG_SND_SOC_CIRRUS_AMP)\n'
        '#include <sound/cirrus/big_data.h>\n'
        '#include <sound/samsung/bigdata_cirrus_sysfs_cb.h>\n'
        '#define CLK_SRC_SCLK 0\n'
        '#define CS35L41_MONO 0x11\n'
        '#define CS35L41_STEREO 0x12\n'
        'static u32 codec_conf;\n'
        'static struct snd_soc_codec_conf cs35l41_mono_conf[] = {\n'
        '\t{\n'
        '\t\t.dlc.name = "cs35l41.18-0040",\n'
        '\t\t.name_prefix = "Mono",\n'
        '\t},\n'
        '};\n'
        'static struct snd_soc_codec_conf cs35l41_stereo_conf[] = {\n'
        '\t{\n'
        '\t\t.dlc.name = "cs35l41.18-0040",\n'
        '\t\t.name_prefix = "Right",\n'
        '\t},\n'
        '\t{\n'
        '\t\t.dlc.name = "cs35l41.18-0041",\n'
        '\t\t.name_prefix = "Left",\n'
        '\t},\n'
        '};\n'
        '#endif\n',
        "lahaina.c Cirrus headers & codec_conf",
    )

    # 7b. quat_tdm_dev_config TX_0: 4 TDM slots {0, 4, 8, 12} for stereo IV-sense
    s = regex_replace_once(
        s,
        r'(static struct tdm_dev_config quat_tdm_dev_config\[MAX_PATH\]\[TDM_PORT_MAX\]\s*=\s*\{.*?\},\s*\{\s*)'
        r'\{\s*\{\s*0,\s*4,\s*0xFFFF\s*\}\s*\},\s*/\*\s*TX_0\s*\*/',
        r'\1{ {0,   4, 8, 12, 0xFFFF} }, /* TX_0 (a73xq Cirrus stereo IV) */',
        "lahaina.c quat_tdm_dev_config TX_0",
        flags=re.DOTALL,
    )

    # 7b2. Fix TDM slot_mask in lahaina_tdm_snd_hw_params() (both playback & capture):
    # Upstream 6.12 lahaina.c computes `slot_mask = 0x0000FFFF >> (16 - slots)` (0x000F = 4 slots
    # when qcom,tdm-max-slots = 4), even when QUAT_TDM_RX_0 uses channels = 2 (0x0003).
    # Match Samsung 5.4 Nova-Kernel lahaina.c: `slot_mask = 0xFFFFFFFF >> (32 - channels)`!
    old_slot_mask = "slot_mask = 0x0000FFFF >> (16 - slots);"
    assert s.count(old_slot_mask) == 2, f"expected 2 TDM slot_mask lines, found {s.count(old_slot_mask)}"
    s = s.replace(old_slot_mask, "slot_mask = 0xFFFFFFFF >> (32 - channels);")

    # 7c. lahaina_tdm_hw_params: clock every Cirrus codec DAI from SCLK & log TDM params
    s = regex_replace_once(
        s,
        r'(ret = snd_soc_dai_set_sysclk\(cpu_dai, 0, clk_freq, SND_SOC_CLOCK_OUT\);\s*'
        r'if \(ret < 0\)\s*'
        r'pr_err\("%s: failed to set tdm clk, err:%d\\n",\s*'
        r'__func__, ret\);)',
        lambda m: (
            'pr_info("%s: a73xq tdm dai=0x%x stream=%d ch=%d slots=%d mask=0x%x rate=%u clk=%u\\n",\n'
            '\t\t__func__, cpu_dai->id, substream->stream, channels, slots, slot_mask, rate, clk_freq);\n\t'
            + m.group(1) + (
                '\n'
                '#if IS_ENABLED(CONFIG_SND_SOC_CIRRUS_AMP)\n'
                '\t{\n'
                '\t\tstruct snd_soc_dai *a73_codec_dai;\n'
                '\t\tint a73_i, a73_ret;\n'
                '\t\tfor_each_rtd_codec_dais(rtd, a73_i, a73_codec_dai) {\n'
                '\t\t\ta73_ret = snd_soc_dai_set_sysclk(a73_codec_dai, 0,\n'
                '\t\t\t\t\tclk_freq, SND_SOC_CLOCK_IN);\n'
                '\t\t\tif (a73_ret < 0 && a73_ret != -ENOTSUPP) {\n'
                '\t\t\t\tpr_err("%s: failed to set codec tdm clk, err:%d\\n",\n'
                '\t\t\t\t\t__func__, a73_ret);\n'
                '\t\t\t\tret = a73_ret;\n'
                '\t\t\t}\n'
                '\t\t\ta73_ret = snd_soc_component_set_sysclk(a73_codec_dai->component,\n'
                '\t\t\t\t\tCLK_SRC_SCLK, 0, clk_freq, SND_SOC_CLOCK_IN);\n'
                '\t\t\tif (a73_ret < 0 && a73_ret != -ENOTSUPP)\n'
                '\t\t\t\tpr_err("%s: failed to set codec comp sysclk, err:%d\\n",\n'
                '\t\t\t\t\t__func__, a73_ret);\n'
                '\t\t}\n'
                '\t}\n'
                '#endif'
            )
        ),
        "lahaina.c TDM codec sysclk",
    )

    # 7d. DAPM speaker widgets + bigdata store hooks + lahaina_tdm_cirrus_init
    s = replace_once(
        s,
        'static const struct snd_soc_dapm_widget msm_int_dapm_widgets[] = {',
        '#if IS_ENABLED(CONFIG_SND_SOC_CIRRUS_AMP)\n'
        'static int cirrus_amp_0_speaker(struct snd_soc_dapm_widget *w,\n'
        '\t\t\t  struct snd_kcontrol *kcontrol, int event)\n'
        '{\n'
        '\tif (event == SND_SOC_DAPM_PRE_PMD)\n'
        '\t\tcirrus_bd_store_values("_0");\n'
        '\treturn 0;\n'
        '}\n'
        'static int cirrus_amp_1_speaker(struct snd_soc_dapm_widget *w,\n'
        '\t\t\t  struct snd_kcontrol *kcontrol, int event)\n'
        '{\n'
        '\tif (event == SND_SOC_DAPM_PRE_PMD)\n'
        '\t\tcirrus_bd_store_values("_1");\n'
        '\treturn 0;\n'
        '}\n'
        'static int lahaina_tdm_cirrus_init(struct snd_soc_pcm_runtime *rtd)\n'
        '{\n'
        '\tstruct snd_soc_dai *right_dai = snd_soc_rtd_to_codec(rtd, 0);\n'
        '\tstruct snd_soc_dai *left_dai = (rtd->dai_link->num_codecs > 1) ?\n'
        '\t\tsnd_soc_rtd_to_codec(rtd, 1) : NULL;\n'
        '\tif (left_dai) {\n'
        '\t\tstruct snd_soc_dapm_context *left_dapm =\n'
        '\t\t\tsnd_soc_component_get_dapm(left_dai->component);\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "AMP Capture");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "AMP Playback");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "AMP SPK");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "VP");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "VBST");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "ISENSE");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "VSENSE");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(left_dapm, "TEMP");\n'
        '\t\tsnd_soc_dapm_sync(left_dapm);\n'
        '\t}\n'
        '\tif (right_dai) {\n'
        '\t\tstruct snd_soc_dapm_context *right_dapm =\n'
        '\t\t\tsnd_soc_component_get_dapm(right_dai->component);\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "AMP Capture");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "AMP Playback");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "AMP SPK");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "VP");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "VBST");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "ISENSE");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "VSENSE");\n'
        '\t\tsnd_soc_dapm_ignore_suspend(right_dapm, "TEMP");\n'
        '\t\tsnd_soc_dapm_sync(right_dapm);\n'
        '\t\tregister_cirrus_bigdata_cb(right_dai->component);\n'
        '\t}\n'
        '\treturn 0;\n'
        '}\n'
        '#endif\n\n'
        'static const struct snd_soc_dapm_widget msm_int_dapm_widgets[] = {',
        "lahaina.c cirrus_amp widgets & init",
    )

    s = replace_once(
        s,
        '\tSND_SOC_DAPM_MIC("Digital Mic7", NULL),',
        '\tSND_SOC_DAPM_MIC("Digital Mic7", NULL),\n'
        '#if IS_ENABLED(CONFIG_SND_SOC_CIRRUS_AMP)\n'
        '\tSND_SOC_DAPM_SPK("AMP0 SPK", cirrus_amp_0_speaker),\n'
        '\tSND_SOC_DAPM_SPK("AMP1 SPK", cirrus_amp_1_speaker),\n'
        '#endif',
        "lahaina.c AMP0/AMP1 SPK widgets",
    )

    s = replace_once(
        s,
        '\tsnd_soc_dapm_ignore_suspend(dapm, "Digital Mic7");',
        '\tsnd_soc_dapm_ignore_suspend(dapm, "Digital Mic7");\n'
        '#if IS_ENABLED(CONFIG_SND_SOC_CIRRUS_AMP)\n'
        '\tsnd_soc_dapm_ignore_suspend(dapm, "AMP0 SPK");\n'
        '\tsnd_soc_dapm_ignore_suspend(dapm, "AMP1 SPK");\n'
        '#endif',
        "lahaina.c ignore_suspend AMP0/AMP1 SPK",
    )

    # 7e. Hook QUAT_TDM_RX_0 and QUAT_TDM_TX_0 dai links
    s = replace_once(
        s,
        '\t\tSND_SOC_DAILINK_REG(quat_tdm_rx_0),',
        '#if IS_ENABLED(CONFIG_SND_SOC_CS35L41)\n'
        '\t\t.init = &lahaina_tdm_cirrus_init,\n'
        '\t\t.dai_fmt = SND_SOC_DAIFMT_DSP_A | SND_SOC_DAIFMT_CBS_CFS |\n'
        '\t\t\t   SND_SOC_DAIFMT_IB_NF,\n'
        '#endif\n'
        '\t\tSND_SOC_DAILINK_REG(quat_tdm_rx_0),',
        "lahaina.c quat_tdm_rx_0 dai_fmt/init",
    )
    s = replace_once(
        s,
        '\t\tSND_SOC_DAILINK_REG(quat_tdm_tx_0),',
        '#if IS_ENABLED(CONFIG_SND_SOC_CS35L41)\n'
        '\t\t.dai_fmt = SND_SOC_DAIFMT_DSP_A | SND_SOC_DAIFMT_CBS_CFS |\n'
        '\t\t\t   SND_SOC_DAIFMT_IB_NF,\n'
        '#endif\n'
        '\t\tSND_SOC_DAILINK_REG(quat_tdm_tx_0),',
        "lahaina.c quat_tdm_tx_0 dai_fmt",
    )

    # 7f. Skip WCD938x/937x MBHC headset detection when qcom,wcd-disabled = <1> (A73 has no WCD codec!)
    s = replace_once(
        s,
        '\tpr_err("%s : codec_reg_done = true \\n",__func__);\n\n'
        '\tmbhc_calibration = def_wcd_mbhc_cal(component);',
        '\tpr_err("%s : codec_reg_done = true \\n",__func__);\n\n'
        '\tif (pdata->wcd_disabled)\n'
        '\t\treturn 0;\n\n'
        '\tmbhc_calibration = def_wcd_mbhc_cal(component);',
        "lahaina.c skip MBHC when wcd_disabled",
    )

    # 7g. Parse qcom,codec-conf and assign card->codec_conf before devm_snd_soc_register_card
    s = replace_once(
        s,
        '\tret = devm_snd_soc_register_card(&pdev->dev, card);',
        '#if IS_ENABLED(CONFIG_SND_SOC_CIRRUS_AMP)\n'
        '\tif (of_property_read_u32(pdev->dev.of_node, "qcom,codec-conf", &codec_conf))\n'
        '\t\tcodec_conf = 0;\n'
        '\tdev_info(&pdev->dev, "%s: codec_conf=0x%x\\n", __func__, codec_conf);\n'
        '\tswitch (codec_conf) {\n'
        '\tcase CS35L41_MONO:\n'
        '\t\tcard->codec_conf = cs35l41_mono_conf;\n'
        '\t\tcard->num_configs = ARRAY_SIZE(cs35l41_mono_conf);\n'
        '\t\tbreak;\n'
        '\tcase CS35L41_STEREO:\n'
        '\t\tcard->codec_conf = cs35l41_stereo_conf;\n'
        '\t\tcard->num_configs = ARRAY_SIZE(cs35l41_stereo_conf);\n'
        '\t\tbreak;\n'
        '\tdefault:\n'
        '\t\tbreak;\n'
        '\t}\n'
        '#endif\n'
        '\tret = devm_snd_soc_register_card(&pdev->dev, card);',
        "lahaina.c codec_conf registration",
    )
    return s

patch_file("asoc/lahaina.c", patch_lahaina)

# 8. asoc/msm-pcm-routing-v2.c: add QUAT_TDM_RX_0_Voice Mixer (Voip, VoiceMMode1, VoiceMMode2)
#    so WhatsApp/VoIP and SIM1/SIM2 cellular voice calls route to the A73 CS35L41 earpiece/speaker.
def patch_routing(s):
    if "quat_tdm_rx_0_voice_mixer_controls" in s:
        return s

    s = replace_once(
        s,
        "static const struct snd_kcontrol_new tx_voicemmode1_mixer_controls[] = {",
        "/* a73xq (Samsung): CS35L41 earpiece/speaker on QUAT_TDM_RX_0 needs Voice/VoIP mixer */\n"
        "static const struct snd_kcontrol_new quat_tdm_rx_0_voice_mixer_controls[] = {\n"
        '\tSOC_DOUBLE_EXT("Voip", SND_SOC_NOPM,\n'
        "\tMSM_BACKEND_DAI_QUAT_TDM_RX_0,\n"
        "\tMSM_FRONTEND_DAI_VOIP, 1, 0, msm_routing_get_voice_mixer,\n"
        "\tmsm_routing_put_voice_mixer),\n"
        '\tSOC_DOUBLE_EXT("VoiceMMode1", SND_SOC_NOPM,\n'
        "\tMSM_BACKEND_DAI_QUAT_TDM_RX_0,\n"
        "\tMSM_FRONTEND_DAI_VOICEMMODE1, 1, 0, msm_routing_get_voice_mixer,\n"
        "\tmsm_routing_put_voice_mixer),\n"
        '\tSOC_DOUBLE_EXT("VoiceMMode2", SND_SOC_NOPM,\n'
        "\tMSM_BACKEND_DAI_QUAT_TDM_RX_0,\n"
        "\tMSM_FRONTEND_DAI_VOICEMMODE2, 1, 0, msm_routing_get_voice_mixer,\n"
        "\tmsm_routing_put_voice_mixer),\n"
        "};\n\n"
        "static const struct snd_kcontrol_new tx_voicemmode1_mixer_controls[] = {",
        "msm-pcm-routing-v2.c quat_tdm_rx_0_voice_mixer_controls",
    )

    s = regex_replace_once(
        s,
        r'(SND_SOC_DAPM_MIXER\("PROXY_RX_Voice Mixer",\s*'
        r'SND_SOC_NOPM,\s*0,\s*0,\s*'
        r'proxy_rx_voice_mixer_controls,\s*'
        r'ARRAY_SIZE\(proxy_rx_voice_mixer_controls\)\),)',
        r'\1\n'
        '\tSND_SOC_DAPM_MIXER("QUAT_TDM_RX_0_Voice Mixer",\n'
        '\t\t\t   SND_SOC_NOPM, 0, 0,\n'
        '\t\t\t   quat_tdm_rx_0_voice_mixer_controls,\n'
        '\t\t\t   ARRAY_SIZE(quat_tdm_rx_0_voice_mixer_controls)),',
        "msm-pcm-routing-v2.c QUAT_TDM_RX_0_Voice Mixer widget",
    )

    s = replace_once(
        s,
        '\t{"PROXY_RX_Voice Mixer", "Voip", "VOIP_DL"},',
        '\t{"PROXY_RX_Voice Mixer", "Voip", "VOIP_DL"},\n\n'
        '\t/* a73xq (Samsung): VoIP and cellular voice routes to QUAT_TDM_RX_0 (CS35L41) */\n'
        '\t{"QUAT_TDM_RX_0_Voice Mixer", "Voip", "VOIP_DL"},\n'
        '\t{"QUAT_TDM_RX_0_Voice Mixer", "VoiceMMode1", "VOICEMMODE1_DL"},\n'
        '\t{"QUAT_TDM_RX_0_Voice Mixer", "VoiceMMode2", "VOICEMMODE2_DL"},\n'
        '\t{"QUAT_TDM_RX_0", NULL, "QUAT_TDM_RX_0_Voice Mixer"},',
        "msm-pcm-routing-v2.c QUAT_TDM_RX_0_Voice Mixer routes",
    )
    return s

patch_file("asoc/msm-pcm-routing-v2.c", patch_routing)
print("a73xq audio-kernel patch complete!")

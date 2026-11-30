#!/usr/bin/env python3
"""Check the actual CI volume staging function without building firmware.

Proves the arithmetic only: every user volume keeps its overall output level
while whole 1.5 dB steps move to HPOUT. It does not measure the analog noise.
"""

from pathlib import Path
import math
import re

from test_iis_peer_recovery import function, run_fixture


SDK = Path(__file__).resolve().parents[1]
PLAYER = (SDK / "components/simple_audio_player/simple_audio_player.c").read_text()


def define(name):
    match = re.search(r"^#define " + name + r" .+$", PLAYER, re.M)
    assert match, name
    return match.group().split("//")[0].split("/*")[0] + "\n"


def main():
    table = re.search(r"static const uint32_t hpout_step_gain_q16\[[^]]*\] = \{[^}]*\};", PLAYER, re.S)
    assert table, "step table missing"
    values = [int(v) for v in re.findall(r"\d+", table.group().split("=", 1)[1])]
    assert values == [round(65536 * 10 ** (0.075 * n)) for n in range(31)], "table is not 1.5 dB steps"

    source = r'''
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
static void mprintf(const char *format, ...) { (void)format; }
static int32_t analog_percent = -1;
static void audio_play_set_vol_gain(int32_t gain) { analog_percent = gain; }
static volatile uint16_t g_audio_play_user_percent, g_audio_play_pcm_gain_percent;
'''
    for name in ("ESP_VOLUME_LINEAR_LIMIT_PERCENT", "ESP_VOLUME_MAX_PCM_LEVEL",
                 "HPOUT_TOP_CODE", "HPOUT_MAX_ATTENUATION_STEPS"):
        source += define(name)
    source += table.group() + "\nstatic volatile uint32_t g_downlink_pcm_boost_q16 = 65536U;\n"
    source += function(PLAYER, "audio_play_set_pcm_gain_percent")
    source += r'''
/* ci130x_codec.c icodec_dac_gain_set: reg = (uint32_t)(gain / (100/31)). */
static uint32_t driver_code(int32_t gain) { return (uint32_t)((float)gain / (100.0f / 31.0f)); }

int main(void) {
    for (uint16_t percent = 1; percent <= 100; percent++) {
        audio_play_set_pcm_gain_percent(percent);
        uint32_t level = percent <= 60 ? percent : 60 + (percent - 60) * (ESP_VOLUME_MAX_PCM_LEVEL - 60) / 40;
        uint32_t code = driver_code(analog_percent);
        assert(code >= 1 && code <= 31);
        uint32_t steps = 31 - code;
        assert(g_downlink_pcm_boost_q16 == hpout_step_gain_q16[steps]);
        /* Downlink: ESP level, digital boost and HPOUT cut cancel exactly. */
        double downlink_db = 20 * log10((double)level / ESP_VOLUME_MAX_PCM_LEVEL) + 20 * log10(g_downlink_pcm_boost_q16 / 65536.0) - 1.5 * steps;
        assert(fabs(downlink_db - 20 * log10((double)level / ESP_VOLUME_MAX_PCM_LEVEL)) < 0.001);
        /* Local prompts: integer PCM level, within 0.5 dB of the old curve. */
        double local_db = 20 * log10(g_audio_play_pcm_gain_percent / (double)ESP_VOLUME_MAX_PCM_LEVEL) - 1.5 * steps;
        assert(fabs(local_db - 20 * log10((double)level / ESP_VOLUME_MAX_PCM_LEVEL)) < 0.5);
        /* Never louder than full scale and HPOUT cut only by whole steps. */
        assert((uint64_t)level * g_downlink_pcm_boost_q16 <= ((uint64_t)ESP_VOLUME_MAX_PCM_LEVEL << 16));
        assert(g_audio_play_pcm_gain_percent <= ESP_VOLUME_MAX_PCM_LEVEL);
        if (percent == 100) assert(steps == 0);
        if (percent == 10) assert(steps == 11);
    }
    puts("Volume staging: 100 volumes keep output level, whole HPOUT steps, no extra digital headroom use passed");
}
'''
    run_fixture("volume_gain_staging", source)


if __name__ == "__main__":
    main()

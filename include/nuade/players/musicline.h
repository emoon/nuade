// SPDX-License-Identifier: MIT
// Musicline Editor player (Conny Cyréus), ported to C11 from the musicline_playback C++ port.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <nuade/nuade.h>
#include <nuade/player.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ML_MAX_CHANNELS 8
#define ML_INTERNAL_RATE 28150

typedef struct MlPlayer MlPlayer;

typedef struct MlRenderResult {
    uint32_t frames;
    bool looped;
    bool ended;
} MlRenderResult;

// True when the data starts with the "MLED" Musicline header.
bool ml_probe(const uint8_t* data, size_t size);

// Create a player from module bytes; nullptr when invalid or out of memory.
MlPlayer* ml_create(const uint8_t* data, size_t size);
void ml_destroy(MlPlayer* player);

// (Re)start a playable subsong at the given output sample rate.
bool ml_start(MlPlayer* player, uint32_t subsong, uint32_t sample_rate);

// Enable or disable HQ float waveform DSP (default false = authentic 68k 8-bit integer DSP).
void ml_set_hq_mode(MlPlayer* player, bool enabled);
bool ml_hq_mode(const MlPlayer* player);

// Render interleaved stereo float samples.
MlRenderResult ml_render(MlPlayer* player, float* stereo, uint32_t frames);

uint32_t ml_subsong_count(const MlPlayer* player);
const char* ml_subsong_name(const MlPlayer* player, uint32_t subsong);
uint32_t ml_voice_count(const MlPlayer* player);

const char* ml_info_title(const MlPlayer* player);
const char* ml_info_author(const MlPlayer* player);
const char* ml_info_text(const MlPlayer* player, int index);

// The player's state behind a song it opened; nullptr when the song is another player's.
MlPlayer* ml_from_nuade(NuadeSong* song);

#ifdef __cplusplus
}
#endif

// SPDX-License-Identifier: MIT
// Musicline module loader, playback engine, 8-channel software mixer, and public C API.

#include "musicline_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static u32 clamp_tick_size(u32 frames, i32 max_output_tick) {
    if (max_output_tick > 0 && frames > (u32)max_output_tick) {
        return (u32)max_output_tick;
    }
    return frames;
}

// Simple open-addressed hash table for loop detection.

static void seen_states_clear(MlPlayer* player) {
    if (player->seen_states != nullptr && player->seen_cap > 0) {
        memset(player->seen_states, 0, sizeof(MlSeenState) * player->seen_cap);
    }
    player->seen_count = 0;
}

static bool seen_states_find_or_insert(MlPlayer* player, u64 hash, u64 samples, u64* out_prev) {
    if (player->seen_cap == 0) {
        const u32 init_cap = 1024;
        player->seen_states = (MlSeenState*)calloc(init_cap, sizeof(MlSeenState));
        if (player->seen_states == nullptr) {
            return false;
        }
        player->seen_cap = init_cap;
    } else if ((player->seen_count + 1) * 4 >= player->seen_cap * 3) {
        const u32 new_cap = player->seen_cap * 2;
        MlSeenState* new_tbl = (MlSeenState*)calloc(new_cap, sizeof(MlSeenState));
        if (new_tbl != nullptr) {
            for (u32 i = 0; i < player->seen_cap; i++) {
                if (!player->seen_states[i].used) {
                    continue;
                }
                u32 idx = (u32)(player->seen_states[i].hash & (new_cap - 1));
                while (new_tbl[idx].used) {
                    idx = (idx + 1) & (new_cap - 1);
                }
                new_tbl[idx] = player->seen_states[i];
            }
            free(player->seen_states);
            player->seen_states = new_tbl;
            player->seen_cap = new_cap;
        } else {
            return false;
        }
    }

    const u32 mask = player->seen_cap - 1;
    u32 idx = (u32)(hash & mask);
    while (player->seen_states[idx].used) {
        if (player->seen_states[idx].hash == hash) {
            *out_prev = player->seen_states[idx].samples;
            return true;
        }
        idx = (idx + 1) & mask;
    }

    player->seen_states[idx].hash = hash;
    player->seen_states[idx].samples = samples;
    player->seen_states[idx].used = true;
    player->seen_count++;
    return false;
}

static void check_loop_state(MlPlayer* player) {
    if (player->loop_detected) {
        return;
    }

    enum { BYTES_PER_CH = 7 };
    u8 state[ML_MAX_CHANNELS * BYTES_PER_CH];
    for (i32 i = 0; i < player->chan_num && i < ML_MAX_CHANNELS; i++) {
        const MlChannel* chan = player->channel_buf[i];
        state[i * BYTES_PER_CH + 0] = chan->tune_pos;
        state[i * BYTES_PER_CH + 1] = chan->part_pos;
        state[i * BYTES_PER_CH + 2] = chan->tune_jump_count;
        state[i * BYTES_PER_CH + 3] = chan->part_jmp_cnt;
        state[i * BYTES_PER_CH + 4] = chan->spd_cnt;
        state[i * BYTES_PER_CH + 5] = chan->tune_wait;
        state[i * BYTES_PER_CH + 6] = chan->part_grv;
    }
    for (i32 i = player->chan_num; i < ML_MAX_CHANNELS; i++) {
        for (i32 j = 0; j < BYTES_PER_CH; j++) {
            state[i * BYTES_PER_CH + j] = 0;
        }
    }

    u64 hash = 14695981039346656037ULL;
    for (i32 i = 0; i < ML_MAX_CHANNELS * BYTES_PER_CH; i++) {
        hash ^= state[i];
        hash *= 1099511628211ULL;
    }

    u64 prev_samples = 0;
    if (seen_states_find_or_insert(player, hash, player->total_samples_accum, &prev_samples)) {
        player->loop_detected = true;
    }
}

void ml_module_end_tune(MlPlayer* player) {
    player->int_mode = 0;
}

bool ml_module_is_song_end(const MlPlayer* player) {
    for (i32 i = 0; i < player->chan_num; i++) {
        if ((player->channels_on & (1 << i)) == 0) {
            continue;
        }
        if (player->channel_buf[i]->voice_off == 0) {
            return false;
        }
    }
    return true;
}

void ml_module_set_song_speed(MlPlayer* player, i32 bpm) {
    // NTSC CIA timing matches UADE's Musicline reference behavior.
    const f64 output_rate = (f64)player->output_rate;
    if (bpm > 0) {
        const i32 timer_value_1 = 1789773;
        const f64 timer_value_3 = 715909.0;
        const i32 cia_timer_latch = timer_value_1 / bpm;
        const f64 ticks_per_sec = timer_value_3 / (f64)cia_timer_latch;
        player->samples_per_tick = output_rate / ticks_per_sec;
        if (player->current_tick_size == 0) {
            player->current_tick_size = clamp_tick_size((u32)player->samples_per_tick, player->max_output_tick);
        }
    }
}

bool ml_module_set_output_rate(MlPlayer* player, i32 rate) {
    if (rate <= 0) {
        rate = ML_INTERNAL_RATE;
    }
    const i32 max_output_tick = (i32)ceil((f64)ML_MAX_INTERNAL_TICK * (f64)rate / (f64)ML_INTERNAL_RATE) + 16;
    const i32 rb_size = max_output_tick * 3;

    f32* ring_buf = (f32*)calloc((size_t)rb_size * 2, sizeof(f32));
    f32* temp_buf = (f32*)calloc((size_t)max_output_tick * 2, sizeof(f32));
    f32* voice_ring[ML_MAX_CHANNELS] = { 0 };
    f32* voice_temp[ML_MAX_CHANNELS] = { 0 };
    bool ok = ring_buf != nullptr && temp_buf != nullptr;
    for (i32 i = 0; ok && i < ML_MAX_CHANNELS; i++) {
        voice_ring[i] = (f32*)calloc((size_t)rb_size, sizeof(f32));
        voice_temp[i] = (f32*)calloc((size_t)max_output_tick, sizeof(f32));
        if (voice_ring[i] == nullptr || voice_temp[i] == nullptr) {
            ok = false;
        }
    }
    if (!ok) {
        free(ring_buf);
        free(temp_buf);
        for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
            free(voice_ring[i]);
            free(voice_temp[i]);
        }
        return false;
    }

    free(player->ring_buf);
    free(player->temp_buf);
    player->ring_buf = ring_buf;
    player->temp_buf = temp_buf;
    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        free(player->voice_ring[i]);
        free(player->voice_temp[i]);
        player->voice_ring[i] = voice_ring[i];
        player->voice_temp[i] = voice_temp[i];
    }

    player->output_rate = rate;
    player->max_output_tick = max_output_tick;
    player->rb_size = rb_size;

    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        player->p_mix_chord[i]->pitch = (f32)rate;
        ml_sfx_set_sample_rate(player->p_mix_chord[i], rate);
        ml_sfx_set_tick_capacity(player->p_mix_chord[i], player->max_output_tick);
    }
    ml_sfx_set_sample_rate(player->p_mix_chan, rate);
    ml_sfx_set_tick_capacity(player->p_mix_chan, player->max_output_tick);

    player->read_pos = 0;
    player->write_pos = 0;
    ml_module_set_song_speed(player, player->tune_tmp);
    return true;
}

static i32 soft_mix_tick_len(const MlPlayer* player) {
    i32 len = (i32)player->current_tick_size;
    if (len <= 0) {
        return 1;
    }
    if (len > ML_SOFT_MIX_MAX) {
        return ML_SOFT_MIX_MAX;
    }
    return len;
}

static void soft_mix_resample(MlPlayer* player, i32 ch, i32 mix_len, bool add) {
    MlChannel* chan = player->channel_buf[ch];
    const i32 idx = ch * 16 + chan->inst_num * 4;
    const MlSfx* sfx = player->p_channel[idx];

    const i32 pair = ch % 4;
    f32* dest = player->soft_mix_buf[pair][player->double_buf];
    f32* vdest = player->voice_soft_buf[ch][player->double_buf];
    MlSoftMixChan* state = &player->soft_mix_chan[ch];
    f32* waveform = state->mix_ws_ptr;

    if (waveform == nullptr || sfx->period == 0 || state->ended) {
        if (!add) {
            memset(dest, 0, (size_t)mix_len * sizeof(f32));
            memset(vdest, 0, (size_t)mix_len * sizeof(f32));
        }
        return;
    }

    const i32 vol = player->p_mix_chord[ch]->volume_int;
    const u16 period = sfx->period;
    const u32 period_value = (u32)(3546900.0 * 32768.0 / (f64)player->output_rate);
    const u32 full_quotient = period_value / period;
    const u16 quotient = (full_quotient > 0xffffu) ? 0u : (u16)full_quotient;
    const u32 step = (u32)quotient * 2u;
    const u16 int_step = (u16)(step >> 16);
    const u16 frac_step = (u16)(step & 0xffffu);

    u32 pos = state->pos;
    u16 frac_acc = state->frac_acc;
    u32 wave_len = state->mix_ws_len;
    MlPlayInst* pi = ml_channel_playing_inst(chan);

    for (i32 i = 0; i < mix_len; i++) {
        if (pos >= wave_len) {
            if (pi->ws_rep_length > 1) {
                state->mix_ws_ptr = pi->ws_rep_pointer;
                state->mix_ws_len = (u32)pi->ws_rep_length << 1;
                waveform = state->mix_ws_ptr;
                wave_len = state->mix_ws_len;
                pos = 0;
                frac_acc = 0;
            } else {
                state->ended = true;
                if (!add) {
                    memset(dest + i, 0, (size_t)(mix_len - i) * sizeof(f32));
                    memset(vdest + i, 0, (size_t)(mix_len - i) * sizeof(f32));
                }
                break;
            }
        }

        const f32 scaled = waveform[pos] * (f32)vol / 64.0f;
        if (add) {
            dest[i] += scaled;
            vdest[i] += scaled;
        } else {
            dest[i] = scaled;
            vdest[i] = scaled;
        }

        const u16 old_frac = frac_acc;
        frac_acc = (u16)(frac_acc + frac_step);
        const u32 carry = (frac_acc < old_frac) ? 1u : 0u;
        pos += int_step + carry;
    }

    state->pos = pos;
    state->frac_acc = frac_acc;
}

static void finalize_soft_mix(MlPlayer* player, i32 size) {
    if (size <= 0) {
        return;
    }
    if (size > ML_SOFT_MIX_MAX) {
        size = ML_SOFT_MIX_MAX;
    }

    for (i32 pair = 0; pair < 4; pair++) {
        f32* dest = player->p_mix_chord[pair]->mix_buf;
        const f32* src = player->soft_mix_buf[pair][player->double_buf ^ 1];
        for (i32 i = 0; i < size; i++) {
            dest[i] = src[i] * (64.0f / 128.0f);
        }
    }
    const i32 vlen = size < player->max_output_tick ? size : player->max_output_tick;
    for (i32 ch = 0; ch < player->chan_num && ch < ML_MAX_CHANNELS; ch++) {
        if (player->voice_temp[ch] == nullptr) {
            continue;
        }
        const f32* vsrc = player->voice_soft_buf[ch][player->double_buf ^ 1];
        for (i32 i = 0; i < vlen; i++) {
            // Match finalize_soft_mix (64/128) and save_float_data (0.5f).
            player->voice_temp[ch][i] = vsrc[i] * (64.0f / 128.0f) * 0.5f;
        }
    }
}

void ml_module_update_channel(MlPlayer* player) {
    const i32 size = (i32)player->current_tick_size;
    MlChannel* chan = player->channel_buf[player->channel_num];
    const i32 i = (i32)player->channel_num * 16 + chan->inst_num * 4;
    const i32 j = (i32)player->channel_num;

    player->p_mix_chord[j]->volume /= 16.0f;
    player->p_channel[i]->volume /= 16.0f;

    MlPlayInst* pi = ml_channel_playing_inst(chan);

    if (pi->part_inst != 0 && pi->part_inst != player->p_channel[i]->sample) {
        player->p_channel[i]->sample = pi->part_inst;
    }
    if (player->p_channel[i]->sample > 0) {
        player->p_channel[i]->size = pi->vu_ws_length;
        player->p_channel[i]->loop_len = pi->vu_ws_rep_length;
        if (pi->vu_ws_rep_length <= 2) {
            player->p_channel[i]->loop_start = -1;
        } else {
            player->p_channel[i]->loop_start = (i32)(pi->vu_ws_rep_pointer - pi->vu_ws_pointer);
        }
        player->p_channel[i]->data = pi->vu_ws_pointer;
    }

    const bool play_bit_set = pi->play_bit0_was_set;
    const bool new_note = player->p_mix_chord[j]->new_note;

    if (new_note || play_bit_set) {
        if (new_note) {
            player->p_mix_chord[j]->mix = true;
            player->p_mix_chord[j]->new_note = false;
            player->p_channel[i]->mix = true;
        }
        player->p_channel[i]->add_pos = 0.0f;

        bool full_dma_restart = false;
        if (play_bit_set) {
            full_dma_restart = (pi->wave_or_sample == 0) || (pi->ws_number != pi->ws_number_old);
            pi->ws_number_old = pi->ws_number;

            if (player->play_mode != 0) {
                MlSoftMixChan* sm = &player->soft_mix_chan[player->channel_num];
                sm->pos = 0;
                sm->frac_acc = 0;
                sm->ended = false;
                sm->mix_ws_ptr = pi->ws_pointer;
                sm->mix_ws_len = (u32)pi->ws_length << 1;
            } else {
                player->p_channel[i]->pos = 0;
                player->p_channel[i]->add_pos = 0.0f;
                player->p_channel[i]->looping = false;

                if (full_dma_restart) {
                    if (pi->vu_ws_rep_length <= 2) {
                        player->p_channel[i]->loop_start = -1;
                    } else {
                        player->p_channel[i]->loop_start = (i32)(pi->vu_ws_rep_pointer - pi->vu_ws_pointer);
                    }
                } else {
                    player->p_channel[i]->loop_start = 0;
                    player->p_channel[i]->loop_len = player->p_channel[i]->size;
                }
            }
        }

        player->p_mix_chord[j]->old_volume = player->p_mix_chord[j]->volume;
        player->p_channel[i]->old_volume = player->p_channel[i]->volume;

        for (i32 k = 1; k <= 3; k++) {
            const f32 pit = player->p_channel[i + k]->pitch;
            ml_sfx_copy_values(player->p_channel[i + k], player->p_channel[i]);
            player->p_channel[i + k]->pitch = pit;
        }
    }

    if (player->play_mode != 0) {
        soft_mix_resample(player, (i32)player->channel_num, soft_mix_tick_len(player), player->channel_num >= 4);
        return;
    }

    player->p_mix_chord[j]->pos = 0;
    player->p_mix_chord[j]->add_pos = 0.0f;
    player->p_mix_chord[j]->pitch = (f32)player->output_rate;

    ml_sfx_store_mix(player->p_channel[i], player->p_mix_chord[j], size);
    for (i32 k = 1; k <= 3; k++) {
        if (player->p_channel[i + k]->pitch != 1.0f) {
            ml_sfx_normal_mix(player->p_channel[i + k], player->p_mix_chord[j], size);
        }
    }
}

static void clear_mix_buff(MlPlayer* player) {
    if (player->p_mix_chan->mix_buf == nullptr) {
        return;
    }
    i32 samples = (i32)player->current_tick_size * 2;
    assert(samples <= player->p_mix_chan->mix_buf_samples && "master mix buffer too small for this tick");
    if (samples > player->p_mix_chan->mix_buf_samples) {
        samples = player->p_mix_chan->mix_buf_samples;
    }
    if (samples > 0) {
        memset(player->p_mix_chan->mix_buf, 0, sizeof(f32) * (size_t)samples);
    }
    const i32 vlen = (i32)player->current_tick_size < player->max_output_tick ? (i32)player->current_tick_size
                                                                              : player->max_output_tick;
    if (vlen > 0) {
        for (i32 ch = 0; ch < ML_MAX_CHANNELS; ch++) {
            if (player->voice_temp[ch] != nullptr) {
                memset(player->voice_temp[ch], 0, sizeof(f32) * (size_t)vlen);
            }
        }
    }
}

static void play_tune(MlPlayer* player) {
    for (i32 i = 0; i < player->chan_num; i++) {
        player->channel_num = (u32)i;
        ml_channel_play_voice(player->channel_buf[i], player);
    }
}

static void play_dma_pass(MlPlayer* player, i32 i) {
    player->channel_num = (u32)i;
    MlChannel* chan = player->channel_buf[i];
    i32 numof = 1;
    if (numof < chan->inst_num_of) {
        numof = chan->inst_num_of;
    }
    const i32 saved_inst = chan->inst_num;
    for (i32 j = 0; j < numof; j++) {
        chan->inst_num = j;
        ml_inst_play_dma_and_mix(&chan->instrument[j], player);
    }
    chan->inst_num = saved_inst;
}

static void play_song_effects(MlPlayer* player) {
    if (player->play_mode != 0) {
        player->double_buf ^= 1;
        for (i32 p = 0; p < 4; p++) {
            memset(player->soft_mix_buf[p][player->double_buf], 0, sizeof(player->soft_mix_buf[p][player->double_buf]));
        }
        for (i32 ch = 0; ch < ML_MAX_CHANNELS; ch++) {
            memset(player->voice_soft_buf[ch][player->double_buf], 0,
                   sizeof(player->voice_soft_buf[ch][player->double_buf]));
        }
    }

    for (i32 i = 0; i < player->chan_num; i++) {
        player->channel_num = (u32)i;
        ml_channel_play_effects(player->channel_buf[i], player);
    }

    for (i32 i = 0; i < player->chan_num; i++) {
        play_dma_pass(player, i);
    }

    if (player->play_mode != 0) {
        const i32 size = (i32)player->current_tick_size;
        finalize_soft_mix(player, size);
        player->p_mix_chan->song_speed = (u32)size;
        for (i32 pair = 0; pair < 4; pair++) {
            player->p_mix_chord[pair]->mix = true;
            ml_sfx_mix(player->p_mix_chord[pair], player->p_mix_chan);
        }
    }
}

static void play_music(MlPlayer* player) {
    if (player->int_mode == 0) {
        return;
    }

    clear_mix_buff(player);

    if (player->play_tune >= 2) {
        player->play_tune--;
        play_song_effects(player);
        return;
    }

    play_tune(player);
    play_song_effects(player);
    check_loop_state(player);
    player->total_samples_accum += player->current_tick_size;
}

static void save_float_data(MlPlayer* player, u32 len) {
    if (player->p_mix_chan->mix_buf == nullptr) {
        return;
    }
    for (u32 i = 0; i < len * 2; i++) {
        // SaveData in C++ scales fval * 16384.0f to s16 [-32768, 32767] -> * 0.5f in [-1, 1] float.
        f32 fval = player->p_mix_chan->mix_buf[i] * 0.5f;
        if (fval > 1.0f) {
            fval = 1.0f;
        } else if (fval < -1.0f) {
            fval = -1.0f;
        }
        player->temp_buf[i] = fval;
    }
}

static i32 subsong_index(const MlPlayer* player, u32 subsong) {
    u32 count = 0;
    for (i32 i = 0; i < player->tune_num; i++) {
        if (player->tune_list[i] != nullptr && player->tune_list[i]->channels > 0) {
            if (count == subsong) {
                return i;
            }
            count++;
        }
    }
    return -1;
}

static bool init_tune(MlPlayer* player, u32 num) {
    if (num >= player->tune_num || player->tune_list[num] == nullptr) {
        return false;
    }

    MlTune* tune = player->tune_list[num];
    player->tune_ptr = tune;
    player->channels_on = 0xff;
    player->tune_pos = 0;
    player->led_filter = true;
    player->play_bits = 0;
    player->play_tune = 2;
    player->master_vol = (u16)(tune->volume << 4);
    player->song_num = (u16)num;
    player->chan_num = tune->channels;
    player->play_mode = tune->play_mode;

    if (player->play_mode == 0 && player->chan_num > 4) {
        player->chan_num = 4;
    }

    player->tune_tmp = tune->tempo;
    ml_module_set_song_speed(player, player->tune_tmp);

    if (player->play_mode != 0) {
        player->double_buf = 0;
        memset(player->soft_mix_buf, 0, sizeof(player->soft_mix_buf));
        memset(player->voice_soft_buf, 0, sizeof(player->voice_soft_buf));
    }

    for (i32 i = 0; i < player->chan_num; i++) {
        MlChannel* chan = player->channel_buf[i];
        ml_channel_clear(chan);
        chan->c_volume = 64 * 16;

        for (i32 j = 0; j < ML_INST_SLOTS; j++) {
            ml_inst_init(&chan->instrument[j]);
            chan->instrument[j].pch_sld_to_note = -1;
            chan->instrument[j].sfx_ptr = player->p_channel[i * 16 + j * 4];
        }

        chan->tune_pos = 0;
        chan->part_pos = 0;
        chan->voice_off = 0;
        chan->channel_off = ((player->channels_on & (1 << i)) == 0) ? 1 : 0;

        player->tune_spd = tune->speed;
        chan->spd = player->tune_spd;
        player->tune_grv = tune->groove;
        chan->grv = player->tune_grv;
        chan->part_grv = (chan->grv == 0) ? 0 : 1;
        chan->spd_cnt = 1;
        chan->chnl = tune->ch_ptrs[i];
    }

    player->loop_detected = false;
    player->loop_reported = false;
    player->total_samples_accum = 0;
    player->tick_accum = 0.0;
    player->tick_count = 0;
    player->read_pos = 0;
    player->write_pos = 0;
    seen_states_clear(player);

    player->int_mode = 1;
    player->play = false;
    play_tune(player);
    player->play = true;

    return true;
}

// Public API

bool ml_probe(const u8* data, size_t size) {
    return data != nullptr && size >= 4 && memcmp(data, "MLED", 4) == 0;
}

MlPlayer* ml_create(const u8* data, size_t size) {
    if (!ml_probe(data, size)) {
        return nullptr;
    }

    ml_tables_init();

    MlPlayer* player = (MlPlayer*)calloc(1, sizeof(MlPlayer));
    if (player == nullptr) {
        return nullptr;
    }

    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        player->channel_buf[i] = (MlChannel*)calloc(1, sizeof(MlChannel));
        if (player->channel_buf[i] == nullptr) {
            ml_destroy(player);
            return nullptr;
        }
    }

    for (i32 i = 0; i < ML_MAX_CHANNELS * 4 * 4; i++) {
        player->p_channel[i] = (MlSfx*)calloc(1, sizeof(MlSfx));
        if (player->p_channel[i] == nullptr) {
            ml_destroy(player);
            return nullptr;
        }
        ml_sfx_init(player->p_channel[i], 0, false, false);
        player->p_channel[i]->size = 0;
    }

    player->output_rate = ML_INTERNAL_RATE;
    player->stereo_sep = 1.0f;

    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        player->p_mix_chord[i] = (MlSfx*)calloc(1, sizeof(MlSfx));
        if (player->p_mix_chord[i] == nullptr) {
            ml_destroy(player);
            return nullptr;
        }
        ml_sfx_init(player->p_mix_chord[i], ML_MAX_INTERNAL_TICK, true, false);
        player->p_mix_chord[i]->volume = 1.0f;
        player->p_mix_chord[i]->old_volume = 1.0f;
        player->p_mix_chord[i]->pitch = (f32)player->output_rate;
        const i32 ch = i % 4;
        player->p_mix_chord[i]->pan = (ch == 0 || ch == 3) ? 0.0f : 1.0f;
    }

    player->p_mix_chan = (MlSfx*)calloc(1, sizeof(MlSfx));
    if (player->p_mix_chan == nullptr) {
        ml_destroy(player);
        return nullptr;
    }
    ml_sfx_init(player->p_mix_chan, ML_MAX_INTERNAL_TICK, false, true);
    player->p_mix_chan->volume = 1.0f;
    player->p_mix_chan->old_volume = 1.0f;

    player->part_list[ML_EMPTY_PART_INDEX] = (MlPart*)calloc(1, sizeof(MlPart));
    if (player->part_list[ML_EMPTY_PART_INDEX] == nullptr) {
        ml_destroy(player);
        return nullptr;
    }
    player->part_list[ML_EMPTY_PART_INDEX]->data[0].note = 0;
    player->part_list[ML_EMPTY_PART_INDEX]->data[1].note = ML_NOTE_END_OF_PART;

    player->max_output_tick = ML_MAX_INTERNAL_TICK;
    player->rb_size = ML_MAX_INTERNAL_TICK * 3;
    player->ring_buf = (f32*)calloc((size_t)player->rb_size * 2, sizeof(f32));
    player->temp_buf = (f32*)calloc((size_t)ML_MAX_INTERNAL_TICK * 2, sizeof(f32));
    if (player->ring_buf == nullptr || player->temp_buf == nullptr) {
        ml_destroy(player);
        return nullptr;
    }
    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        player->voice_ring[i] = (f32*)calloc((size_t)player->rb_size, sizeof(f32));
        player->voice_temp[i] = (f32*)calloc((size_t)ML_MAX_INTERNAL_TICK, sizeof(f32));
        if (player->voice_ring[i] == nullptr || player->voice_temp[i] == nullptr) {
            ml_destroy(player);
            return nullptr;
        }
    }

    ml_module_set_song_speed(player, 120);

    if (!ml_load_mod(player, data, (u32)size)) {
        ml_destroy(player);
        return nullptr;
    }

    if (ml_subsong_count(player) == 0) {
        ml_destroy(player);
        return nullptr;
    }

    return player;
}

void ml_destroy(MlPlayer* player) {
    if (player == nullptr) {
        return;
    }

    ml_free_mod(player);
    free(player->part_list[ML_EMPTY_PART_INDEX]);
    player->part_list[ML_EMPTY_PART_INDEX] = nullptr;

    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        if (player->channel_buf[i] != nullptr) {
            for (i32 j = 0; j < ML_INST_SLOTS; j++) {
                ml_sfx_release_buffers(&player->channel_buf[i]->instrument[j].sfx);
            }
            free(player->channel_buf[i]);
        }
    }

    for (i32 i = 0; i < ML_MAX_CHANNELS * 4 * 4; i++) {
        if (player->p_channel[i] != nullptr) {
            ml_sfx_release_buffers(player->p_channel[i]);
            free(player->p_channel[i]);
        }
    }

    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        if (player->p_mix_chord[i] != nullptr) {
            ml_sfx_release_buffers(player->p_mix_chord[i]);
            free(player->p_mix_chord[i]);
        }
    }

    if (player->p_mix_chan != nullptr) {
        ml_sfx_release_buffers(player->p_mix_chan);
        free(player->p_mix_chan);
    }

    free(player->seen_states);
    free(player->ring_buf);
    free(player->temp_buf);
    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        free(player->voice_ring[i]);
        free(player->voice_temp[i]);
    }
    free(player);
}

bool ml_start(MlPlayer* player, u32 subsong, u32 sample_rate) {
    if (player == nullptr) {
        return false;
    }
    const i32 tune_idx = subsong_index(player, subsong);
    if (tune_idx < 0) {
        return false;
    }
    if (sample_rate == 0) {
        sample_rate = ML_INTERNAL_RATE;
    }
    if (!ml_module_set_output_rate(player, (i32)sample_rate)) {
        return false;
    }
    return init_tune(player, (u32)tune_idx);
}

void ml_set_hq_mode(MlPlayer* player, bool enabled) {
    if (player != nullptr) {
        player->hq_mode = enabled;
    }
}

bool ml_hq_mode(const MlPlayer* player) {
    return (player != nullptr) ? player->hq_mode : false;
}

MlRenderResult ml_render(MlPlayer* player, f32* stereo, u32 frames) {
    return ml_render_ex(player, stereo, nullptr, frames);
}

static void write_voice_ring(const MlPlayer* player, u32 dst_offset, u32 src_offset, u32 count) {
    for (u32 v = 0; v < ML_MAX_CHANNELS; v++) {
        if (player->voice_ring[v] != nullptr && player->voice_temp[v] != nullptr) {
            memcpy(player->voice_ring[v] + dst_offset, player->voice_temp[v] + src_offset, (size_t)count * sizeof(f32));
        }
    }
}

MlRenderResult ml_render_ex(MlPlayer* player, f32* stereo, f32* const* voices, u32 frames) {
    MlRenderResult result = { 0 };
    if (player == nullptr || stereo == nullptr || frames == 0) {
        return result;
    }

    const u32 voice_count = ml_voice_count(player);
    memset(stereo, 0, (size_t)frames * 2 * sizeof(f32));
    if (voices != nullptr) {
        for (u32 v = 0; v < voice_count; v++) {
            memset(voices[v], 0, (size_t)frames * sizeof(f32));
        }
    }

    u32 w = player->write_pos;
    if (player->read_pos > w) {
        w += (u32)player->rb_size;
    }

    i32 hang_detect = 0;
    while ((w - player->read_pos) < frames) {
        hang_detect++;
        if (hang_detect > 10000) {
            break;
        }
        player->tick_accum += player->samples_per_tick;
        player->current_tick_size = (u32)player->tick_accum;
        player->tick_accum -= player->current_tick_size;
        player->current_tick_size = clamp_tick_size(player->current_tick_size, player->max_output_tick);

        play_music(player);

        ml_module_set_song_speed(player, player->tune_tmp);
        player->current += player->samples_per_tick;
        player->tick_count++;

        const u32 size = player->current_tick_size;
        player->p_mix_chan->old_volume = player->p_mix_chan->volume;
        ml_sfx_surround(player->p_mix_chan, (i32)size);
        save_float_data(player, size);

        f32* p = player->temp_buf;
        u32 remain = size;
        if ((player->write_pos + remain) >= (u32)player->rb_size) {
            const u32 num = (u32)player->rb_size - player->write_pos;
            memcpy(player->ring_buf + (size_t)player->write_pos * 2, p, (size_t)num * 2 * sizeof(f32));
            write_voice_ring(player, player->write_pos, 0, num);
            player->write_pos = 0;
            p += (size_t)num * 2;
            remain -= num;
            if (remain > 0) {
                memcpy(player->ring_buf, p, (size_t)remain * 2 * sizeof(f32));
                write_voice_ring(player, 0, num, remain);
            }
        } else if (remain > 0) {
            memcpy(player->ring_buf + (size_t)player->write_pos * 2, p, (size_t)remain * 2 * sizeof(f32));
            write_voice_ring(player, player->write_pos, 0, remain);
        }
        player->write_pos += remain;
        w = player->write_pos;
        if (player->read_pos > player->write_pos) {
            w += (u32)player->rb_size;
        }
    }

    for (u32 i = 0; i < frames; i++) {
        if (player->read_pos == (u32)player->rb_size) {
            player->read_pos = 0;
        }
        stereo[i * 2] = player->ring_buf[(size_t)player->read_pos * 2];
        stereo[i * 2 + 1] = player->ring_buf[(size_t)player->read_pos * 2 + 1];
        if (voices != nullptr) {
            const u32 active = (u32)player->chan_num < voice_count ? (u32)player->chan_num : voice_count;
            for (u32 v = 0; v < active; v++) {
                if (player->voice_ring[v] != nullptr) {
                    voices[v][i] = player->voice_ring[v][player->read_pos];
                }
            }
        }
        player->read_pos++;
    }

    result.frames = frames;
    if (player->loop_detected && !player->loop_reported) {
        result.looped = true;
        player->loop_reported = true;
    }
    if (player->int_mode == 0 || ml_module_is_song_end(player)) {
        result.ended = true;
    }
    return result;
}

static const MlPart* order_part(const MlPlayer* player, u32 order, u32 channel) {
    if (player == nullptr || player->tune_ptr == nullptr || order >= ML_MAX_ORDERS
        || channel >= (u32)player->chan_num || channel >= ML_MAX_CHANNELS) {
        return nullptr;
    }
    const MlChnl* chnl = player->tune_ptr->ch_ptrs[channel];
    if (chnl == nullptr) {
        return nullptr;
    }
    const u16 fx = chnl->data[order].fx;
    if (ml_chli_iscom(fx) != 0) {
        return nullptr;
    }
    const u16 part_num = (u16)(((u16)ml_chli_command(fx) << 8) | ml_chli_data(fx));
    if (part_num >= ML_MAX_PARTS) {
        return nullptr;
    }
    return player->part_list[part_num];
}

static u32 part_row_count(const MlPart* part) {
    if (part == nullptr) {
        return ML_PART_SIZE;
    }
    for (u32 r = 0; r < ML_PART_SIZE; r++) {
        if (part->data[r].note == ML_NOTE_END_OF_PART) {
            return r > 0 ? r : 1;
        }
    }
    return ML_PART_SIZE;
}

u32 ml_active_channels(const MlPlayer* player) {
    if (player == nullptr) {
        return 0;
    }
    return (u32)player->chan_num;
}

u32 ml_order_rows(const MlPlayer* player, u32 order) {
    if (player == nullptr || player->tune_ptr == nullptr || order >= ML_MAX_ORDERS) {
        return 0;
    }
    u32 max_rows = 0;
    for (i32 ch = 0; ch < player->chan_num && ch < ML_MAX_CHANNELS; ch++) {
        const MlPart* part = order_part(player, order, (u32)ch);
        if (part != nullptr) {
            const u32 rows = part_row_count(part);
            if (rows > max_rows) {
                max_rows = rows;
            }
        }
    }
    return max_rows > 0 ? max_rows : ML_PART_SIZE;
}

MlPosition ml_position(const MlPlayer* player) {
    MlPosition pos = { 0 };
    if (player == nullptr || player->tune_ptr == nullptr || player->chan_num == 0) {
        return pos;
    }
    const MlChannel* chan = player->channel_buf[0];
    if (chan == nullptr) {
        return pos;
    }
    pos.order = chan->tune_pos_work;
    pos.pattern = chan->part_num;
    pos.row = chan->part_pos_work;
    pos.rows = ml_order_rows(player, pos.order);
    pos.speed = chan->spd;
    pos.tick = chan->spd > chan->spd_cnt ? (u32)(chan->spd - chan->spd_cnt) : 0;
    pos.tempo = player->tune_tmp;
    return pos;
}

MlVoiceState ml_voice_state(const MlPlayer* player, u32 channel) {
    MlVoiceState state = { .note = -1, .instrument = -1 };
    if (player == nullptr || channel >= (u32)player->chan_num || channel >= ML_MAX_CHANNELS) {
        return state;
    }
    const MlChannel* chan = player->channel_buf[channel];
    if (chan == nullptr) {
        return state;
    }
    const i32 slot = (chan->inst_num >= 0 && chan->inst_num < ML_INST_SLOTS) ? chan->inst_num : 0;
    const MlPlayInst* pi = &chan->instrument[slot];
    if (pi->old_note > 0 && pi->old_note < ML_NOTE_END_OF_PART) {
        state.note = (i32)pi->old_note - 1;
    }
    if (pi->old_inst > 0) {
        state.instrument = (i32)pi->old_inst;
    }
    state.order = chan->tune_pos_work;
    state.row = chan->part_pos_work;
    return state;
}

MlCell ml_pattern_cell(const MlPlayer* player, u32 order, u32 channel, u32 row) {
    MlCell cell = { 0 };
    if (row >= ML_PART_SIZE) {
        return cell;
    }
    const MlPart* part = order_part(player, order, channel);
    if (part == nullptr) {
        return cell;
    }
    // An end-of-part marker (127) terminates the part immediately, including at row 0.
    for (u32 r = 0; r <= row; r++) {
        if (part->data[r].note == ML_NOTE_END_OF_PART) {
            return cell;
        }
    }
    const MlPartLine* pline = &part->data[row];
    cell.note = pline->note;
    if ((pline->note & 0x80) == 0) {
        cell.inst = pline->inst;
    }
    for (i32 j = 0; j < ML_MAX_FX_CHANGES_PER_LINE; j++) {
        if (pline->fx[j] != 0) {
            cell.effect = (u8)(pline->fx[j] >> 8);
            cell.param = (u8)(pline->fx[j] & 0xff);
            break;
        }
    }
    return cell;
}

u32 ml_subsong_count(const MlPlayer* player) {
    if (player == nullptr) {
        return 0;
    }
    u32 count = 0;
    for (i32 i = 0; i < player->tune_num; i++) {
        if (player->tune_list[i] != nullptr && player->tune_list[i]->channels > 0) {
            count++;
        }
    }
    return count;
}

const char* ml_subsong_name(const MlPlayer* player, u32 subsong) {
    if (player == nullptr) {
        return nullptr;
    }
    const i32 idx = subsong_index(player, subsong);
    if (idx < 0) {
        return nullptr;
    }
    return (const char*)player->tune_list[idx]->title;
}

u32 ml_voice_count(const MlPlayer* player) {
    if (player == nullptr) {
        return 0;
    }
    u32 max_ch = 0;
    for (i32 i = 0; i < player->tune_num; i++) {
        if (player->tune_list[i] != nullptr && player->tune_list[i]->channels > max_ch) {
            max_ch = player->tune_list[i]->channels;
        }
    }
    return max_ch > 0 ? max_ch : 4;
}

const char* ml_info_title(const MlPlayer* player) {
    return (player != nullptr) ? player->info_title : "";
}

const char* ml_info_author(const MlPlayer* player) {
    return (player != nullptr) ? player->info_author : "";
}

const char* ml_info_text(const MlPlayer* player, int index) {
    if (player == nullptr || index < 0 || index >= 5) {
        return "";
    }
    return player->info_text[index];
}

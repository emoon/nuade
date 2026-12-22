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

static bool is_valid_chunk_id(const u8* p) {
    const u32 id = ml_get_be_u32(p);
    switch (id) {
        case 0x4D4F444C: // MODL
        case 0x56455253: // VERS
        case 0x54554E45: // TUNE
        case 0x50415254: // PART
        case 0x41525047: // ARPG
        case 0x494E5354: // INST
        case 0x534D504C: // SMPL
        case 0x494E464F: // INFO
            return true;
        default:
            return false;
    }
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
        player->loop_duration_samples = player->total_samples_accum - prev_samples;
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

void ml_module_set_stereo_separation(MlPlayer* player, f32 sep) {
    if (sep < 0.0f) {
        sep = 0.0f;
    }
    if (sep > 1.0f) {
        sep = 1.0f;
    }
    player->stereo_sep = sep;
    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        player->p_mix_chord[i]->stereo_sep = sep;
    }
}

void ml_module_set_output_rate(MlPlayer* player, i32 rate) {
    if (rate <= 0) {
        rate = ML_INTERNAL_RATE;
    }
    player->output_rate = rate;
    player->max_output_tick = (i32)ceil((f64)ML_MAX_INTERNAL_TICK * (f64)rate / (f64)ML_INTERNAL_RATE) + 16;
    player->rb_size = player->max_output_tick * 3;

    free(player->ring_buf);
    free(player->temp_buf);
    player->ring_buf = (f32*)calloc((size_t)player->rb_size * 2, sizeof(f32));
    player->temp_buf = (f32*)calloc((size_t)player->max_output_tick * 2, sizeof(f32));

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
}

static void compute_mix_length(MlPlayer* player) {
    const u32 ntsc_clock = 3579545u;
    const u16 mix_period = 126u;
    const u16 tune_tmp = player->tune_tmp ? player->tune_tmp : 125u;

    const u16 q1 = (u16)(ntsc_clock / mix_period);
    const u32 d1 = (u32)q1 * 125u;
    const u32 d2 = (u32)tune_tmp * 50u;
    u16 q2 = (u16)(d1 / d2);
    q2 &= (u16)~1u;

    if (player->output_rate != ML_INTERNAL_RATE) {
        q2 = (u16)((u32)q2 * (u32)player->output_rate / (u32)ML_INTERNAL_RATE);
        q2 &= (u16)~1u;
    }

    player->mix_length = q2;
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
    MlSoftMixChan* state = &player->soft_mix_chan[ch];
    f32* waveform = state->mix_ws_ptr;

    if (waveform == nullptr || sfx->period == 0 || state->ended) {
        if (!add) {
            memset(dest, 0, (size_t)mix_len * sizeof(f32));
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
                }
                break;
            }
        }

        const f32 scaled = waveform[pos] * (f32)vol / 64.0f;
        if (add) {
            dest[i] += scaled;
        } else {
            dest[i] = scaled;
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
    if (player->p_channel[i + 1]->pitch != 1.0f) {
        ml_sfx_normal_mix(player->p_channel[i + 1], player->p_mix_chord[j], size);
    }
    if (player->p_channel[i + 2]->pitch != 1.0f) {
        ml_sfx_normal_mix(player->p_channel[i + 2], player->p_mix_chord[j], size);
    }
    if (player->p_channel[i + 3]->pitch != 1.0f) {
        ml_sfx_normal_mix(player->p_channel[i + 3], player->p_mix_chord[j], size);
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

    if (player->pattern != -1) {
        do {
            clear_mix_buff(player);
            player->channel_num = (u32)player->valid_single_channel;
            ml_channel_play_pattern(player->channel_buf[player->valid_single_channel], player, player->pattern);
            ml_channel_play_effects(player->channel_buf[player->valid_single_channel], player);
            play_dma_pass(player, player->valid_single_channel);
        } while (!player->play);
    } else {
        play_tune(player);
        play_song_effects(player);
        check_loop_state(player);
    }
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

static void free_mod(MlPlayer* player) {
    for (i32 i = 0; i < ML_MAX_TUNES; i++) {
        MlTune* tune = player->tune_list[i];
        if (tune != nullptr) {
            for (i32 j = 0; j < ML_MAX_CHANNELS; j++) {
                free(tune->ch_ptrs[j]);
            }
            free(tune);
            player->tune_list[i] = nullptr;
        }
    }

    for (i32 i = 0; i < 1024; i++) {
        free(player->part_list[i]);
        player->part_list[i] = nullptr;
    }

    for (i32 i = 0; i < 256; i++) {
        free(player->arpg_list[i]);
        player->arpg_list[i] = nullptr;
    }

    for (i32 i = 0; i < ML_MAX_INSTRUMENTS; i++) {
        free(player->inst_list[i]);
        player->inst_list[i] = nullptr;
    }

    for (i32 i = 0; i < 256; i++) {
        MlSmpl* smpl = player->smpl_list[i];
        if (smpl != nullptr) {
            free(smpl->f_data);
            free(smpl);
            player->smpl_list[i] = nullptr;
        }
    }

    player->tune_num = 0;
    player->part_num = 0;
    player->arpg_num = 0;
    player->inst_num = 0;
    player->smpl_num = 0;
    player->tune_ptr = nullptr;
    player->chan_num = 0;
    for (i32 i = 0; i < ML_MAX_CHANNELS; i++) {
        player->channel_buf[i]->chnl = nullptr;
    }
}

static bool load_mod(MlPlayer* player, const u8* mod, u32 len) {
    if (mod == nullptr || len < 4 || memcmp(mod, "MLED", 4) != 0) {
        return false;
    }

    mod += 4;
    len -= 4;

    for (;;) {
        if (len < 4) {
            break;
        }

        while (len >= 4 && !is_valid_chunk_id(mod)) {
            mod++;
            len--;
        }
        if (len < 4) {
            break;
        }

        const u32 chunk_id = ml_get_be_u32(mod);
        mod += 4;
        len -= 4;

        switch (chunk_id) {
            case 0x4D4F444C: { // MODL
                if (len < 4) {
                    return false;
                }
                if (memcmp(mod, "VERS", 4) != 0) {
                    const u32 chunk_len = ml_get_be_u32(mod);
                    mod += 4;
                    len -= 4;
                    if (len < chunk_len) {
                        return false;
                    }
                    mod += chunk_len;
                    len -= chunk_len;
                }
                break;
            }

            case 0x56455253: { // VERS
                if (len < 4) {
                    return false;
                }
                const u32 chunk_len = ml_get_be_u32(mod);
                mod += 4;
                len -= 4;
                if (len < chunk_len) {
                    return false;
                }
                mod += chunk_len;
                len -= chunk_len;
                break;
            }

            case 0x54554E45: { // TUNE
                if (len < 4) {
                    return false;
                }
                mod += 4;
                len -= 4;

                if (player->tune_num >= ML_MAX_TUNES) {
                    return false;
                }
                MlTune* tune = (MlTune*)calloc(1, sizeof(MlTune));
                if (tune == nullptr) {
                    return false;
                }
                player->tune_list[player->tune_num] = tune;

                if (len < ML_TUNE_LOADSIZE) {
                    return false;
                }
                memcpy(tune->title, mod + ML_TUNE_TITLE, 32);
                tune->tempo = ml_get_be_u16(mod + ML_TUNE_TEMPO);
                tune->speed = ml_get_be_u8(mod + ML_TUNE_SPEED);
                tune->groove = ml_get_be_u8(mod + ML_TUNE_GROOVE);
                tune->volume = ml_get_be_u16(mod + ML_TUNE_VOLUME);
                tune->play_mode = ml_get_be_u8(mod + ML_TUNE_PLAYMODE);
                tune->channels = ml_get_be_u8(mod + ML_TUNE_CHANNELS);
                mod += ML_TUNE_LOADSIZE;
                len -= ML_TUNE_LOADSIZE;

                if (tune->channels > ML_MAX_CHANNELS) {
                    return false;
                }
                const u32 ptrs_bytes = (u32)tune->channels * 4u;
                if (len < ptrs_bytes) {
                    return false;
                }
                const u8* ptr = mod;
                mod += ptrs_bytes;
                len -= ptrs_bytes;

                i32 i;
                for (i = 0; i < tune->channels; i++) {
                    const u32 ch_len = ml_get_be_u32(ptr + i * 4);
                    if (ch_len != 0) {
                        MlChnl* chnl = (MlChnl*)calloc(1, sizeof(MlChnl));
                        if (chnl == nullptr) {
                            return false;
                        }
                        tune->ch_ptrs[i] = chnl;
                        for (i32 j = 0; j < 256; j++) {
                            chnl->data[j].fx = 0x0010;
                        }
                        if (len < ch_len) {
                            return false;
                        }
                        i32 nwords = (i32)(ch_len / 2u);
                        if (nwords > 256) {
                            nwords = 256;
                        }
                        for (i32 j = 0; j < nwords; j++) {
                            chnl->data[j].fx = ml_get_be_u16(mod + j * 2);
                        }
                        mod += ch_len;
                        len -= ch_len;
                    }
                }
                for (; i < ML_MAX_CHANNELS; i++) {
                    if (tune->ch_ptrs[i] == nullptr) {
                        MlChnl* chnl = (MlChnl*)calloc(1, sizeof(MlChnl));
                        if (chnl == nullptr) {
                            return false;
                        }
                        tune->ch_ptrs[i] = chnl;
                        for (i32 j = 0; j < 256; j++) {
                            chnl->data[j].fx = 0x0010;
                        }
                    }
                }
                player->tune_num++;
                break;
            }

            case 0x50415254: { // PART
                if (len < 4) {
                    return false;
                }
                const u32 chunk_len = ml_get_be_u32(mod);
                mod += 4;
                len -= 4;
                if (len < chunk_len) {
                    return false;
                }

                const u8* ptr = mod;
                const u16 partnum = ml_get_be_u16(ptr);
                ptr += 2;
                if (partnum >= 1024) {
                    return false;
                }

                MlPart* part = (MlPart*)calloc(1, sizeof(MlPart));
                if (part == nullptr) {
                    return false;
                }
                free(player->part_list[partnum]);
                player->part_list[partnum] = part;

                for (i32 i = 0; i < 128; i++) {
                    const u8 partpak = ml_get_be_u8(ptr++);
                    if ((partpak & 0x80) != 0) {
                        break;
                    }
                    if ((partpak & (1 << 0)) != 0) {
                        part->data[i].note = ml_get_be_u8(ptr + 0);
                        part->data[i].inst = ml_get_be_u8(ptr + 1);
                        if (part->data[i].note == 61) {
                            part->data[i].note = 127;
                        }
                        ptr += 2;
                    }
                    for (i32 j = 0; j < 5; j++) {
                        if ((partpak & (2 << j)) != 0) {
                            part->data[i].fx[j] = ml_get_be_u16(ptr);
                            ptr += 2;
                        }
                    }
                }

                // Some ML files have incorrect PART chunk lengths; advance by consumed bytes.
                const u32 actual_len = (u32)(ptr - mod);
                mod += actual_len;
                len -= actual_len;
                player->part_num++;
                break;
            }

            case 0x41525047: { // ARPG
                if (len < 4) {
                    return false;
                }
                const u32 chunk_len = ml_get_be_u32(mod);
                mod += 4;
                len -= 4;
                if (len < chunk_len || chunk_len < 2) {
                    return false;
                }

                const u8* ptr = mod;
                const u16 arpnum = ml_get_be_u16(ptr);
                ptr += 2;
                if (arpnum >= 256) {
                    return false;
                }

                MlArpg* arpg = (MlArpg*)calloc(1, sizeof(MlArpg));
                if (arpg == nullptr) {
                    return false;
                }
                free(player->arpg_list[arpnum]);
                player->arpg_list[arpnum] = arpg;

                i32 arpentries = (i32)((chunk_len - 2) / 6);
                if (arpentries > 128) {
                    arpentries = 128;
                }
                for (i32 i = 0; i < arpentries; i++) {
                    arpg->data[i].note = ml_get_be_u8(ptr + 0);
                    arpg->data[i].smpl = ml_get_be_u8(ptr + 1);
                    ptr += 2;
                    for (i32 j = 0; j < 2; j++) {
                        arpg->data[i].fx[j] = ml_get_be_u16(ptr);
                        ptr += 2;
                    }
                }

                mod += chunk_len;
                len -= chunk_len;
                player->arpg_num++;
                break;
            }

            case 0x494E5354: { // INST
                if (len < 4) {
                    return false;
                }
                const u32 chunk_len = ml_get_be_u32(mod);
                mod += 4;
                len -= 4;

                if (player->inst_num + 1 >= ML_MAX_INSTRUMENTS) {
                    return false;
                }
                MlInst* inst = (MlInst*)calloc(1, sizeof(MlInst));
                if (inst == nullptr) {
                    return false;
                }
                player->inst_list[player->inst_num + 1] = inst;

                if (len < ML_INST_SIZEOF || len < chunk_len) {
                    return false;
                }

                memcpy(inst->title, mod + ML_INST_TITLE, 32);
                inst->smpl.number = ml_get_be_u8(mod + ML_INST_SMPL_NUMBER);
                inst->smpl.type = ml_get_be_u8(mod + ML_INST_SMPL_TYPE);
                inst->smpl.length = ml_get_be_u16(mod + ML_INST_SMPL_LENGTH);
                inst->smpl.rep_length = ml_get_be_u16(mod + ML_INST_SMPL_REP_LENGTH);
                inst->smpl.fine_tune = (i16)ml_get_be_u16(mod + ML_INST_FINE_TUNE);
                inst->smpl.semi_tone = (i16)ml_get_be_u16(mod + ML_INST_SEMI_TONE);
                inst->smpl_start = ml_get_be_u16(mod + ML_INST_SMPL_START);
                inst->smpl_end = ml_get_be_u16(mod + ML_INST_SMPL_END);
                inst->smpl_rep_start = ml_get_be_u16(mod + ML_INST_SMPL_REP_START);
                inst->smpl_rep_len = ml_get_be_u16(mod + ML_INST_SMPL_REP_LEN);
                inst->volume = ml_get_be_u16(mod + ML_INST_VOLUME);
                inst->transpose = ml_get_be_u8(mod + ML_INST_TRANSPOSE);
                inst->slide_speed = ml_get_be_u8(mod + ML_INST_SLIDE_SPEED);

                u8 bits = ml_get_be_u8(mod + ML_INST_EFFECTS1);
                for (i32 i = 0; i < MlInstEffect_Transform; i++) {
                    inst->effects[i] = (bits & 1) != 0;
                    bits >>= 1;
                }
                bits = ml_get_be_u8(mod + ML_INST_EFFECTS2);
                for (i32 i = MlInstEffect_Transform; i <= MlInstEffect_Filter; i++) {
                    inst->effects[i] = (bits & 1) != 0;
                    bits >>= 1;
                }

                inst->env.att_len = ml_get_be_u16(mod + ML_INST_ENV_ATT_LEN);
                inst->env.dec_len = ml_get_be_u16(mod + ML_INST_ENV_DEC_LEN);
                inst->env.sus_len = ml_get_be_u16(mod + ML_INST_ENV_SUS_LEN);
                inst->env.rel_len = ml_get_be_u16(mod + ML_INST_ENV_REL_LEN);
                inst->env.att_spd = (i16)ml_get_be_u16(mod + ML_INST_ENV_ATT_SPD);
                inst->env.dec_spd = (i16)ml_get_be_u16(mod + ML_INST_ENV_DEC_SPD);
                inst->env.sus_spd = (i16)ml_get_be_u16(mod + ML_INST_ENV_SUS_SPD);
                inst->env.rel_spd = (i16)ml_get_be_u16(mod + ML_INST_ENV_REL_SPD);
                inst->env.att_vol = ml_get_be_u16(mod + ML_INST_ENV_ATT_VOL);
                inst->env.dec_vol = ml_get_be_u16(mod + ML_INST_ENV_DEC_VOL);
                inst->env.sus_vol = ml_get_be_u16(mod + ML_INST_ENV_SUS_VOL);
                inst->env.rel_vol = ml_get_be_u16(mod + ML_INST_ENV_REL_VOL);

                inst->vib.dir = ml_get_be_u8(mod + ML_INST_VIB_DIR);
                inst->vib.wave_num = ml_get_be_u8(mod + ML_INST_VIB_WAVE_NUM);
                inst->vib.speed = ml_get_be_u16(mod + ML_INST_VIB_SPEED);
                inst->vib.delay = ml_get_be_u16(mod + ML_INST_VIB_DELAY);
                inst->vib.atk_spd = ml_get_be_u16(mod + ML_INST_VIB_ATK_SPD);
                inst->vib.attack = ml_get_be_u16(mod + ML_INST_VIB_ATTACK);
                inst->vib.depth = ml_get_be_u16(mod + ML_INST_VIB_DEPTH);

                inst->tre.dir = ml_get_be_u8(mod + ML_INST_TRE_DIR);
                inst->tre.wave_num = ml_get_be_u8(mod + ML_INST_TRE_WAVE_NUM);
                inst->tre.speed = ml_get_be_u16(mod + ML_INST_TRE_SPEED);
                inst->tre.delay = ml_get_be_u16(mod + ML_INST_TRE_DELAY);
                inst->tre.atk_spd = ml_get_be_u16(mod + ML_INST_TRE_ATK_SPD);
                inst->tre.attack = ml_get_be_u16(mod + ML_INST_TRE_ATTACK);
                inst->tre.depth = ml_get_be_u16(mod + ML_INST_TRE_DEPTH);

                inst->arp.table = ml_get_be_u16(mod + ML_INST_ARP_TABLE);
                inst->arp.speed = ml_get_be_u8(mod + ML_INST_ARP_SPEED);
                inst->arp.groove = ml_get_be_u8(mod + ML_INST_ARP_GROOVE);

                inst->tra.env_tra_pha_fil_bits = ml_get_be_u8(mod + ML_INST_ENV_TRA_PHA_FIL_BITS);
                memcpy(inst->tra.wave_nums, mod + ML_INST_TRA_WAVE_NUMS, 5);
                inst->tra.start = ml_get_be_u16(mod + ML_INST_TRA_START);
                inst->tra.repeat = ml_get_be_u16(mod + ML_INST_TRA_REPEAT);
                inst->tra.rep_end = ml_get_be_u16(mod + ML_INST_TRA_REP_END);
                inst->tra.speed = ml_get_be_u16(mod + ML_INST_TRA_SPEED);
                inst->tra.turns = ml_get_be_u16(mod + ML_INST_TRA_TURNS);
                inst->tra.delay = ml_get_be_u16(mod + ML_INST_TRA_DELAY);

                inst->pha.start = ml_get_be_u16(mod + ML_INST_PHA_START);
                inst->pha.repeat = ml_get_be_u16(mod + ML_INST_PHA_REPEAT);
                inst->pha.rep_end = ml_get_be_u16(mod + ML_INST_PHA_REP_END);
                inst->pha.speed = ml_get_be_u16(mod + ML_INST_PHA_SPEED);
                inst->pha.turns = ml_get_be_u16(mod + ML_INST_PHA_TURNS);
                inst->pha.delay = ml_get_be_u16(mod + ML_INST_PHA_DELAY);
                inst->pha.type = ml_get_be_u16(mod + ML_INST_PHA_TYPE);

                inst->mix.res_loo_bits = ml_get_be_u8(mod + ML_INST_MIX_RES_LOO_BITS);
                inst->mix.wave_num = ml_get_be_u8(mod + ML_INST_MIX_WAVE_NUM);
                inst->mix.start = ml_get_be_u16(mod + ML_INST_MIX_START);
                inst->mix.repeat = ml_get_be_u16(mod + ML_INST_MIX_REPEAT);
                inst->mix.rep_end = ml_get_be_u16(mod + ML_INST_MIX_REP_END);
                inst->mix.speed = ml_get_be_u16(mod + ML_INST_MIX_SPEED);
                inst->mix.turns = ml_get_be_u16(mod + ML_INST_MIX_TURNS);
                inst->mix.delay = ml_get_be_u16(mod + ML_INST_MIX_DELAY);

                inst->res.start = ml_get_be_u16(mod + ML_INST_RES_START);
                inst->res.repeat = ml_get_be_u16(mod + ML_INST_RES_REPEAT);
                inst->res.rep_end = ml_get_be_u16(mod + ML_INST_RES_REP_END);
                inst->res.speed = ml_get_be_u16(mod + ML_INST_RES_SPEED);
                inst->res.turns = ml_get_be_u16(mod + ML_INST_RES_TURNS);
                inst->res.delay = ml_get_be_u16(mod + ML_INST_RES_DELAY);
                inst->res.mix_res_fil_boost = ml_get_be_u8(mod + ML_INST_MIX_RES_FIL_BOOST);
                inst->res.amp = ml_get_be_u8(mod + ML_INST_RES_AMP);

                inst->fil.start = ml_get_be_u16(mod + ML_INST_FIL_START);
                inst->fil.repeat = ml_get_be_u16(mod + ML_INST_FIL_REPEAT);
                inst->fil.rep_end = ml_get_be_u16(mod + ML_INST_FIL_REP_END);
                inst->fil.speed = ml_get_be_u16(mod + ML_INST_FIL_SPEED);
                inst->fil.turns = ml_get_be_u16(mod + ML_INST_FIL_TURNS);
                inst->fil.delay = ml_get_be_u16(mod + ML_INST_FIL_DELAY);
                inst->fil.type = ml_get_be_u8(mod + ML_INST_FIL_TYPE);

                inst->loo.start = ml_get_be_u16(mod + ML_INST_LOO_START);
                inst->loo.repeat = ml_get_be_u16(mod + ML_INST_LOO_REPEAT);
                inst->loo.rep_end = ml_get_be_u16(mod + ML_INST_LOO_REP_END);
                inst->loo.length = ml_get_be_u16(mod + ML_INST_LOO_LENGTH);
                inst->loo.lp_step = ml_get_be_u16(mod + ML_INST_LOO_LP_STEP);
                inst->loo.wait = ml_get_be_u16(mod + ML_INST_LOO_WAIT);
                inst->loo.delay = ml_get_be_u16(mod + ML_INST_LOO_DELAY);
                inst->loo.turns = ml_get_be_u16(mod + ML_INST_LOO_TURNS);

                mod += chunk_len;
                len -= chunk_len;
                player->inst_num++;
                break;
            }

            case 0x534D504C: { // SMPL
                if (len < 4) {
                    return false;
                }
                const u32 chunk_len = ml_get_be_u32(mod);
                mod += 4;
                len -= 4;

                if (len < 6) {
                    return false;
                }
                const u32 origlen = ml_get_be_u32(mod + 0);
                const i8 cmdbyte = (i8)ml_get_be_u8(mod + 4);
                mod += 6;
                len -= 6;

                if (player->smpl_num + 1 >= 256 || len < ML_SMPL_SIZEOF || chunk_len < ML_SMPL_SIZEOF) {
                    return false;
                }
                MlSmpl* smpl = (MlSmpl*)calloc(1, sizeof(MlSmpl));
                if (smpl == nullptr) {
                    return false;
                }
                player->smpl_list[player->smpl_num + 1] = smpl;

                const u8* ptr = mod;
                memcpy(smpl->title, mod + ML_SMPL_TITLE, 32);
                smpl->number = (u8)(player->smpl_num + 1);
                smpl->type = ml_get_be_u8(mod + ML_SMPL_TYPE);
                smpl->length = ml_get_be_u16(mod + ML_SMPL_LENGTH);
                smpl->rep_length = ml_get_be_u16(mod + ML_SMPL_REP_LENGTH);
                smpl->fine_tune = (i16)ml_get_be_u16(mod + ML_SMPL_FINE_TUNE);
                smpl->semi_tone = (i16)ml_get_be_u16(mod + ML_SMPL_SEMI_TONE);
                mod += ML_SMPL_SIZEOF;
                len -= ML_SMPL_SIZEOF;

                u32 samplen = origlen;
                if (origlen == 256) {
                    samplen += 240;
                }

                f32* p_samp = (f32*)calloc(samplen > 0 ? samplen : 1, sizeof(f32));
                if (p_samp == nullptr) {
                    return false;
                }
                smpl->f_data = p_samp;
                smpl->f_pointer = p_samp;
                smpl->data_len = samplen > 0 ? samplen : 1;

                const u32 smpl_ptr = ml_get_be_u32(ptr + ML_SMPL_POINTER);
                const u32 rep_ptr = ml_get_be_u32(ptr + ML_SMPL_REP_POINTER);
                u32 rep_offset = 0;
                if (rep_ptr >= smpl_ptr && (rep_ptr - smpl_ptr) < smpl->data_len) {
                    rep_offset = rep_ptr - smpl_ptr;
                }
                smpl->f_rep_pointer = p_samp + rep_offset;
                if (((u32)smpl->length << 1) > smpl->data_len) {
                    smpl->length = (u16)(smpl->data_len >> 1);
                }
                if (rep_offset + ((u32)smpl->rep_length << 1) > smpl->data_len) {
                    smpl->rep_length = (u16)((smpl->data_len - rep_offset) >> 1);
                }

                const u32 packlen = chunk_len - ML_SMPL_SIZEOF;
                const u32 available = (len < packlen) ? len : packlen;

                if (origlen == packlen) {
                    for (u32 i = 0; i < available; i++) {
                        p_samp[i] = (f32)(i8)mod[i] / 128.0f;
                    }
                } else {
                    ml_smpl_delta_depacker(mod, cmdbyte, p_samp, origlen, available);
                }

                mod += available;
                len -= available;

                if (origlen == 256) {
                    for (i32 i = 0; i < 256; i++) {
                        if (p_samp[i] == -1.0f) {
                            p_samp[i] = -127.0f / 128.0f;
                        }
                    }
                    for (i32 i = 0; i < 240; i++) {
                        p_samp[256 + i] = p_samp[i * 2];
                    }
                    smpl->octave_slices = 1;
                }

                player->smpl_num++;
                break;
            }

            case 0x494E464F: { // INFO
                if (len < 4) {
                    return false;
                }
                const u32 info_len = ml_get_be_u32(mod);
                mod += 4;
                len -= 4;
                if (len < info_len) {
                    return false;
                }

                const u8* info_ptr = mod;
                u32 info_remain = info_len;

                struct {
                    char* dst;
                    i32 max_len;
                } fields[] = {
                    { player->info_title, 64 },    { player->info_author, 64 },  { player->info_date, 16 },
                    { player->info_duration, 16 }, { player->info_text[0], 64 }, { player->info_text[1], 64 },
                    { player->info_text[2], 64 },  { player->info_text[3], 64 }, { player->info_text[4], 64 },
                };

                for (size_t f = 0; f < sizeof(fields) / sizeof(fields[0]); f++) {
                    i32 copied = 0;
                    bool found_null = false;
                    while (info_remain > 0 && copied < fields[f].max_len) {
                        const u8 c = *info_ptr++;
                        info_remain--;
                        if (c == 0) {
                            found_null = true;
                            break;
                        }
                        fields[f].dst[copied++] = (char)c;
                    }
                    fields[f].dst[copied] = '\0';
                    if (!found_null) {
                        while (info_remain > 0) {
                            const u8 c = *info_ptr++;
                            info_remain--;
                            if (c == 0) {
                                break;
                            }
                        }
                    }
                }

                mod += info_len;
                len -= info_len;
                break;
            }

            default: {
                if (len < 4) {
                    return false;
                }
                const u32 chunk_len = ml_get_be_u32(mod);
                mod += 4;
                len -= 4;
                if (len < chunk_len) {
                    return false;
                }
                mod += chunk_len;
                len -= chunk_len;
                break;
            }
        }
    }

    if (player->tune_num == 0) {
        return false;
    }

    for (i32 i = 1; i <= player->inst_num; i++) {
        MlInst* inst = player->inst_list[i];
        if (inst == nullptr) {
            continue;
        }
        for (i32 j = 1; j <= player->smpl_num; j++) {
            MlSmpl* smpl = player->smpl_list[j];
            if (smpl != nullptr && inst->smpl.number == smpl->number) {
                const u32 start_off = (u32)inst->smpl_start << 1;
                const u32 rep_off = (u32)inst->smpl_rep_start << 1;
                inst->smpl.f_pointer = (start_off < smpl->data_len) ? (smpl->f_pointer + start_off) : smpl->f_pointer;
                inst->smpl.f_rep_pointer = (rep_off < smpl->data_len) ? (smpl->f_pointer + rep_off) : smpl->f_pointer;
                const u32 eff_start = (start_off < smpl->data_len) ? start_off : 0;
                if (eff_start + ((u32)inst->smpl.length << 1) > smpl->data_len) {
                    inst->smpl.length = (u16)((smpl->data_len - eff_start) >> 1);
                }
                const u32 eff_rep = (rep_off < smpl->data_len) ? rep_off : 0;
                if (eff_rep + ((u32)inst->smpl.rep_length << 1) > smpl->data_len) {
                    inst->smpl.rep_length = (u16)((smpl->data_len - eff_rep) >> 1);
                }
                inst->smpl.octave_slices = (smpl->octave_slices && inst->smpl_start == 0) ? 1 : 0;
            }
        }
    }

    for (i32 i = 0; i < 1024; i++) {
        if (player->part_list[i] == nullptr) {
            player->part_list[i] = (MlPart*)calloc(1, sizeof(MlPart));
        }
    }

    return true;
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
        compute_mix_length(player);
        player->double_buf = 0;
        memset(player->soft_mix_buf, 0, sizeof(player->soft_mix_buf));
    }

    for (i32 i = 0; i < player->chan_num; i++) {
        if (i == player->single_channel || player->single_channel == -1) {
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
        } else {
            player->channel_buf[i]->voice_off = 1;
        }
    }

    player->valid_single_channel = player->single_channel;
    player->single_channel = -1;

    player->loop_detected = false;
    player->loop_reported = false;
    player->loop_duration_samples = 0;
    player->total_samples_accum = 0;
    player->tick_accum = 0.0;
    player->tick_count = 0;
    player->read_pos = 0;
    player->write_pos = 0;
    seen_states_clear(player);

    player->int_mode = 1;
    player->play = false;
    play_tune(player);
    if (player->pattern == -1) {
        player->play = true;
    }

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

    player->part_list[1024] = (MlPart*)calloc(1, sizeof(MlPart));
    if (player->part_list[1024] == nullptr) {
        ml_destroy(player);
        return nullptr;
    }
    player->part_list[1024]->data[0].note = 0;
    player->part_list[1024]->data[1].note = 127;

    player->single_channel = -1;
    player->valid_single_channel = -1;
    player->pattern = -1;
    player->max_output_tick = ML_MAX_INTERNAL_TICK;
    player->rb_size = ML_MAX_INTERNAL_TICK * 3;
    player->ring_buf = (f32*)calloc((size_t)player->rb_size * 2, sizeof(f32));
    player->temp_buf = (f32*)calloc((size_t)ML_MAX_INTERNAL_TICK * 2, sizeof(f32));
    if (player->ring_buf == nullptr || player->temp_buf == nullptr) {
        ml_destroy(player);
        return nullptr;
    }

    ml_module_set_song_speed(player, 120);

    if (!load_mod(player, data, (u32)size)) {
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

    free_mod(player);
    free(player->part_list[1024]);
    player->part_list[1024] = nullptr;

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
    ml_module_set_output_rate(player, (i32)sample_rate);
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
    MlRenderResult result = { 0 };
    if (player == nullptr || stereo == nullptr || frames == 0) {
        return result;
    }

    memset(stereo, 0, (size_t)frames * 2 * sizeof(f32));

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
            player->write_pos = 0;
            p += (size_t)num * 2;
            remain -= num;
        }
        if (remain > 0) {
            memcpy(player->ring_buf + (size_t)player->write_pos * 2, p, (size_t)remain * 2 * sizeof(f32));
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

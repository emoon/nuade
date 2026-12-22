// SPDX-License-Identifier: MIT
// Musicline real-time waveform DSP effects (Phase, Mix, Transform, Filter, Resonance).

#include "musicline_internal.h"

void ml_inst_phase_play(MlPlayInst* pi, MlPlayer* player) {
    if (!pi->effects[MlInstEffect_Phase]) {
        return;
    }

    MlCounter* count = &pi->pha_data;
    const u16 len = (u16)(pi->ws_rep_length << 1);

    if ((pi->effects_par1 & (1 << ML_BIT_PHASE_STEP)) != 0) {
        if ((pi->effects_par1 & (1 << ML_BIT_PHASE_INIT)) == 0) {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
                ml_inst_counter(pi, player, count);
            }
        } else {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
            }
            ml_inst_counter(pi, player, count);
        }
    } else {
        count->save_counter = count->counter;
        ml_inst_counter(pi, player, count);
    }

    u16 cnt = count->save_counter;

    if ((pi->effects_par1 & (1 << ML_BIT_PHASE_STEP)) != 0) {
        if (count->delay != 0) {
            count->delay -= 1;
        } else {
            i32 counter = count->save_counter - (i8)pi->pha_spd;
            if (counter < 2) {
                counter = 2;
            } else if (counter > 512) {
                counter = 512;
            }
            count->save_counter = (u16)counter;
        }
    }

    u8* sizertab;
    const u8* sizerend;
    u16* sizeroff;

    if (len > 128) {
        cnt = (u16)((cnt + 1) >> 1);
        sizertab = ml_sizer_table_256;
        sizerend = sizertab + sizeof(ml_sizer_table_256);
        sizeroff = ml_sizer_offset_256;
    } else if (len > 64) {
        cnt = (u16)((cnt + 3) >> 2);
        sizertab = ml_sizer_table_128;
        sizerend = sizertab + sizeof(ml_sizer_table_128);
        sizeroff = ml_sizer_offset_128;
    } else if (len > 32) {
        cnt = (u16)((cnt + 7) >> 3);
        sizertab = ml_sizer_table_64;
        sizerend = sizertab + sizeof(ml_sizer_table_64);
        sizeroff = ml_sizer_offset_64;
    } else if (len > 16) {
        cnt = (u16)((cnt + 15) >> 4);
        sizertab = ml_sizer_table_32;
        sizerend = sizertab + sizeof(ml_sizer_table_32);
        sizeroff = ml_sizer_offset_32;
    } else {
        cnt = (u16)((cnt + 31) >> 5);
        sizertab = ml_sizer_table_16;
        sizerend = sizertab + sizeof(ml_sizer_table_16);
        sizeroff = ml_sizer_offset_16;
    }

    f32* ssamp = pi->ws_rep_pointer;
    f32* dsamp = pi->pha_wave_buffer;
    pi->ws_rep_pointer = dsamp;
    if (!player->play) {
        return;
    }

    if (pi->effects[MlInstEffect_Loop] || pi->wave_or_sample != 0) {
        pi->ws_pointer = dsamp;
    }

    if ((player->play_bits & (1 << 1)) != 0) {
        return;
    }

    if (cnt >= len || cnt == 0) {
        for (i32 i = 0; i < len; i++) {
            dsamp[i] = ssamp[i];
        }
        return;
    }

    sizertab += sizeroff[cnt - 1];
    const i32 remaining = len - cnt;
    const i32 sizer_avail = (i32)(sizerend - sizertab);
    const bool do_fill = (pi->effects_par1 & (1 << ML_BIT_PHASE_FILL)) != 0;

    switch (pi->pha_type) {
        default: { // Phase_Quick
            u8 idx = 0;
            i32 i;
            for (i = 0; i < cnt; i++) {
                idx = *sizertab++;
                dsamp[i] = ssamp[idx];
            }
            if (!do_fill) {
                if (remaining > 0) {
                    const f32 last_val = ssamp[idx];
                    for (; i < len; i++) {
                        dsamp[i] = last_val;
                    }
                }
            } else if (remaining > 0) {
                for (; i < len; i++) {
                    dsamp[i] = dsamp[i - cnt];
                }
            }
            break;
        }
        case 1: { // Phase_High
            const u8* sizer_start = sizertab;
            u8 idx = 0;
            i32 seq_pos = 0;
            i32 i;
            for (i = 0; i < cnt; i++) {
                idx = *sizertab++;
                dsamp[i] = (3.0f * ssamp[idx] + ssamp[seq_pos]) * 0.25f;
                seq_pos++;
            }
            if (!do_fill) {
                if (remaining > 0) {
                    const f32 last_phase = ssamp[idx];
                    for (; i < len; i++) {
                        dsamp[i] = (3.0f * last_phase + ssamp[seq_pos]) * 0.25f;
                        seq_pos++;
                    }
                }
            } else if (remaining > 0) {
                for (i32 k = 0; i < len; i++, k++) {
                    idx = sizer_start[k < sizer_avail ? k : sizer_avail - 1];
                    dsamp[i] = (3.0f * ssamp[idx] + ssamp[seq_pos]) * 0.25f;
                    seq_pos++;
                }
            }
            break;
        }
        case 2: { // Phase_Med
            const u8* sizer_start = sizertab;
            u8 idx = 0;
            i32 seq_pos = 0;
            i32 i;
            for (i = 0; i < cnt; i++) {
                idx = *sizertab++;
                dsamp[i] = (ssamp[idx] + ssamp[seq_pos]) * 0.5f;
                seq_pos++;
            }
            if (!do_fill) {
                if (remaining > 0) {
                    const f32 last_phase = ssamp[idx];
                    for (; i < len; i++) {
                        dsamp[i] = (last_phase + ssamp[seq_pos]) * 0.5f;
                        seq_pos++;
                    }
                }
            } else if (remaining > 0) {
                i32 sizer_j = 0;
                for (; i < len; i++) {
                    idx = sizer_start[sizer_j];
                    dsamp[i] = (ssamp[idx] + ssamp[seq_pos]) * 0.5f;
                    seq_pos++;
                    sizer_j++;
                    if (sizer_j >= cnt) {
                        sizer_j = 0;
                    }
                }
            }
            break;
        }
        case 3: { // Phase_Low
            const u8* sizer_start = sizertab;
            u8 idx = 0;
            i32 seq_pos = 0;
            i32 i;
            for (i = 0; i < cnt; i++) {
                idx = *sizertab++;
                dsamp[i] = (ssamp[idx] + 3.0f * ssamp[seq_pos]) * 0.25f;
                seq_pos++;
            }
            if (!do_fill) {
                if (remaining > 0) {
                    const f32 last_phase = ssamp[idx];
                    for (; i < len; i++) {
                        dsamp[i] = (last_phase + 3.0f * ssamp[seq_pos]) * 0.25f;
                        seq_pos++;
                    }
                }
            } else if (remaining > 0) {
                for (i32 k = 0; i < len; i++, k++) {
                    idx = sizer_start[k < sizer_avail ? k : sizer_avail - 1];
                    dsamp[i] = (ssamp[idx] + 3.0f * ssamp[seq_pos]) * 0.25f;
                    seq_pos++;
                }
            }
            break;
        }
    }
}

void ml_inst_mix_play(MlPlayInst* pi, MlPlayer* player) {
    if (!pi->effects[MlInstEffect_Mix]) {
        return;
    }

    MlCounter* count = &pi->mix_data;
    const u16 len = (u16)(pi->ws_rep_length << 1);
    const bool oneway = (pi->effects_par2 & (1 << ML_BIT_MIX_COUNTER)) != 0;

    if ((pi->effects_par2 & (1 << ML_BIT_MIX_STEP)) != 0) {
        if ((pi->effects_par2 & (1 << ML_BIT_MIX_INIT)) == 0) {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
                if (oneway) {
                    ml_inst_one_way_counter(pi, player, count);
                } else {
                    ml_inst_counter(pi, player, count);
                }
            }
        } else {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
            }
            if (oneway) {
                ml_inst_one_way_counter(pi, player, count);
            } else {
                ml_inst_counter(pi, player, count);
            }
        }
    } else {
        count->save_counter = count->counter;
        if (oneway) {
            ml_inst_one_way_counter(pi, player, count);
        } else {
            ml_inst_counter(pi, player, count);
        }
    }

    u16 cnt = count->save_counter;

    if ((pi->effects_par2 & (1 << ML_BIT_MIX_STEP)) != 0) {
        if (count->delay != 0) {
            count->delay -= 1;
        } else {
            i32 counter = count->save_counter + (i8)pi->mix_spd;
            if (counter < 0) {
                counter = 0;
            } else if (counter > 510) {
                counter = 510;
            }
            count->save_counter = (u16)counter;
        }
    }

    u16 off;
    if (len > 128) {
        cnt >>= 1;
        off = 0;
    } else if (len > 64) {
        cnt >>= 2;
        off = 256;
    } else if (len > 32) {
        cnt >>= 3;
        off = 256 + 128;
    } else if (len > 16) {
        cnt >>= 4;
        off = 256 + 128 + 64;
    } else {
        cnt >>= 5;
        off = 256 + 128 + 64 + 32;
    }

    f32* ssamp1 = pi->ws_rep_pointer;
    f32* ssamp2 = pi->mix_wave_buffer;

    if ((pi->effects_par2 & (1 << ML_BIT_MIX_BUFF)) == 0) {
        ssamp2 = ssamp1;
        if (pi->mix_wave_num != 0) {
            MlSmpl* smpl = player->smpl_list[pi->mix_wave_num];
            if (smpl != nullptr && smpl->f_rep_pointer != nullptr) {
                ssamp2 = smpl->f_rep_pointer + off;
            }
        }
    }

    f32* dsamp = pi->mix_wave_buffer;
    pi->ws_rep_pointer = dsamp;

    if (pi->wave_or_sample != 0) {
        pi->ws_pointer = dsamp;
    }
    if (!player->play) {
        return;
    }

    if ((player->play_bits & (1 << 1)) == 0) {
        const f32 scale = (pi->mix_res_fil_boost & (1 << 2)) ? 1.0f : 0.5f;

        for (i32 i = 0; i < (len - cnt); i++) {
            dsamp[i] = ml_wrap_asm_byte((ssamp1[i] + ssamp2[cnt + i]) * scale);
        }
        if (cnt != 0) {
            for (i32 i = 0; i < cnt; i++) {
                const i32 idx = (len - cnt) + i;
                dsamp[idx] = ml_wrap_asm_byte((ssamp1[idx] + ssamp2[i]) * scale);
            }
        }
    }
}

void ml_inst_transform_play(MlPlayInst* pi, MlPlayer* player) {
    if (!pi->effects[MlInstEffect_Transform]) {
        return;
    }

    MlCounter* count = &pi->tra_data;
    const u16 len = (u16)(pi->ws_rep_length << 1);

    u16 off;
    if (len == 256) {
        off = 0;
    } else if (len == 128) {
        off = 256;
    } else if (len == 64) {
        off = 256 + 128;
    } else if (len == 32) {
        off = 256 + 128 + 64;
    } else {
        off = 256 + 128 + 64 + 32;
    }

    if ((pi->effects_par1 & (1 << ML_BIT_TRANSFORM_STEP)) != 0) {
        if ((pi->effects_par1 & (1 << ML_BIT_TRANSFORM_INIT)) == 0) {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
                ml_inst_counter(pi, player, count);
            }
        } else {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
            }
            ml_inst_counter(pi, player, count);
        }
    } else {
        count->save_counter = count->counter;
        ml_inst_counter(pi, player, count);
    }

    u16 cnt = count->save_counter;

    if ((pi->effects_par1 & (1 << ML_BIT_TRANSFORM_STEP)) != 0) {
        if (count->delay != 0) {
            count->delay -= 1;
        } else {
            i32 counter = count->save_counter + (i8)pi->tra_spd;
            if (counter < 0) {
                counter = 0;
            } else if (counter > 510) {
                counter = 510;
            }
            count->save_counter = (u16)counter;
        }
    }

    cnt >>= 1;
    u16 tra = 0;
    for (i32 i = 0; i < 5; i++) {
        if (cnt <= 256) {
            break;
        }
        cnt = (u16)(cnt - 256);
        tra += 1;
    }

    if (tra >= 5 || pi->tra_ws_ptrs[tra] == 0) {
        return;
    }

    f32* ssamp1 = pi->ws_rep_pointer;
    if (tra != 0) {
        MlSmpl* smpl1 = player->smpl_list[pi->tra_ws_ptrs[tra]];
        if (smpl1 == nullptr || smpl1->f_rep_pointer == nullptr) {
            return;
        }
        ssamp1 = smpl1->f_rep_pointer + off;
    }
    if (!player->play) {
        return;
    }

    if (pi->tra_ws_ptrs[tra + 1] == 0) {
        return;
    }

    MlSmpl* smpl2 = player->smpl_list[pi->tra_ws_ptrs[tra + 1]];
    if (smpl2 == nullptr || smpl2->f_rep_pointer == nullptr) {
        return;
    }
    f32* ssamp2 = smpl2->f_rep_pointer + off;
    f32* dsamp = pi->tra_wave_buffer;

    if ((player->play_bits & (1 << 1)) == 0) {
        const f32 t = (f32)cnt / 256.0f;
        for (i32 i = 0; i < len; i++) {
            dsamp[i] = ssamp1[i] + (ssamp2[i] - ssamp1[i]) * t;
        }
    }

    pi->ws_rep_pointer = dsamp;
    if (pi->effects[MlInstEffect_Loop] || pi->wave_or_sample != 0) {
        pi->ws_pointer = dsamp;
    }
}

void ml_inst_filter_play(MlPlayInst* pi, MlPlayer* player) {
    if (!pi->effects[MlInstEffect_Filter]) {
        return;
    }

    MlCounter* count = &pi->fil_data;

    if ((pi->effects_par1 & (1 << ML_BIT_FILTER_STEP)) != 0) {
        if ((pi->effects_par1 & (1 << ML_BIT_FILTER_INIT)) == 0) {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
                ml_inst_counter(pi, player, count);
            }
        } else {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
            }
            ml_inst_counter(pi, player, count);
        }
    } else {
        count->save_counter = count->counter;
        ml_inst_counter(pi, player, count);
    }

    u16 cnt = count->save_counter;

    if ((pi->effects_par1 & (1 << ML_BIT_FILTER_STEP)) != 0) {
        if (count->delay != 0) {
            count->delay -= 1;
        } else {
            i32 counter = count->save_counter + (i8)pi->fil_spd;
            if (counter < 0) {
                counter = 0;
            } else if (counter > 510) {
                counter = 510;
            }
            count->save_counter = (u16)counter;
        }
    }

    f32* ssamp = pi->ws_rep_pointer;
    f32* dsamp = pi->fil_wave_buffer;
    pi->ws_rep_pointer = dsamp;

    if (pi->effects[MlInstEffect_Loop] || pi->wave_or_sample != 0) {
        pi->ws_pointer = dsamp;
    }
    if (!player->play) {
        return;
    }
    if ((player->play_bits & (1 << 1)) != 0) {
        return;
    }

    const i32 len = pi->ws_rep_length << 1;

    if (pi->fil_type != 0) {
        // Resonance filter
        f32 oldsmp_f;
        if (pi->fil_last_init != 0) {
            pi->fil_last_init = 0;
            oldsmp_f = ssamp[len - 1] * 0.5f;
        } else {
            oldsmp_f = pi->fil_last_sample;
        }

        f32 fil_f = 0.0f;
        cnt &= 0xfffeu;
        const u16 coeff = ml_res_filter_list[cnt >> 1];
        const f32 coeff_f = (f32)coeff / 32768.0f;

        const u16 d2_u = (u16)(0x8000u - coeff);
        const u32 d2_32 = (u32)d2_u * 0xe666u;
        const f32 damp_f = (f32)(i16)(d2_32 >> 16) * 2.0f / 65536.0f;

        const f32 scale = (pi->mix_res_fil_boost & 1) ? 2.0f : 1.0f;

        for (i32 i = 0; i < len; i++) {
            const f32 input_f = ssamp[i] * 0.5f;
            const f32 diff = ml_wrap_asm_word(input_f - oldsmp_f);
            fil_f = ml_wrap_asm_word(fil_f + diff * coeff_f);
            oldsmp_f = ml_wrap_asm_word(oldsmp_f + fil_f);
            dsamp[i] = ml_wrap_asm_byte(oldsmp_f * scale);
            fil_f *= damp_f;
        }

        pi->fil_last_sample = ml_save_asm_byte_state(oldsmp_f * scale);
    } else {
        // Normal filter
        f32 oldsmp_f;
        if (pi->fil_last_init != 0) {
            pi->fil_last_init = 0;
            oldsmp_f = ssamp[len - 1];
        } else {
            oldsmp_f = pi->fil_last_sample;
        }

        f32 fil_f = 0.0f;
        cnt &= 0xfffeu;
        const u16 coeff = ml_filter_list[cnt >> 1];
        const f32 coeff_f = (f32)coeff / 32768.0f;

        const i16 d2_s = (i16)(0x8000u - coeff);
        const i32 d2_32 = (i32)d2_s * (i32)(i16)0xf000;
        const f32 damp_f = (f32)(i16)(d2_32 >> 16) * 2.0f / 65536.0f;

        const f32 scale = (pi->mix_res_fil_boost & 1) ? 2.0f : 1.0f;

        for (i32 i = 0; i < len; i++) {
            const f32 input_f = ssamp[i];
            const f32 diff = ml_wrap_asm_word(input_f - oldsmp_f);
            fil_f = ml_wrap_asm_word(fil_f + diff * coeff_f);
            oldsmp_f = ml_wrap_asm_word(oldsmp_f + fil_f);
            dsamp[i] = ml_wrap_asm_byte(oldsmp_f * scale);
            fil_f *= damp_f;
        }

        pi->fil_last_sample = ml_save_asm_byte_state(oldsmp_f * scale);
    }
}

void ml_inst_resonance_play(MlPlayInst* pi, MlPlayer* player) {
    if (!pi->effects[MlInstEffect_Resonance]) {
        return;
    }

    MlCounter* count = &pi->res_data;

    if ((pi->effects_par2 & (1 << ML_BIT_RESONANCE_STEP)) != 0) {
        if ((pi->effects_par2 & (1 << ML_BIT_RESONANCE_INIT)) == 0) {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
                ml_inst_counter(pi, player, count);
            }
        } else {
            if (pi->part_note != 0) {
                count->save_counter = count->counter;
            }
            ml_inst_counter(pi, player, count);
        }
    } else {
        count->save_counter = count->counter;
        ml_inst_counter(pi, player, count);
    }

    u32 cnt = count->save_counter;

    if ((pi->effects_par2 & (1 << ML_BIT_RESONANCE_STEP)) != 0) {
        if (count->delay != 0) {
            count->delay -= 1;
        } else {
            i32 counter = count->save_counter + (i8)pi->res_spd;
            if (counter < 0) {
                counter = 0;
            } else if (counter > 510) {
                counter = 510;
            }
            count->save_counter = (u16)counter;
        }
    }

    f32* ssamp = pi->ws_rep_pointer;
    f32* dsamp = pi->res_wave_buffer;
    pi->ws_rep_pointer = dsamp;

    if (pi->effects[MlInstEffect_Loop] || pi->wave_or_sample != 0) {
        pi->ws_pointer = dsamp;
    }
    if (!player->play) {
        return;
    }
    if ((player->play_bits & (1 << 1)) != 0) {
        return;
    }

    const u16 len = (u16)(pi->ws_rep_length << 1);

    f32 oldsmp_f;
    if (pi->res_last_init != 0) {
        pi->res_last_init = 0;
        oldsmp_f = ssamp[len - 1] * 0.25f;
    } else {
        oldsmp_f = pi->res_last_sample;
    }

    f32 fil_f = 0.0f;
    cnt >>= 1;

    const f32 res_f = (f32)ml_resonance_list[cnt];
    const u32 amp_temp = (u32)(32768u - ml_res_amp_list[pi->res_amp]) * 0xe666u;
    const f32 amp_f = (f32)(i16)(amp_temp >> 16) * 2.0f / 65536.0f;
    const f32 scale = (pi->mix_res_fil_boost & (1 << 1)) ? 2.0f : 1.0f;

    for (i32 i = 0; i < len; i++) {
        const f32 input_f = ssamp[i] * 0.25f;
        const f32 diff = ml_wrap_asm_word(input_f - oldsmp_f);
        const f32 dividend = diff * 128.0f;
        const f32 quotient = dividend / res_f;
        const f32 term = ml_fits_asm_word(quotient) ? quotient : ml_wrap_asm_word(dividend);

        fil_f = ml_wrap_asm_word(fil_f + term);
        oldsmp_f = ml_wrap_asm_word(oldsmp_f + fil_f);
        dsamp[i] = ml_wrap_asm_byte(oldsmp_f * scale);
        fil_f *= amp_f;
    }

    pi->reso_sinus = 0.0f;
    pi->res_last_sample = ml_save_asm_byte_state(oldsmp_f * scale);
}

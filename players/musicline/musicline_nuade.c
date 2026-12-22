// SPDX-License-Identifier: MIT
// Musicline Editor as a nuade self-rendering player.

#include <nuade/player.h>

#include "nuade_base.h"
#include <nuade/players/musicline.h>
#include <stdio.h>

static NuadeProbe musicline_probe(const uint8_t* data, size_t size, const char* filename) {
    (void)filename;
    return ml_probe(data, size) ? NuadeProbe_Supported : NuadeProbe_Unsupported;
}

static NuadePlayerOpenResult musicline_open(const NuadeSongSource* source) {
    NuadePlayerOpenResult result = { 0 };
    MlPlayer* player = ml_create(source->data, source->size);
    if (player == nullptr) {
        result.error.status = NuadeStatus_InvalidData;
        snprintf(result.error.message, sizeof(result.error.message), "not a valid Musicline module");
        return result;
    }
    ml_set_hq_mode(player, source->hq_mode);
    result.user_data = player;
    result.info = (NuadeSongInfo) {
        .voice_count = ml_voice_count(player),
        .subsong_count = ml_subsong_count(player),
        .default_subsong = 0,
        .timebase_hz = 0,
    };
    return result;
}

static void musicline_close(void* user_data) {
    ml_destroy((MlPlayer*)user_data);
}

static bool musicline_start(void* user_data, uint32_t subsong, uint32_t sample_rate, NuadeVoices* voices) {
    (void)voices;
    return ml_start((MlPlayer*)user_data, subsong, sample_rate);
}

static NuadeRenderResult musicline_render_raw(void* user_data, float* stereo, float* const* voices, uint32_t frames) {
    (void)voices;
    const MlRenderResult r = ml_render((MlPlayer*)user_data, stereo, frames);
    uint32_t flags = NuadeRenderFlags_None;
    if (r.looped) {
        flags |= NuadeRenderFlags_Looped;
    }
    if (r.ended) {
        flags |= NuadeRenderFlags_Ended;
    }
    return (NuadeRenderResult) { .frames = r.frames, .flags = flags };
}

static void musicline_metadata(void* user_data, const NuadeMetadataSink* sink) {
    const MlPlayer* player = (const MlPlayer*)user_data;
    sink->set_tag(sink->ctx, NUADE_META_FORMAT, "Musicline Editor");
    const char* title = ml_info_title(player);
    if (title != nullptr && title[0] != '\0') {
        sink->set_tag(sink->ctx, NUADE_META_TITLE, title);
    }
    const char* author = ml_info_author(player);
    if (author != nullptr && author[0] != '\0') {
        sink->set_tag(sink->ctx, NUADE_META_ARTIST, author);
    }
}

static bool musicline_set_hq_mode(void* user_data, bool enabled) {
    ml_set_hq_mode((MlPlayer*)user_data, enabled);
    return true;
}

const NuadePlayer nuade_player_musicline = {
    .api_version = NUADE_PLAYER_API_VERSION,
    .id = "musicline",
    .name = "Musicline Editor",
    .version = "1",
    .extensions = "ml",
    .probe = musicline_probe,
    .open = musicline_open,
    .close = musicline_close,
    .start = musicline_start,
    .render_raw = musicline_render_raw,
    .metadata = musicline_metadata,
    .set_hq_mode = musicline_set_hq_mode,
};

MlPlayer* ml_from_nuade(NuadeSong* song) {
    if (nuade_player(song) != &nuade_player_musicline) {
        return nullptr;
    }
    return (MlPlayer*)nuade_player_data(song);
}

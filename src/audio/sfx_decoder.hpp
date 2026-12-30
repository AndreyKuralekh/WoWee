#pragma once

// miniaudio enables its Vorbis backend when these declarations precede it.
// The implementation is compiled once as C, outside the C++ precompiled header.
#define STB_VORBIS_HEADER_ONLY
#include "../../extern/stb_vorbis.c"
#undef STB_VORBIS_HEADER_ONLY
#include "../../extern/miniaudio.h"

#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>

namespace wowee::audio {
inline bool isOggClip(const std::vector<uint8_t>& data) {
    return data.size()>=4 && std::memcmp(data.data(),"OggS",4)==0;
}

inline ma_result openSfxDecoder(const std::vector<uint8_t>& data, ma_decoder& decoder) {
    auto config=ma_decoder_config_init_default();
    if (isOggClip(data)) {
        static const bool enabled=[] {
            const auto* value=std::getenv("WOWEE_VORBIS_SFX");
            return !value || std::strcmp(value,"0")!=0;
        }();
        if (!enabled) return MA_INVALID_FILE;
        // Skip MP3 probing for Ogg. Unsupported codecs must still fail.
        config.encodingFormat=ma_encoding_format_vorbis;
    }
    return ma_decoder_init_memory(data.data(),data.size(),&config,&decoder);
}
} // namespace wowee::audio

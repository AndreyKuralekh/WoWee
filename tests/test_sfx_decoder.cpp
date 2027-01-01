// Standalone CPU-only regression. Supply local Ogg Vorbis effects as arguments.
// Build with TEST_LEGACY_SFX to reproduce the old miniaudio configuration.
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DEVICE_IO
#define MA_NO_ENGINE
#ifdef TEST_LEGACY_SFX
#include "../extern/miniaudio.h"
#else
#include "../src/audio/sfx_decoder.hpp"
#endif
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>
#include <cmath>
#include <algorithm>

static void check(const std::vector<unsigned char>& bytes, bool ogg, bool valid) {
    ma_decoder decoder;
#ifdef TEST_LEGACY_SFX
    auto cfg=ma_decoder_config_init_default();
    const auto rc=ma_decoder_init_memory(bytes.data(),bytes.size(),&cfg,&decoder);
    if (ogg && valid) {
        std::cout<<bytes.size()<<" bytes, legacy result "<<rc<<"\n";
        assert(rc==MA_INVALID_FILE);
        return;
    }
#else
    const auto rc=wowee::audio::openSfxDecoder(bytes,decoder);
#endif
    if (!valid) {
        assert(rc!=MA_SUCCESS);
        return;
    }
    assert(rc==MA_SUCCESS);
    ma_uint64 frames=0, read=0;
    assert(ma_decoder_get_length_in_pcm_frames(&decoder,&frames)==MA_SUCCESS);
    assert(frames>0 && frames<=60ULL*decoder.outputSampleRate);
    if (ogg) {
        // Check against the identification header and final granule position.
        constexpr char magic[]={'O','g','g','S'};
        const auto end=std::find_end(bytes.begin(),bytes.end(),std::begin(magic),std::end(magic));
        assert(bytes.size()>=44 && bytes.end()-end>=14);
        ma_uint64 granule=0;
        for (int i=7;i>=0;--i) granule=granule*256+end[6+i];
        ma_uint32 rate=0;
        for (int i=3;i>=0;--i) rate=rate*256+bytes[40+i];
        assert(frames==granule && decoder.outputChannels==bytes[39] && decoder.outputSampleRate==rate);
    } else {
        assert(frames==4 && decoder.outputSampleRate==8000 && decoder.outputChannels==1);
    }
    std::vector<unsigned char> pcm(frames*ma_get_bytes_per_frame(decoder.outputFormat,decoder.outputChannels));
    assert(ma_decoder_read_pcm_frames(&decoder,pcm.data(),frames,&read)==MA_SUCCESS && read==frames);
    assert(std::any_of(pcm.begin(),pcm.end(),[](unsigned char x){return x!=0;}));
    std::cout<<bytes.size()<<" bytes, "<<read<<" frames, "<<decoder.outputSampleRate<<" Hz, "<<decoder.outputChannels<<" ch\n";
    ma_decoder_uninit(&decoder);
}

int main(int argc,char** argv) {
    check({'R','I','F','F',44,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,
           1,0,1,0,64,31,0,0,128,62,0,0,2,0,16,0,'d','a','t','a',8,0,0,0,
           0,0,1,0,255,255,0,0},false,true);
    check({'O','g','g','S',0,2},true,false);
    for(int i=1;i<argc;++i) {
        std::ifstream f(argv[i],std::ios::binary);
        assert(f);
        std::vector<unsigned char> bytes(std::istreambuf_iterator<char>(f),{});
        check(bytes,true,true);
    }
}

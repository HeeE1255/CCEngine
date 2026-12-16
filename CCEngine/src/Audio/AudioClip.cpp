#include "Audio/AudioClip.h"
#include <array>
#include <cmath>
#include <new>

#pragma warning(push, 0)
#define STB_VORBIS_HEADER_ONLY
#include "../../vendor/audio-codecs/stb_vorbis.inc"
#define MA_NO_DEVICE_IO
#define MA_NO_ENGINE
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MINIAUDIO_IMPLEMENTATION
#include "../../vendor/audio-codecs/miniaudio.h"
#undef STB_VORBIS_HEADER_ONLY
#include "../../vendor/audio-codecs/stb_vorbis.inc"
#pragma warning(pop)

namespace CCEngine
{
    bool DecodeAudioClip(const std::filesystem::path& path, AudioClipData& out, std::string& error)
    {
        error.clear();
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec)
        { error = "Audio file is missing or inaccessible"; return false; }
        // 내장 디코더로 OS 코덱 의존성을 없앤다. 스테레오 변환으로 포맷별 채널 순서도 통일한다.
        ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 2, 0);
        ma_decoder decoder{};
        ma_result result = ma_decoder_init_file_w(path.c_str(), &config, &decoder);
        if (result != MA_SUCCESS)
        { error = std::string("Audio decoder initialization failed: ") + ma_result_description(result); return false; }
        struct Cleanup { ma_decoder* Value; ~Cleanup() { ma_decoder_uninit(Value); } } cleanup{ &decoder };
        AudioClipData decoded;
        ma_format format;
        result = ma_decoder_get_data_format(&decoder, &format, &decoded.Channels, &decoded.SampleRate, nullptr, 0);
        if (result != MA_SUCCESS || format != ma_format_f32 || decoded.Channels != 2
            || decoded.SampleRate < 1000 || decoded.SampleRate > 200000)
        { error = "Unsupported decoded audio format"; return false; }
        decoded.ChannelMask = 3;
        constexpr size_t MaxSamples = 256u * 1024u * 1024u / sizeof(float);
        std::array<float, 8192> block;
        try
        {
            for (;;)
            {
                ma_uint64 frames = 0;
                result = ma_decoder_read_pcm_frames(&decoder, block.data(), block.size() / 2, &frames);
                if (result != MA_SUCCESS && result != MA_AT_END)
                { error = std::string("Audio decode failed: ") + ma_result_description(result); return false; }
                const size_t samples = static_cast<size_t>(frames) * 2;
                if (samples > block.size() || samples > MaxSamples - decoded.Samples.size())
                { error = "Decoded audio exceeds 256 MiB limit"; return false; }
                for (size_t i = 0; i < samples; ++i)
                    if (!std::isfinite(block[i])) { error = "Non-finite PCM sample"; return false; }
                decoded.Samples.insert(decoded.Samples.end(), block.begin(), block.begin() + samples);
                if (result == MA_AT_END) break;
                if (!frames) { error = "Audio decoder made no progress"; return false; }
            }
        }
        catch (const std::bad_alloc&) { error = "Insufficient memory to decode audio"; return false; }
        if (decoded.Samples.empty()) { error = "Audio stream has no samples"; return false; }
        out = std::move(decoded);
        return true;
    }
}

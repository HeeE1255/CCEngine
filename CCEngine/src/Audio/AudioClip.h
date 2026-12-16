#pragma once
#include "Core.h"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace CCEngine
{
    struct AudioClipData
    {
        uint32_t SampleRate = 0;
        uint32_t Channels = 0;
        uint32_t ChannelMask = 0;
        std::vector<float> Samples;
    };

    // 성공할 때만 out을 교체한다. 실패한 로드가 현재 재생 중인 음원을 손상시키지 않는다.
    CC_API bool DecodeAudioClip(const std::filesystem::path& path, AudioClipData& out, std::string& error);
}

#pragma once
#include <memory>

namespace CCEngine
{
    class Scene;
    class AudioRuntime
    {
    public:
        AudioRuntime();
        ~AudioRuntime();
        AudioRuntime(const AudioRuntime&) = delete;
        AudioRuntime& operator=(const AudioRuntime&) = delete;
        void Update(Scene& scene, bool paused);
    private:
        struct Impl;
        std::unique_ptr<Impl> m_Impl;
    };
}

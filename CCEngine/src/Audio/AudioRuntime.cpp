#include "Audio/AudioRuntime.h"
#include "Audio/AudioClip.h"
#include "Scene/Scene.h"
#include "Scene/Entity.h"
#include "Scene/Components.h"
#include "Core/AssetDatabase.h"
#include "Core/PathContext.h"
#include "Core/ConsoleLog.h"
#include <Windows.h>
#include <xaudio2.h>
#include <ks.h>
#include <ksmedia.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <unordered_map>
#include <unordered_set>


namespace CCEngine
{
    struct AudioRuntime::Impl : IXAudio2EngineCallback
    {
        struct Voice
        {
            AudioClipData Clip;
            IXAudio2SourceVoice* Source = nullptr;
            std::filesystem::path Path;
            bool Loop = false, Paused = false;
            // XAudio2는 버퍼를 복사하지 않는다. 콜백/재생이 끝나도록 voice부터 파괴한 뒤 PCM을 해제한다.
            ~Voice() { if (Source) Source->DestroyVoice(); }
        };
        HRESULT Com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HMODULE AudioModule = nullptr;
        using CreateEngine = HRESULT(WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
        CreateEngine Create = nullptr;
        Microsoft::WRL::ComPtr<IXAudio2> Engine;
        IXAudio2MasteringVoice* Master = nullptr;
        std::unordered_map<entt::entity, std::unique_ptr<Voice>> Voices;
        std::atomic<bool> DeviceFailed{ false };
        void STDMETHODCALLTYPE OnProcessingPassStart() override {}
        void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
        void STDMETHODCALLTYPE OnCriticalError(HRESULT) override { DeviceFailed.store(true); }
        void ResetDevice()
        {
            Voices.clear();
            if (Engine) Engine->UnregisterForCallbacks(this);
            if (Master) Master->DestroyVoice();
            Master = nullptr;
            Engine.Reset();
            // 마지막 voice와 엔진을 해제하기 전에 DLL을 내리면 오디오 스레드가 해제된 코드를 실행한다.
            if (AudioModule) FreeLibrary(AudioModule);
            AudioModule = nullptr;
            Create = nullptr;
        }
        ~Impl()
        {
            ResetDevice();
            if (SUCCEEDED(Com)) CoUninitialize();
        }
        bool Initialize()
        {
            if (Master) return true;
            if (FAILED(Com) && Com != RPC_E_CHANGED_MODE) return false;
            AudioModule = LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!AudioModule) return false;
            Create = reinterpret_cast<CreateEngine>(GetProcAddress(AudioModule, "XAudio2Create"));
            if (!Create) { ResetDevice(); return false; }
            HRESULT hr = Create(Engine.GetAddressOf(), 0, XAUDIO2_DEFAULT_PROCESSOR);
            if (SUCCEEDED(hr)) hr = Engine->RegisterForCallbacks(this);
            if (SUCCEEDED(hr)) hr = Engine->CreateMasteringVoice(&Master);
            if (FAILED(hr)) { ResetDevice(); return false; }
            return true;
        }
    };
    AudioRuntime::AudioRuntime() : m_Impl(std::make_unique<Impl>()) {}
    AudioRuntime::~AudioRuntime() = default;

    void AudioRuntime::Update(Scene& scene, bool paused)
    {
        auto& runtime = *m_Impl;
        if (runtime.DeviceFailed.exchange(false))
        {
            runtime.ResetDevice();
            ConsoleLog::Error("Audio output device failed; playback stopped. Request Play again to reopen the device.");
        }
        std::unordered_set<entt::entity> retained;
        auto view = scene.GetRegistry().view<AudioComponent>();
        for (auto id : view)
        {
            auto& audio = view.get<AudioComponent>(id);
            retained.insert(id);
            auto fail = [&](const std::string& reason) {
                runtime.Voices.erase(id);
                audio.RuntimePlaying = false;
                ConsoleLog::Error("Audio entity " + std::to_string(static_cast<uint32_t>(id)) + ": " + reason);
            };
            if (!audio.Enabled || !scene.IsEntityActiveInHierarchy(Entity{ id, &scene }) || audio.RuntimeStopRequested)
            {
                runtime.Voices.erase(id);
                audio.RuntimePlaying = audio.RuntimePlayRequested = audio.RuntimeStopRequested = false;
                continue;
            }
            auto path = audio.AudioAssetGuid.empty() ? std::filesystem::path{} : AssetDatabase::GetPathFromGuid(audio.AudioAssetGuid);
            if (path.empty()) path = std::filesystem::path(audio.AudioPath);
            if (!path.empty()) path = PathContext::ResolveProject(path);
            auto found = runtime.Voices.find(id);
            bool restart = found != runtime.Voices.end() && (found->second->Path != path || found->second->Loop != audio.Loop);
            if (!paused && (audio.RuntimePlayRequested || restart))
            {
                // 같은 컴포넌트의 재요청은 겹쳐 재생하지 않고 처음부터 재시작한다.
                audio.RuntimePlayRequested = false;
                runtime.Voices.erase(id);
                audio.RuntimePlaying = false;
                auto voice = std::make_unique<Impl::Voice>();
                std::string error;
                if (!DecodeAudioClip(path, voice->Clip, error)) { fail(error); continue; }
                if (!runtime.Initialize()) { fail("Windows XAudio2 2.9 or an output device is unavailable; check Windows audio/device setup and request Play again"); continue; }
                WAVEFORMATEXTENSIBLE format{};
                format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
                format.Format.nChannels = static_cast<WORD>(voice->Clip.Channels);
                format.Format.nSamplesPerSec = voice->Clip.SampleRate;
                format.Format.wBitsPerSample = 32;
                format.Format.nBlockAlign = static_cast<WORD>(voice->Clip.Channels * sizeof(float));
                format.Format.nAvgBytesPerSec = format.Format.nSamplesPerSec * format.Format.nBlockAlign;
                format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
                format.Samples.wValidBitsPerSample = 32;
                format.dwChannelMask = voice->Clip.ChannelMask;
                format.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
                HRESULT hr = runtime.Engine->CreateSourceVoice(&voice->Source, &format.Format, 0, XAUDIO2_MAX_FREQ_RATIO);
                XAUDIO2_BUFFER buffer{};
                buffer.Flags = XAUDIO2_END_OF_STREAM;
                buffer.AudioBytes = static_cast<UINT32>(voice->Clip.Samples.size() * sizeof(float));
                buffer.pAudioData = reinterpret_cast<const BYTE*>(voice->Clip.Samples.data());
                buffer.LoopCount = audio.Loop ? XAUDIO2_LOOP_INFINITE : 0;
                if (SUCCEEDED(hr)) hr = voice->Source->SubmitSourceBuffer(&buffer);
                if (FAILED(hr)) { fail("voice creation/buffer submission failed: " + std::to_string(hr)); continue; }
                voice->Path = path;
                voice->Loop = audio.Loop;
                voice->Paused = true;
                runtime.Voices.emplace(id, std::move(voice));
            }
            found = runtime.Voices.find(id);
            if (found == runtime.Voices.end()) { audio.RuntimePlaying = false; continue; }
            auto& voice = *found->second;
            // 편집 값이 손상돼도 NaN/무한대가 장치 호출로 넘어가지 않게 제한한다.
            const float volume = std::isfinite(audio.Volume) ? std::clamp(audio.Volume, 0.0f, 1.0f) : 0.0f;
            const float pitch = std::isfinite(audio.Pitch) ? std::clamp(audio.Pitch, 0.01f, XAUDIO2_MAX_FREQ_RATIO) : 1.0f;
            HRESULT hr = voice.Source->SetVolume(volume);
            if (SUCCEEDED(hr)) hr = voice.Source->SetFrequencyRatio(pitch);
            if (SUCCEEDED(hr) && paused != voice.Paused)
                hr = paused ? voice.Source->Stop() : voice.Source->Start();
            if (FAILED(hr)) { fail("voice update failed: " + std::to_string(hr)); continue; }
            voice.Paused = paused;
            XAUDIO2_VOICE_STATE state{};
            voice.Source->GetState(&state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
            audio.RuntimePlaying = state.BuffersQueued != 0 && !paused;
            if (!state.BuffersQueued) runtime.Voices.erase(id);
        }
        // 엔티티 삭제뿐 아니라 Inspector에서 Audio만 제거한 경우에도 다음 프레임에 즉시 해제한다.
        for (auto it = runtime.Voices.begin(); it != runtime.Voices.end();)
            if (!retained.count(it->first)) it = runtime.Voices.erase(it); else ++it;
    }
}

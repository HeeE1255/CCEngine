#include "Core/GameKeyboardInput.h"
#include "Core/Window.h"
#include "Application.h"
#include <array>
#include <utility>
#include <Windows.h>

namespace CCEngine
{
    namespace
    {
        Window* s_Window = nullptr;
        void* s_NativeWindow = nullptr;
        std::function<bool()> s_AcceptsInput;
        std::array<bool, 256> s_Held{}, s_PendingDown{}, s_PendingUp{}, s_Down{}, s_Up{};

        void ReleaseAll()
        {
            for (size_t i = 0; i < s_Held.size(); ++i)
            {
                s_PendingUp[i] = s_PendingUp[i] || s_Held[i];
                s_Held[i] = false;
                s_PendingDown[i] = false;
                s_Down[i] = false;
            }
        }
    }

    void GameKeyboardInput::SetTarget(Window* window, std::function<bool()> acceptsInput)
    {
        void* native = window ? window->GetNativeWindow() : nullptr;
        if (native != s_NativeWindow)
            ReleaseAll();
        s_Window = window;
        s_NativeWindow = native;
        s_AcceptsInput = std::move(acceptsInput);
        if (!AcceptsInput())
            ReleaseAll();
    }

    bool GameKeyboardInput::AcceptsInput()
    {
        return s_NativeWindow && GetForegroundWindow() == s_NativeWindow
            && (!Application::Get() || Application::Get()->IsInputEnabledForWindow(s_Window))
            && (!s_AcceptsInput || s_AcceptsInput());
    }

    bool GameKeyboardInput::OnKey(void* nativeWindow, int key, bool pressed, bool repeat)
    {
        if (nativeWindow != s_NativeWindow || key < 8 || key >= 256)
            return false;
        if (!AcceptsInput())
        {
            ReleaseAll();
            return false;
        }
        if (pressed)
        {
            // 포커스를 얻기 전부터 누른 키의 자동 반복은 새 입력으로 취급하지 않는다.
            if (!repeat && !s_Held[key])
            {
                s_Held[key] = true;
                s_PendingDown[key] = true;
            }
        }
        else if (s_Held[key])
        {
            s_Held[key] = false;
            s_PendingUp[key] = true;
        }
        return true;
    }

    bool GameKeyboardInput::OnFocusLost(void* nativeWindow)
    {
        if (nativeWindow == s_NativeWindow)
        {
            ReleaseAll();
            s_Window = nullptr;
            s_NativeWindow = nullptr;
            s_AcceptsInput = {};
            return true;
        }
        return false;
    }

    void GameKeyboardInput::BeginFrame()
    {
        if (!AcceptsInput())
            ReleaseAll();
        // 두 렌더 프레임 사이에 눌렀다 떼어도 Down/Up을 각각 한 프레임 보존한다.
        // 조회할 때 소모하지 않으므로 모든 스크립트가 같은 프레임 값을 읽는다.
        s_Down = s_PendingDown;
        s_Up = s_PendingUp;
        s_PendingDown.fill(false);
        s_PendingUp.fill(false);
    }

    int GameKeyboardInput::Read(int key, int query)
    {
        if (key < 8 || key >= 256)
            return 0;
        if (query == 2) return s_Up[key] ? 1 : 0;
        if (!AcceptsInput()) return 0;
        if (query == 0) return s_Held[key] ? 1 : 0;
        if (query == 1) return s_Down[key] ? 1 : 0;
        return 0;
    }

    void GameKeyboardInput::Reset()
    {
        s_Window = nullptr;
        s_NativeWindow = nullptr;
        s_AcceptsInput = {};
        s_Held.fill(false);
        s_PendingDown.fill(false);
        s_PendingUp.fill(false);
        s_Down.fill(false);
        s_Up.fill(false);
    }
}

#pragma once
#include "Core.h"
#include <functional>

namespace CCEngine
{
    class Window;

    class CC_API GameKeyboardInput
    {
    public:
        static void SetTarget(Window* window, std::function<bool()> acceptsInput = {});
        static bool AcceptsInput();
        static bool OnKey(void* nativeWindow, int key, bool pressed, bool repeat);
        static bool OnFocusLost(void* nativeWindow);
        static void BeginFrame();
        static int Read(int key, int query);
        static void Reset();
    };
}

#pragma once

#include "Core.h"
#include <cstdint>
#include <string>

namespace CCEngine
{
    class Scene;
    struct ScriptComponent;
    struct ExternalAssetReferences;
    struct AnimatorIKTarget;

    enum class ScriptLifecycleEvent : int
    {
        Awake = 0,
        OnEnable,
        Start,
        FixedUpdate,
        Update,
        LateUpdate,
        OnDisable,
        OnDestroy
    };

    enum class ScriptPhysicsEvent : int
    {
        OnCollisionEnter2D = 0,
        OnCollisionStay2D,
        OnCollisionExit2D,
        OnTriggerEnter2D,
        OnTriggerStay2D,
        OnTriggerExit2D,
        OnCollisionEnter3D,
        OnCollisionStay3D,
        OnCollisionExit3D,
        OnTriggerEnter3D,
        OnTriggerStay3D,
        OnTriggerExit3D
    };

    class CC_API ScriptEngine
    {
    public:
        static bool Start(Scene* scene);
        static void Stop();
        static void Shutdown();
        static bool CreateInstance(uint32_t entityID, const ScriptComponent& script);
        static bool SetInstanceField(uint32_t entityID, const std::string& fieldName, const std::string& value);
        static void DestroyInstance(uint32_t entityID);
        static void InvokeLifecycle(uint32_t entityID, ScriptLifecycleEvent eventType, float deltaTime = 0.0f);
        static void InvokePhysicsEvent(uint32_t entityID, ScriptPhysicsEvent eventType, uint32_t otherEntityID);
        static void InvokeAnimationEvent(uint32_t entityID, const char* functionName, const char* stringArgument);
        static void InvokeAnimatorIK(uint32_t entityID, int layerIndex, AnimatorIKTarget* targets = nullptr);
        static void UpdateInstance(uint32_t entityID, float deltaTime);
        static bool IsRunning();
        static ExternalAssetReferences CollectAssetReferences();
    };
}

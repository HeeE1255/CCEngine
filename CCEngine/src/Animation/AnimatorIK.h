#pragma once
#include "Core.h"
#include "Animation/Animator.h"
#include <array>

namespace CCEngine
{
    struct ModelNode;
    struct AnimatorIKTarget
    {
        DirectX::XMFLOAT3 Position{};
        float Weight = 0.0f;
        DirectX::XMFLOAT4 Rotation{ 0, 0, 0, 1 };
        float RotationWeight = 0.0f;
    };
    using AnimatorIKTargets = std::array<AnimatorIKTarget, 4>;

    // 목표 좌표는 모델 로컬 공간이며, pose에는 각 본의 부모 기준 로컬 회전을 저장한다.
    CC_API bool SolveTwoBoneIK(const ModelNode& root, const std::array<std::string, 3>& chain,
        const AnimatorIKTarget& target, std::unordered_map<std::string, BonePose>& pose, std::string& error);
    CC_API bool SolveIKRotation(const ModelNode& root, const std::string& bone,
        const AnimatorIKTarget& target, std::unordered_map<std::string, BonePose>& pose, std::string& error);
}

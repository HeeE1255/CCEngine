#pragma once
#include "Physics/PhysicsWorld3D.h"
#include <array>

namespace CCEngine
{
    bool EvaluateConvexContact(const PhysicsWorld3D::BodyDesc& a, const PhysicsWorld3D::BodyDesc& b,
        DirectX::XMFLOAT3& normal, float& depth);
    bool EvaluateConvexTriangleContact(const PhysicsWorld3D::BodyDesc& body,
        const std::array<DirectX::XMFLOAT3, 3>& triangle, uint32_t meshEntity,
        DirectX::XMFLOAT3& normal, float& depth);
}

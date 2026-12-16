#pragma once

#include <DirectXMath.h>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace CCEngine
{
    class PhysicsWorld3D
    {
    public:
        enum class BodyType : uint8_t { Static = 0, Dynamic, Kinematic };
        enum class ShapeType : uint8_t { Box = 0, Sphere, Cylinder, MeshBounds };
        enum class EventPhase : uint8_t { Enter = 0, Stay, Exit };

        struct TriangleMeshGeometry
        {
            struct Node
            {
                DirectX::XMFLOAT3 Min{}, Max{};
                uint32_t First = 0, Count = 0, Left = 0, Right = 0;
            };
            std::vector<DirectX::XMFLOAT3> Positions;
            std::vector<uint32_t> Indices;
            std::vector<uint32_t> TriangleOrder;
            std::vector<uint32_t> SupportVertices;
            bool HasVolume = false;
            std::vector<Node> Nodes;
            DirectX::XMFLOAT3 BoundsMin{}, BoundsMax{};
            size_t StorageBytes() const { return Positions.capacity() * sizeof(DirectX::XMFLOAT3)
                + Indices.capacity() * sizeof(uint32_t) + TriangleOrder.capacity() * sizeof(uint32_t)
                + Nodes.capacity() * sizeof(Node) + SupportVertices.capacity() * sizeof(uint32_t); }
        };

        static std::shared_ptr<const TriangleMeshGeometry> BuildTriangleMeshGeometry(
            std::span<const DirectX::XMFLOAT3> positions, std::span<const uint32_t> indices, std::string& error);

        struct BodyDesc
        {
            uint32_t EntityID = 0;
            BodyType Type = BodyType::Static;
            ShapeType Shape = ShapeType::Box;
            // MeshBounds는 기존 enum 이름이다. 실제 접촉은 Convex support 또는 삼각형 BVH로 판정한다.
            std::shared_ptr<const TriangleMeshGeometry> MeshGeometry;
            bool MeshConvex = false;
            DirectX::XMFLOAT3 Position = { 0.0f, 0.0f, 0.0f };
            DirectX::XMFLOAT3 Rotation = { 0.0f, 0.0f, 0.0f };
            DirectX::XMFLOAT3 Scale = { 1.0f, 1.0f, 1.0f };
            DirectX::XMFLOAT3 Offset = { 0.0f, 0.0f, 0.0f };
            DirectX::XMFLOAT3 Size = { 1.0f, 1.0f, 1.0f };
            DirectX::XMFLOAT3 LinearVelocity = { 0.0f, 0.0f, 0.0f };
            DirectX::XMFLOAT3 AngularVelocity = { 0.0f, 0.0f, 0.0f };
            float Mass = 1.0f;
            float LinearDamping = 0.05f;
            float AngularDamping = 0.05f;
            float Friction = 0.5f;
            float Restitution = 0.0f;
            bool UseGravity = true;
            bool FixedRotation = false;
            bool IsTrigger = false;
        };

        struct BodyState
        {
            DirectX::XMFLOAT3 Scale = {1, 1, 1};
            bool Enabled = true;
            BodyType Type = BodyType::Static;
            DirectX::XMFLOAT3 Position = { 0.0f, 0.0f, 0.0f };
            DirectX::XMFLOAT3 Rotation = { 0.0f, 0.0f, 0.0f };
            DirectX::XMFLOAT3 LinearVelocity = { 0.0f, 0.0f, 0.0f };
            DirectX::XMFLOAT3 AngularVelocity = { 0.0f, 0.0f, 0.0f };
        };

        struct Event
        {
            uint32_t EntityA = 0;
            uint32_t EntityB = 0;
            EventPhase Phase = EventPhase::Enter;
            bool IsTrigger = false;
        };

        void Clear();
        bool AddBody(const BodyDesc& desc);
        void RemoveBody(uint32_t entityID);
        void SetKinematicTransform(uint32_t entityID, const DirectX::XMFLOAT3& position, const DirectX::XMFLOAT3& rotation, float deltaTime);
        bool SetBodyTransform(uint32_t entityID, const DirectX::XMFLOAT3& position, const DirectX::XMFLOAT3& rotation,
            const DirectX::XMFLOAT3& scale, float deltaTime);
        void SetBodyEnabled(uint32_t entityID, bool enabled);
        std::vector<uint32_t> GetBodyIDs() const;
        bool GetBodyState(uint32_t entityID, BodyState& state) const;
        void Step(float deltaTime);
        const std::vector<Event>& GetEvents() const { return m_Events; }

        void SetGravity(const DirectX::XMFLOAT3& gravity);
        const DirectX::XMFLOAT3& GetGravity() const { return m_Gravity; }

    private:
        struct Body : BodyDesc { bool Enabled = true; };
        struct AABB
        {
            DirectX::XMFLOAT3 Min;
            DirectX::XMFLOAT3 Max;
        };
        struct Contact
        {
            DirectX::XMFLOAT3 Normal = { 0.0f, 1.0f, 0.0f };
            float Penetration = 0.0f;
        };

        static uint64_t MakePairKey(uint32_t a, uint32_t b);
        static AABB ComputeBounds(const Body& body);
        static bool HasValidBounds(const Body& body);
        static bool TestContact(const Body& a, const Body& b, Contact& contact);
        static bool TestSphereMesh(const Body& sphere, const Body& mesh, Contact& contact);
        static bool TestBoxMesh(const Body& box, const Body& mesh, Contact& contact);
        static bool TestConvexMesh(const Body& shape, const Body& mesh, Contact& contact);
        static bool TestMeshPair(const Body& a, const Body& b, Contact& contact);
        static void ResolveContact(Body& a, Body& b, const Contact& contact);

        DirectX::XMFLOAT3 m_Gravity = { 0.0f, -9.81f, 0.0f };
        std::unordered_map<uint32_t, Body> m_Bodies;
        std::unordered_set<uint64_t> m_ActiveCollisionPairs;
        std::unordered_set<uint64_t> m_ActiveTriggerPairs;
        std::vector<Event> m_Events;
        std::vector<Event> m_RemovedEvents;
    };
}

#include "Physics/PhysicsWorld3D.h"
#include "Physics/ConvexContact.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <new>
#include <DirectXCollision.h>
#include <array>
#include <numeric>

namespace CCEngine
{
    namespace
    {
        using DirectX::XMFLOAT3;

        XMFLOAT3 Add(const XMFLOAT3& a, const XMFLOAT3& b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
        XMFLOAT3 Sub(const XMFLOAT3& a, const XMFLOAT3& b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
        XMFLOAT3 Mul(const XMFLOAT3& v, float s) { return { v.x * s, v.y * s, v.z * s }; }
        float Dot(const XMFLOAT3& a, const XMFLOAT3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
        float LengthSq(const XMFLOAT3& v) { return Dot(v, v); }
        bool Finite(const XMFLOAT3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
        bool ValidScale(const XMFLOAT3& v) { return Finite(v) && std::abs(v.x) >= 1e-6f && std::abs(v.y) >= 1e-6f && std::abs(v.z) >= 1e-6f; }

        bool ValidTriangle(const std::array<XMFLOAT3, 3>& triangle)
        {
            for (const auto& p : triangle) if (!Finite(p)) return false;
            const double x = double(triangle[1].x) - triangle[0].x;
            const double y = double(triangle[1].y) - triangle[0].y;
            const double z = double(triangle[1].z) - triangle[0].z;
            const double u = double(triangle[2].x) - triangle[0].x;
            const double v = double(triangle[2].y) - triangle[0].y;
            const double w = double(triangle[2].z) - triangle[0].z;
            const double nx = y*w-z*v, ny = z*u-x*w, nz = x*v-y*u;
            const double product = (x*x+y*y+z*z)*(u*u+v*v+w*w);
            return product > 0 && nx*nx+ny*ny+nz*nz > product*1e-12;
        }

        XMFLOAT3 Rotate(const XMFLOAT3& value, const XMFLOAT3& rotation)
        {
            DirectX::XMVECTOR vector = DirectX::XMLoadFloat3(&value);
            vector = DirectX::XMVector3TransformNormal(vector, DirectX::XMMatrixRotationRollPitchYaw(rotation.x, rotation.y, rotation.z));
            XMFLOAT3 result;
            DirectX::XMStoreFloat3(&result, vector);
            return result;
        }

        XMFLOAT3 BodyCenter(const PhysicsWorld3D::BodyDesc& body)
        {
            XMFLOAT3 scaledOffset = { body.Offset.x * body.Scale.x, body.Offset.y * body.Scale.y, body.Offset.z * body.Scale.z };
            return Add(body.Position, Rotate(scaledOffset, body.Rotation));
        }

        float SphereRadius(const PhysicsWorld3D::BodyDesc& body)
        {
            return body.Size.x * (std::max)({ std::abs(body.Scale.x), std::abs(body.Scale.y), std::abs(body.Scale.z) });
        }

        float InverseMass(const PhysicsWorld3D::BodyDesc& body)
        {
            return body.Type == PhysicsWorld3D::BodyType::Dynamic ? 1.0f / (std::max)(body.Mass, 0.001f) : 0.0f;
        }

        XMFLOAT3 RotatedExtents(const XMFLOAT3& half, const XMFLOAT3& rotation)
        {
            DirectX::XMMATRIX matrix = DirectX::XMMatrixRotationRollPitchYaw(rotation.x, rotation.y, rotation.z);
            DirectX::XMFLOAT4X4 m;
            DirectX::XMStoreFloat4x4(&m, matrix);
            return {
                std::abs(m._11) * half.x + std::abs(m._21) * half.y + std::abs(m._31) * half.z,
                std::abs(m._12) * half.x + std::abs(m._22) * half.y + std::abs(m._32) * half.z,
                std::abs(m._13) * half.x + std::abs(m._23) * half.y + std::abs(m._33) * half.z
            };
        }
    }

    std::shared_ptr<const PhysicsWorld3D::TriangleMeshGeometry> PhysicsWorld3D::BuildTriangleMeshGeometry(
        std::span<const XMFLOAT3> positions, std::span<const uint32_t> indices, std::string& error)
    {
        error.clear();
        const auto fail = [&](const std::string& message) -> std::shared_ptr<const TriangleMeshGeometry> {
            error = message;
            return {};
        };
        if (positions.empty() || indices.empty() || indices.size() % 3 != 0)
            return fail("MeshCollider requires indexed triangles");
        constexpr size_t maxBytes = 64u * 1024u * 1024u;
        if (positions.size() > maxBytes / sizeof(XMFLOAT3) || indices.size() > maxBytes / sizeof(uint32_t)
            || positions.size() * sizeof(XMFLOAT3) > maxBytes - indices.size() * sizeof(uint32_t))
            return fail("MeshCollider geometry exceeds the 64 MiB budget");
        const size_t triangles = indices.size() / 3;
        const size_t dataBytes = positions.size() * sizeof(XMFLOAT3) + indices.size() * sizeof(uint32_t);
        // 최악의 노드 수까지 계산해서 가속 구조가 원본 예산 밖으로 메모리를 늘리지 못하게 한다.
        const size_t treeBytes = triangles * (sizeof(uint32_t) + 2 * sizeof(TriangleMeshGeometry::Node))
            + positions.size() * (sizeof(uint32_t) + sizeof(uint8_t));
        if (treeBytes > maxBytes - dataBytes) return fail("MeshCollider BVH exceeds the 64 MiB budget");
        for (size_t i = 0; i < positions.size(); ++i)
        {
            const auto& p = positions[i];
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
                return fail("MeshCollider has a non-finite vertex at " + std::to_string(i));
        }
        // 축척과 무관하게 퇴화한 면을 거부한다. float 좌표라도 외적은 double로 계산해 작은 메시의 언더플로를 피한다.
        for (size_t i = 0; i < indices.size(); i += 3)
        {
            const uint32_t ia = indices[i], ib = indices[i + 1], ic = indices[i + 2];
            if (ia >= positions.size() || ib >= positions.size() || ic >= positions.size())
                return fail("MeshCollider triangle index is out of range at " + std::to_string(i / 3));
            const auto& a = positions[ia];
            const auto& b = positions[ib];
            const auto& c = positions[ic];
            const double ux = double(b.x) - a.x, uy = double(b.y) - a.y, uz = double(b.z) - a.z;
            const double vx = double(c.x) - a.x, vy = double(c.y) - a.y, vz = double(c.z) - a.z;
            const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
            const double edgeProduct = (ux * ux + uy * uy + uz * uz) * (vx * vx + vy * vy + vz * vz);
            if (edgeProduct == 0.0 || nx * nx + ny * ny + nz * nz <= edgeProduct * 1e-12)
                return fail("MeshCollider has a degenerate triangle at " + std::to_string(i / 3));
        }
        try
        {
            auto geometry = std::make_shared<TriangleMeshGeometry>();
            geometry->Positions.assign(positions.begin(), positions.end());
            geometry->Indices.assign(indices.begin(), indices.end());
            std::vector<uint8_t> referenced(positions.size(), 0);
            geometry->SupportVertices.reserve(positions.size());
            for (uint32_t index : indices)
                if (!referenced[index]) { referenced[index] = 1; geometry->SupportVertices.push_back(index); }
            // UV/법선 경계에서 복제된 정점은 충돌 support에 한 번만 필요하다. 근접 정점은 합치지 않는다.
            const auto comparePosition = [&](uint32_t a, uint32_t b) {
                const auto& p = positions[a]; const auto& q = positions[b];
                if (p.x != q.x) return p.x < q.x;
                if (p.y != q.y) return p.y < q.y;
                if (p.z != q.z) return p.z < q.z;
                return a < b;
            };
            auto& support = geometry->SupportVertices;
            std::sort(support.begin(), support.end(), comparePosition);
            support.erase(std::unique(support.begin(), support.end(), [&](uint32_t a, uint32_t b) {
                const auto& p = positions[a]; const auto& q = positions[b];
                return p.x == q.x && p.y == q.y && p.z == q.z;
            }), support.end());
            // support 점 집합의 볼록 껍질을 사용한다. 삼각형 면을 볼록하다고 가정하거나 AABB로 대체하지 않는다.
            const auto& origin = positions[geometry->SupportVertices.front()];
            std::array<double, 3> edge{}, plane{};
            double edgeSq = 0, planeSq = 0;
            for (uint32_t index : geometry->SupportVertices)
            {
                const auto& p = positions[index];
                const std::array<double, 3> d{double(p.x) - origin.x, double(p.y) - origin.y, double(p.z) - origin.z};
                const double squared = d[0]*d[0] + d[1]*d[1] + d[2]*d[2];
                if (squared > edgeSq) { edgeSq = squared; edge = d; }
            }
            for (uint32_t index : geometry->SupportVertices)
            {
                const auto& p = positions[index];
                const double x = double(p.x) - origin.x, y = double(p.y) - origin.y, z = double(p.z) - origin.z;
                const std::array<double, 3> n{edge[1]*z-edge[2]*y, edge[2]*x-edge[0]*z, edge[0]*y-edge[1]*x};
                const double squared = n[0]*n[0] + n[1]*n[1] + n[2]*n[2];
                if (squared > planeSq) { planeSq = squared; plane = n; }
            }
            for (uint32_t index : geometry->SupportVertices)
            {
                const auto& p = positions[index];
                const double distance = (double(p.x)-origin.x)*plane[0] + (double(p.y)-origin.y)*plane[1] + (double(p.z)-origin.z)*plane[2];
                if (std::abs(distance) > std::sqrt(planeSq * edgeSq) * 1e-6) { geometry->HasVolume = true; break; }
            }
            geometry->BoundsMin = geometry->BoundsMax = positions[indices.front()];
            // 실제 참조된 정점만 경계에 포함한다. 렌더링용 미사용 정점이 충돌 영역을 부풀리지 않게 한다.
            for (uint32_t index : indices)
            {
                const auto& p = positions[index];
                auto& low = geometry->BoundsMin;
                auto& high = geometry->BoundsMax;
                low = {(std::min)(low.x, p.x), (std::min)(low.y, p.y), (std::min)(low.z, p.z)};
                high = {(std::max)(high.x, p.x), (std::max)(high.y, p.y), (std::max)(high.z, p.z)};
            }
            geometry->TriangleOrder.resize(triangles);
            std::iota(geometry->TriangleOrder.begin(), geometry->TriangleOrder.end(), 0u);
            geometry->Nodes.reserve(triangles * 2);
            const auto component = [](const XMFLOAT3& p, int axis) { return axis == 0 ? p.x : axis == 1 ? p.y : p.z; };
            const auto build = [&](auto&& self, uint32_t first, uint32_t count) -> uint32_t {
                const uint32_t nodeIndex = static_cast<uint32_t>(geometry->Nodes.size());
                geometry->Nodes.emplace_back();
                TriangleMeshGeometry::Node node;
                node.First = first;
                node.Count = count;
                node.Min = node.Max = positions[indices[geometry->TriangleOrder[first] * 3]];
                for (uint32_t i = first; i < first + count; ++i)
                    for (uint32_t corner = 0; corner < 3; ++corner)
                    {
                        const auto& p = positions[indices[geometry->TriangleOrder[i] * 3 + corner]];
                        node.Min = {(std::min)(node.Min.x, p.x), (std::min)(node.Min.y, p.y), (std::min)(node.Min.z, p.z)};
                        node.Max = {(std::max)(node.Max.x, p.x), (std::max)(node.Max.y, p.y), (std::max)(node.Max.z, p.z)};
                    }
                if (count > 8)
                {
                    const auto extent = Sub(node.Max, node.Min);
                    const int axis = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
                    const auto centroid = [&](uint32_t triangle) {
                        return (double(component(positions[indices[triangle * 3]], axis))
                            + component(positions[indices[triangle * 3 + 1]], axis)
                            + component(positions[indices[triangle * 3 + 2]], axis)) / 3.0;
                    };
                    const uint32_t middle = first + count / 2;
                    std::nth_element(geometry->TriangleOrder.begin() + first, geometry->TriangleOrder.begin() + middle,
                        geometry->TriangleOrder.begin() + first + count, [&](uint32_t a, uint32_t b) {
                            const double ca = centroid(a), cb = centroid(b);
                            return ca == cb ? a < b : ca < cb;
                        });
                    node.Left = self(self, first, middle - first);
                    node.Right = self(self, middle, first + count - middle);
                    node.Count = 0;
                }
                geometry->Nodes[nodeIndex] = node;
                return nodeIndex;
            };
            build(build, 0, static_cast<uint32_t>(triangles));
            // 원본 버퍼와 분리된 불변 스냅샷이다. 재임포트가 진행돼도 기존 물리 형상은 바뀌지 않는다.
            return geometry;
        }
        catch (const std::bad_alloc&)
        {
            return fail("MeshCollider geometry allocation failed");
        }
    }

    void PhysicsWorld3D::Clear()
    {
        m_Bodies.clear();
        m_ActiveCollisionPairs.clear();
        m_ActiveTriggerPairs.clear();
        m_Events.clear();
        m_RemovedEvents.clear();
    }

    bool PhysicsWorld3D::AddBody(const BodyDesc& desc)
    {
        if (m_Bodies.contains(desc.EntityID))
            return false;
        if (!Finite(desc.Position) || !Finite(desc.Rotation) || !ValidScale(desc.Scale) || !Finite(desc.Offset)
            || !Finite(desc.Size) || desc.Size.x <= 0 || desc.Size.y <= 0 || desc.Size.z <= 0
            || !Finite(desc.LinearVelocity) || !Finite(desc.AngularVelocity)
            || !std::isfinite(desc.Mass) || desc.Mass <= 0 || !std::isfinite(desc.Friction)
            || !std::isfinite(desc.Restitution) || !std::isfinite(desc.LinearDamping) || !std::isfinite(desc.AngularDamping)
            || desc.Type > BodyType::Kinematic || desc.Shape > ShapeType::MeshBounds) return false;
        if (desc.Shape == ShapeType::MeshBounds)
        {
            const auto finite = [](const XMFLOAT3& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); };
            if (!desc.MeshGeometry || desc.MeshGeometry->Nodes.empty()
                || (!desc.MeshConvex && desc.Type == BodyType::Dynamic)
                || (desc.MeshConvex && (!desc.MeshGeometry->HasVolume || desc.MeshGeometry->SupportVertices.empty()
                    || desc.MeshGeometry->SupportVertices.size() > 4096))
                || !finite(desc.Scale) || !finite(desc.Position) || !finite(desc.Rotation) || !finite(desc.Offset)
                || std::abs(desc.Scale.x) < 1e-6f || std::abs(desc.Scale.y) < 1e-6f || std::abs(desc.Scale.z) < 1e-6f)
                return false;
        }

        Body body;
        static_cast<BodyDesc&>(body) = desc;
        body.Mass = (std::max)(body.Mass, 0.001f);
        body.Friction = std::clamp(body.Friction, 0.0f, 1.0f);
        body.Restitution = std::clamp(body.Restitution, 0.0f, 1.0f);
        body.LinearDamping = (std::max)(body.LinearDamping, 0.0f);
        body.AngularDamping = (std::max)(body.AngularDamping, 0.0f);
        if (!HasValidBounds(body)) return false;
        m_Bodies.emplace(body.EntityID, body);
        return true;
    }

    void PhysicsWorld3D::RemoveBody(uint32_t entityID)
    {
        m_Bodies.erase(entityID);
        auto removePairs = [this, entityID](std::unordered_set<uint64_t>& pairs, bool trigger)
        {
            for (auto it = pairs.begin(); it != pairs.end();)
            {
                uint32_t a = static_cast<uint32_t>(*it >> 32);
                uint32_t b = static_cast<uint32_t>(*it);
                if (a == entityID || b == entityID)
                {
                    m_RemovedEvents.push_back({a, b, EventPhase::Exit, trigger});
                    it = pairs.erase(it);
                }
                else ++it;
            }
        };
        removePairs(m_ActiveCollisionPairs, false);
        removePairs(m_ActiveTriggerPairs, true);
    }

    void PhysicsWorld3D::SetKinematicTransform(uint32_t entityID, const XMFLOAT3& position, const XMFLOAT3& rotation, float deltaTime)
    {
        auto found = m_Bodies.find(entityID);
        if (found == m_Bodies.end() || found->second.Type != BodyType::Kinematic)
            return;

        SetBodyTransform(entityID, position, rotation, found->second.Scale, deltaTime);
    }

    bool PhysicsWorld3D::SetBodyTransform(uint32_t entityID, const XMFLOAT3& position, const XMFLOAT3& rotation,
        const XMFLOAT3& scale, float deltaTime)
    {
        auto found = m_Bodies.find(entityID);
        if (found == m_Bodies.end() || !Finite(position) || !Finite(rotation) || !ValidScale(scale)
            || !std::isfinite(deltaTime) || deltaTime < 0.0f) return false;
        Body body = found->second;
        if (body.Type == BodyType::Kinematic)
        {
            XMFLOAT3 linear{}, angular{};
            if (deltaTime > 0.0f)
            {
                linear = Mul(Sub(position, body.Position), 1.0f / deltaTime);
                auto delta = Sub(rotation, body.Rotation);
                angular = {std::remainder(delta.x, DirectX::XM_2PI) / deltaTime,
                    std::remainder(delta.y, DirectX::XM_2PI) / deltaTime, std::remainder(delta.z, DirectX::XM_2PI) / deltaTime};
                if (!Finite(linear) || !Finite(angular)) return false;
            }
            body.LinearVelocity = linear;
            body.AngularVelocity = angular;
        }
        else if (body.Type == BodyType::Static)
            body.LinearVelocity = body.AngularVelocity = {};
        body.Position = position;
        body.Rotation = rotation;
        body.Scale = scale;
        // 모든 필드와 계산된 경계를 확인한 뒤 한 번에 게시한다. 실패하면 속도도 이전 상태를 유지한다.
        if (!HasValidBounds(body)) return false;
        found->second = std::move(body);
        return true;
    }

    void PhysicsWorld3D::SetBodyEnabled(uint32_t entityID, bool enabled)
    {
        auto found = m_Bodies.find(entityID);
        if (found != m_Bodies.end()) found->second.Enabled = enabled;
    }

    std::vector<uint32_t> PhysicsWorld3D::GetBodyIDs() const
    {
        std::vector<uint32_t> ids;
        ids.reserve(m_Bodies.size());
        for (const auto& [id, body] : m_Bodies) ids.push_back(id);
        std::sort(ids.begin(), ids.end());
        return ids;
    }

    void PhysicsWorld3D::SetGravity(const XMFLOAT3& gravity)
    {
        if (Finite(gravity)) m_Gravity = gravity;
    }

    bool PhysicsWorld3D::GetBodyState(uint32_t entityID, BodyState& state) const
    {
        auto found = m_Bodies.find(entityID);
        if (found == m_Bodies.end())
            return false;
        const Body& body = found->second;
        state.Scale = body.Scale;
        state.Type = body.Type;
        state.Enabled = body.Enabled;
        state.Position = body.Position;
        state.Rotation = body.Rotation;
        state.LinearVelocity = body.LinearVelocity;
        state.AngularVelocity = body.AngularVelocity;
        return true;
    }

    uint64_t PhysicsWorld3D::MakePairKey(uint32_t a, uint32_t b)
    {
        if (a > b)
            std::swap(a, b);
        return (static_cast<uint64_t>(a) << 32) | b;
    }

    PhysicsWorld3D::AABB PhysicsWorld3D::ComputeBounds(const Body& body)
    {
        XMFLOAT3 scale = { std::abs(body.Scale.x), std::abs(body.Scale.y), std::abs(body.Scale.z) };
        XMFLOAT3 center = BodyCenter(body);
        XMFLOAT3 half;
        if (body.Shape == ShapeType::MeshBounds && body.MeshGeometry)
        {
            const auto& geometry = *body.MeshGeometry;
            const auto localCenter = Add(Mul(geometry.BoundsMin, 0.5f), Mul(geometry.BoundsMax, 0.5f));
            center = Add(center, Rotate({localCenter.x * body.Scale.x, localCenter.y * body.Scale.y, localCenter.z * body.Scale.z}, body.Rotation));
            const auto localHalf = Sub(Mul(geometry.BoundsMax, 0.5f), Mul(geometry.BoundsMin, 0.5f));
            half = RotatedExtents({localHalf.x * scale.x, localHalf.y * scale.y, localHalf.z * scale.z}, body.Rotation);
        }
        else if (body.Shape == ShapeType::Sphere)
        {
            float radius = SphereRadius(body);
            half = { radius, radius, radius };
        }
        else if (body.Shape == ShapeType::Cylinder)
        {
            half = { body.Size.x * scale.x, body.Size.y * scale.y * 0.5f, body.Size.x * scale.z };
            half = RotatedExtents(half, body.Rotation);
        }
        else
        {
            half = { body.Size.x * scale.x * 0.5f, body.Size.y * scale.y * 0.5f, body.Size.z * scale.z * 0.5f };
            half = RotatedExtents(half, body.Rotation);
        }
        return { Sub(center, half), Add(center, half) };
    }

    bool PhysicsWorld3D::HasValidBounds(const Body& body)
    {
        const auto bounds = ComputeBounds(body);
        if (!Finite(bounds.Min) || !Finite(bounds.Max)) return false;
        // 유한한 입력도 Scale/Offset 결합 후 넘칠 수 있다. 탐색 범위로 NaN/Inf를 넘기지 않는다.
        const auto extent = Sub(bounds.Max, bounds.Min);
        return Finite(extent) && extent.x >= 0 && extent.y >= 0 && extent.z >= 0;
    }

    bool PhysicsWorld3D::TestSphereMesh(const Body& sphere, const Body& mesh, Contact& contact)
    {
        using namespace DirectX;
        if (!mesh.MeshGeometry || mesh.MeshGeometry->Nodes.empty()) return false;
        const float radius = SphereRadius(sphere);
        if (!std::isfinite(radius) || radius <= 0.0f) return false;
        const auto center = BodyCenter(sphere);
        if (!std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z)) return false;
        const BoundingSphere worldSphere(center, radius);
        // Size는 기존 bounds 표시 값이다. 실제 메시에는 Offset과 오브젝트 SRT만 적용한다.
        const auto world = XMMatrixTranslation(mesh.Offset.x, mesh.Offset.y, mesh.Offset.z)
            * XMMatrixScaling(mesh.Scale.x, mesh.Scale.y, mesh.Scale.z)
            * XMMatrixRotationRollPitchYaw(mesh.Rotation.x, mesh.Rotation.y, mesh.Rotation.z)
            * XMMatrixTranslation(mesh.Position.x, mesh.Position.y, mesh.Position.z);
        XMFLOAT3 localCenter;
        XMStoreFloat3(&localCenter, XMVector3TransformCoord(XMLoadFloat3(&center), XMMatrixInverse(nullptr, world)));
        if (!std::isfinite(localCenter.x) || !std::isfinite(localCenter.y) || !std::isfinite(localCenter.z)) return false;
        const XMFLOAT3 extent{radius / std::abs(mesh.Scale.x), radius / std::abs(mesh.Scale.y), radius / std::abs(mesh.Scale.z)};
        const auto queryMin = Sub(localCenter, extent), queryMax = Add(localCenter, extent);
        const auto& geometry = *mesh.MeshGeometry;
        std::array<uint32_t, 64> pending{};
        size_t pendingCount = 1;
        bool found = false;
        contact.Penetration = 0.0f;
        const auto p = XMLoadFloat3(&center);
        while (pendingCount)
        {
            const auto& node = geometry.Nodes[pending[--pendingCount]];
            if (queryMax.x < node.Min.x || queryMin.x > node.Max.x || queryMax.y < node.Min.y
                || queryMin.y > node.Max.y || queryMax.z < node.Min.z || queryMin.z > node.Max.z) continue;
            if (node.Count == 0)
            {
                // 중앙 분할 BVH의 깊이는 uint32 삼각형 수의 비트 수 이하이므로 64칸이면 충분하다.
                pending[pendingCount++] = node.Right;
                pending[pendingCount++] = node.Left;
                continue;
            }
            for (uint32_t i = node.First; i < node.First + node.Count; ++i)
            {
                const uint32_t triangle = geometry.TriangleOrder[i] * 3;
                const auto vertex = [&](uint32_t corner) {
                    return XMVector3TransformCoord(XMLoadFloat3(&geometry.Positions[geometry.Indices[triangle + corner]]), world);
                };
                const auto a = vertex(0), b = vertex(1), c = vertex(2);
                const auto cross = XMVector3Cross(XMVectorSubtract(b, a), XMVectorSubtract(c, a));
                const float normalLength = XMVectorGetX(XMVector3LengthSq(cross));
                if (!std::isfinite(normalLength) || normalLength <= 1e-20f) continue;
                // 교차 여부는 SDK의 검증된 삼각형 검사에 맡기고 접촉 위치/깊이만 기존 솔버용으로 구한다.
                if (!worldSphere.Intersects(a, b, c)) continue;
                const auto normal = XMVector3Normalize(cross);
                const float planeDistance = XMVectorGetX(XMVector3Dot(XMVectorSubtract(p, a), normal));
                auto closest = XMVectorSubtract(p, XMVectorScale(normal, planeDistance));
                const auto side = [&](FXMVECTOR u, FXMVECTOR v) {
                    return XMVectorGetX(XMVector3Dot(XMVector3Cross(XMVectorSubtract(v, u), XMVectorSubtract(closest, u)), normal));
                };
                if (side(a, b) < 0.0f || side(b, c) < 0.0f || side(c, a) < 0.0f)
                {
                    const auto onSegment = [&](FXMVECTOR u, FXMVECTOR v) {
                        const auto edge = XMVectorSubtract(v, u);
                        const float length = XMVectorGetX(XMVector3LengthSq(edge));
                        const float t = length > 0.0f ? std::clamp(XMVectorGetX(XMVector3Dot(XMVectorSubtract(p, u), edge)) / length, 0.0f, 1.0f) : 0.0f;
                        return XMVectorMultiplyAdd(XMVectorReplicate(t), edge, u);
                    };
                    closest = onSegment(a, b);
                    float best = XMVectorGetX(XMVector3LengthSq(XMVectorSubtract(closest, p)));
                    const std::array<XMVECTOR, 2> candidates{onSegment(b, c), onSegment(c, a)};
                    for (const auto candidate : candidates)
                    {
                        const float distance = XMVectorGetX(XMVector3LengthSq(XMVectorSubtract(candidate, p)));
                        if (distance < best) { best = distance; closest = candidate; }
                    }
                }
                const auto delta = XMVectorSubtract(closest, p);
                const float distance = XMVectorGetX(XMVector3Length(delta));
                const float depth = radius - distance;
                if (!std::isfinite(depth) || depth <= contact.Penetration) continue;
                auto direction = normal;
                if (distance > 1e-7f) direction = XMVectorScale(delta, 1.0f / distance);
                else
                {
                    const auto velocity = Sub(sphere.LinearVelocity, mesh.LinearVelocity);
                    const float approach = XMVectorGetX(XMVector3Dot(XMLoadFloat3(&velocity), normal));
                    if (planeDistance > 0.0f || (planeDistance == 0.0f && approach <= 0.0f)) direction = XMVectorNegate(normal);
                }
                XMStoreFloat3(&contact.Normal, direction);
                contact.Penetration = depth;
                found = true;
            }
        }
        return found;
    }

    bool PhysicsWorld3D::TestBoxMesh(const Body& box, const Body& mesh, Contact& contact)
    {
        using namespace DirectX;
        if (!mesh.MeshGeometry || mesh.MeshGeometry->Nodes.empty()) return false;
        const XMFLOAT3 half{ std::abs(box.Size.x * box.Scale.x) * 0.5f,
            std::abs(box.Size.y * box.Scale.y) * 0.5f, std::abs(box.Size.z * box.Scale.z) * 0.5f };
        const auto finite = [](const XMFLOAT3& p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); };
        const auto center = BodyCenter(box);
        if (!finite(half) || !finite(center) || !finite(box.Rotation)
            || half.x <= 0.0f || half.y <= 0.0f || half.z <= 0.0f) return false;
        const auto rotation = XMMatrixRotationRollPitchYaw(box.Rotation.x, box.Rotation.y, box.Rotation.z);
        const auto boxWorld = rotation * XMMatrixTranslation(center.x, center.y, center.z);
        const auto meshWorld = XMMatrixTranslation(mesh.Offset.x, mesh.Offset.y, mesh.Offset.z)
            * XMMatrixScaling(mesh.Scale.x, mesh.Scale.y, mesh.Scale.z)
            * XMMatrixRotationRollPitchYaw(mesh.Rotation.x, mesh.Rotation.y, mesh.Rotation.z)
            * XMMatrixTranslation(mesh.Position.x, mesh.Position.y, mesh.Position.z);
        const auto meshToBox = meshWorld * XMMatrixInverse(nullptr, boxWorld);
        const BoundingBox localBox(XMFLOAT3{0, 0, 0}, half);
        BoundingBox meshQuery;
        // 박스의 8개 꼭짓점을 감싸는 보수적 범위로 BVH만 줄인다. 이 범위 자체를 접촉으로 쓰지 않는다.
        localBox.Transform(meshQuery, boxWorld * XMMatrixInverse(nullptr, meshWorld));
        if (!finite(meshQuery.Center) || !finite(meshQuery.Extents)) return false;
        const auto queryMin = Sub(meshQuery.Center, meshQuery.Extents), queryMax = Add(meshQuery.Center, meshQuery.Extents);
        const auto& geometry = *mesh.MeshGeometry;
        std::array<uint32_t, 64> pending{};
        size_t pendingCount = 1;
        bool found = false;
        contact.Penetration = 0.0f;
        while (pendingCount)
        {
            const auto& node = geometry.Nodes[pending[--pendingCount]];
            if (queryMax.x < node.Min.x || queryMin.x > node.Max.x || queryMax.y < node.Min.y
                || queryMin.y > node.Max.y || queryMax.z < node.Min.z || queryMin.z > node.Max.z) continue;
            if (node.Count == 0)
            {
                pending[pendingCount++] = node.Right;
                pending[pendingCount++] = node.Left;
                continue;
            }
            for (uint32_t i = node.First; i < node.First + node.Count; ++i)
            {
                const uint32_t triangle = geometry.TriangleOrder[i] * 3;
                std::array<XMFLOAT3, 3> vertices;
                for (uint32_t corner = 0; corner < 3; ++corner)
                    XMStoreFloat3(&vertices[corner], XMVector3TransformCoord(
                        XMLoadFloat3(&geometry.Positions[geometry.Indices[triangle + corner]]), meshToBox));
                if (!finite(vertices[0]) || !finite(vertices[1]) || !finite(vertices[2])) continue;
                const auto a = XMLoadFloat3(&vertices[0]), b = XMLoadFloat3(&vertices[1]), c = XMLoadFloat3(&vertices[2]);
                const auto normal = XMVector3Cross(XMVectorSubtract(b, a), XMVectorSubtract(c, a));
                const float area = XMVectorGetX(XMVector3LengthSq(normal));
                if (!std::isfinite(area) || area <= 1e-20f || !localBox.Intersects(a, b, c)) continue;
                float depth = (std::numeric_limits<float>::max)();
                XMFLOAT3 direction{};
                bool separated = false;
                const auto axisTest = [&](FXMVECTOR rawAxis) {
                    const float length = XMVectorGetX(XMVector3LengthSq(rawAxis));
                    if (!std::isfinite(length)) { separated = true; return; }
                    if (length <= 1e-20f) return;
                    XMFLOAT3 axis;
                    XMStoreFloat3(&axis, XMVector3Normalize(rawAxis));
                    const float p0 = Dot(vertices[0], axis), p1 = Dot(vertices[1], axis), p2 = Dot(vertices[2], axis);
                    const float low = (std::min)({p0, p1, p2}), high = (std::max)({p0, p1, p2});
                    const float radius = half.x * std::abs(axis.x) + half.y * std::abs(axis.y) + half.z * std::abs(axis.z);
                    // 삼각형은 두께가 0이라 겹친 구간 길이를 쓰면 깊이가 0이 된다. 분리될 때까지의 이동량을 비교한다.
                    const float negativeMove = radius - low, positiveMove = high + radius;
                    if (!std::isfinite(negativeMove) || !std::isfinite(positiveMove)
                        || negativeMove <= 0.0f || positiveMove <= 0.0f) { separated = true; return; }
                    const float candidate = (std::min)(negativeMove, positiveMove);
                    if (candidate < depth)
                    {
                        depth = candidate;
                        direction = negativeMove < positiveMove ? axis : Mul(axis, -1.0f);
                        if (negativeMove == positiveMove)
                        {
                            const auto velocity = Sub(box.LinearVelocity, mesh.LinearVelocity);
                            XMFLOAT3 localVelocity;
                            XMStoreFloat3(&localVelocity, XMVector3TransformNormal(XMLoadFloat3(&velocity), XMMatrixTranspose(rotation)));
                            direction = Dot(localVelocity, axis) > 0.0f ? axis : Mul(axis, -1.0f);
                        }
                    }
                };
                const std::array<XMVECTOR, 3> axes{XMVectorSet(1, 0, 0, 0), XMVectorSet(0, 1, 0, 0), XMVectorSet(0, 0, 1, 0)};
                for (auto axis : axes) axisTest(axis);
                axisTest(normal);
                const std::array<XMVECTOR, 3> edges{XMVectorSubtract(b, a), XMVectorSubtract(c, b), XMVectorSubtract(a, c)};
                for (auto edge : edges)
                    for (auto axis : axes) axisTest(XMVector3Cross(edge, axis));
                if (separated || depth <= contact.Penetration) continue;
                XMStoreFloat3(&contact.Normal, XMVector3TransformNormal(XMLoadFloat3(&direction), rotation));
                contact.Penetration = depth;
                found = true;
            }
        }
        return found;
    }

    bool PhysicsWorld3D::TestConvexMesh(const Body& shape, const Body& mesh, Contact& contact)
    {
        using namespace DirectX;
        if (!mesh.MeshGeometry || mesh.MeshGeometry->Nodes.empty()) return false;
        const auto world = XMMatrixTranslation(mesh.Offset.x, mesh.Offset.y, mesh.Offset.z)
            * XMMatrixScaling(mesh.Scale.x, mesh.Scale.y, mesh.Scale.z)
            * XMMatrixRotationRollPitchYaw(mesh.Rotation.x, mesh.Rotation.y, mesh.Rotation.z)
            * XMMatrixTranslation(mesh.Position.x, mesh.Position.y, mesh.Position.z);
        const auto bounds = ComputeBounds(shape);
        const BoundingBox box(Add(Mul(bounds.Min, 0.5f), Mul(bounds.Max, 0.5f)), Mul(Sub(bounds.Max, bounds.Min), 0.5f));
        BoundingBox query;
        box.Transform(query, XMMatrixInverse(nullptr, world));
        if (!Finite(query.Center) || !Finite(query.Extents)) return false;
        const auto low = Sub(query.Center, query.Extents), high = Add(query.Center, query.Extents);
        const auto& geometry = *mesh.MeshGeometry;
        std::array<uint32_t, 64> stack{};
        size_t count = 1;
        bool hit = false;
        contact.Penetration = 0;
        while (count)
        {
            const auto& node = geometry.Nodes[stack[--count]];
            if (high.x < node.Min.x || low.x > node.Max.x || high.y < node.Min.y || low.y > node.Max.y
                || high.z < node.Min.z || low.z > node.Max.z) continue;
            if (!node.Count) { stack[count++] = node.Right; stack[count++] = node.Left; continue; }
            for (uint32_t i = node.First; i < node.First + node.Count; ++i)
            {
                std::array<XMFLOAT3, 3> triangle;
                for (uint32_t corner = 0; corner < 3; ++corner)
                    XMStoreFloat3(&triangle[corner], XMVector3TransformCoord(XMLoadFloat3(
                        &geometry.Positions[geometry.Indices[geometry.TriangleOrder[i] * 3 + corner]]), world));
                if (!ValidTriangle(triangle)) continue;
                Contact candidate;
                if (EvaluateConvexTriangleContact(shape, triangle, mesh.EntityID, candidate.Normal, candidate.Penetration)
                    && candidate.Penetration > contact.Penetration) { contact = candidate; hit = true; }
            }
        }
        return hit;
    }

    bool PhysicsWorld3D::TestMeshPair(const Body& a, const Body& b, Contact& contact)
    {
        using namespace DirectX;
        if (!a.MeshGeometry || !b.MeshGeometry) return false;
        if (a.MeshGeometry->Indices.size() > b.MeshGeometry->Indices.size()) return TestMeshPair(b, a, contact);
        const auto world = [](const Body& body) {
            return XMMatrixTranslation(body.Offset.x, body.Offset.y, body.Offset.z)
                * XMMatrixScaling(body.Scale.x, body.Scale.y, body.Scale.z)
                * XMMatrixRotationRollPitchYaw(body.Rotation.x, body.Rotation.y, body.Rotation.z)
                * XMMatrixTranslation(body.Position.x, body.Position.y, body.Position.z);
        };
        const auto transform = world(a) * XMMatrixInverse(nullptr, world(b));
        const auto& first = *a.MeshGeometry;
        const auto& second = *b.MeshGeometry;
        for (size_t i = 0; i < first.Indices.size(); i += 3)
        {
            std::array<XMFLOAT3, 3> triangle;
            for (size_t k = 0; k < 3; ++k)
                XMStoreFloat3(&triangle[k], XMVector3TransformCoord(XMLoadFloat3(&first.Positions[first.Indices[i + k]]), transform));
            if (!ValidTriangle(triangle)) continue;
            XMFLOAT3 low = triangle[0], high = low;
            for (const auto& p : triangle)
            {
                low = {(std::min)(low.x,p.x), (std::min)(low.y,p.y), (std::min)(low.z,p.z)};
                high = {(std::max)(high.x,p.x), (std::max)(high.y,p.y), (std::max)(high.z,p.z)};
            }
            std::array<uint32_t, 64> stack{};
            size_t count = 1;
            while (count)
            {
                const auto& node = second.Nodes[stack[--count]];
                if (high.x < node.Min.x || low.x > node.Max.x || high.y < node.Min.y || low.y > node.Max.y
                    || high.z < node.Min.z || low.z > node.Max.z) continue;
                if (!node.Count) { stack[count++] = node.Right; stack[count++] = node.Left; continue; }
                for (uint32_t j = node.First; j < node.First + node.Count; ++j)
                {
                    const auto index = second.TriangleOrder[j] * 3;
                    if (TriangleTests::Intersects(XMLoadFloat3(&triangle[0]), XMLoadFloat3(&triangle[1]), XMLoadFloat3(&triangle[2]),
                        XMLoadFloat3(&second.Positions[second.Indices[index]]), XMLoadFloat3(&second.Positions[second.Indices[index+1]]),
                        XMLoadFloat3(&second.Positions[second.Indices[index+2]])))
                    {
                        // 비볼록 두 Body는 Static/Kinematic만 허용한다. 접촉 이벤트만 만들고 가짜 침투 깊이는 만들지 않는다.
                        contact.Normal = {0,1,0};
                        contact.Penetration = 0;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    bool PhysicsWorld3D::TestContact(const Body& a, const Body& b, Contact& contact)
    {
        if (!HasValidBounds(a) || !HasValidBounds(b)) return false;
        const auto boundsA = ComputeBounds(a), boundsB = ComputeBounds(b);
        if (boundsA.Max.x < boundsB.Min.x || boundsA.Min.x > boundsB.Max.x || boundsA.Max.y < boundsB.Min.y
            || boundsA.Min.y > boundsB.Max.y || boundsA.Max.z < boundsB.Min.z || boundsA.Min.z > boundsB.Max.z) return false;
        // 이 조합은 삼각형 검사 실패 뒤 bounds 검사로 되돌아가지 않는다. 메시의 구멍은 비어 있어야 한다.
        if (a.Shape == ShapeType::Sphere && b.Shape == ShapeType::MeshBounds && !b.MeshConvex)
            return TestSphereMesh(a, b, contact);
        if (b.Shape == ShapeType::Sphere && a.Shape == ShapeType::MeshBounds && !a.MeshConvex)
        {
            const bool hit = TestSphereMesh(b, a, contact);
            contact.Normal = Mul(contact.Normal, -1.0f);
            return hit;
        }
        if (a.Shape == ShapeType::Box && b.Shape == ShapeType::MeshBounds && !b.MeshConvex)
            return TestBoxMesh(a, b, contact);
        if (b.Shape == ShapeType::Box && a.Shape == ShapeType::MeshBounds && !a.MeshConvex)
        {
            const bool hit = TestBoxMesh(b, a, contact);
            contact.Normal = Mul(contact.Normal, -1.0f);
            return hit;
        }
        const bool triangleA = a.Shape == ShapeType::MeshBounds && !a.MeshConvex;
        const bool triangleB = b.Shape == ShapeType::MeshBounds && !b.MeshConvex;
        if (triangleB && !triangleA) return TestConvexMesh(a, b, contact);
        if (triangleA && !triangleB)
        {
            const bool hit = TestConvexMesh(b, a, contact);
            contact.Normal = Mul(contact.Normal, -1.0f);
            return hit;
        }
        if (triangleA && triangleB) return TestMeshPair(a, b, contact);
        if (!triangleA && !triangleB && !(a.Shape == ShapeType::Sphere && b.Shape == ShapeType::Sphere))
            return EvaluateConvexContact(a, b, contact.Normal, contact.Penetration);

        if (a.Shape == ShapeType::Sphere && b.Shape == ShapeType::Sphere)
        {
            const auto ca = BodyCenter(a), cb = BodyCenter(b);
            const double dx = double(cb.x)-ca.x, dy = double(cb.y)-ca.y, dz = double(cb.z)-ca.z;
            const double distanceSq = dx*dx + dy*dy + dz*dz;
            const double radiusSum = double(SphereRadius(a)) + SphereRadius(b);
            if (distanceSq >= radiusSum * radiusSum)
                return false;
            const double distance = std::sqrt(distanceSq);
            const double penetration = radiusSum - distance;
            if (!std::isfinite(penetration) || penetration > (std::numeric_limits<float>::max)()) return false;
            // 동일 중심에서 임의의 최소 거리를 빼면 작은 구는 음수 깊이가 된다. 방향만 별도로 정한다.
            contact.Normal = distance > 0 ? XMFLOAT3{float(dx/distance), float(dy/distance), float(dz/distance)} : XMFLOAT3{1,0,0};
            contact.Penetration = static_cast<float>(penetration);
            return true;
        }

        return false;
    }

    void PhysicsWorld3D::ResolveContact(Body& a, Body& b, const Contact& contact)
    {
        float inverseMassA = InverseMass(a);
        float inverseMassB = InverseMass(b);
        float inverseMassSum = inverseMassA + inverseMassB;
        if (inverseMassSum <= 0.0f)
            return;

        // 겹침을 먼저 해소한 뒤 속도 임펄스를 적용해야 낮은 속도에서 물체가 바닥 안으로 서서히 잠기지 않는다.
        constexpr float correctionPercent = 0.8f;
        constexpr float penetrationSlop = 0.001f;
        float correctionMagnitude = (std::max)(contact.Penetration - penetrationSlop, 0.0f) * correctionPercent / inverseMassSum;
        XMFLOAT3 correction = Mul(contact.Normal, correctionMagnitude);
        if (inverseMassA > 0.0f) a.Position = Sub(a.Position, Mul(correction, inverseMassA));
        if (inverseMassB > 0.0f) b.Position = Add(b.Position, Mul(correction, inverseMassB));

        XMFLOAT3 relativeVelocity = Sub(b.LinearVelocity, a.LinearVelocity);
        float normalSpeed = Dot(relativeVelocity, contact.Normal);
        if (normalSpeed > 0.0f)
            return;

        float restitution = (std::max)(a.Restitution, b.Restitution);
        float normalImpulseMagnitude = -(1.0f + restitution) * normalSpeed / inverseMassSum;
        XMFLOAT3 normalImpulse = Mul(contact.Normal, normalImpulseMagnitude);
        if (inverseMassA > 0.0f) a.LinearVelocity = Sub(a.LinearVelocity, Mul(normalImpulse, inverseMassA));
        if (inverseMassB > 0.0f) b.LinearVelocity = Add(b.LinearVelocity, Mul(normalImpulse, inverseMassB));

        relativeVelocity = Sub(b.LinearVelocity, a.LinearVelocity);
        XMFLOAT3 tangent = Sub(relativeVelocity, Mul(contact.Normal, Dot(relativeVelocity, contact.Normal)));
        float tangentLengthSq = LengthSq(tangent);
        if (tangentLengthSq <= 0.000001f)
            return;
        tangent = Mul(tangent, 1.0f / std::sqrt(tangentLengthSq));
        float frictionImpulseMagnitude = -Dot(relativeVelocity, tangent) / inverseMassSum;
        float friction = std::sqrt(a.Friction * b.Friction);
        frictionImpulseMagnitude = std::clamp(frictionImpulseMagnitude, -normalImpulseMagnitude * friction, normalImpulseMagnitude * friction);
        XMFLOAT3 frictionImpulse = Mul(tangent, frictionImpulseMagnitude);
        if (inverseMassA > 0.0f) a.LinearVelocity = Sub(a.LinearVelocity, Mul(frictionImpulse, inverseMassA));
        if (inverseMassB > 0.0f) b.LinearVelocity = Add(b.LinearVelocity, Mul(frictionImpulse, inverseMassB));
    }

    void PhysicsWorld3D::Step(float deltaTime)
    {
        m_Events.clear();
        if (!std::isfinite(deltaTime) || deltaTime <= 0.0f)
            return;
        m_Events.swap(m_RemovedEvents);
        m_RemovedEvents.clear();

        for (auto& [_, body] : m_Bodies)
        {
            if (!body.Enabled || body.Type != BodyType::Dynamic)
                continue;
            const Body before = body;
            if (body.UseGravity)
                body.LinearVelocity = Add(body.LinearVelocity, Mul(m_Gravity, deltaTime));
            body.LinearVelocity = Mul(body.LinearVelocity, 1.0f / (1.0f + body.LinearDamping * deltaTime));
            body.Position = Add(body.Position, Mul(body.LinearVelocity, deltaTime));
            if (!body.FixedRotation)
            {
                body.AngularVelocity = Mul(body.AngularVelocity, 1.0f / (1.0f + body.AngularDamping * deltaTime));
                body.Rotation = Add(body.Rotation, Mul(body.AngularVelocity, deltaTime));
            }
            if (!Finite(body.Position) || !Finite(body.Rotation) || !Finite(body.LinearVelocity) || !Finite(body.AngularVelocity)
                || !HasValidBounds(body))
            {
                body = before;
                body.LinearVelocity = body.AngularVelocity = {};
            }
        }

        std::unordered_set<uint64_t> currentCollisions;
        std::unordered_set<uint64_t> currentTriggers;
        const auto ids = GetBodyIDs();
        for (size_t first = 0; first < ids.size(); ++first)
        {
            for (size_t second = first + 1; second < ids.size(); ++second)
            {
                Body& a = m_Bodies.at(ids[first]);
                Body& b = m_Bodies.at(ids[second]);
                if (!a.Enabled || !b.Enabled) continue;
                if (a.Type == BodyType::Static && b.Type == BodyType::Static)
                    continue;

                Contact contact;
                if (!TestContact(a, b, contact) || !Finite(contact.Normal)
                    || !std::isfinite(contact.Penetration) || contact.Penetration < 0.0f)
                    continue;

                uint64_t pair = MakePairKey(a.EntityID, b.EntityID);
                bool trigger = a.IsTrigger || b.IsTrigger;
                auto& current = trigger ? currentTriggers : currentCollisions;
                auto& active = trigger ? m_ActiveTriggerPairs : m_ActiveCollisionPairs;
                current.insert(pair);
                m_Events.push_back({ a.EntityID, b.EntityID, active.contains(pair) ? EventPhase::Stay : EventPhase::Enter, trigger });
                if (!trigger)
                {
                    const Body beforeA = a, beforeB = b;
                    ResolveContact(a, b, contact);
                    if (!Finite(a.Position) || !Finite(b.Position) || !Finite(a.LinearVelocity) || !Finite(b.LinearVelocity)
                        || !HasValidBounds(a) || !HasValidBounds(b))
                    {
                        a = beforeA;
                        b = beforeB;
                    }
                }
            }
        }

        auto appendExits = [this](const std::unordered_set<uint64_t>& active, const std::unordered_set<uint64_t>& current, bool trigger)
        {
            for (uint64_t pair : active)
            {
                if (!current.contains(pair))
                    m_Events.push_back({ static_cast<uint32_t>(pair >> 32), static_cast<uint32_t>(pair), EventPhase::Exit, trigger });
            }
        };
        appendExits(m_ActiveCollisionPairs, currentCollisions, false);
        appendExits(m_ActiveTriggerPairs, currentTriggers, true);
        std::sort(m_Events.begin(), m_Events.end(), [](const Event& a, const Event& b) {
            if (a.EntityA != b.EntityA) return a.EntityA < b.EntityA;
            if (a.EntityB != b.EntityB) return a.EntityB < b.EntityB;
            if (a.IsTrigger != b.IsTrigger) return a.IsTrigger < b.IsTrigger;
            const auto rank = [](EventPhase phase) { return phase == EventPhase::Exit ? 0 : phase == EventPhase::Enter ? 1 : 2; };
            return rank(a.Phase) < rank(b.Phase);
        });
        m_ActiveCollisionPairs = std::move(currentCollisions);
        m_ActiveTriggerPairs = std::move(currentTriggers);
    }
}

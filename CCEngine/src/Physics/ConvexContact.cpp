#include "Physics/ConvexContact.h"
#include "Core/ConsoleLog.h"
#include <ccd/ccd.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>

namespace CCEngine
{
    namespace
    {
        using namespace DirectX;
        using Body = PhysicsWorld3D::BodyDesc;
        using Shape = PhysicsWorld3D::ShapeType;
        struct Proxy
        {
            const Body* BodyData = nullptr;
            const std::array<XMFLOAT3, 3>* Triangle = nullptr;
            XMFLOAT4X4 Rotation{};
            XMFLOAT3 Origin{};
            uint32_t EntityID = 0;
        };

        Proxy MakeProxy(const Body& body, const XMFLOAT3& origin)
        {
            Proxy proxy;
            proxy.BodyData = &body;
            proxy.EntityID = body.EntityID;
            proxy.Origin = origin;
            XMStoreFloat4x4(&proxy.Rotation, XMMatrixRotationRollPitchYaw(body.Rotation.x, body.Rotation.y, body.Rotation.z));
            return proxy;
        }

        void Support(const void* object, const ccd_vec3_t* direction, ccd_vec3_t* point)
        {
            const auto& proxy = *static_cast<const Proxy*>(object);
            const double dx = ccdVec3X(direction), dy = ccdVec3Y(direction), dz = ccdVec3Z(direction);
            if (proxy.Triangle)
            {
                double best = -(std::numeric_limits<double>::max)();
                for (const auto& vertex : *proxy.Triangle)
                {
                    const double x = double(vertex.x) - proxy.Origin.x, y = double(vertex.y) - proxy.Origin.y, z = double(vertex.z) - proxy.Origin.z;
                    const double dot = x * dx + y * dy + z * dz;
                    if (dot > best) { best = dot; ccdVec3Set(point, x, y, z); }
                }
                return;
            }
            const auto& body = *proxy.BodyData;
            const auto& r = proxy.Rotation;
            // 방향에는 평행이동을 적용하지 않는다. 전치 회전과 축척으로 로컬 support 방향을 만든다.
            const double x = (r._11 * dx + r._12 * dy + r._13 * dz) * body.Scale.x;
            const double y = (r._21 * dx + r._22 * dy + r._23 * dz) * body.Scale.y;
            const double z = (r._31 * dx + r._32 * dy + r._33 * dz) * body.Scale.z;
            double px = 0, py = 0, pz = 0;
            if (body.Shape == Shape::MeshBounds)
            {
                double best = -(std::numeric_limits<double>::max)();
                for (uint32_t index : body.MeshGeometry->SupportVertices)
                {
                    const auto& v = body.MeshGeometry->Positions[index];
                    const double dot = v.x * x + v.y * y + v.z * z;
                    if (dot > best) { best = dot; px = v.x; py = v.y; pz = v.z; }
                }
            }
            else if (body.Shape == Shape::Cylinder)
            {
                const double length = std::hypot(x, z);
                if (length > 0) { px = body.Size.x * x / length; pz = body.Size.x * z / length; }
                py = y >= 0 ? body.Size.y * 0.5 : -body.Size.y * 0.5;
            }
            else if (body.Shape == Shape::Box)
            {
                px = (x >= 0 ? 0.5 : -0.5) * body.Size.x;
                py = (y >= 0 ? 0.5 : -0.5) * body.Size.y;
                pz = (z >= 0 ? 0.5 : -0.5) * body.Size.z;
            }
            // 공통 원점 기준 double 좌표로 계산해 멀리 배치된 작은 형상의 차감 오차를 줄인다.
            px = (px + body.Offset.x) * body.Scale.x;
            py = (py + body.Offset.y) * body.Scale.y;
            pz = (pz + body.Offset.z) * body.Scale.z;
            double wx = px * r._11 + py * r._21 + pz * r._31 + double(body.Position.x) - proxy.Origin.x;
            double wy = px * r._12 + py * r._22 + pz * r._32 + double(body.Position.y) - proxy.Origin.y;
            double wz = px * r._13 + py * r._23 + pz * r._33 + double(body.Position.z) - proxy.Origin.z;
            if (body.Shape == Shape::Sphere)
            {
                const double length = std::sqrt(dx * dx + dy * dy + dz * dz);
                const double radius = body.Size.x * (std::max)({std::abs(body.Scale.x), std::abs(body.Scale.y), std::abs(body.Scale.z)});
                if (length > 0) { wx += radius * dx / length; wy += radius * dy / length; wz += radius * dz / length; }
            }
            ccdVec3Set(point, wx, wy, wz);
        }

        void ReportFailure(const Proxy& a, const Proxy& b, const char* reason)
        {
            // 오류가 매 접촉마다 반복되어도 로그와 카운터가 무한히 증가하지 않게 제한한다.
            static std::atomic<unsigned int> reports{0};
            auto count = reports.load(std::memory_order_relaxed);
            while (count < 8)
            {
                if (reports.compare_exchange_weak(count, count + 1, std::memory_order_relaxed))
                {
                    ConsoleLog::Warning("Convex contact entities " + std::to_string(a.EntityID) + "/"
                        + std::to_string(b.EntityID) + ": " + reason + "; no bounds fallback used"
                        + (count == 7 ? " (further convex solver warnings suppressed)" : ""));
                    return;
                }
            }
        }

        bool Solve(const Proxy& a, const Proxy& b, XMFLOAT3& normal, float& depth)
        {
            normal = {};
            depth = 0;
            ccd_t solver;
            CCD_INIT(&solver);
            solver.support1 = Support;
            solver.support2 = Support;
            solver.max_iterations = 128;
            solver.epa_tolerance = 1e-7;
            solver.dist_tolerance = 1e-7;
            ccd_real_t penetration = 0;
            ccd_vec3_t direction{}, position{};
            const int result = ccdGJKPenetration(&a, &b, &solver, &penetration, &direction, &position);
            if (result < -1)
            {
                ReportFailure(a, b, result == -2 ? "allocation failed" : result == -3 ? "EPA iteration limit"
                    : result == -4 ? "GJK iteration limit" : "unexpected solver error");
                return false;
            }
            if (result != 0) return false;
            const double length = ccdVec3Len2(&direction);
            if (!std::isfinite(penetration) || penetration < 0 || penetration > (std::numeric_limits<float>::max)()
                || !std::isfinite(length))
            {
                ReportFailure(a, b, "non-finite or out-of-range contact");
                return false;
            }
            if (penetration == 0) return false;
            if (length < 1e-20) { ReportFailure(a, b, "invalid penetration direction"); return false; }
            const double inverse = 1.0 / std::sqrt(length);
            // libccd의 방향은 B를 A 밖으로 옮기는 방향이며 기존 솔버의 A->B 법선과 같다.
            normal = {float(ccdVec3X(&direction) * inverse), float(ccdVec3Y(&direction) * inverse), float(ccdVec3Z(&direction) * inverse)};
            depth = static_cast<float>(penetration);
            return true;
        }
    }

    bool EvaluateConvexContact(const Body& a, const Body& b, XMFLOAT3& normal, float& depth)
    {
        return Solve(MakeProxy(a, a.Position), MakeProxy(b, a.Position), normal, depth);
    }

    bool EvaluateConvexTriangleContact(const Body& body, const std::array<XMFLOAT3, 3>& triangle, uint32_t meshEntity,
        XMFLOAT3& normal, float& depth)
    {
        Proxy other;
        other.Triangle = &triangle;
        other.EntityID = meshEntity;
        other.Origin = body.Position;
        return Solve(MakeProxy(body, body.Position), other, normal, depth);
    }
}

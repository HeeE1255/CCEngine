#include "Animation/AnimatorIK.h"
#include "Renderer/Model.h"
#include <algorithm>
#include <cmath>

namespace CCEngine
{
    using namespace DirectX;
    namespace
    {
        struct Joint
        {
            const ModelNode* Node;
            int Parent;
            BonePose Local;
            XMMATRIX World;
        };
        void Gather(const ModelNode& node, int parent, std::vector<Joint>& joints,
            const std::unordered_map<std::string, BonePose>& pose)
        {
            BonePose local;
            local.Translation = node.Translation;
            local.Rotation = node.Rotation;
            local.Scale = node.Scale;
            if (auto found = pose.find(node.Name); found != pose.end())
            {
                if (found->second.HasTranslation) local.Translation = found->second.Translation;
                if (found->second.HasRotation) local.Rotation = found->second.Rotation;
                if (found->second.HasScale) local.Scale = found->second.Scale;
            }
            int index = static_cast<int>(joints.size());
            joints.push_back({ &node, parent, local, XMMatrixIdentity() });
            for (const auto& child : node.Children) Gather(child, index, joints, pose);
        }
        void UpdateWorld(std::vector<Joint>& joints)
        {
            for (auto& joint : joints)
            {
                const auto& p = joint.Local;
                joint.World = XMMatrixScaling(p.Scale.x, p.Scale.y, p.Scale.z)
                    * XMMatrixRotationQuaternion(XMLoadFloat4(&p.Rotation))
                    * XMMatrixTranslation(p.Translation.x, p.Translation.y, p.Translation.z);
                if (joint.Parent >= 0) joint.World *= joints[joint.Parent].World;
            }
        }
        bool RotationOf(FXMMATRIX matrix, XMVECTOR& rotation)
        {
            XMVECTOR scale, translation;
            if (!XMMatrixDecompose(&scale, &rotation, &translation, matrix)) return false;
            XMFLOAT3 s;
            XMStoreFloat3(&s, scale);
            // 비균일/반전 스케일은 회전만 바꿔 길이를 유지할 수 없다. 임의 보정 대신 안전하게 거부한다.
            return std::isfinite(s.x) && std::isfinite(s.y) && std::isfinite(s.z) && s.x > 1e-7f
                && std::abs(s.x - s.y) <= s.x * 1e-4f && std::abs(s.x - s.z) <= s.x * 1e-4f;
        }
        bool ValidateChain(const std::vector<Joint>& joints, int end, std::string& error)
        {
            for (int i = end; i >= 0; i = joints[i].Parent)
            {
                const auto& p = joints[i].Local;
                const float length = XMVectorGetX(XMVector4LengthSq(XMLoadFloat4(&p.Rotation)));
                // 월드 행렬만 검사하면 서로 상쇄된 음수/비균일 스케일을 놓칠 수 있다.
                // 회전으로 길이를 보존하는 솔버이므로 각 조상 본의 로컬 변형도 검사한다.
                if (!std::isfinite(length) || std::abs(length - 1.0f) > 1e-3f
                    || !std::isfinite(p.Translation.x) || !std::isfinite(p.Translation.y) || !std::isfinite(p.Translation.z)
                    || !std::isfinite(p.Scale.x) || !std::isfinite(p.Scale.y) || !std::isfinite(p.Scale.z)
                    || p.Scale.x <= 0 || p.Scale.y <= 0 || p.Scale.z <= 0
                    || std::abs(p.Scale.x - p.Scale.y) > p.Scale.x * 1e-4f
                    || std::abs(p.Scale.x - p.Scale.z) > p.Scale.x * 1e-4f)
                { error = "IK requires finite transforms, normalized rotations and positive uniform bone scales"; return false; }
                XMVECTOR rotation;
                if (!RotationOf(joints[i].World, rotation))
                { error = "degenerate or unsupported accumulated bone transform"; return false; }
            }
            return true;
        }
        bool IsDescendant(const std::vector<Joint>& joints, int child, int ancestor)
        {
            for (int i = joints[child].Parent; i >= 0; i = joints[i].Parent)
                if (i == ancestor) return true;
            return false;
        }
        bool UniquePoseName(const std::vector<Joint>& joints, int index)
        {
            // Avatar 경로로 대상을 찾더라도 현재 포즈 저장 키는 이름이다. 중복 이름은 덮어쓰지 않는다.
            return std::count_if(joints.begin(), joints.end(), [&](const Joint& other) {
                return other.Node->Name == joints[index].Node->Name;
            }) == 1;
        }
        XMVECTOR Between(XMVECTOR from, XMVECTOR to)
        {
            from = XMVector3Normalize(from);
            to = XMVector3Normalize(to);
            float dot = std::clamp(XMVectorGetX(XMVector3Dot(from, to)), -1.0f, 1.0f);
            if (dot > 0.999999f) return XMQuaternionIdentity();
            if (dot < -0.999999f)
            {
                XMVECTOR axis = XMVector3Cross(from, XMVectorSet(1, 0, 0, 0));
                if (XMVectorGetX(XMVector3LengthSq(axis)) < 1e-6f)
                    axis = XMVector3Cross(from, XMVectorSet(0, 1, 0, 0));
                return XMQuaternionRotationAxis(axis, XM_PI);
            }
            return XMQuaternionNormalize(XMVectorSetW(XMVector3Cross(from, to), 1.0f + dot));
        }
        bool RotateJoint(std::vector<Joint>& joints, int index, XMVECTOR from, XMVECTOR to)
        {
            XMVECTOR worldRotation, parentRotation = XMQuaternionIdentity();
            if (!RotationOf(joints[index].World, worldRotation)) return false;
            if (joints[index].Parent >= 0 && !RotationOf(joints[joints[index].Parent].World, parentRotation)) return false;
            auto desiredWorld = XMMatrixRotationQuaternion(worldRotation) * XMMatrixRotationQuaternion(Between(from, to));
            auto desiredLocal = desiredWorld * XMMatrixTranspose(XMMatrixRotationQuaternion(parentRotation));
            XMStoreFloat4(&joints[index].Local.Rotation, XMQuaternionNormalize(XMQuaternionRotationMatrix(desiredLocal)));
            UpdateWorld(joints);
            return true;
        }
    }

    bool SolveIKRotation(const ModelNode& root, const std::string& bone,
        const AnimatorIKTarget& target, std::unordered_map<std::string, BonePose>& pose, std::string& error)
    {
        error.clear();
        auto desired = XMLoadFloat4(&target.Rotation);
        float length = XMVectorGetX(XMVector4LengthSq(desired));
        if (!std::isfinite(length) || length < 1e-8f || !std::isfinite(target.RotationWeight))
        { error = "invalid IK rotation target"; return false; }
        std::vector<Joint> joints;
        Gather(root, -1, joints, pose);
        UpdateWorld(joints);
        int index = -1;
        for (int i = 0; i < static_cast<int>(joints.size()); ++i)
            if (joints[i].Node->Name == bone || joints[i].Node->Path == bone)
            {
                if (index >= 0) { error = "ambiguous rotation bone"; return false; }
                index = i;
            }
        if (index < 0) { error = "rotation bone not found"; return false; }
        if (!UniquePoseName(joints, index)) { error = "duplicate pose bone name"; return false; }
        XMVECTOR current, parent = XMQuaternionIdentity();
        if (!ValidateChain(joints, index, error)) return false;
        RotationOf(joints[index].World, current);
        if (joints[index].Parent >= 0) RotationOf(joints[joints[index].Parent].World, parent);
        // 목표는 모델 기준 방향이다. 위치 IK 적용 후의 부모 회전을 제거해야 말단 방향이 맞는다.
        auto blended = XMQuaternionSlerp(current, XMQuaternionNormalize(desired),
            std::clamp(target.RotationWeight, 0.0f, 1.0f));
        auto local = XMQuaternionNormalize(XMQuaternionRotationMatrix(
            XMMatrixRotationQuaternion(blended) * XMMatrixTranspose(XMMatrixRotationQuaternion(parent))));
        XMFLOAT4 result;
        XMStoreFloat4(&result, local);
        if (!std::isfinite(result.x) || !std::isfinite(result.y) || !std::isfinite(result.z) || !std::isfinite(result.w))
        { error = "non-finite solved orientation"; return false; }
        auto& output = pose[joints[index].Node->Name];
        output.Rotation = result;
        output.HasRotation = true;
        return true;
    }

    bool SolveTwoBoneIK(const ModelNode& root, const std::array<std::string, 3>& chain,
        const AnimatorIKTarget& target, std::unordered_map<std::string, BonePose>& pose, std::string& error)
    {
        error.clear();
        if (!std::isfinite(target.Weight) || !std::isfinite(target.Position.x)
            || !std::isfinite(target.Position.y) || !std::isfinite(target.Position.z))
        { error = "non-finite IK target"; return false; }
        std::vector<Joint> joints;
        Gather(root, -1, joints, pose);
        UpdateWorld(joints);
        std::array<int, 3> indices{ -1, -1, -1 };
        for (int i = 0; i < static_cast<int>(joints.size()); ++i)
            for (int c = 0; c < 3; ++c)
                if (joints[i].Node->Name == chain[c] || joints[i].Node->Path == chain[c])
                {
                    if (indices[c] >= 0) { error = "ambiguous bone names"; return false; }
                    indices[c] = i;
                }
        if (indices[0] < 0 || indices[1] < 0 || indices[2] < 0
            || !IsDescendant(joints, indices[1], indices[0]) || !IsDescendant(joints, indices[2], indices[1]))
        { error = "expected ordered upper, lower and end bones in one ancestor chain"; return false; }
        for (int index : indices)
            if (!UniquePoseName(joints, index)) { error = "duplicate pose bone name"; return false; }
        if (!ValidateChain(joints, indices[2], error)) return false;
        // 보조 본의 로컬 포즈는 유지한다. 조상 회전이 보조 본을 거쳐 전달되므로
        // 매핑된 관절 사이의 실제 위치로 두 구간 길이를 계산하면 직계 자식일 필요가 없다.
        auto a = joints[indices[0]].World.r[3];
        auto b = joints[indices[1]].World.r[3];
        auto c = joints[indices[2]].World.r[3];
        float upper = XMVectorGetX(XMVector3Length(b - a));
        float lower = XMVectorGetX(XMVector3Length(c - b));
        auto direction = XMLoadFloat3(&target.Position) - a;
        float distance = XMVectorGetX(XMVector3Length(direction));
        if (!std::isfinite(upper + lower + distance) || upper < 1e-6f || lower < 1e-6f || distance < 1e-6f)
        { error = "zero-length limb or target at limb origin"; return false; }
        direction = XMVector3Normalize(direction);
        // 삼각형의 두 변 길이는 고정한다. 닿지 않는 목표는 도달 가능한 구간으로 제한한다.
        float epsilon = (std::min)(upper, lower) * 1e-4f;
        distance = std::clamp(distance, std::abs(upper - lower) + epsilon, upper + lower - epsilon);
        auto bend = (b - a) - direction * XMVectorGetX(XMVector3Dot(b - a, direction));
        if (XMVectorGetX(XMVector3LengthSq(bend)) < 1e-10f)
        {
            bend = XMVector3Cross(direction, XMVectorSet(0, 1, 0, 0));
            if (XMVectorGetX(XMVector3LengthSq(bend)) < 1e-10f)
                bend = XMVector3Cross(direction, XMVectorSet(1, 0, 0, 0));
        }
        bend = XMVector3Normalize(bend);
        const double u = upper, l = lower, d = distance;
        const double alongDouble = (u * u - l * l + d * d) / (2.0 * d);
        float along = static_cast<float>(alongDouble);
        float height = static_cast<float>(std::sqrt((std::max)(0.0, u * u - alongDouble * alongDouble)));
        auto elbow = a + direction * along + bend * height;
        auto end = a + direction * distance;
        const auto originalUpper = joints[indices[0]].Local.Rotation;
        const auto originalLower = joints[indices[1]].Local.Rotation;
        for (auto rotation : { originalUpper, originalLower })
        {
            float length = XMVectorGetX(XMVector4LengthSq(XMLoadFloat4(&rotation)));
            if (!std::isfinite(length) || length < 1e-8f)
            { error = "invalid source rotation"; return false; }
        }
        if (!RotateJoint(joints, indices[0], b - a, elbow - a))
        { error = "invalid upper limb rotation"; return false; }
        b = joints[indices[1]].World.r[3];
        c = joints[indices[2]].World.r[3];
        if (!RotateJoint(joints, indices[1], c - b, end - b))
        { error = "invalid lower limb rotation"; return false; }
        float weight = std::clamp(target.Weight, 0.0f, 1.0f);
        std::array<XMFLOAT4, 2> rotations;
        for (int i = 0; i < 2; ++i)
        {
            auto original = i == 0 ? originalUpper : originalLower;
            XMStoreFloat4(&rotations[i], XMQuaternionNormalize(XMQuaternionSlerp(
                XMQuaternionNormalize(XMLoadFloat4(&original)), XMLoadFloat4(&joints[indices[i]].Local.Rotation), weight)));
            const auto& q = rotations[i];
            if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w))
            { error = "non-finite solved rotation"; return false; }
        }
        // 두 회전이 모두 유효할 때만 반영해 실패한 계산이 포즈의 일부를 바꾸지 않도록 한다.
        for (int i = 0; i < 2; ++i)
        {
            auto& output = pose[joints[indices[i]].Node->Name];
            output.Rotation = rotations[i];
            output.HasRotation = true;
        }
        return true;
    }
}

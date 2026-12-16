#pragma once
#include "Mesh.h"
#include <cstddef>
#include <algorithm>
#include <cmath>

namespace CCEngine
{
    static_assert(sizeof(Vertex3D) == 64);
    static_assert(offsetof(Vertex3D, Normal) == 12);
    static_assert(offsetof(Vertex3D, TexCoord) == 24);
    static_assert(offsetof(Vertex3D, BoneIDs) == 32);
    static_assert(offsetof(Vertex3D, Weights) == 48);
    Mesh::Mesh(const std::vector<Vertex3D>& vertices, const std::vector<uint32_t>& indices)
        : m_Vertices(vertices), m_Indices(indices)
    {
        m_AnimationBoundsValid = !vertices.empty();
        if (!vertices.empty()) m_BoundsMin = m_BoundsMax = vertices.front().Position;
        // 정적 경계와 사용하는 본 목록은 생성 시 한 번만 구한다. 매 프레임 정점 전체를 순회하지 않는다.
        for (const auto& vertex : vertices)
        {
            const auto& p = vertex.Position;
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) m_AnimationBoundsValid = false;
            m_BoundsMin = { (std::min)(m_BoundsMin.x, p.x), (std::min)(m_BoundsMin.y, p.y), (std::min)(m_BoundsMin.z, p.z) };
            m_BoundsMax = { (std::max)(m_BoundsMax.x, p.x), (std::max)(m_BoundsMax.y, p.y), (std::max)(m_BoundsMax.z, p.z) };
            float total = 0;
            for (int i = 0; i < 4; ++i)
            {
                float weight = vertex.Weights[i];
                if (!std::isfinite(weight) || weight < 0) m_AnimationBoundsValid = false;
                if (weight <= 0) continue;
                if (vertex.BoneIDs[i] < 0) { m_AnimationBoundsValid = false; continue; }
                total += weight;
                if (std::find(m_BoundsBoneIDs.begin(), m_BoundsBoneIDs.end(), vertex.BoneIDs[i]) == m_BoundsBoneIDs.end())
                    m_BoundsBoneIDs.push_back(vertex.BoneIDs[i]);
            }
            if (total > 0 && std::abs(total - 1.0f) > 1e-4f) m_AnimationBoundsValid = false;
        }
        // Animator가 붙어 있어도 모든 메시가 스킨드 메시는 아니다.
        // 생성 시 한 번만 본 가중치를 확인해 두면 렌더 루프에서 정점 배열을 매번 훑지 않아도 된다.
        for (const Vertex3D& vertex : vertices)
        {
            for (int i = 0; i < 4; ++i)
            {
                if (vertex.BoneIDs[i] >= 0 && vertex.Weights[i] > 0.0f)
                {
                    m_HasSkinWeights = true;
                    break;
                }
            }

            if (m_HasSkinWeights)
                break;
        }

        // 디버그 와이어, bounds 계산, 에디터 피킹처럼 CPU에서 다시 읽어야 하는 기능이 있다.
        // GPU 버퍼를 만든 뒤 원본을 버리면 이런 에디터 기능이 매번 임포터를 다시 열어야 해서 느려진다.
        // 1. Vertex Buffer 생성 및 데이터 전송
        m_VertexBuffer.reset(VertexBuffer::Create((void*)vertices.data(), (uint32_t)(vertices.size() * sizeof(Vertex3D))));

        // 2. 버퍼 레이아웃 설정 
        BufferLayout layout = {
            { ShaderDataType::Float3, "POSITION" },
            { ShaderDataType::Float3, "NORMAL" },
            { ShaderDataType::Float2, "TEXCOORD" },
            { ShaderDataType::Int4, "BONEIDS" },
            { ShaderDataType::Float4, "WEIGHTS" }
        };
        layout.Validate(sizeof(Vertex3D));
        m_VertexBuffer->SetLayout(layout);

        // 3. Index Buffer 생성 및 데이터 전송
        m_IndexBuffer.reset(IndexBuffer::Create((uint32_t*)indices.data(), (uint32_t)indices.size()));
    }

    void Mesh::Bind() const
    {
        if (m_VertexBuffer) m_VertexBuffer->Bind();
        if (m_IndexBuffer) m_IndexBuffer->Bind();
    }

    void Mesh::Unbind() const
    {
        if (m_VertexBuffer) m_VertexBuffer->Unbind();
        if (m_IndexBuffer) m_IndexBuffer->Unbind();
    }
}

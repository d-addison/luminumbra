#pragma once

// Private to the opt-in Diligent renderer. The caller binds each physical
// mesh/material and its index buffer between dispatch and submit.
#include "../../InstanceCulling.h"
#include "../SceneDraw.h"

#include "Buffer.h"
#include "BufferView.h"
#include "DeviceContext.h"
#include "PipelineState.h"
#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"
#include "Shader.h"
#include "ShaderResourceBinding.h"
#include "ShaderResourceVariable.h"
#include "TextureView.h"

#include <span>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

class InstanceDraw {
public:
    bool dispatch(Diligent::IRenderDevice& device,
                  Diligent::IDeviceContext& context,
                  const char* source,
                  CullView view,
                  std::span<const CullInstance> items,
                  std::span<const CullGroup> groups,
                  std::span<const CullBin> bins,
                  std::span<const int> history,
                  Diligent::ITextureView* prior,
                  Diligent::ITextureView* current) {
        using namespace Diligent;
        m_bins.clear();
        const auto total = m_layout.command_count(items, groups, bins, history.size());
        if (!source || !total || !prior || !current)
            return false;
        ShaderCreateInfo shader;
        shader.Desc.Name = "instance_cull";
        shader.Desc.ShaderType = SHADER_TYPE_COMPUTE;
        shader.Desc.UseCombinedTextureSamplers = true;
        shader.SourceLanguage = SHADER_SOURCE_LANGUAGE_GLSL_VERBATIM;
        shader.Source = source;
        shader.EntryPoint = "main";
        RefCntAutoPtr<IShader> compute;
        device.CreateShader(shader, &compute);
        if (!compute)
            return false;
        ComputePipelineStateCreateInfo pipeline;
        pipeline.PSODesc.Name = shader.Desc.Name;
        pipeline.PSODesc.PipelineType = PIPELINE_TYPE_COMPUTE;
        const ImmutableSamplerDesc samplers[]{
            {SHADER_TYPE_COMPUTE, "u_priorDepth", SamplerDesc{}},
            {SHADER_TYPE_COMPUTE, "u_currentDepth", SamplerDesc{}}};
        pipeline.PSODesc.ResourceLayout.ImmutableSamplers = samplers;
        pipeline.PSODesc.ResourceLayout.NumImmutableSamplers = 2;
        pipeline.pCS = compute;
        RefCntAutoPtr<IPipelineState> state;
        device.CreateComputePipelineState(pipeline, &state);
        if (!state)
            return false;
        auto* previous = state->GetStaticVariableByName(SHADER_TYPE_COMPUTE, "u_priorDepth");
        auto* depth = state->GetStaticVariableByName(SHADER_TYPE_COMPUTE, "u_currentDepth");
        if (!previous || !depth)
            return false;
        previous->Set(prior);
        depth->Set(current);
        const auto bind = [&](const char* name, auto records, BIND_FLAGS flags = BIND_NONE) {
            auto* var = state->GetStaticVariableByName(SHADER_TYPE_COMPUTE, name);
            RefCntAutoPtr<IBuffer> result;
            if (!var)
                return result;
            ShaderResourceDesc resource;
            var->GetResourceDesc(resource);
            const bool read = resource.Type == SHADER_RESOURCE_TYPE_BUFFER_SRV;
            BufferDesc desc;
            desc.Name = name;
            desc.Mode = BUFFER_MODE_STRUCTURED;
            desc.ElementByteStride = sizeof(typename decltype(records)::element_type);
            desc.Size = records.size_bytes();
            desc.BindFlags = flags | (read ? BIND_SHADER_RESOURCE : BIND_UNORDERED_ACCESS);
            BufferData data;
            data.pData = records.data();
            data.DataSize = desc.Size;
            device.CreateBuffer(desc, &data, &result);
            if (result)
                var->Set(result->GetDefaultView(read ? BUFFER_VIEW_SHADER_RESOURCE
                                                     : BUFFER_VIEW_UNORDERED_ACCESS));
            return result;
        };
        view.count = static_cast<Uint32>(items.size());
        std::vector<IndexedRange> zero(total, IndexedRange{0, 0});
        std::vector<Uint32> initial_counts(4 + bins.size());
        const auto constants = bind("View", std::span(&view, 1));
        const auto families = bind("Groups", groups);
        const auto ranges = bind("Bins", bins);
        instances = bind("Instances", items, BIND_VERTEX_BUFFER);
        levels = bind("History", history);
        commands = bind("Commands", std::span(zero), BIND_INDIRECT_DRAW_ARGS);
        counts = bind("Counts", std::span(initial_counts), BIND_INDIRECT_DRAW_ARGS);
        if (!constants || !families || !ranges || !instances || !levels || !commands || !counts)
            return false;
        RefCntAutoPtr<IShaderResourceBinding> bindings;
        state->CreateShaderResourceBinding(&bindings, true);
        if (!bindings)
            return false;
        context.SetPipelineState(state);
        context.CommitShaderResources(bindings, RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
        context.DispatchCompute(DispatchComputeAttribs{(view.count + 63) / 64, 1});
        m_bins.assign(bins.begin(), bins.end());
        return true;
    }

    bool submit(Diligent::IRenderDevice& device,
                Diligent::IDeviceContext& context,
                std::size_t bin) const {
        using namespace Diligent;
        if (bin >= m_bins.size())
            return false;
        const auto& caps = device.GetAdapterInfo().DrawCommand;
        const auto& range = m_bins[bin];
        if (!(caps.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT) ||
            range.capacity > caps.MaxDrawIndirectCount)
            return false;
        DrawIndexedIndirectAttribs draw;
        draw.IndexType = VT_UINT32;
        draw.pAttribsBuffer = commands;
        draw.DrawArgsOffset = range.first * sizeof(IndexedRange);
        draw.DrawArgsStride = sizeof(IndexedRange);
        draw.DrawCount = range.capacity;
        draw.Flags = DRAW_FLAG_VERIFY_ALL;
        draw.AttribsBufferStateTransitionMode = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        const auto& info = device.GetDeviceInfo();
        const bool gl_supports_indirect_count =
            !info.IsGLDevice() || info.APIVersion.Major > 4 ||
            (info.APIVersion.Major == 4 && info.APIVersion.Minor >= 6);
        if (gl_supports_indirect_count &&
            (caps.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT_COUNTER_BUFFER)) {
            draw.pCounterBuffer = counts;
            draw.CounterOffset = sizeof(CullCounters) + bin * sizeof(Uint32);
            draw.CounterBufferStateTransitionMode = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        }
        context.DrawIndexedIndirect(draw);
        return true;
    }

    Diligent::IBuffer* counters() const {
        return counts;
    }
    Diligent::RefCntAutoPtr<Diligent::IBuffer> instances, levels;

private:
    CullLayout m_layout;
    std::vector<CullBin> m_bins;
    Diligent::RefCntAutoPtr<Diligent::IBuffer> commands, counts;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend

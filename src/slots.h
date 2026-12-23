#pragma once
/* vtable slot indices; filled by slots.c from the SDK's C vtable structs */
#ifdef __cplusplus
extern "C" {
#endif
typedef struct VrSlots {
    int QueryInterface;
    /* ID3D12Device */
    int Dev_CreateCommandQueue, Dev_CreateCommandAllocator, Dev_CreateGraphicsPipelineState,
        Dev_CreateComputePipelineState, Dev_CreateCommandList, Dev_CreateDescriptorHeap,
        Dev_GetDescriptorHandleIncrementSize, Dev_CreateRootSignature, Dev_CreateRenderTargetView,
        Dev_CreateDepthStencilView, Dev_CreateCommittedResource, Dev_CreateHeap,
        Dev_CreatePlacedResource, Dev_CreateReservedResource, Dev_CreateFence,
        Dev2_CreatePipelineState, Dev4_CreateCommandList1, Dev4_CreateCommittedResource1,
        Dev4_CreateReservedResource1, Dev8_CreateCommittedResource2, Dev8_CreatePlacedResource1,
        Dev10_CreateCommittedResource3, Dev10_CreatePlacedResource2, Dev10_CreateReservedResource2,
        Dev_CreateConstantBufferView, Dev_CreateShaderResourceView, Dev_CreateUnorderedAccessView,
        Dev_CopyDescriptors, Dev_CopyDescriptorsSimple,
        Dev1_CreatePipelineLibrary, Lib_StorePipeline, Lib_LoadGraphicsPipeline, Lib_LoadComputePipeline,
        Lib_GetSerializedSize, Lib_Serialize, Lib1_LoadPipeline, Pso_GetCachedBlob;
    int Res_Map, Res_Unmap;
    /* ID3D12CommandQueue */
    int Q_ExecuteCommandLists, Q_Signal, Q_Wait, Q_GetDesc;
    /* ID3D12GraphicsCommandList */
    int CL_Close, CL_Reset, CL_DrawInstanced, CL_DrawIndexedInstanced, CL_Dispatch,
        CL_CopyBufferRegion, CL_CopyTextureRegion, CL_CopyResource, CL_ResolveSubresource,
        CL_RSSetViewports, CL_RSSetScissorRects, CL_SetPipelineState, CL_ResourceBarrier,
        CL_ExecuteBundle, CL_SetGraphicsRootSignature, CL_SetGraphicsRoot32BitConstant,
        CL_SetGraphicsRoot32BitConstants, CL_SetGraphicsRootConstantBufferView,
        CL_OMSetRenderTargets, CL_ClearDepthStencilView, CL_ClearRenderTargetView,
        CL_ExecuteIndirect, CL4_BeginRenderPass, CL7_Barrier,
        CL_IASetPrimitiveTopology, CL_IASetVertexBuffers, CL_IASetIndexBuffer, CL_SetDescriptorHeaps,
        CL_SetComputeRootSignature, CL_SetComputeRootDescriptorTable, CL_SetGraphicsRootDescriptorTable,
        CL_SetComputeRoot32BitConstant, CL_SetComputeRoot32BitConstants, CL_SetComputeRootConstantBufferView,
        CL_SetComputeRootShaderResourceView, CL_SetGraphicsRootShaderResourceView,
        CL_SetComputeRootUnorderedAccessView, CL_SetGraphicsRootUnorderedAccessView, CL4_EndRenderPass;
    /* DXGI */
    int F_CreateSwapChain, F2_CreateSwapChainForHwnd;
    int SC_Present, SC_GetBuffer, SC_SetFullscreenState, SC_ResizeBuffers, SC1_Present1,
        SC2_SetMaximumFrameLatency, SC2_GetFrameLatencyWaitableObject, SC3_ResizeBuffers1;
    /* DirectInput8 */
    int DI_CreateDevice, DI_EnumDevices, DID_GetDeviceInfo;
} VrSlots;
extern const VrSlots g_slots;
#ifdef __cplusplus
}
#endif

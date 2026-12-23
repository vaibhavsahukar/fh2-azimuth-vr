/* slots.c - vtable slot indices computed from the Windows SDK's C interface
   definitions (offsetof on the *Vtbl structs), so we never hand-count slots. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <stddef.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dinput.h>
#include "slots.h"

#define S(vt, m) (int)(offsetof(vt, m) / sizeof(void*))

const VrSlots g_slots = {
    /* IUnknown */
    S(IUnknownVtbl, QueryInterface),
    /* ID3D12Device */
    S(ID3D12DeviceVtbl, CreateCommandQueue),
    S(ID3D12DeviceVtbl, CreateCommandAllocator),
    S(ID3D12DeviceVtbl, CreateGraphicsPipelineState),
    S(ID3D12DeviceVtbl, CreateComputePipelineState),
    S(ID3D12DeviceVtbl, CreateCommandList),
    S(ID3D12DeviceVtbl, CreateDescriptorHeap),
    S(ID3D12DeviceVtbl, GetDescriptorHandleIncrementSize),
    S(ID3D12DeviceVtbl, CreateRootSignature),
    S(ID3D12DeviceVtbl, CreateRenderTargetView),
    S(ID3D12DeviceVtbl, CreateDepthStencilView),
    S(ID3D12DeviceVtbl, CreateCommittedResource),
    S(ID3D12DeviceVtbl, CreateHeap),
    S(ID3D12DeviceVtbl, CreatePlacedResource),
    S(ID3D12DeviceVtbl, CreateReservedResource),
    S(ID3D12DeviceVtbl, CreateFence),
    S(ID3D12Device2Vtbl, CreatePipelineState),
    S(ID3D12Device4Vtbl, CreateCommandList1),
    S(ID3D12Device4Vtbl, CreateCommittedResource1),
    S(ID3D12Device4Vtbl, CreateReservedResource1),
    S(ID3D12Device8Vtbl, CreateCommittedResource2),
    S(ID3D12Device8Vtbl, CreatePlacedResource1),
    S(ID3D12Device10Vtbl, CreateCommittedResource3),
    S(ID3D12Device10Vtbl, CreatePlacedResource2),
    S(ID3D12Device10Vtbl, CreateReservedResource2),
    S(ID3D12DeviceVtbl, CreateConstantBufferView),
    S(ID3D12DeviceVtbl, CreateShaderResourceView),
    S(ID3D12DeviceVtbl, CreateUnorderedAccessView),
    S(ID3D12DeviceVtbl, CopyDescriptors),
    S(ID3D12DeviceVtbl, CopyDescriptorsSimple),
    S(ID3D12Device1Vtbl, CreatePipelineLibrary),
    S(ID3D12PipelineLibraryVtbl, StorePipeline),
    S(ID3D12PipelineLibraryVtbl, LoadGraphicsPipeline),
    S(ID3D12PipelineLibraryVtbl, LoadComputePipeline),
    S(ID3D12PipelineLibraryVtbl, GetSerializedSize),
    S(ID3D12PipelineLibraryVtbl, Serialize),
    S(ID3D12PipelineLibrary1Vtbl, LoadPipeline),
    S(ID3D12PipelineStateVtbl, GetCachedBlob),
    /* ID3D12Resource */
    S(ID3D12ResourceVtbl, Map),
    S(ID3D12ResourceVtbl, Unmap),
    /* ID3D12CommandQueue */
    S(ID3D12CommandQueueVtbl, ExecuteCommandLists),
    S(ID3D12CommandQueueVtbl, Signal),
    S(ID3D12CommandQueueVtbl, Wait),
    S(ID3D12CommandQueueVtbl, GetDesc),
    /* ID3D12GraphicsCommandList */
    S(ID3D12GraphicsCommandListVtbl, Close),
    S(ID3D12GraphicsCommandListVtbl, Reset),
    S(ID3D12GraphicsCommandListVtbl, DrawInstanced),
    S(ID3D12GraphicsCommandListVtbl, DrawIndexedInstanced),
    S(ID3D12GraphicsCommandListVtbl, Dispatch),
    S(ID3D12GraphicsCommandListVtbl, CopyBufferRegion),
    S(ID3D12GraphicsCommandListVtbl, CopyTextureRegion),
    S(ID3D12GraphicsCommandListVtbl, CopyResource),
    S(ID3D12GraphicsCommandListVtbl, ResolveSubresource),
    S(ID3D12GraphicsCommandListVtbl, RSSetViewports),
    S(ID3D12GraphicsCommandListVtbl, RSSetScissorRects),
    S(ID3D12GraphicsCommandListVtbl, SetPipelineState),
    S(ID3D12GraphicsCommandListVtbl, ResourceBarrier),
    S(ID3D12GraphicsCommandListVtbl, ExecuteBundle),
    S(ID3D12GraphicsCommandListVtbl, SetGraphicsRootSignature),
    S(ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstant),
    S(ID3D12GraphicsCommandListVtbl, SetGraphicsRoot32BitConstants),
    S(ID3D12GraphicsCommandListVtbl, SetGraphicsRootConstantBufferView),
    S(ID3D12GraphicsCommandListVtbl, OMSetRenderTargets),
    S(ID3D12GraphicsCommandListVtbl, ClearDepthStencilView),
    S(ID3D12GraphicsCommandListVtbl, ClearRenderTargetView),
    S(ID3D12GraphicsCommandListVtbl, ExecuteIndirect),
    S(ID3D12GraphicsCommandList4Vtbl, BeginRenderPass),
    S(ID3D12GraphicsCommandList7Vtbl, Barrier),
    S(ID3D12GraphicsCommandListVtbl, IASetPrimitiveTopology),
    S(ID3D12GraphicsCommandListVtbl, IASetVertexBuffers),
    S(ID3D12GraphicsCommandListVtbl, IASetIndexBuffer),
    S(ID3D12GraphicsCommandListVtbl, SetDescriptorHeaps),
    S(ID3D12GraphicsCommandListVtbl, SetComputeRootSignature),
    S(ID3D12GraphicsCommandListVtbl, SetComputeRootDescriptorTable),
    S(ID3D12GraphicsCommandListVtbl, SetGraphicsRootDescriptorTable),
    S(ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstant),
    S(ID3D12GraphicsCommandListVtbl, SetComputeRoot32BitConstants),
    S(ID3D12GraphicsCommandListVtbl, SetComputeRootConstantBufferView),
    S(ID3D12GraphicsCommandListVtbl, SetComputeRootShaderResourceView),
    S(ID3D12GraphicsCommandListVtbl, SetGraphicsRootShaderResourceView),
    S(ID3D12GraphicsCommandListVtbl, SetComputeRootUnorderedAccessView),
    S(ID3D12GraphicsCommandListVtbl, SetGraphicsRootUnorderedAccessView),
    S(ID3D12GraphicsCommandList4Vtbl, EndRenderPass),
    /* IDXGIFactory / IDXGIFactory2 */
    S(IDXGIFactoryVtbl, CreateSwapChain),
    S(IDXGIFactory2Vtbl, CreateSwapChainForHwnd),
    /* IDXGISwapChain* */
    S(IDXGISwapChainVtbl, Present),
    S(IDXGISwapChainVtbl, GetBuffer),
    S(IDXGISwapChainVtbl, SetFullscreenState),
    S(IDXGISwapChainVtbl, ResizeBuffers),
    S(IDXGISwapChain1Vtbl, Present1),
    S(IDXGISwapChain2Vtbl, SetMaximumFrameLatency),
    S(IDXGISwapChain2Vtbl, GetFrameLatencyWaitableObject),
    S(IDXGISwapChain3Vtbl, ResizeBuffers1),
    /* IDirectInput8 (W and A share the layout) */
    S(IDirectInput8WVtbl, CreateDevice),
    S(IDirectInput8WVtbl, EnumDevices),
    S(IDirectInputDevice8WVtbl, GetDeviceInfo),
};

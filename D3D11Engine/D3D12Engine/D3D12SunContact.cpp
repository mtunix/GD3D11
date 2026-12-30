// Contact shadows of the sun or moon without ray tracing (Shaders/D3D12/SunContact.hlsl). A sun mask from
// TraceRtShadows has its own, so this pass stays out of those frames.
#include "../pch.h"
#include "D3D12GraphicsEngine.h"
#include "../Engine.h"
#include "../GothicAPI.h"

#include "D3D12EngineCommon.h"

bool D3D12GraphicsEngine::CreateSunContactResources( INT2 size ) {
    m_SunContactSize = {};
    Rhi::Device* device = m_Rhi.Get();
    if ( !device || size.x < 4 || size.y < 4 ) return false;
    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = static_cast<UINT64>( size.x );
    dd.Height = static_cast<UINT>( size.y );
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = DXGI_FORMAT_R8_UNORM;
    dd.SampleDesc.Count = 1;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if ( FAILED( m_Rhi->CreateResource( D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
        m_SunContactMask.ReleaseAndGetAddressOf(), Rhi::RESOURCE_FLAG_TRACK_LAYOUT ) ) ) {
        Logging::Wrn( "D3D12: failed to create the sun contact shadow mask ({}x{}).", size.x, size.y );
        return false;
    }
    m_SunContactMask->SetName( L"SunContactMask" );
    if ( m_SunContactSrvSlot == UINT_MAX ) m_SunContactSrvSlot = AllocateSrvSlot();
    if ( m_SunContactUavSlot == UINT_MAX ) m_SunContactUavSlot = AllocateSrvSlot();
    if ( m_SunContactSrvSlot == UINT_MAX || m_SunContactUavSlot == UINT_MAX ) {
        m_SunContactMask.Reset();
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView( m_SunContactMask.Get(), &srv, GetSrvCpuHandle( m_SunContactSrvSlot ) );
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.Format = DXGI_FORMAT_R8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView( m_SunContactMask.Get(), nullptr, &uav, GetSrvCpuHandle( m_SunContactUavSlot ) );
    m_SunContactInPixelState = false;
    m_SunContactSize = size;
    return true;
}

void D3D12GraphicsEngine::RenderSunContactShadows() {
    const GothicRendererSettings& rs = Engine::GAPI->GetRendererState().RendererSettings;
    if ( m_RtSunTraced || !rs.SunContactShadows || !rs.EnableShadows || !m_FrameOpen || !m_SunContactMask || !m_Pipelines.SunContact.PSO
        || !m_DepthBuffer || m_DepthSrvSlot == UINT_MAX || m_ShadowMap.GetSunLight().Intensity <= 0.0f ) return;

    DX_ZONE( m_CmdList.Get(), "Sun Contact Shadows" );
    const XMFLOAT4X4& proj = Engine::GAPI->GetProjectionMatrix();
    XMFLOAT4X4 invView;
    Engine::GAPI->GetInverseViewMatrixXM( &invView );
    const XMFLOAT3& dir = m_ShadowMap.GetSunDirWS();
    auto toView = [&]( int axis ) { return invView.m[0][axis] * dir.x + invView.m[1][axis] * dir.y + invView.m[2][axis] * dir.z; };

    struct SunContactCB {
        float ProjScaleX, ProjScaleY, ProjZX, ProjZY;
        float LightDirVS[3]; float MarchLength;
        UINT Width, Height; float Range, Strength;
        float NoiseFrame, NoiseAmount, Pad[2];
    } cb = {
        proj._11, proj._22, proj._33, proj._34,
        { toView( 0 ), toView( 1 ), toView( 2 ) }, 70.0f,
        static_cast<UINT>( m_SunContactSize.x ), static_cast<UINT>( m_SunContactSize.y ), 6000.0f, 0.85f,
        // Only a temporal resolve averages the jitter away; without one it would stay as grain
        static_cast<float>( Engine::GAPI->GetFrameNumber() & 63 ), rs.GetIsTAAEnabled() ? 1.0f : 0.0f, {}
    };
    static_assert( sizeof( cb ) == 16 * sizeof( UINT ), "SunContactCB is 16 root constants" );

    TransitionSceneDepth( m_CmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE );
    if ( m_SunContactInPixelState )
        m_CmdList->TransitionBarrier( m_SunContactMask.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS );
    m_CmdList->SetPipelineState( m_Pipelines.SunContact.PSO.Get() );
    m_CmdList->SetComputeRootSignature( m_Pipelines.SunContact.RootSig.Get() );
    m_CmdList->SetComputeRoot32BitConstants( 0, 16, &cb, 0 );
    m_CmdList->SetComputeRootDescriptorTable( 1, GetSrvGpuHandle( m_DepthSrvSlot ) );
    m_CmdList->SetComputeRootDescriptorTable( 2, GetSrvGpuHandle( m_SunContactUavSlot ) );
    m_CmdList->Dispatch( ( cb.Width + 7 ) / 8, ( cb.Height + 7 ) / 8, 1 );
    m_CmdList->TransitionBarrier( m_SunContactMask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE );
    m_SunContactInPixelState = true;
    m_SunContactMaskSlot = m_SunContactMaskFrameSlot = m_SunContactSrvSlot;
}

#include "pch.h"
#include "AsyncVisualExtractor.h"
#include "WorldObjects.h"
#include "SkeletalNodeAttachments.h"
#include "WorldMeshSection.h"
#include "zCPolygon.h"
#include "GothicAPI.h"
#include "StaticLightFarField.h"
#include "Engine.h"
#include "BaseGraphicsEngine.h"
#include "zCVob.h"
#include "zCVobLight.h"
#include "zCVisual.h"
#include "zCMaterial.h"
#include "zCProgMeshProto.h"
#include "oCVisFX.h"
#include "MaterialFx.h"
#include "zCTexture.h"
#include "D3D11_Helpers.h"
#include "SharedVisualRegistry.h"
#include "WorldConverter.h"
#include "MorphGpu.h"
#include "ImGuiShim.h"
#include "RHI/GpuDebug.h"

MeshVisualInfo::~MeshVisualInfo() {
    // Backends that cache this pointer (D3D12's VOB arena retry list) must drop it before anything below
    // or in the base class frees what they would read through it.
    EngineLifetime::Notify( EngineLifetime::Kind::MeshVisualInfo, EngineLifetime::Event::Destroyed, this );
    // Node attachments may be extracted on a worker thread (WorldConverter::ExtractNodeVisualAsync).
    // Never free the target out from under a running job.
    if ( !GetIsReady() ) {
        WaitForPendingNodeVisualExtraction( this );
    }
    // The rest mesh is shared with every other zCMorphMesh resolving to the same rest pose.
    if ( RestVisual ) {
        s_SharedVisualRegistry->Release( RestVisual );
        RestVisual = nullptr;
    }
    if ( MorphMeshVisual ) {
        // Never inline: this can be the last reference, and the zCMorphMesh's destructor re-enters
        // OnVisualDeleted, which walks and deletes out of the very containers our callers are iterating
        // (render loops, ResetVobs, the shared-visual registry).
        s_AsyncVisualExtractor->QueueRelease( MorphMeshVisual );
        MorphMeshVisual = nullptr;
    }
    delete FullMesh;
}

void MeshVisualInfo::operator delete( void* p, size_t size ) {
    static const bool poison = [] {
        const bool on = GpuDebug::CommandLineHas( "-GSTRESSPOISONVISUALS" );
        if ( on ) Logging::Wrn( "-GSTRESSPOISONVISUALS: deleted MeshVisualInfos are poisoned and leaked (lifetime stress test)" );
        return on;
    }();
    if ( !p ) return;
    if ( poison ) {
        // Leaked on purpose: memory that is never reused keeps the poison, so a stale reader can't get lucky.
        memset( p, 0xDD, size );
        return;
    }
    ::operator delete( p, size );
}

SkeletalVobInfo::SkeletalVobInfo() :
    NodeAttachments( std::make_unique<SkeletalNodeAttachments>() ),
    IndoorVob{},
    VisibleInRenderPass{},
    WorldMatrix{},
    ParentBSPNodes{},
    PrevBoneTransforms{},
    PrevWorldMatrix{},
    HasValidPrevTransforms{},
    LastAniUpdateFrame{}
{
}

SkeletalVobInfo::~SkeletalVobInfo() {
    WorldConverter::ReleaseAllNodeAttachments( *NodeAttachments );
}

/** Updates the vobs constantbuffer */
void VobInfo::UpdateVobConstantBuffer(VS_ExConstantBuffer_PerInstance& cb) {
    UpdateState();
    cb.World = WorldMatrix;
    cb.Color = {0.0f, 0.0f, 0.0f, 1.0f};
}

void VobInfo::UpdateState() {
    WorldMatrix = *Vob->GetWorldMatrixPtr();
    LastRenderPosition = Vob->GetPositionWorld();
    LastRenderBBox = Vob->GetBBox();

    // Colorize the vob according to the underlaying polygon
    if ( GetStaticLightFarField().UsesEngineLight() ) {
        const float level = StaticLightFarField::GroundLevel( Vob );
        GroundColor = float4( level, level, level, 1.0f ).ToDWORD();
        if ( !FarFieldColor ) FarFieldColor = StaticLightFarField::VobFarField( Vob );   // new or moved: the bake has none
    } else if ( IsIndoorVob ) {
        // All lightmapped polys have this color, so just use it
        GroundColor = DEFAULT_LIGHTMAP_POLY_COLOR;
    } else {
        // Get the color of the first found feature of the ground poly
        GroundColor = Vob->GetGroundPoly() ? Vob->GetGroundPoly()->getFeatures()[0]->lightStatic : 0xFFFFFFFF;
    }
    UpdateItemEnv();
}

void VobInfo::UpdateItemEnv() {
    ItemEnv = 0;
#ifdef BUILD_GOTHIC_2_6_fix
    if ( Vob->GetVobType() != zVOB_TYPE_ITEM ) return;
    const oCItem* item = Vob->As<oCItem>();
    if ( !item || item->GetMainFlag() == oCItem::kMainFlagMelee ) return;
    const int material = item->GetSoundMaterial();
    if ( material != oCItem::kSoundMaterialMetal && material != oCItem::kSoundMaterialGlass ) return;

    // As ZenGin, plain meshes only (no morph meshes)
    zCVisual* visual = Vob->GetVisual();
    if ( !visual || strcmp( reinterpret_cast<zCObject*>(visual)->_GetClassDef()->className.ToChar(), "zCProgMeshProto" ) != 0 ) return;
    zCProgMeshProto* mesh = static_cast<zCProgMeshProto*>(visual);
    for ( int i = 0; i < mesh->GetNumSubmeshes(); ++i ) MaterialFx::AddItemMaterial( mesh->GetSubmesh( i )->Material );

    ItemEnv = ( material == oCItem::kSoundMaterialMetal ? kItemEnvMetal : kItemEnvGlass ) | ( Vob->IsIndoorVob() ? kItemEnvRoom : 0 );
#endif
}

VobInfo::EngineLightStats VobInfo::s_EngineLightStats;

void VobInfo::UpdateEngineLight() {
    EngineLight = 255;
#if GD_HAVE_VOB_CALC_STATIC_LIGHT
    // -GNODX7VOBLIGHT: light every vob as before (A/B of this rule)
    static const bool disabled = GpuDebug::CommandLineHas( "-GNODX7VOBLIGHT" );
    if ( disabled ) return;
    // How the DX7 renderer lights a mover in a lightmapped room (zCRenderLightContainer::CollectLights): the lights
    // in the BSP leaves it touches whose sphere reaches its bbox become D3D point lights, and its ambient is
    // 0.15 x zCVob::CalcStaticLight, which sums the static lights in range of the bbox center that a ray reaches.
    // With a sample of 0 it gets no ambient: the plates of the trap-plate puzzle in the Adanos temple stay black
    // unless a light spell is near. GD3D11 gave them the full sun/sky/GI ambient. Its point lights already stand
    // in for DX7's, so only the ambient is scaled. Static vobs take the same CalcStaticLight path, but cellar props
    // and lightmapped firs then turn into black silhouettes in GD3D11's lighting, so they are left out.
    if ( IsIndoorVob && Vob && Vob->GetHomeWorld() && Vob->As<zCMover>() ) {
        const auto t0 = std::chrono::steady_clock::now();
        const float3 c = Vob->CalcStaticLight();
        s_EngineLightStats.Seconds += std::chrono::duration<double>( std::chrono::steady_clock::now() - t0 ).count();
        ++s_EngineLightStats.Sampled;
        const float lum = 0.299f * c.x + 0.587f * c.y + 0.114f * c.z;
        constexpr float kFullLightLum = 40.0f;   // full light from about 40 of 255 up, darker below
        if ( lum < kFullLightLum )
            EngineLight = static_cast<uint8_t>( std::max( lum, 0.0f ) / kFullLightLum * 254.0f + 0.5f );
    }
#endif
    if ( EngineLight != 255 ) ++s_EngineLightStats.Limited;
    if ( EngineLight == 0 ) ++s_EngineLightStats.Black;
}

/** Updates the vobs constantbuffer */
void SkeletalVobInfo::UpdateVobConstantBuffer(VS_ExConstantBuffer_PerInstance& cb) {
    UpdateState();
    cb.World = WorldMatrix;
    cb.Color = {0.0f, 0.0f, 0.0f, 1.0f};
}

void SkeletalVobInfo::UpdateState() {
    WorldMatrix = *Vob->GetWorldMatrixPtr();
}

WorldMeshSectionInfo::~WorldMeshSectionInfo() {
    for ( auto& [k, mesh] : WorldMeshes ) {
        delete mesh;
    }

    for ( auto& [k, mesh] : SuppressedMeshes ) {
        delete mesh;
    }

    for ( auto& [texture, meshes] : WorldMeshesByCustomTexture ) {
        delete texture; // Meshes are stored in "WorldMeshes". Only delete the texture
    }

    for ( VobInfo* vob : Vobs ) {
        delete vob;
    }

    for ( zCPolygon* poly : SectionPolygons ) {
        delete poly;
    }

    delete FullStaticMesh;
}

SectionInstanceCache::~SectionInstanceCache() {
    InstanceCache.clear();
}

MeshInfo::~MeshInfo() {
    //Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize -= Indices.size() * sizeof(VERTEX_INDEX);
    //Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize -= Vertices.size() * sizeof(ExVertexStruct);

    // Drop any raw MeshInfo* a backend cached outside this object's own owner (D3D12's VOB arena
    // mega-buffer) BEFORE Vertices/Indices below are torn down - see OnMeshInfoDestroyed's comment.
    EngineLifetime::Notify( EngineLifetime::Kind::MeshInfo, EngineLifetime::Event::Destroyed, this );
    if ( Engine::ImGuiHandle ) Engine::ImGuiHandle->OnMeshInfoDestroyed( this );   // the editor's selection
    // Queued morph-fold jobs hold this pointer; the flag keeps every other mesh off MorphGpu's lock.
    if ( MorphFoldQueued ) MorphGpu::Forget( this );

    MeshVertexBuffer.reset();
    MeshPositionBuffer.reset();
    MeshTessBuffer.reset();
    MeshIndexBuffer.reset();
    MeshShadowIndexBuffer.reset();
}

void WorldMeshInfo::ShrinkCpuVertices() {
    if ( Vertices.empty() ) {
        return;
    }

    CpuVertices.resize( Vertices.size() );
    for ( size_t i = 0; i < Vertices.size(); ++i ) {
        CpuVertices[i].Position = Vertices[i].Position;
    }

    // clear() alone keeps the capacity, which is the whole 60-bytes-per-vertex allocation we are here to
    // give back. Swap with a temporary is the only way to actually release it.
    std::vector<ExVertexStruct>().swap( Vertices );
}

SkeletalMeshInfo::~SkeletalMeshInfo() {
    // Before Vertices/Indices go: a backend arena may still re-upload from them.
    EngineLifetime::Notify( EngineLifetime::Kind::SkeletalMeshInfo, EngineLifetime::Event::Destroyed, this );

    Engine::GAPI->GetRendererState().RendererInfo.SkeletalVerticesDataSize -= Indices.size() * sizeof( VERTEX_INDEX );
    Engine::GAPI->GetRendererState().RendererInfo.SkeletalVerticesDataSize -= Vertices.size() * sizeof( ExSkelVertexStruct );

    MeshVertexBuffer.reset();
    MeshIndexBuffer.reset();
}

/** Clears the cache for the given progmesh */
void SectionInstanceCache::ClearCacheForStatic( MeshVisualInfo* pm ) {
    if ( InstanceCache.contains( pm ) ) {
        InstanceCache[pm].reset();
        InstanceCacheData[pm].clear();
    }
}

/** Saves this sections mesh to a file */
void WorldMeshSectionInfo::SaveSectionMeshToFile( const std::string& name ) {
    FILE* f;
    fopen_s( &f, name.c_str(), "wb" );

    if ( !f )
        return;
}

/** Creates buffers for this mesh info */
XRESULT MeshInfo::Create( ExVertexStruct* vertices, unsigned int numVertices, VERTEX_INDEX* indices, unsigned int numIndices ) {
    Vertices.resize( numVertices );
    memcpy( &Vertices[0], vertices, numVertices * sizeof( ExVertexStruct ) );

    Indices.resize( numIndices );
    memcpy( &Indices[0], indices, numIndices * sizeof( VERTEX_INDEX ) );

    // Create the buffers
    Engine::GraphicsEngine->CreateVertexBuffer( MeshVertexBuffer );
    Engine::GraphicsEngine->CreateVertexBuffer( MeshIndexBuffer );

    // Init and fill it
    MeshVertexBuffer->Init( vertices, numVertices * sizeof( ExVertexStruct ) );
    MeshIndexBuffer->Init( indices, numIndices * sizeof( VERTEX_INDEX ), D3D11VertexBuffer::B_INDEXBUFFER );

    Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += numVertices * sizeof( ExVertexStruct );
    Engine::GAPI->GetRendererState().RendererInfo.VOBVerticesDataSize += numIndices * sizeof( VERTEX_INDEX );

    return XR_SUCCESS;
}

namespace {
    /** A flame sprite or a fire effect. zCVisual::GetVisualType would allocate for every vob. */
    bool IsFlameVisual( zCVisual* visual, bool decalOnly = false ) {
        for ( int i = 0; visual; ++i ) {
            const char* ext = visual->GetFileExtension( i );
            if ( !*ext ) break;
            if ( strcmp( ext, ".TGA" ) == 0 || ( !decalOnly && strcmp( ext, ".PFX" ) == 0 ) ) return true;
        }
        return false;
    }

    /** Nearest flame to pos among the given node and its siblings, maxDepth levels deep. */
    void FindFlame( const zCTree<zCVob>* first, const XMFLOAT3& pos, int maxDepth, float& best, XMFLOAT3& out ) {
        for ( const zCTree<zCVob>* node = first; node; node = node->Next ) {
            if ( zCVob* vob = node->Data ) {
                const XMFLOAT3 p = vob->GetPositionWorld();
                const float dist = XMVectorGetX( XMVector3Length( XMLoadFloat3( &p ) - XMLoadFloat3( &pos ) ) );
                if ( dist < best && IsFlameVisual( vob->GetVisual() ) ) { best = dist; out = p; }
            }
            if ( maxDepth > 0 && node->FirstChild ) FindFlame( node->FirstChild, pos, maxDepth - 1, best, out );
        }
    }

    /** A part of the level, or the top of the vob tree. */
    bool IsLevelNode( const zCTree<zCVob>* node ) {
        if ( !node->Data ) return true;
        zCVisual* visual = node->Data->GetVisual();
        return visual && strstr( visual->GetObjectName(), "_PART_" );
    }

    /** Where flames hang in the level, up to one object deep. Gathered at most once per frame, holds no vobs. */
    const std::vector<XMFLOAT3>& LevelFlames( size_t frame ) {
        static std::vector<XMFLOAT3> s_flames;
        static size_t s_frame = SIZE_MAX;
        if ( s_frame == frame ) return s_flames;
        ZoneScopedN( "LevelFlames" );
        s_frame = frame;
        s_flames.clear();
        const auto add = []( const std::vector<TrackedVobRef>& vobs ) {
            for ( const TrackedVobRef& ref : vobs ) {
                zCVob* vob = ref.Get();
                const zCTree<zCVob>* node = vob ? vob->GetVobTreeNode() : nullptr;
                const zCTree<zCVob>* parent = node ? node->Parent : nullptr;
                if ( parent && ( IsLevelNode( parent ) || ( parent->Parent && IsLevelNode( parent->Parent ) ) ) )
                    s_flames.push_back( vob->GetPositionWorld() );
            }
        };
        add( Engine::GAPI->GetParticleEffectVobs() );
        add( Engine::GAPI->GetDecalVobs() );
        return s_flames;
    }

    constexpr uint8_t kFlameLookups = 5;         // a flame can appear after its light
    constexpr uint8_t kRelitLookups = 2;         // ... or when the light is switched on again
    constexpr size_t kFlameRetryFrames = 30;     // doubles with every miss
    constexpr int kLevelLookupsPerFrame = 32;    // lights that search LevelFlames
    constexpr float kAboveFlame = 12.0f;         // so the candle does not shadow the room
    constexpr float kCrystalBelowTop = 25.0f;
    constexpr float kCrystalShare = 0.45f;       // of a fire's glow
    constexpr float kSpellGlowRange = 600.0f;    // spells that reach further glow weaker, or they veil the whole view
    constexpr float kGlowEaseSeconds = 0.4f;
    constexpr float kGlowFadeShare = 0.3f;       // of VisualFXDrawRadius
    constexpr float kHueEaseSeconds = 2.0f;
    constexpr float kFlickerShare = 0.35f;
    constexpr float kCandleShare = 0.5f;         // Gothic gives a candle the light of an oil lamp

    float FireFrameTime() { return std::clamp( Engine::GAPI->GetFrameTimeSec(), 0.0f, 0.1f ); }

    /** The offset in world axes. ZenGin's matrices hold the axes in their columns. */
    XMFLOAT3 ToWorldAxes( const XMFLOAT4X4& m, const XMFLOAT3& v ) {
        return XMFLOAT3( m.m[0][0] * v.x + m.m[0][1] * v.y + m.m[0][2] * v.z,
            m.m[1][0] * v.x + m.m[1][1] * v.y + m.m[1][2] * v.z,
            m.m[2][0] * v.x + m.m[2][1] * v.y + m.m[2][2] * v.z );
    }

    /** Inverse of ToWorldAxes, also for a scaled matrix. */
    XMFLOAT3 ToLocalAxes( const XMFLOAT4X4& m, const XMFLOAT3& v ) {
        const auto axis = [&]( int c ) {
            const float lengthSq = m.m[0][c] * m.m[0][c] + m.m[1][c] * m.m[1][c] + m.m[2][c] * m.m[2][c];
            return ( m.m[0][c] * v.x + m.m[1][c] * v.y + m.m[2][c] * v.z ) / std::max( lengthSq, 1e-6f );
        };
        return XMFLOAT3( axis( 0 ), axis( 1 ), axis( 2 ) );
    }

    /** One search for the flame a light belongs to. Returns false when it has to wait for a later frame. */
    bool LookUpFlame( VobLightInfo& light, size_t frame ) {
        VobLightInfo::FireState& fire = light.Fire;
        const zCTree<zCVob>* node = light.Vob->GetVobTreeNode();
        if ( !node || !node->Parent ) return true;
        const XMFLOAT3 pos = light.Vob->GetPositionWorld();
        zCVob* holder = node->Parent->Data;
        zCVisual* visual = holder ? holder->GetVisual() : nullptr;
        const std::string_view name = visual ? visual->GetObjectName() : "";
        const bool isLamp = name.find( "LAMP" ) != std::string_view::npos;
        const bool levelMesh = name.empty() || name.find( "_PART_" ) != std::string_view::npos;
        fire.HasHolder = !levelMesh;
        // Only the small lights: the ones reaching further light the room, not the candle. Decided once, ranges are animated.
        if ( fire.Lookups == 0 ) fire.IsCandle = name.find( "CANDLE" ) != std::string_view::npos && light.Vob->GetLightRange() <= 400.0f;

        XMFLOAT3 flame = pos;
        const bool isStatic = light.Vob->IsStatic();
        if ( IsFlameVisual( visual, isStatic ) ) {
            flame = holder->GetPositionWorld();   // street lamps: the light hangs on the flame sprite itself
            fire.InLantern = IsFlameVisual( visual, true );
        } else if ( !levelMesh || !isStatic ) {
            const float limit = levelMesh ? 130.0f : 250.0f;
            float best = limit;
            if ( IsLevelNode( node->Parent ) ) {
                static size_t s_frame = 0;
                static int s_left = 0;
                if ( s_frame != frame ) { s_frame = frame; s_left = kLevelLookupsPerFrame; }
                if ( s_left-- <= 0 ) return false;
                for ( const XMFLOAT3& p : LevelFlames( frame ) ) {
                    const float dist = XMVectorGetX( XMVector3Length( XMLoadFloat3( &p ) - XMLoadFloat3( &pos ) ) );
                    if ( dist < best ) { best = dist; flame = p; }
                }
            } else {
                FindFlame( node->Parent->FirstChild, pos, levelMesh ? 1 : 0, best, flame );
            }
            if ( best >= limit ) {
                const bool isCrystal = name.find( "CRYSTAL" ) != std::string_view::npos;
                if ( !isLamp && !isCrystal ) return true;
                const zTBBox3D& box = holder->GetBBox();   // oil lamps and crystals have no flame
                flame = XMFLOAT3( ( box.Min.x + box.Max.x ) * 0.5f, ( box.Min.y + box.Max.y ) * 0.5f, ( box.Min.z + box.Max.z ) * 0.5f );
                if ( isCrystal ) flame.y = std::max( flame.y, box.Max.y - kCrystalBelowTop );   // it sits on a post
                fire.InLantern = isCrystal;
                fire.Share = isCrystal ? kCrystalShare : 1.0f;
            }
        } else {
            return true;
        }
        const XMFLOAT3 offset( flame.x - pos.x, flame.y - pos.y, flame.z - pos.z );
        if ( XMVectorGetX( XMVector3Length( XMLoadFloat3( &offset ) ) ) >= VobLightInfo::kMaxFlameOffset ) return true;
        fire.Flame = ToLocalAxes( *light.Vob->GetWorldMatrixPtr(), offset );
        fire.HasFlame = true;
        return true;
    }
}

void VobLightInfo::UpdateFire() {
    if ( !Vob || Engine::GAPI->GetRendererState().RendererSettings.VolumetricLevel() == GothicRendererSettings::VOLUMETRIC_LIGHT_OFF ) return;
    const size_t frame = Engine::GAPI->GetFrameNumber();
    if ( Fire.UpdateFrame == frame ) return;
    Fire.UpdateFrame = frame;

    const bool enabled = Vob->IsEnabled();
    if ( enabled && !Fire.HasFlame && !IsPFXVobLight ) {
        // Lit again: its flame may be back as well
        if ( !Fire.WasEnabled && Fire.Lookups >= kFlameLookups ) { Fire.Lookups = kFlameLookups - kRelitLookups; Fire.NextLookup = 0; }
        // Retries meet in the same frames, so one LevelFlames serves many lights
        if ( Fire.Lookups < kFlameLookups && frame >= Fire.NextLookup && LookUpFlame( *this, frame ) )
            Fire.NextLookup = ( frame / kFlameRetryFrames + ( size_t( 1 ) << Fire.Lookups++ ) ) * kFlameRetryFrames;
    }
    Fire.WasEnabled = enabled;

    // A light that hangs free in the level without a flame near it only brightens the room
    const bool glows = enabled && ( IsPFXVobLight || Fire.HasFlame || Fire.HasHolder );
    const float time = FireFrameTime();   // 0 = the game is paused: nothing to ease, but a switched setting has to show
    Fire.GlowEase = std::clamp( Fire.GlowEase + ( glows ? 1.0f : -1.0f ) * ( time > 0.0f ? time / kGlowEaseSeconds : 1.0f ), 0.0f, 1.0f );
}

void VobLightInfo::CalmColor() {
    if ( IsPFXVobLight || Vob->IsStatic() || !Engine::GAPI->GetRendererState().RendererSettings.CalmFires() ) return;
    const size_t frame = Engine::GAPI->GetFrameNumber();
    if ( Fire.CalmFrame == frame ) return;
    Fire.CalmFrame = frame;

    const float3 color( Vob->GetLightColor() );
    const float brightness = color.x * 0.299f + color.y * 0.587f + color.z * 0.114f;
    const bool first = Fire.Brightness < 0.0f;
    if ( first && brightness <= 0.001f ) return;
    const float ease = first ? 1.0f : 1.0f - std::exp( -FireFrameTime() / kHueEaseSeconds );
    if ( brightness > 0.001f ) {   // black has no hue
        Fire.Hue.x += ( color.x / brightness - Fire.Hue.x ) * ease;
        Fire.Hue.y += ( color.y / brightness - Fire.Hue.y ) * ease;
        Fire.Hue.z += ( color.z / brightness - Fire.Hue.z ) * ease;
    }
    Fire.Brightness = first ? brightness : Fire.Brightness + ( brightness - Fire.Brightness ) * ease;
}

XMFLOAT3 VobLightInfo::GetLightPosition() const {
    XMFLOAT3 pos = Vob->GetPositionWorld();
    if ( Fire.IsCandle && Fire.HasFlame && Engine::GAPI->GetRendererState().RendererSettings.CalmFires() ) {
        const XMFLOAT3 flame = ToWorldAxes( *Vob->GetWorldMatrixPtr(), Fire.Flame );
        pos.x += flame.x; pos.y += flame.y + kAboveFlame; pos.z += flame.z;
    }
    return pos;
}

float3 VobLightInfo::GetLightColor() const {
    float3 color( Vob->GetLightColor() );
    if ( !Engine::GAPI->GetRendererState().RendererSettings.CalmFires() ) return color;
    if ( Fire.Brightness >= 0.0f && !IsPFXVobLight && !Vob->IsStatic() ) {
        const float brightness = color.x * 0.299f + color.y * 0.587f + color.z * 0.114f;
        const float calm = std::lerp( Fire.Brightness, brightness, kFlickerShare );
        color = float3( Fire.Hue.x * calm, Fire.Hue.y * calm, Fire.Hue.z * calm );
    }
    if ( Fire.IsCandle ) color = float3( color.x * kCandleShare, color.y * kCandleShare, color.z * kCandleShare );
    return color;
}

XMFLOAT3 VobLightInfo::GetGlowOffset() const {
    if ( !Fire.HasFlame ) return {};
    if ( Fire.IsCandle && Engine::GAPI->GetRendererState().RendererSettings.CalmFires() ) return XMFLOAT3( 0.0f, -kAboveFlame, 0.0f );
    return ToWorldAxes( *Vob->GetWorldMatrixPtr(), Fire.Flame );
}

float VobLightInfo::GetGlowStrength( float cameraDist, float range ) const {
    const GothicRendererSettings& settings = Engine::GAPI->GetRendererState().RendererSettings;
    if ( settings.VolumetricLevel() == GothicRendererSettings::VOLUMETRIC_LIGHT_OFF || settings.VolumetricLightsStrength <= 0.0f ) return 0.0f;
    if ( Vob->IsStatic() && !IsPFXVobLight && !Fire.HasFlame ) return 0.0f;   // fill light
    // Lights are collected while distance + range is below VisualFXDrawRadius
    const float radius = std::max( settings.VisualFXDrawRadius, 1.0f );
    const float spell = IsPFXVobLight ? std::min( 1.0f, kSpellGlowRange / std::max( range, 1.0f ) ) : 1.0f;
    return Fire.GlowEase * Fire.Share * spell * std::clamp( ( radius - cameraDist - range ) / ( radius * kGlowFadeShare ), 0.0f, 1.0f );
}

uint32_t VobLightInfo::PackGlowOffset( const XMFLOAT3& offset, bool lantern ) {
    const auto pack = []( float cm ) { return static_cast<uint32_t>( std::clamp( cm, -511.0f, 511.0f ) + 512.5f ); };
    return pack( offset.x ) | pack( offset.y ) << 10 | pack( offset.z ) << 20 | ( lantern ? 1u << 30 : 0u );
}

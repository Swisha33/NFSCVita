#ifndef PLATFORM_RENDER_H_
#define PLATFORM_RENDER_H_

// The frame data model between the Direct3D 9 layer (game thread, records) and a device that draws it (the GXM
// render thread on the Vita). Platform neutral.
//
// A Frame is a list of scenes (one render target and depth surface each) and of draw calls. A draw call has a
// DrawState (compared with memcmp: equal states need no state changes), the vertex and index data it reads, its
// shader constants (offsets into the frame's constant arena) and a viewport. Clears are draw calls of the clear
// programs. Programs are the port's own: one pair per effect pass of the game and the fixed-function variants.
//
// Coordinates follow Direct3D: clip space z in [0, 1], window y down, pixel centres at integer coordinates (the
// devices add the half pixel). Matrices are Direct3D row-vector matrices, stored as 4 rows of float4.

#include <platform/texture.h>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace pf { namespace render {

using texture::Format;

// ---- Resources (created by the device; the layer keeps pointers) ---------------------------------------------------

// lastUse: index of the last frame that read the resource; a frame with a higher index than the device's completed
// frame may still read it, so the layer writes a busy resource only through a new copy.
struct Resource
{
    uint32_t lastUse = 0;
};

struct TextureDesc
{
    Format      format;
    uint8_t     levels;
    bool        cube;
    bool        target;     // render target: one level, rendered to by scenes
    uint16_t    width, height;
    bool        linear = false; // streamed: one uncompressed level in linear rows, rewritten by the CPU (movie frames)
};

struct TextureStorage : Resource
{
    TextureDesc desc;
    std::atomic<uint32_t> uploads{0};   // writes into it queued on worker threads and not finished
    // Smallest alpha of each level as last written (2D textures that are not targets), 0 while unknown. Set by the
    // write before its uploads decrement.
    std::atomic<uint8_t> levelAlpha[16] = {};
};

struct DepthStorage : Resource
{
    uint16_t    width, height;
};

struct BufferStorage : Resource
{
    uint32_t    size;
    void*       data;       // vertex or index data the GPU reads; written by the layer
    std::atomic<uint32_t> writes{0};    // in-place writes of the layer
    // Render thread (d3d9 resolver): smallest byte at alphaOffset + n * alphaStride over the buffer, valid while writes
    // equals alphaWrites; alphaScans counts the scans.
    uint32_t    alphaWrites = ~0u;
    uint16_t    alphaStride = 0, alphaOffset = 0;
    uint8_t     alpha = 0, alphaScans = 0;
};

// ---- Programs ------------------------------------------------------------------------------------------------------

enum VertexProgram : uint8_t
{
    VpFixed,                    // fixed function, untransformed positions
    VpFixedScreen,              // fixed function, POSITIONT
    VpWorld,
    VpWorldProjected,           // world, four texture coordinates (stage 0 PROJECTED)
    VpWorldHeadlight,
    VpWorldReflect,
    VpWorldHeadlightReflect,
    VpWorldBone,
    VpCar,
    VpFilter,
    VpClear,
    VpCWorld,                   // Carbon world family (cworld_v.cg)
    VpCScreen,                  // Carbon screen family (cscreen_v.cg)
    VpCCar,                     // Carbon car (ccar_v.cg)
    VpCMask,                    // Carbon FE mask (cmask_v.cg)
    VpCParticle,                // Carbon particles and flares (cparticle_v.cg)
    VpCSky,                     // Carbon sky, technique 0 (csky_v.cg)
    VpCUcap,                    // Carbon UCAP faces (cucap_v.cg), with world_f
    VpCWorldHeadlight,          // Carbon world family with the player's headlight (cworldhl_v.cg)
    VpCFe,                      // Carbon FE quads (cfe_v.cg), with cfe_f
    VpCWorldReflect,            // Carbon world family, shader detail 2: road lighting (cworldrf_v.cg)
    VpCSky2,                    // VpCSky for csky2_f (csky2_v.cg)
    VpCount
};

enum FragmentProgram : uint8_t
{
    FpFixedColor,               // fixed function, no texture
    FpFixedTexture,
    FpFixedProjected,           // texture coordinates divided by z (COUNT3 | PROJECTED)
    FpWorld,
    FpWorldProjected,           // world, texture coordinates divided by w (stage 0 PROJECTED)
    FpWorldHeadlight,
    FpWorldReflect,
    FpWorldHeadlightReflect,
    FpWorldBone,
    FpCar,
    FpFilter1,
    FpFilter2,
    FpFilter3,
    FpFilter4,
    FpClear,
    FpCWorld,                   // Carbon world family (cworld_f.cg)
    FpCScreen,                  // Carbon screen family (cscreen_f.cg)
    FpCCar,                     // Carbon car (ccar_f.cg)
    FpCMask,                    // Carbon FE mask (cmask_f.cg)
    FpCParticle,                // Carbon particles and flares (cparticle_f.cg)
    FpCSky,                     // Carbon sky, technique 0 (csky_f.cg)
    FpCWorldHeadlight,          // Carbon world family with the player's headlight (cworldhl_f.cg)
    FpCPost,                    // Carbon screen effects' tap filters: downscale, bright pass, blur (cpost_f.cg)
    FpCVt,                      // Carbon visual treatment: bloom, colour-grading LUT, vignette (cvt_f.cg)
    FpCHeadlightCombine,        // Carbon road reflection colour + headlight alpha, screen effect t7 (chlcomb_f.cg)
    FpCPip,                     // Carbon picture-in-picture: scene colour + mask alpha (cpip_f.cg)
    FpCFe,                      // Carbon FE quads: texture * doubled colour (cfe_f.cg)
    FpCWorldReflect,            // Carbon world family, shader detail 2: road lighting (cworldrf_f.cg)
    FpCVtLut,                   // FpCVt with its LUT read from the padded atlas (cvtlut_f.cg)
    FpCSky2,                    // FpCSky in fewer instructions (csky2_f.cg)
    FpCount
};

// Constant blocks: arrays of floats; the field tables below give the uniform names.
struct FixedVertexConstants
{
    float wvp[16];              // VpFixed: world * view * projection
    float screen[4];            // VpFixedScreen: x scale, y scale, x offset, y offset (window -> clip)
    float texMatrix[16];        // stage 0 texture transform (identity without one)
    float texPad[4];            // added to the texture coordinate input: missing components become (.., 1, 0)
    float diffuseMask[4];       // 1: the vertex colour is a factor of the stage result, per component
    float factorMask[4];        // 1: the texture factor is a factor
    float factor[4];            // TEXTUREFACTOR as rgba
};

struct WorldVertexConstants
{
    float wvp[16];
    float textureOffset[4];
};

struct WorldHeadlightVertexConstants
{
    float wvp[16];
    float headlightWvp[16];
    float textureOffset[4];
};

struct WorldReflectVertexConstants
{
    float wvp[16];
};

struct WorldHeadlightReflectVertexConstants
{
    float wvp[16];
    float headlightWvp[16];
};

struct WorldBoneVertexConstants
{
    float wvp[16];
    float localEyePos[4];
    float harmonic[40];
    float diffuseMin[4];
    float diffuseRange[4];
    float bones[256];           // 16 matrices
};

struct CarVertexConstants
{
    float wvp[16];
    float worldView[16];
    float localEyePos[4];
    float harmonic[40];
    float diffuseMin[4];
    float diffuseRange[4];
    float specularMin[4];
    float specularRange[4];
    float powers[4];            // specular power, envmap power
};

// Every fragment block starts with the alpha test: discard when alphaTest.x * alpha < alphaTest.y (programs
// built with ATEST).
struct FixedFragmentConstants
{
    float alphaTest[4];
    float textureMask[4];       // 1: the texel is a factor, per component
    float scale[4];             // 1, 2 or 4 (MODULATE, 2X, 4X)
    float addMask[4];           // 1: the texel is added (ADD)
};

struct WorldFragmentConstants
{
    float alphaTest[4];
};

struct WorldHeadlightFragmentConstants
{
    float alphaTest[4];
    float headlightColor[4];
};

struct CarFragmentConstants
{
    float alphaTest[4];
    float envmapMin[4];
    float envmapRange[4];
};

struct FilterFragmentConstants
{
    float alphaTest[4];
    float weights[16];
    float blendFactor[4];       // factor variants: what the program outputs or multiplies by (FactorOutput)
};

struct ClearFragmentConstants
{
    float alphaTest[4];
    float color[4];
};

// Carbon (d3dx9_fx.cpp): the world family.
struct CWorldVertexConstants
{
    float wvp[16];
    float textureOffset[4];
    float powerBrightness[4];   // vertex colour power, brightness
    float fogValue[4];          // cvFogValue
    float fogColour[4];         // cvFogColour, w: cfFogEnable
};

struct CWorldFragmentConstants
{
    float alphaTest[4];
    float scale[4];             // x: factor of texture * colour (2: mul_x2)
    float fogColour[4];         // cvFogColour
};

// The world family with the projected headlight (cworldhl_v / cworldhl_f).
struct CWorldHeadlightVertexConstants
{
    float wvp[16];
    float textureOffset[4];
    float powerBrightness[4];
    float headlightWvp[16];     // cmHeadlight1WVP
    float fogValue[4];
    float fogColour[4];
};

// The world family at shader detail 2 (cworldrf_v / cworldrf_f).
struct CWorldReflectVertexConstants
{
    float wvp[16];
    float powerBrightness[4];
    float fogValue[4];
    float fogColour[4];
};

struct CWorldReflectFragmentConstants
{
    float alphaTest[4];
    float scale[4];
    float hlPosition[4];        // cavWorldHeadlightPosition
    float hlDirection[4];       // cavWorldHeadlightDirection
    float hlUp[4];              // cavWorldHeadlightUpDirection
    float surface[4];           // x: cfSurfaceReflection
    float fogColour[4];
};

struct CWorldHeadlightFragmentConstants
{
    float alphaTest[4];
    float scale[4];
    float headlight[4];         // x: headlight_colour_scale.x
    float fogColour[4];
};

struct CScreenFragmentConstants
{
    float alphaTest[4];
    float debug[4];             // x 1: debug_carbon_colors
};

struct CPostFragmentConstants
{
    float alphaTest[4];
    float offsets[64];          // 16 tap offsets (xy)
    float weights[64];          // 16 tap weights (rgba)
    float mode[4];              // x 1: bright pass
};

struct CVtFragmentConstants
{
    float alphaTest[4];
    float params[4];            // brightness, bloom scale, LUT on, vignette on
};

struct CCarVertexConstants
{
    float wvp[16];
    float harmonic[40];
    float localEyePos[4];
    float diffuseMin[4];
    float diffuseRange[4];
    float powers[4];
    float clampAndScales[4];
    float flakes[4];            // cvFlakes
    float fogValue[4];          // cvFogValue
    float fogColour[4];         // cvFogColour, w: cfFogEnable
    float worldView[16];        // cmWorldView (rows 0-2: the reflection vector's transform)
    float envmapMin[4];         // cvEnvmapMin
    float envmapRange[4];       // cvEnvmapRange
    float envmapPull[4];        // x cfEnvmapPullAmount, y 1 with an environment map
    float spec[36];             // technique 1/2 terms: cvSpecularMin, cvSpecularRange, cmLocalDirectionMatrix (3),
                                // cmLocalColourMatrix (3), mode (x specular kind, y back-face threshold, z raw env)
};

struct CUcapVertexConstants
{
    float wvp[16];
    float bones[256];           // camBlendMatrices: 16 matrices
    float pcaX[32];             // cavPcaWeightsX: 8 float4
    float pcaY[32];
    float pcaZ[32];
};
struct CCarFragmentConstants
{
    float alphaTest[4];
    float vinylScales[4];
    float fogColour[4];
    float mode[4];              // x environment map scale, y vinyl alpha masks reflection/specular (technique 2)
};

struct CParticleVertexConstants
{
    float wvp[16];
    float worldView[16];
    float textureOffset[4];
    float mode[4];              // x: NDC size limit, y: colour factor
};

struct CParticleFragmentConstants
{
    float alphaTest[4];
    float ambient[4];
};

struct CFeVertexConstants
{
    float wvp[16];
    float texOffset[4];         // cvTextureOffset
};

struct CSkyVertexConstants
{
    float wvp[16];
    float fogFalloff[4];        // cfSkyFogFalloff
};

// csky2_v.
struct CSky2VertexConstants
{
    float wvp[16];
    float fogFalloff[4];
    float eyePos[4];            // cvLocalEyePos
    float time[4];              // x: cfTimeTicker
};

struct CSkyFragmentConstants
{
    float alphaTest[4];
    float fogColour[4];         // cvFogColour
    float powerBrightness[4];   // cvVertexPowerBrightness
    float eyePos[4];            // cvLocalEyePos
    float time[4];              // x: cfTimeTicker
};

struct UniformField
{
    const char* name;
    uint16_t    offset;         // floats
    uint16_t    count;
};

// Vertex inputs, by Direct3D usage.
enum Usage : uint8_t
{
    UsagePosition,
    UsageNormal,
    UsageColor,
    UsageTex0,
    UsageTex1,
    UsageTex2,
    UsageTex3,
    UsageWeight,
    UsageIndices,
    UsageTex4,                  // texcoord 4-8: the UCAP faces' PCA coefficient sets (texcoord 1-8)
    UsageTex5,
    UsageTex6,
    UsageTex7,
    UsageTex8,
    UsageTangent,
    UsageCount
};

struct VertexProgramInfo
{
    const char*         name;           // shader binary shader_<name>
    uint16_t            constantFloats;
    uint8_t             fieldCount;
    const UniformField* fields;
};

struct FragmentProgramInfo
{
    const char*         name;           // shader_<name>; the alpha-tested variant is shader_<name>_atest
    uint16_t            constantFloats;
    uint8_t             fieldCount;
    const UniformField* fields;
    uint8_t             samplers;       // uTex0..uTex<n-1>
    uint16_t            blendFactor;    // float offset of uBlendFactor; 0: no factor variants
};

// Blend factor variants of a program (shader_<name>_bfcolor, _bfalpha, _bfscale; no alpha test). Direct3D's
// constant blend colour has no GXM factor: the layer turns BLENDFACTOR and INVBLENDFACTOR terms into fixed factors
// and one of these outputs, with uBlendFactor holding the factor (or 1 - factor).
enum FactorOutput : uint8_t
{
    FactorNone,
    FactorColor,                // output = uBlendFactor (source factor ZERO, destination SRCCOLOR)
    FactorAlpha,                // alpha = uBlendFactor.a (SRCALPHA, INVSRCALPHA)
    FactorScale,                // output = saturate(colour) * uBlendFactor (source factor ONE)
    FactorCount
};
const char* factorSuffix(FactorOutput output);

const VertexProgramInfo& vertexProgram(VertexProgram program);
const FragmentProgramInfo& fragmentProgram(FragmentProgram program);
// Name of a vertex input in the programs: aPosition, aNormal, aColor, aTex0..3, aWeight, aIndex.
const char* inputName(Usage usage);

// ---- Vertex layouts ------------------------------------------------------------------------------------------------

enum ElementType : uint8_t
{
    TypeFloat1,
    TypeFloat2,
    TypeFloat3,
    TypeFloat4,
    TypeColor,                  // D3DCOLOR: bytes B, G, R, A (normalised)
    TypeUByte4,
    TypeShort2,
    TypeShort4,
    TypeUByte4N,
    TypeCount
};

struct VertexElement
{
    uint8_t     usage;          // Usage
    uint8_t     type;           // ElementType
    uint16_t    offset;
};

enum
{
    MaxVertexElements = 12
};

struct VertexLayout
{
    uint16_t        stride;
    uint8_t         count;
    bool            positionT;  // POSITIONT: window coordinates and 1/w
    VertexElement   elements[MaxVertexElements];
};

// Registers a layout (equal layouts share an id) and returns its id; game thread. Ids are small and stay valid.
uint8_t registerLayout(const VertexLayout& layout);
const VertexLayout& layout(uint8_t id);

// ---- Draw state ----------------------------------------------------------------------------------------------------

enum
{
    MaxSamplers = 4
};

enum Address : uint8_t
{
    AddressWrap,
    AddressClamp,
    AddressMirror
};

enum Mip : uint8_t
{
    MipNone,
    MipPoint,
    MipLinear
};

struct Sampler
{
    uint8_t addressU;           // Address
    uint8_t addressV;
    uint8_t filter;             // bit 0: min linear, bit 1: mag linear
    uint8_t mip;                // Mip
};
// Sampler::filter bit 2: a samplerCUBE; without a cube texture it reads a black cube.
const uint8_t FilterCube = 4;

enum Primitive : uint8_t
{
    PrimitiveTriangles,
    PrimitiveStrip,
    PrimitiveFan
};

// Direct3D values: blend factors D3DBLEND (1..13; the layer resolves 14 and 15), compare D3DCMP (1..8), cull
// D3DCULL (1 none, 2 cw, 3 ccw), colour mask D3DCOLORWRITEENABLE bits (1 r, 2 g, 4 b, 8 a).
// DrawState::colorMask of an unblended draw: red, green, blue, and alpha written as 0. A draw that leaves alpha alone
// counts as translucent on the GPU, which then shades what is hidden behind it.
const uint8_t ColorMaskZeroAlpha = 0x1f;

struct DrawState
{
    const TextureStorage*   textures[MaxSamplers];
    Sampler                 samplers[MaxSamplers];
    uint8_t                 vertexProgram;
    uint8_t                 fragmentProgram;
    uint8_t                 layout;
    uint8_t                 primitive;
    uint8_t                 blendEnable;
    uint8_t                 srcBlend;
    uint8_t                 dstBlend;
    uint8_t                 colorMask;
    uint8_t                 alphaTest;      // the program variant with the alpha test
    uint8_t                 depthEnable;
    uint8_t                 depthWrite;
    uint8_t                 depthFunc;
    uint8_t                 cullMode;
    uint8_t                 factorOutput;   // FactorOutput; FactorNone with the alpha test
    uint8_t                 pad[2];
};

struct Viewport
{
    float x, y, width, height;
    float minZ, maxZ;
};

enum : uint32_t
{
    NoConstants = 0xffffffffu
};

struct DrawCall
{
    DrawState       state;
    uint32_t        vertexConstants;    // float offset into Frame::constants, or NoConstants
    uint32_t        fragmentConstants;
    const void*     vertices;           // vertex 0 of the draw
    const uint16_t* indices;            // null: vertices in order
    uint32_t        count;              // indices or vertices
    uint32_t        vertexCount;        // vertices the indices reach (min index 0)
    uint16_t        viewport;           // index into Frame::viewports
};

// A render target: a target texture (a cube face) or the back buffer (null), and a depth surface or none.
struct Target
{
    const TextureStorage*   color;
    uint8_t                 face;
    const DepthStorage*     depth;      // null: no depth surface
};

struct Scene
{
    Target      target;
    uint16_t    width, height;
    uint32_t    firstDraw, drawCount;
    bool        depthCleared;           // the scene starts with a clear of the whole depth surface
    float       clearDepth;
};

// Arenas and arrays of a frame slot; the device sets the pointers and capacities, the layer the counts.
struct Frame
{
    uint32_t    index;                  // 1, 2, ... in submission order
    uint16_t    width, height;          // back buffer

    Scene*      scenes;
    uint32_t    sceneCount, sceneCapacity;
    DrawCall*   draws;
    uint32_t    drawCount, drawCapacity;
    Viewport*   viewports;
    uint32_t    viewportCount, viewportCapacity;
    float*      constants;
    uint32_t    constantCount, constantCapacity;   // floats
    uint8_t*    vertices;                           // GPU-visible arena for user-pointer draws
    uint32_t    vertexBytes, vertexCapacity;

    // The layer's recording of the frame: resolve (render thread, before the frame is drawn) completes the
    // draws from it. Null: the draws are complete.
    void        (*resolve)(Frame& frame);
    const uint32_t* commands;
    uint32_t    commandCount;                       // words
    bool        uploads;                            // a texture it reads had uploads when it was recorded
};

// Smallest alpha a sampler reads from a texture (all levels): 0 when unknown or while writes are queued.
uint8_t minAlpha(const TextureStorage& texture);

// Arena helpers: null when the arena is full.
float* allocateConstants(Frame& frame, uint32_t count, uint32_t* offset);
void* allocateVertices(Frame& frame, uint32_t bytes);

inline bool operator==(const DrawState& a, const DrawState& b)
{
    return __builtin_memcmp(&a, &b, sizeof(DrawState)) == 0;
}

}}

#endif

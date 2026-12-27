// ID3DXEffect of d3dx9_30 for Carbon: compiled effects (fx_2_0, tag 0xFEFF0901) read from NFSC.exe's RCDATA
// resources (IDI_*_FX). Parameters, annotations, techniques and passes are real: the game gets handles, sets and
// reads values, and walks techniques and passes. The shaders inside (vertex and pixel bytecode) are kept for the
// renderer; drawing with them is the next step (docs/STATUS.md, milestone 3).
//
// The fx_2_0 layout and the interface order follow the NFS Carbon macOS port's kit/dx/d3dx9.cpp
// (github.com/vasist15-source/nfs-carbon-mac, MIT), which follows Wine's d3dx9 effect.c.

#include <winapi/d3d9_internal.h>
#include <winapi/d3d9_native.h>
#include <winapi/kernel32.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <psp2/kernel/processmgr.h>
#include "crt.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace win32 { namespace d3d9
{

extern bool g_carCubeSampled;   // d3dx9.cpp

namespace
{

using x86::reg32;

const reg32 E_NOTIMPL_ = 0x80004001;

enum : uint32_t { ClassScalar, ClassVector, ClassMatrixRows, ClassMatrixColumns, ClassObject, ClassStruct };
enum : uint32_t
{
    TypeBool = 1, TypeInt = 2, TypeFloat = 3, TypeString = 4, TypeTexture = 5, TypeTextureCube = 9, TypeSampler = 10,
    TypeSamplerCube = 14, TypePixelShader = 15, TypeVertexShader = 16
};
enum : uint32_t { StateVertexShader = 146, StatePixelShader = 147 };

// Handles: tagged values far above any guest address. Anything else non-zero is a guest string (a name).
enum : reg32
{
    HandleParam = 0xF1000000, HandleTechnique = 0xF2000000, HandlePass = 0xF3000000, HandleAnnotation = 0xF4000000,
    HandleTagMask = 0xFF000000
};

reg32 ld(reg32 a)               { reg32 v; memcpy(&v, g_guestBase + a, 4); return v; }
void st(reg32 a, reg32 v)       { memcpy(g_guestBase + a, &v, 4); }
reg32 arg(const x86::CPU& cpu, unsigned i) { return ld(cpu.esp + 4 + 4 * i); }

std::string guestString(reg32 a, size_t limit = 256)
{
    std::string s;
    while (a && s.size() < limit)
    {
        const char c = char(g_guestBase[a + reg32(s.size())]);
        if (!c)
            break;
        s += c;
    }
    return s;
}

bool sameName(const std::string& a, const std::string& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (toupper(uint8_t(a[i])) != toupper(uint8_t(b[i])))
            return false;
    return true;
}

// A guest copy of a string, made once and kept (descriptions hand these out).
reg32 keptString(const std::string& s, reg32& slot)
{
    if (!slot)
    {
        slot = crt::allocate(reg32(s.size() + 1), true);
        if (slot)
            memcpy(g_guestBase + slot, s.c_str(), s.size() + 1);
    }
    return slot;
}

struct FxType
{
    uint32_t type = 0, cls = 0, rows = 0, cols = 0, elements = 0;
    std::string name, semantic;
    std::vector<FxType> members;

    bool numeric() const    { return cls <= ClassMatrixColumns; }
    bool sampler() const    { return cls == ClassObject && type >= TypeSampler && type <= TypeSamplerCube; }
    bool texture() const    { return cls == ClassObject && type >= TypeTexture && type <= TypeTextureCube; }
    uint32_t count() const  { return elements ? elements : 1; }
    // Bytes of one element.
    uint32_t elementBytes() const
    {
        if (numeric())
            return 4 * rows * cols;
        if (cls == ClassStruct)
        {
            uint32_t n = 0;
            for (const FxType& m : members)
                n += m.bytes();
            return n;
        }
        return 4;
    }
    uint32_t bytes() const  { return elementBytes() * count(); }
};

struct FxState
{
    uint32_t op = 0, index = 0;
    FxType t;
    std::vector<uint8_t> value;
    std::vector<uint8_t> preshader;
    uint32_t object() const
    {
        uint32_t v = 0;
        if (value.size() >= 4)
            memcpy(&v, value.data(), 4);
        return v;
    }
};

// The value of a shared parameter, one per (pool, name), kept for the life of the process: every effect of the pool
// reads and writes it in place. (Before run 96 each set was copied into every other effect of the pool: with ~28
// effects that was ~5% of the game thread, plus the C library time under it.)
// Every write of a parameter value takes the next number of this counter as the parameter's version (unique across
// parameters and slots), so applyFamily can skip a constant whose source has not changed since it stored it.
uint32_t g_fxVersion = 1;

struct SharedSlot
{
    std::vector<uint8_t> value;
    uint32_t version = 0;
    Object* texture = nullptr;      // bound: one reference
};

struct FxParam
{
    FxType t;
    std::vector<uint8_t> value;     // own value; shared parameters use slot->value (v())
    std::vector<FxState> sampler;
    std::vector<uint32_t> annotations;
    Object* texture = nullptr;      // set with SetTexture (bound: one reference); shared: slot->texture (tex())
    uint32_t version = 0;           // own value's version (g_fxVersion); shared: slot->version (ver())
    bool shared = false;            // one value across the effects of a pool
    SharedSlot* slot = nullptr;     // shared parameters of an effect in a pool (joinPool)
    reg32 guestName = 0, guestSemantic = 0;
    std::vector<uint8_t>& v()               { return slot ? slot->value : value; }
    const std::vector<uint8_t>& v() const   { return slot ? slot->value : value; }
    Object*& tex()                          { return slot ? slot->texture : texture; }
    Object* tex() const                     { return slot ? slot->texture : texture; }
    uint32_t ver() const                    { return slot ? slot->version : version; }
    void changed()                          { (slot ? slot->version : version) = ++g_fxVersion; }
};

enum FxName : uint8_t { FxNameUnknown, FxNameOther, FxNameSky, FxNameWorldReflect, FxNameWorldPrelit,
                        FxNameScreenEffect, FxNameRvmPip, FxNameCarNormalMap };

struct FxPass
{
    std::string name;
    std::vector<FxState> states;
    std::vector<uint32_t> annotations;
    reg32 guestName = 0, guestVs = 0, guestPs = 0;
    // Sampler registers of the pass's pixel shader (register, parameter name), read on first use.
    std::vector<std::pair<uint32_t, std::string>> samplers;
    std::vector<int> samplerParams;     // index of each sampler's parameter (-1: none), with samplers
    bool samplersParsed = false;
    // CommitChanges cache (applyPass), built once the samplers are parsed: (stage, texture parameter index) in the
    // order the uncached path sets them; -1 sets no texture (nullptr). Plus the family flags applyFamily needs.
    std::vector<std::pair<uint32_t, int>> commitTextures;
    bool commitCached = false;
    int8_t headlight = -1;              // world family: stage 1 is HEADLIGHT_SAMPLER_OLD (1) or not (0)
    int8_t roadLighting = -1;           // world family: stages 1-3 MISCMAP1 / NORMALMAP / HEADLIGHT_SAMPLER (cworldrf)
    int8_t diffuseStage = -1;           // car family: stage of DIFFUSEMAP_SAMPLER
    int8_t envStage = -1;               // car family: stage of ENVIROMAP_SAMPLER (-1: none)
    // BeginPass's states in their order, built on first use (applyPass): kind 0 render state (a = state), 1 stage
    // state (b = stage, a = type), 2 sampler state (b = stage, a = type), 3 a state the loop handles itself
    // (a = index in states: sampler texture, pixel shader). Walking the 112-byte FxStates and checking each was
    // ~1.3 % of the game thread (run 428).
    struct Compiled { uint32_t kind, a, b, v; };
    std::vector<Compiled> compiled;
    bool compiledBuilt = false;
};

struct FxTechnique
{
    std::string name;
    int8_t particleKind = -1;           // particle family: 0 particles, 1 flares, 2 streak_flares (skipped)
    std::vector<FxPass> passes;
    std::vector<uint32_t> annotations;
    reg32 guestName = 0;
};

struct FxObject
{
    std::vector<uint8_t> data;      // shader bytecode or a string
    std::string param;              // a parameter this object names instead
    int paramIndex = -2;            // index of param in the effect (-2: not looked up yet)
};

// Bounds-checked reader over the effect body (offsets are relative to the byte after the 8-byte header).
struct Reader
{
    const uint8_t* d;
    size_t n;
    size_t p = 0;
    bool ok = true;

    uint32_t at(size_t off)
    {
        if (off + 4 > n)
        {
            ok = false;
            return 0;
        }
        uint32_t v;
        memcpy(&v, d + off, 4);
        return v;
    }
    uint32_t u32()
    {
        const uint32_t v = at(p);
        p += 4;
        return v;
    }
    std::string str(uint32_t off)
    {
        if (!off)
            return std::string();
        const uint32_t size = at(off);
        if (!ok || off + 4 + size > n)
        {
            ok = false;
            return std::string();
        }
        std::string s(reinterpret_cast<const char*>(d) + off + 4, size);
        return s.substr(0, s.find('\0'));
    }
    std::vector<uint8_t> bytes(size_t off, size_t size)
    {
        if (off + size > n)
        {
            ok = false;
            return std::vector<uint8_t>();
        }
        return std::vector<uint8_t>(d + off, d + off + size);
    }
};

FxType readType(Reader& r, size_t& pos)
{
    FxType t;
    const size_t save = r.p;
    r.p = pos;
    t.type = r.u32();
    t.cls = r.u32();
    t.name = r.str(r.u32());
    t.semantic = r.str(r.u32());
    t.elements = r.u32();
    if (t.cls <= ClassMatrixColumns)
    {
        t.cols = r.u32();
        t.rows = r.u32();
    }
    else if (t.cls == ClassStruct)
    {
        const uint32_t n = r.u32();
        for (uint32_t i = 0; i < n && r.ok && i < 256; ++i)
        {
            size_t member = r.p;
            t.members.push_back(readType(r, member));
            r.p = member;
        }
    }
    pos = r.p;
    r.p = save;
    return t;
}

FxType typeAt(Reader& r, uint32_t off)
{
    size_t pos = off;
    return readType(r, pos);
}

FxState readState(Reader& r);

void readValue(Reader& r, const FxType& t, uint32_t off, std::vector<uint8_t>& value, std::vector<FxState>* sampler)
{
    if (t.sampler() && sampler)
    {
        const size_t save = r.p;
        r.p = off;
        const uint32_t count = r.u32();
        for (uint32_t i = 0; i < count && r.ok && i < 64; ++i)
            sampler->push_back(readState(r));
        r.p = save;
        return;
    }
    value = r.bytes(off, t.bytes());
}

FxState readState(Reader& r)
{
    FxState s;
    s.op = r.u32();
    s.index = r.u32();
    const uint32_t typeOffset = r.u32(), valueOffset = r.u32();
    s.t = typeAt(r, typeOffset);
    readValue(r, s.t, valueOffset, s.value, nullptr);
    return s;
}

}

// Effect families drawn with the port's own programs (Vita preset, as NFSUG2_VITA does it): every technique of the
// family uses one program pair; other effects keep the fixed-function stand-in.
enum FxFamily : uint8_t
{
    FamilyNone,
    FamilyWorld,        // cworld: the "lowlod" world shaders
    FamilyScreen,       // clip-space quads: cscreen (sampler 0 as it is), cpost (tap filters), cvt (visual treatment)
    FamilyCar,          // ccar: harmonic diffuse light, paint and decals, environment map (no specular)
    FamilyMask,         // cmask: front-end quads cut out by a mask texture (the minimap)
    FamilyParticle,     // cparticle: camera-facing particle and flare quads (not streak_flares)
    FamilyBone,         // UG1VITA's worldbone_v / world_f: skinned meshes (cutscene characters)
    FamilyUcap          // cucap_v / world_f: the cutscene characters' faces (PCA facial animation, skinned)
};

FxFamily familyOf(const std::string& name)
{
    static pf::LazyBool enabled_setting;
    const bool enabled = enabled_setting.get("carbon_shaders", true);
    if (!enabled)
        return FamilyNone;
    static const char* const world[] = { "IDI_WORLD_FX", "IDI_WORLDNORMALMAP_FX", "IDI_GLASSREFLECTSHADER_FX",
                                         "IDI_WORLDREFLECT_FX", "IDI_WORLDPRELIT_FX", "IDI_SKY_FX" };
    for (const char* w : world)
        if (name == w)
            return FamilyWorld;
    // The scene is drawn into a 640x480 target; visual treatment puts it on the back buffer (run 53's dump).
    if (name == "IDI_VISUALTREATMENT_FX")
        return FamilyScreen;
    // The boss race's picture-in-picture (technique pip; screenPass): a clip-space quad of a 256x256 scene target.
    if (name == "IDI_RVMPIP_FX")
        return FamilyScreen;
    // The bloom chain before it: bright pass and downscales (DownScaleForBloom, DownScale4x4, ...). Through the
    // stand-in they were plain copies: no bloom, no glow (run vtprobe).
    if (name == "IDI_SCREENEFFECT_FX")
        return FamilyScreen;
    // IDI_CARNORMALMAP_FX (the tyres) has IDI_CAR_FX's inputs; drawn without its normal map. Through the stand-in its
    // model-space positions landed as clip coordinates: a tread-textured block mid-screen (runs 87-91).
    if (name == "IDI_CAR_FX" || name == "IDI_CARNORMALMAP_FX")
        return FamilyCar;
    if (name == "IDI_FE_MASK_FX")
        return FamilyMask;
    // Plain front-end quads (menus, title, HUD) share its vertex program: the PC's fe_t0p0_vs doubles the vertex
    // colour (0x80 = full). Through the stand-in every 2D element was drawn at half brightness (white text at 127).
    if (name == "IDI_FE_FX" && pf::Config::getBool("carbon_fe", true))
        return FamilyMask;
    if (name == "IDI_PARTICLES_FX" && pf::Config::getBool("carbon_particles", true))
        return FamilyParticle;
    // Skinned meshes: the characters of the cutscenes. Through the stand-in their bone-space positions were drawn
    // without the bones (characters missing).
    if (name == "IDI_WORLDBONE_FX" && pf::Config::getBool("carbon_bones", true))
        return FamilyBone;
    // Their faces: positions rebuilt from PCA weights (through the stand-in: no faces, run 245).
    if (name == "IDI_UCAP_FX" && pf::Config::getBool("carbon_bones", true))
        return FamilyUcap;
    return FamilyNone;
}

class FxEffect : public Object, public EffectPass
{
public:
    FxEffect(Object* device, Object* pool, const std::string& name)
        :   Object(KindFxEffect), m_device(device), m_pool(pool), m_name(name), m_family(familyOf(name)),
            m_fe(name == "IDI_FE_FX"),
            m_consoleBrightness(name == "IDI_WORLDNORMALMAP_FX" || name == "IDI_WATERSHADER_FX" ? 1.9f : 2.0f)
    {
        if (m_device)
            m_device->addRef();
        s_all.push_back(this);
        ++s_generation;
        if (m_family != FamilyNone)
            m_block = carbonBlockCreate();
    }
    ~FxEffect() override
    {
        leaveDevice();
        if (m_block != NoBlock)
            carbonBlockDestroy(m_block);
        for (FxParam& p : m_params)
            if (p.texture)
                p.texture->unbind();
        ++s_generation;
        for (size_t i = 0; i < s_all.size(); ++i)
            if (s_all[i] == this)
            {
                s_all.erase(s_all.begin() + i);
                break;
            }
        if (m_device)
            m_device->release();
    }

    bool parse(const uint8_t* blob, size_t size);
    void describe() const;
    void joinPool();

    // ---- Handles ----

    FxParam* param(reg32 h)
    {
        if ((h & HandleTagMask) == HandleParam)
            return (h & 0xffffff) < m_params.size() ? &m_params[h & 0xffffff] : nullptr;
        if ((h & HandleTagMask) == HandleAnnotation)
            return (h & 0xffffff) < m_annotations.size() ? &m_annotations[h & 0xffffff] : nullptr;
        if (!h || (h & 0xF0000000) == 0xF0000000)
            return nullptr;
        // A name: cached by guest address, checked against the name (the string at h may change).
        for (const std::pair<reg32, int>& c : m_nameIndices)
            if (c.first == h && m_params[size_t(c.second)].t.name == reinterpret_cast<const char*>(g_guestBase + h))
                return &m_params[size_t(c.second)];
        const int i = paramIndex(guestString(h));
        if (i >= 0 && m_nameIndices.size() < 64)
            m_nameIndices.emplace_back(h, i);
        return i >= 0 ? &m_params[size_t(i)] : nullptr;
    }
    // paramIndex for string literals (the families' parameter names), cached by pointer.
    // A direct-mapped slot per literal first (run fps1: the list scan was 0.6 % of the game thread).
    int literalIndex(const char* name) const
    {
        std::pair<const char*, int>& slot = m_literalSlots[((uintptr_t(name) >> 2) ^ (uintptr_t(name) >> 7)) & 31];
        if (slot.first == name)
            return slot.second;
        int i = -2;
        for (const std::pair<const char*, int>& c : m_literalIndices)
            if (c.first == name)
            {
                i = c.second;
                break;
            }
        if (i == -2)
        {
            i = paramIndex(std::string(name));
            m_literalIndices.emplace_back(name, i);
        }
        slot = std::make_pair(name, i);
        return i;
    }
    int paramIndex(const std::string& name) const
    {
        for (size_t i = 0; i < m_params.size(); ++i)
            if (m_params[i].t.name == name)
                return int(i);
        return -1;
    }
    int technique(reg32 h) const
    {
        if ((h & HandleTagMask) == HandleTechnique)
            return (h & 0xffffff) < m_techniques.size() ? int(h & 0xffffff) : -1;
        if (!h || (h & 0xF0000000) == 0xF0000000)
            return -1;
        const std::string name = guestString(h);
        for (size_t i = 0; i < m_techniques.size(); ++i)
            if (m_techniques[i].name == name)
                return int(i);
        return -1;
    }
    FxPass* pass(reg32 h)
    {
        if ((h & HandleTagMask) != HandlePass)
            return nullptr;
        const uint32_t t = (h >> 12) & 0xfff, p = h & 0xfff;
        return t < m_techniques.size() && p < m_techniques[t].passes.size() ? &m_techniques[t].passes[p] : nullptr;
    }
    // Annotation indices of a parameter, technique or pass handle.
    const std::vector<uint32_t>* annotationsOf(reg32 h)
    {
        if (FxPass* p = pass(h))
            return &p->annotations;
        if ((h & HandleTagMask) == HandleTechnique)
        {
            const int t = technique(h);
            return t >= 0 ? &m_techniques[size_t(t)].annotations : nullptr;
        }
        if (FxParam* p = param(h))
            return &p->annotations;
        const int t = technique(h);
        return t >= 0 ? &m_techniques[size_t(t)].annotations : nullptr;
    }

    // A shared parameter's value reaches the other effects of the pool.
    // (Run 65: the name search over every effect on each set took 7% of the game thread's time.)
    // Shared parameters live in their pool slot (FxParam::slot): nothing to copy.
    void shareParam(const FxParam&) {}
    static void setTexture(FxParam& p, Object* texture)
    {
        Object*& current = p.tex();
        if (current == texture)
            return;
        if (texture)
            texture->bind();
        if (current)
            current->unbind();
        current = texture;
    }

    Object* device() const              { return m_device; }
    Object* pool() const                { return m_pool; }
    const std::string& name() const     { return m_name; }
    FxFamily family() const             { return m_family; }
    uint16_t block() const              { return m_block; }

    // EffectPass: a draw of a family pass. Textures come from the device stages applyPass set.
    void record(EffectDraw& effect, const render::TextureStorage* textures[render::MaxSamplers]) const override
    {
        effect.own = m_block;
        effect.shared = NoBlock;
        effect.kind = m_family == FamilyScreen ? EffectKindCarbonScreen
                    : m_family == FamilyCar ? EffectKindCarbonCar
                    : m_family == FamilyMask ? EffectKindCarbonMask
                    : m_family == FamilyParticle ? EffectKindCarbonParticle
                    : m_family == FamilyBone ? EffectKindCarbonBone
                    : m_family == FamilyUcap ? EffectKindCarbonUcap
                    : m_skyProcedural ? EffectKindCarbonSky : EffectKindCarbonWorld;
        // Car family: the stage the diffuse map is on (s0 in IDI_CAR_FX technique 2, s1 in technique 3).
        // Mask family: pass 1 = IDI_FE_FX (no mask texture, cfe_f).
        effect.pass = m_family == FamilyCar ? m_diffuseStage : m_family == FamilyScreen ? m_screenVariant
                    : m_family == FamilyMask && m_fe ? 1 : 0;
        // Screen variant 5 (picture-in-picture): the stages of the scene and of the mask.
        const bool pip = m_family == FamilyScreen && m_screenVariant == 5;
        effect.pad[0] = pip ? m_pipScene : m_family == FamilyCar ? m_envStage : m_roadLighting ? 1 : 0;
        effect.pad[1] = pip ? m_pipMask : 0;
        for (uint32_t i = 0; i < render::MaxSamplers; ++i)
            textures[i] = nullptr;
    }
    const char* effectName() const override { return m_name.c_str(); }
    void dump(const void* vertices, uint8_t layout) const override
    {
        float m[16], pos[3] = { 0, 0, 0 }, pb[4] = {};
        floatsOf("WorldViewProj", m, 16);
        floatsOf("cvVertexPowerBrightness", pb, 4);
        if (vertices)
            memcpy(pos, vertices, sizeof(pos));
        float clip[4];
        for (int c = 0; c < 4; ++c)
            clip[c] = pos[0] * m[c] + pos[1] * m[4 + c] + pos[2] * m[8 + c] + m[12 + c];
        const char* tech = m_technique < m_techniques.size() ? m_techniques[m_technique].name.c_str() : "?";
        pf::logInfo("dump:   effect %s technique %u %s, layout %u, vertex 0 (%.2f %.2f %.2f) -> clip (%.2f %.2f %.2f "
                    "%.2f), power/brightness %.2f %.2f", m_name.c_str(), unsigned(m_technique), tech, unsigned(layout),
                    pos[0], pos[1], pos[2], clip[0], clip[1], clip[2], clip[3], pb[0], pb[1]);
        pf::logInfo("dump:   WorldViewProj %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f / %.3f %.3f "
                    "%.3f %.3f", m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12],
                    m[13], m[14], m[15]);
    }
    void leaveDevice()
    {
        if (m_device && m_device->kind() == KindDevice)
        {
            Device* d = static_cast<Device*>(m_device);
            if (d->effectPass() == this)
                d->setEffectPass(nullptr);
        }
    }
    // The effects applyFamily tells apart by name (looked up once).
    FxName nameKind() const
    {
        if (m_nameKind == FxNameUnknown)
            m_nameKind = m_name == "IDI_SKY_FX" ? FxNameSky : m_name == "IDI_WORLDREFLECT_FX" ? FxNameWorldReflect
                       : m_name == "IDI_WORLDPRELIT_FX" ? FxNameWorldPrelit
                       : m_name == "IDI_SCREENEFFECT_FX" ? FxNameScreenEffect
                       : m_name == "IDI_RVMPIP_FX" ? FxNameRvmPip
                       : m_name == "IDI_CARNORMALMAP_FX" ? FxNameCarNormalMap : FxNameOther;
        return m_nameKind;
    }
    // Floats of a numeric parameter (n of them, zero-filled), false when the effect has no such parameter.
    // Zeros when the effect has no such parameter: IDI_WORLDNORMALMAP_FX / WORLDPRELIT_FX / WORLDREFLECT_FX have no
    // cvTextureOffset, and the uninitialized array the world family passed in held stack leftovers of the camera
    // maths, added to every UV: road and building textures slid when the camera view changed (run 259:
    // debug_texoffset, 70 % of the world commits with values like (0.95, -0.027, -0.298, -0.296)).
    bool floatsOf(const char* name, float* out, uint32_t n) const
    {
        const int i = literalIndex(name);
        if (i < 0)
        {
            memset(out, 0, n * 4);
            return false;
        }
        const std::vector<uint8_t>& v = m_params[size_t(i)].v();
        const size_t copied = std::min<size_t>(v.size(), n * 4);
        memcpy(out, v.data(), copied);
        if (copied < n * 4)
            memset(reinterpret_cast<uint8_t*>(out) + copied, 0, n * 4 - copied);
        return true;
    }
    // A parameter's floats (zero-filled to n, as floatsOf) into slot of this effect's block, skipped when the slot
    // already holds this parameter at this version (run fps6: floatsOf + carbonBlockStore + their compares were
    // ~3 % of the game thread). Missing parameter: zeros when storeMissing, else nothing; returns whether it exists.
    // Setting fx_store_cache (default on).
    bool paramStore(Device* d, CarbonSlot slot, const char* name, uint32_t n, bool storeMissing = true)
    {
        static pf::LazyBool cache_setting;
        const bool cache = cache_setting.get("fx_store_cache", true);
        const int i = literalIndex(name);
        StoreCache& c = m_storeCache[slot];
        if (i < 0)
        {
            if (!storeMissing)
                return false;
            if (cache && c.param == -1 && c.n == n)
                return false;
            float zeros[352] = {};
            carbonBlockStore(d, m_block, slot, zeros, n);
            c = StoreCache{ -1, 0, n };
            return false;
        }
        const FxParam& p = m_params[size_t(i)];
        const uint32_t version = p.ver();
        if (cache && c.param == i && c.version == version && c.n == n)
            return true;
        const std::vector<uint8_t>& v = p.v();
        if (v.size() >= n * 4)
            carbonBlockStore(d, m_block, slot, reinterpret_cast<const float*>(v.data()), n);
        else
        {
            float out[352];
            const uint32_t m = n < 352 ? n : 352;
            memcpy(out, v.data(), v.size());
            memset(reinterpret_cast<uint8_t*>(out) + v.size(), 0, m * 4 - v.size());
            carbonBlockStore(d, m_block, slot, out, m);
        }
        c = StoreCache{ i, version, n };
        return true;
    }
    // A computed value into slot: the slot no longer holds a parameter's value.
    void plainStore(Device* d, CarbonSlot slot, const float* data, uint32_t n)
    {
        m_storeCache[slot].param = -3;
        carbonBlockStore(d, m_block, slot, data, n);
    }
    struct StoreCache { int param = -3; uint32_t version = 0; uint32_t n = 0; };
    StoreCache m_storeCache[CarbonSlotCount];

    std::vector<FxParam>        m_params;
    std::vector<FxParam>        m_annotations;
    std::vector<FxTechnique>    m_techniques;
    std::map<uint32_t, FxObject> m_objects;
    uint32_t                    m_technique = 0;
    uint32_t                    m_queuedTechnique = 0;  // m_technique once the queued calls ran (game thread)
    uint32_t                    m_pass = 0xffffffff;
    bool                        m_begun = false;
    reg32                       m_guestCreator = 0;
    bool                        m_skyProcedural = false;
    const bool                  m_fe;                   // IDI_FE_FX: mask family pass 1 (cfe_f)
    const float                 m_consoleBrightness;    // console_lighting: in-game cvVertexPowerBrightness.y
    mutable FxName m_nameKind = FxNameUnknown;
    std::vector<std::pair<reg32, int>> m_nameIndices;       // param() cache for name handles
    mutable std::pair<const char*, int> m_literalSlots[32] = {};
    mutable std::vector<std::pair<const char*, int>> m_literalIndices;     // literalIndex cache   // IDI_SKY_FX technique 0 open: csky programs
    uint8_t                     m_diffuseStage = 1;     // car family: stage of DIFFUSEMAP_SAMPLER in the open pass
    uint8_t                     m_envStage = 0xff;      // car family: stage of ENVIROMAP_SAMPLER, 0xff: none
    uint8_t                     m_screenVariant = 0;    // screen family: the pass's program (screenPass)
    bool                        m_roadLighting = false; // world family: the pass draws with cworldrf (shader detail 2)
    uint8_t                     m_pipScene = 1;         // screen variant 5: stage of MISCMAP1_SAMPLER (the scene)
    uint8_t                     m_pipMask = 0;          // screen variant 5: stage of OPACITYMAP_SAMPLER (the mask)

private:
    Object*                     m_device;
    Object*                     m_pool;
    std::string                 m_name;
    FxFamily                    m_family;
    uint16_t                    m_block = NoBlock;
    static std::vector<FxEffect*> s_all;
    static uint32_t s_generation;       // changes when an effect is created or destroyed
};

std::vector<FxEffect*> FxEffect::s_all;
uint32_t FxEffect::s_generation = 0;

namespace
{

void readAnnotations(Reader& r, uint32_t count, FxEffect& fx, std::vector<uint32_t>& out)
{
    for (uint32_t i = 0; i < count && r.ok && i < 256; ++i)
    {
        const uint32_t typeOffset = r.u32(), valueOffset = r.u32();
        FxParam a;
        a.t = typeAt(r, typeOffset);
        readValue(r, a.t, valueOffset, a.value, nullptr);
        out.push_back(uint32_t(fx.m_annotations.size()));
        fx.m_annotations.push_back(std::move(a));
    }
}

}

bool FxEffect::parse(const uint8_t* blob, size_t size)
{
    if (size < 8)
        return false;
    uint32_t tag, start;
    memcpy(&tag, blob, 4);
    memcpy(&start, blob + 4, 4);
    if (tag != 0xFEFF0901)
        return false;
    Reader r{ blob + 8, size - 8 };
    r.p = start;
    const uint32_t paramCount = r.u32(), techniqueCount = r.u32();
    r.u32();
    r.u32();
    for (uint32_t i = 0; i < paramCount && r.ok && i < 4096; ++i)
    {
        FxParam p;
        const uint32_t typeOffset = r.u32(), valueOffset = r.u32();
        p.shared = (r.u32() & 1) != 0;
        readAnnotations(r, r.u32(), *this, p.annotations);
        p.t = typeAt(r, typeOffset);
        readValue(r, p.t, valueOffset, p.value, &p.sampler);
        if (p.value.size() < p.t.bytes() && p.t.cls != ClassObject)
            p.value.resize(p.t.bytes(), 0);
        m_params.push_back(std::move(p));
    }
    for (uint32_t i = 0; i < techniqueCount && r.ok && i < 256; ++i)
    {
        FxTechnique t;
        t.name = r.str(r.u32());
        const uint32_t annotations = r.u32(), passes = r.u32();
        readAnnotations(r, annotations, *this, t.annotations);
        for (uint32_t j = 0; j < passes && r.ok && j < 256; ++j)
        {
            FxPass p;
            p.name = r.str(r.u32());
            const uint32_t passAnnotations = r.u32(), states = r.u32();
            readAnnotations(r, passAnnotations, *this, p.annotations);
            for (uint32_t k = 0; k < states && r.ok && k < 1024; ++k)
                p.states.push_back(readState(r));
            t.passes.push_back(std::move(p));
        }
        m_techniques.push_back(std::move(t));
    }
    const uint32_t strings = r.u32(), resources = r.u32();
    for (uint32_t i = 0; i < strings && r.ok && i < 65536; ++i)
    {
        const uint32_t id = r.u32(), length = r.u32();
        m_objects[id].data = r.bytes(r.p, length);
        r.p += (length + 3) & ~3u;
    }
    for (uint32_t i = 0; i < resources && r.ok && i < 65536; ++i)
    {
        const uint32_t tech = r.u32(), index = r.u32();
        r.u32();                                            // element
        const uint32_t state = r.u32(), usage = r.u32(), length = r.u32();
        std::vector<uint8_t> data = r.bytes(r.p, length);
        r.p += (length + 3) & ~3u;
        FxState* s = nullptr;
        if (tech == 0xffffffff)
        {
            if (index < m_params.size() && state < m_params[index].sampler.size())
                s = &m_params[index].sampler[state];
        }
        else if (tech < m_techniques.size() && index < m_techniques[tech].passes.size()
                 && state < m_techniques[tech].passes[index].states.size())
        {
            s = &m_techniques[tech].passes[index].states[state];
        }
        if (!s)
            continue;
        if (s->t.cls != ClassObject)
        {
            if (usage == 0)
                s->preshader = std::move(data);     // a value computed from parameters
            continue;
        }
        FxObject& o = m_objects[s->object()];
        if (usage == 0)
            o.data = std::move(data);
        else if (usage == 1)
            o.param = std::string(reinterpret_cast<const char*>(data.data()), data.size()).c_str();
    }
    return r.ok;
}

void FxEffect::describe() const
{
    size_t passes = 0, shaders = 0;
    for (const FxTechnique& t : m_techniques)
        for (const FxPass& p : t.passes)
        {
            ++passes;
            for (const FxState& s : p.states)
                if ((s.op == StateVertexShader || s.op == StatePixelShader) && s.t.cls == ClassObject)
                {
                    const auto it = m_objects.find(s.object());
                    shaders += it != m_objects.end() && it->second.data.size() >= 4;
                }
        }
    pf::logInfo("d3dx9: effect %s: %u parameters, %u techniques, %u passes, %u shaders", m_name.c_str(),
                unsigned(m_params.size()), unsigned(m_techniques.size()), unsigned(passes), unsigned(shaders));
}

void FxEffect::joinPool()
{
    if (!m_pool)
        return;
    static std::map<std::pair<Object*, std::string>, SharedSlot*> s_slots;
    for (FxParam& p : m_params)
    {
        if (!p.shared)
            continue;
        SharedSlot*& slot = s_slots[std::make_pair(m_pool, p.t.name)];
        if (!slot)
        {
            // The first effect of the pool with the parameter gives its default value.
            slot = new SharedSlot();
            slot->value = p.value;
        }
        if (slot->value.size() != p.value.size())
            continue;       // same name, other type: keeps its own value
        p.slot = slot;
        p.changed();
    }
}

// ---- Methods -------------------------------------------------------------------------------------------------------

namespace
{

FxEffect* self(const x86::CPU& cpu)
{
    Object* o = lookup(arg(cpu, 0));
    return o && o->kind() == KindFxEffect ? static_cast<FxEffect*>(o) : nullptr;
}

void logOnce(const char* method)
{
    static std::vector<std::string> seen;
    for (const std::string& s : seen)
        if (s == method)
            return;
    seen.push_back(method);
    pf::logError("d3dx9: ID3DXEffect::%s is not implemented (answers E_NOTIMPL)", method);
}

typedef reg32 (*FxMethod)(FxEffect& fx, const x86::CPU& cpu);

struct FxEntry
{
    const char* name;
    uint32_t    args;       // stack arguments including this
    FxMethod    method;     // null: E_NOTIMPL (logged once)
};

// ---- Descriptions and handles ----

reg32 GetDesc(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    if (!out)
        return D3DERR_INVALIDCALL;
    st(out + 0, keptString("NFSCVita fx_2_0", fx.m_guestCreator));
    st(out + 4, reg32(fx.m_params.size()));
    st(out + 8, reg32(fx.m_techniques.size()));
    st(out + 12, 0);
    return D3D_OK;
}

void writeParamDesc(FxParam& p, reg32 out)
{
    st(out + 0, keptString(p.t.name, p.guestName));
    st(out + 4, p.t.semantic.empty() ? 0 : keptString(p.t.semantic, p.guestSemantic));
    st(out + 8, p.t.cls);
    st(out + 12, p.t.type);
    st(out + 16, p.t.rows);
    st(out + 20, p.t.cols);
    st(out + 24, p.t.elements);
    st(out + 28, reg32(p.annotations.size()));
    st(out + 32, reg32(p.t.members.size()));
    st(out + 36, p.shared ? 1 : 0);
    st(out + 40, p.t.bytes());
}

reg32 GetParameterDesc(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (!p || !out)
        return D3DERR_INVALIDCALL;
    writeParamDesc(*p, out);
    return D3D_OK;
}

reg32 GetTechniqueDesc(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (t < 0 || !out)
        return D3DERR_INVALIDCALL;
    FxTechnique& tech = fx.m_techniques[size_t(t)];
    st(out + 0, keptString(tech.name, tech.guestName));
    st(out + 4, reg32(tech.passes.size()));
    st(out + 8, reg32(tech.annotations.size()));
    return D3D_OK;
}

reg32 GetPassDesc(FxEffect& fx, const x86::CPU& cpu)
{
    FxPass* p = fx.pass(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (!p || !out)
        return D3DERR_INVALIDCALL;
    st(out + 0, keptString(p->name, p->guestName));
    st(out + 4, reg32(p->annotations.size()));
    // Shader functions: guest copies of the bytecode.
    for (int which = 0; which < 2; ++which)
    {
        reg32& slot = which ? p->guestPs : p->guestVs;
        if (!slot)
            for (const FxState& s : p->states)
                if (s.op == (which ? StatePixelShader : StateVertexShader) && s.t.cls == ClassObject)
                {
                    const auto it = fx.m_objects.find(s.object());
                    if (it != fx.m_objects.end() && it->second.data.size() >= 4)
                    {
                        slot = crt::allocate(reg32(it->second.data.size()));
                        if (slot)
                            memcpy(g_guestBase + slot, it->second.data.data(), it->second.data.size());
                    }
                }
        st(out + 8 + 4 * which, slot);
    }
    return D3D_OK;
}

reg32 GetParameter(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 parent = arg(cpu, 1), index = arg(cpu, 2);
    if (parent)
        return 0;                       // struct members: not used by Carbon so far
    return index < fx.m_params.size() ? HandleParam | index : 0;
}

reg32 GetParameterByName(FxEffect& fx, const x86::CPU& cpu)
{
    if (arg(cpu, 1))
        return 0;
    const int i = fx.paramIndex(guestString(arg(cpu, 2)));
    return i >= 0 ? HandleParam | reg32(i) : 0;
}

reg32 GetParameterBySemantic(FxEffect& fx, const x86::CPU& cpu)
{
    if (arg(cpu, 1))
        return 0;
    const std::string semantic = guestString(arg(cpu, 2));
    for (size_t i = 0; i < fx.m_params.size(); ++i)
        if (sameName(fx.m_params[i].t.semantic, semantic))
            return HandleParam | reg32(i);
    return 0;
}

reg32 GetTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 index = arg(cpu, 1);
    return index < fx.m_techniques.size() ? HandleTechnique | index : 0;
}

reg32 GetTechniqueByName(FxEffect& fx, const x86::CPU& cpu)
{
    const std::string name = guestString(arg(cpu, 1));
    for (size_t i = 0; i < fx.m_techniques.size(); ++i)
        if (fx.m_techniques[i].name == name)
            return HandleTechnique | reg32(i);
    return 0;
}

reg32 GetPass(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    const reg32 index = arg(cpu, 2);
    if (t < 0 || index >= fx.m_techniques[size_t(t)].passes.size())
        return 0;
    return HandlePass | (reg32(t) << 12) | index;
}

reg32 GetPassByName(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    if (t < 0)
        return 0;
    const std::string name = guestString(arg(cpu, 2));
    const std::vector<FxPass>& passes = fx.m_techniques[size_t(t)].passes;
    for (size_t i = 0; i < passes.size(); ++i)
        if (passes[i].name == name)
            return HandlePass | (reg32(t) << 12) | reg32(i);
    return 0;
}

reg32 GetFunction(FxEffect&, const x86::CPU&)
{
    return 0;
}

reg32 GetAnnotation(FxEffect& fx, const x86::CPU& cpu)
{
    const std::vector<uint32_t>* list = fx.annotationsOf(arg(cpu, 1));
    const reg32 index = arg(cpu, 2);
    return list && index < list->size() ? HandleAnnotation | (*list)[index] : 0;
}

reg32 GetAnnotationByName(FxEffect& fx, const x86::CPU& cpu)
{
    const std::vector<uint32_t>* list = fx.annotationsOf(arg(cpu, 1));
    if (!list)
        return 0;
    const std::string name = guestString(arg(cpu, 2));
    for (uint32_t a : *list)
        if (fx.m_annotations[a].t.name == name)
            return HandleAnnotation | a;
    return 0;
}

// ---- Values ----
// Numeric values are kept as the effect file stores them: 4 bytes per component, bool/int as integers, floats as
// floats. Matrices are kept row-major whatever their class (the renderer transposes for column-major constants).

uint32_t components(const FxParam& p)
{
    return p.t.numeric() ? uint32_t(p.v().size() / 4) : 0;
}

void putFloat(FxParam& p, uint32_t i, float f)
{
    if (i >= components(p))
        return;
    p.changed();
    if (p.t.type == TypeFloat)
        memcpy(&p.v()[4 * i], &f, 4);
    else
    {
        const int32_t v = p.t.type == TypeBool ? (f != 0.0f) : int32_t(f);
        memcpy(&p.v()[4 * i], &v, 4);
    }
}

void putInt(FxParam& p, uint32_t i, int32_t n)
{
    if (i >= components(p))
        return;
    p.changed();
    if (p.t.type == TypeFloat)
    {
        const float f = float(n);
        memcpy(&p.v()[4 * i], &f, 4);
    }
    else
    {
        const int32_t v = p.t.type == TypeBool ? (n != 0) : n;
        memcpy(&p.v()[4 * i], &v, 4);
    }
}

float getFloat(const FxParam& p, uint32_t i)
{
    if (i >= components(p))
        return 0.0f;
    if (p.t.type == TypeFloat)
    {
        float f;
        memcpy(&f, &p.v()[4 * i], 4);
        return f;
    }
    int32_t v;
    memcpy(&v, &p.v()[4 * i], 4);
    return float(v);
}

int32_t getInt(const FxParam& p, uint32_t i)
{
    if (i >= components(p))
        return 0;
    if (p.t.type == TypeFloat)
    {
        float f;
        memcpy(&f, &p.v()[4 * i], 4);
        return int32_t(f);
    }
    int32_t v;
    memcpy(&v, &p.v()[4 * i], 4);
    return v;
}

float asFloat(reg32 bits)
{
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

reg32 SetValue(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), bytes = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    if (p->t.texture())
    {
        FxEffect::setTexture(*p, lookup(ld(data)));
        fx.shareParam(*p);
        return D3D_OK;
    }
    const size_t n = std::min<size_t>(bytes, p->v().size());
    p->changed();
    memcpy(p->v().data(), g_guestBase + data, n);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetValue(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), bytes = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    if (p->t.texture())
    {
        if (p->tex())
            p->tex()->addRef();
        st(data, p->tex() ? p->tex()->guest() : 0);
        return D3D_OK;
    }
    memcpy(g_guestBase + data, p->v().data(), std::min<size_t>(bytes, p->v().size()));
    return D3D_OK;
}

reg32 SetBool(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    putInt(*p, 0, arg(cpu, 2) != 0);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetBool(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p || !arg(cpu, 2))
        return D3DERR_INVALIDCALL;
    st(arg(cpu, 2), getInt(*p, 0) != 0);
    return D3D_OK;
}

reg32 SetInt(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    putInt(*p, 0, int32_t(arg(cpu, 2)));
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetInt(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p || !arg(cpu, 2))
        return D3DERR_INVALIDCALL;
    st(arg(cpu, 2), reg32(getInt(*p, 0)));
    return D3D_OK;
}

reg32 SetFloat(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    putFloat(*p, 0, asFloat(arg(cpu, 2)));
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetFloat(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p || !arg(cpu, 2))
        return D3DERR_INVALIDCALL;
    const float f = getFloat(*p, 0);
    memcpy(g_guestBase + arg(cpu, 2), &f, 4);
    return D3D_OK;
}

// Arrays of `count` items of `width` components from guest memory (ints or floats).
reg32 setArray(FxEffect& fx, const x86::CPU& cpu, uint32_t width, bool ints, bool boolean)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < count * width; ++i)
    {
        const reg32 v = ld(data + 4 * i);
        if (ints)
            putInt(*p, i, boolean ? (v != 0) : int32_t(v));
        else
            putFloat(*p, i, asFloat(v));
    }
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 getArray(FxEffect& fx, const x86::CPU& cpu, uint32_t width, bool ints)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < count * width; ++i)
    {
        if (ints)
            st(data + 4 * i, reg32(getInt(*p, i)));
        else
        {
            const float f = getFloat(*p, i);
            memcpy(g_guestBase + data + 4 * i, &f, 4);
        }
    }
    return D3D_OK;
}

reg32 SetBoolArray(FxEffect& fx, const x86::CPU& cpu)   { return setArray(fx, cpu, 1, true, true); }
reg32 GetBoolArray(FxEffect& fx, const x86::CPU& cpu)   { return getArray(fx, cpu, 1, true); }
reg32 SetIntArray(FxEffect& fx, const x86::CPU& cpu)    { return setArray(fx, cpu, 1, true, false); }
reg32 GetIntArray(FxEffect& fx, const x86::CPU& cpu)    { return getArray(fx, cpu, 1, true); }
reg32 SetFloatArray(FxEffect& fx, const x86::CPU& cpu)  { return setArray(fx, cpu, 1, false, false); }
reg32 GetFloatArray(FxEffect& fx, const x86::CPU& cpu)  { return getArray(fx, cpu, 1, false); }

// A vector parameter takes as many components as it has (up to 4).
reg32 SetVector(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < 4; ++i)
        putFloat(*p, i, asFloat(ld(data + 4 * i)));
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetVector(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < 4; ++i)
    {
        const float f = getFloat(*p, i);
        memcpy(g_guestBase + data + 4 * i, &f, 4);
    }
    return D3D_OK;
}

reg32 SetVectorArray(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    // Vectors of an array are as wide as the parameter's columns.
    const uint32_t width = p->t.cols ? p->t.cols : 4;
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!data)
        return D3DERR_INVALIDCALL;
    for (uint32_t v = 0; v < count; ++v)
        for (uint32_t c = 0; c < width; ++c)
            putFloat(*p, v * width + c, asFloat(ld(data + 16 * v + 4 * c)));
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetVectorArray(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = arg(cpu, 3);
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    const uint32_t width = p->t.cols ? p->t.cols : 4;
    for (uint32_t v = 0; v < count; ++v)
        for (uint32_t c = 0; c < 4; ++c)
        {
            const float f = c < width ? getFloat(*p, v * width + c) : 0.0f;
            memcpy(g_guestBase + data + 16 * v + 4 * c, &f, 4);
        }
    return D3D_OK;
}

// Matrix `m` (16 guest floats, row-major) into matrix element `element` of the parameter.
void putMatrix(FxParam& p, uint32_t element, reg32 m, bool transpose)
{
    const uint32_t rows = p.t.rows ? p.t.rows : 4, cols = p.t.cols ? p.t.cols : 4;
    const uint32_t base = element * rows * cols;
    // float4x4: straight copy (run 151: setMatrices took 2.2 % of the game thread through putFloat).
    std::vector<uint8_t>& v = p.v();
    if (p.t.type == TypeFloat && rows == 4 && cols == 4 && 4 * size_t(base) + 64 <= v.size())
    {
        p.changed();
        float* to = reinterpret_cast<float*>(&v[4 * size_t(base)]);
        if (!transpose)
            memcpy(to, g_guestBase + m, 64);
        else
        {
            float in[16];
            memcpy(in, g_guestBase + m, 64);
            for (uint32_t r = 0; r < 4; ++r)
                for (uint32_t c = 0; c < 4; ++c)
                    to[r * 4 + c] = in[c * 4 + r];
        }
        return;
    }
    for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
        {
            const reg32 source = transpose ? m + 4 * (c * 4 + r) : m + 4 * (r * 4 + c);
            putFloat(p, base + r * cols + c, asFloat(ld(source)));
        }
}

void getMatrix(const FxParam& p, uint32_t element, reg32 m, bool transpose)
{
    const uint32_t rows = p.t.rows ? p.t.rows : 4, cols = p.t.cols ? p.t.cols : 4;
    const uint32_t base = element * rows * cols;
    for (uint32_t r = 0; r < 4; ++r)
        for (uint32_t c = 0; c < 4; ++c)
        {
            const float f = r < rows && c < cols ? getFloat(p, base + r * cols + c) : (r == c ? 1.0f : 0.0f);
            const reg32 target = transpose ? m + 4 * (c * 4 + r) : m + 4 * (r * 4 + c);
            memcpy(g_guestBase + target, &f, 4);
        }
}

// Setting debug_bone_check=on: bone matrices of skinned meshes (IDI_WORLDBONE_FX, IDI_UCAP_FX) that leave their pose
// for one to three frames and come back to it (user, 2026-12-27: the start girl is "messed up sometimes for 1-2
// frames"). The meshes of a frame are told apart by their order; a pause of 6 ms or more starts a new frame. Also
// logged: matrices with a number that is not finite, or an axis far from length 1.
// A frame whose meshes disagree is logged as torn: the meshes of a character share bones, so two matrices that were
// equal in the frame before must still be equal (else some meshes are drawn with another pose than the rest).
struct BoneFrame
{
    std::vector<float>      m;      // 16 floats per matrix, in draw order
    std::vector<uint16_t>   mesh;   // the mesh of each matrix
};

// Frame `now` against the pairs of equal matrices in `before`; returns how many broke, with the first one.
uint32_t boneTears(const BoneFrame& before, const BoneFrame& now, uint32_t& a, uint32_t& b, float& by)
{
    if (before.mesh != now.mesh)
        return 0;
    uint32_t broken = 0;
    const uint32_t n = uint32_t(now.mesh.size());
    for (uint32_t i = 1; i < n; ++i)
        for (uint32_t j = 0; j < i; ++j)
        {
            if (before.mesh[j] == before.mesh[i] || memcmp(&before.m[16 * i], &before.m[16 * j], 64))
                continue;
            float d = 0.0f;
            for (uint32_t k = 0; k < 16; ++k)
                d = std::max(d, std::fabs(now.m[16 * i + k] - now.m[16 * j + k]));
            if (d > 1.0e-4f)    // less is rounding: the same bone computed twice
            {
                if (d > by)
                {
                    by = d;
                    a = j;
                    b = i;
                }
                ++broken;
            }
            break;      // the first equal one stands for all
        }
    return broken;
}

void boneCheck(const FxEffect& fx, const float* bones, uint32_t count, reg32 source)
{
    static pf::LazyBool s_on;
    if (!s_on.get("debug_bone_check", false))
        return;
    struct Palette { float m[256]; uint32_t count; uint32_t frame; };
    struct Mesh { Palette p[5]; uint32_t frames; };
    static pf::LwMutex s_mutex("bone_check");
    static std::vector<Mesh> s_meshes(24);
    static uint64_t s_last = 0, s_report = 0;
    static uint32_t s_frame = 0, s_order = 0, s_calls = 0, s_jumps = 0, s_glitches = 0, s_bad = 0, s_logged = 0;
    pf::LwLockGuard guard(s_mutex);
    const uint64_t now = sceKernelGetProcessTimeWide();
    static BoneFrame s_now, s_before;
    static uint32_t s_torn = 0;
    if (now - s_last > 6000)
    {
        uint32_t one = 0, two = 0;
        float by = 0.0f;
        const uint32_t broken = boneTears(s_before, s_now, one, two, by);
        if (broken)
        {
            ++s_torn;
            if (s_logged++ < 400)
                pf::logInfo("bone_check: frame %u TORN: %u of %u matrices differ from their equals, most mesh %u and mesh "
                            "%u by %g", unsigned(s_frame), unsigned(broken), unsigned(s_now.mesh.size()),
                            unsigned(s_now.mesh[one]), unsigned(s_now.mesh[two]), double(by));
        }
        std::swap(s_before, s_now);
        s_now.m.clear();
        s_now.mesh.clear();
        ++s_frame;
        s_order = 0;
    }
    s_last = now;
    ++s_calls;
    if (now - s_report > 10000000)
    {
        pf::logInfo("bone_check: %u palettes in %u frames, %u jumps, %u glitches, %u broken, %u torn frames",
                    unsigned(s_calls), unsigned(s_frame), unsigned(s_jumps), unsigned(s_glitches), unsigned(s_bad),
                    unsigned(s_torn));
        s_report = now;
    }
    const uint32_t order = s_order++;
    count = std::min<uint32_t>(count, 16);
    if (order >= s_meshes.size() || !count)
        return;
    s_now.m.insert(s_now.m.end(), bones, bones + 16 * count);
    s_now.mesh.insert(s_now.mesh.end(), count, uint16_t(order));
    for (uint32_t i = 0; i < count; ++i)
    {
        const float* m = bones + 16 * i;
        float worst = 0.0f;
        bool finite = true;
        for (uint32_t r = 0; r < 4; ++r)
            for (uint32_t c = 0; c < 3; ++c)
                finite = finite && std::isfinite(m[r * 4 + c]);
        for (uint32_t r = 0; r < 3 && finite; ++r)
            worst = std::max(worst, std::fabs(m[r * 4] * m[r * 4] + m[r * 4 + 1] * m[r * 4 + 1]
                                              + m[r * 4 + 2] * m[r * 4 + 2] - 1.0f));
        if (finite && worst < 0.5f)
            continue;
        ++s_bad;
        if (s_logged++ < 200)
            pf::logInfo("bone_check: frame %u mesh %u of %s: matrix %u of %u broken: (%g %g %g) (%g %g %g) (%g %g %g) "
                        "(%g %g %g), from 0x%08x", unsigned(s_frame), unsigned(order), fx.name().c_str(), unsigned(i),
                        unsigned(count), double(m[0]), double(m[1]), double(m[2]), double(m[4]), double(m[5]),
                        double(m[6]), double(m[8]), double(m[9]), double(m[10]), double(m[12]), double(m[13]),
                        double(m[14]), unsigned(source));
        break;
    }
    Mesh& mesh = s_meshes[order];
    const Palette& before = mesh.p[(mesh.frames + 4) % 5];
    if (mesh.frames && (before.count != count || before.frame + 1 != s_frame))
        mesh.frames = 0;    // another mesh at this place, or a gap
    Palette& cur = mesh.p[mesh.frames % 5];
    memcpy(cur.m, bones, count * 64);
    cur.count = count;
    cur.frame = s_frame;
    // The largest difference of any matrix entry: axes 0..2, translations in metres.
    const auto distance = [count](const Palette& a, const Palette& b, uint32_t* where)
    {
        float d = 0.0f;
        for (uint32_t i = 0; i < count * 16; ++i)
            if ((i & 3) != 3 && !(std::fabs(a.m[i] - b.m[i]) <= d))
            {
                d = std::fabs(a.m[i] - b.m[i]);
                *where = i;
            }
        return d;
    };
    if (mesh.frames >= 1)
    {
        uint32_t at = 0, other = 0;
        const float step = distance(cur, mesh.p[(mesh.frames - 1) % 5], &at);
        if (!(step < 1.0f))
        {
            ++s_jumps;
            bool back = false;
            for (uint32_t n = 2; n <= 4 && n <= mesh.frames && !back; ++n)
            {
                const float home = distance(cur, mesh.p[(mesh.frames - n) % 5], &other);
                back = home < 0.5f * step;
                if (back)
                {
                    ++s_glitches;
                    if (s_logged++ < 200)
                        pf::logInfo("bone_check: frame %u mesh %u of %s (%u matrices): %u frames away from its pose and "
                                    "back (by %g at entry %u of matrix %u, now %g from the pose before), from 0x%08x",
                                    unsigned(s_frame), unsigned(order), fx.name().c_str(), unsigned(count),
                                    unsigned(n - 1), double(step), unsigned(at % 16), unsigned(at / 16), double(home),
                                    unsigned(source));
                }
            }
            if (!back && s_logged++ < 200)
                pf::logInfo("bone_check: frame %u mesh %u of %s (%u matrices) jumps by %g (entry %u of matrix %u), from "
                            "0x%08x", unsigned(s_frame), unsigned(order), fx.name().c_str(), unsigned(count),
                            double(step), unsigned(at % 16), unsigned(at / 16), unsigned(source));
        }
    }
    ++mesh.frames;
}

// The same for the camera: the skinned draws of a frame use one WorldViewProj per character. Logged when the number of
// different ones changes from one frame to the next.
void boneCameraCheck(const FxEffect& fx)
{
    static pf::LazyBool s_on;
    if (!s_on.get("debug_bone_check", false))
        return;
    static pf::LwMutex s_mutex("bone_camera_check");
    static uint64_t s_last = 0;
    static float s_seen[8][16];
    static uint32_t s_count = 0, s_before = 0, s_draws = 0, s_drawsBefore = 0, s_logged = 0, s_frame = 0;
    float m[16];
    fx.floatsOf("WorldViewProj", m, 16);
    pf::LwLockGuard guard(s_mutex);
    const uint64_t now = sceKernelGetProcessTimeWide();
    if (now - s_last > 6000)
    {
        if (s_draws == s_drawsBefore && s_count != s_before && s_logged++ < 200)
        {
            float d = 0.0f;
            for (uint32_t k = 0; k < 16 && s_count > 1; ++k)
                d = std::max(d, std::fabs(s_seen[0][k] - s_seen[1][k]));
            pf::logInfo("bone_check: camera frame %u: %u different matrices in %u skinned draws, %u in the frame before (%g "
                        "apart)", unsigned(s_frame), unsigned(s_count), unsigned(s_draws), unsigned(s_before), double(d));
        }
        s_before = s_count;
        s_drawsBefore = s_draws;
        s_count = s_draws = 0;
        ++s_frame;
    }
    s_last = now;
    ++s_draws;
    for (uint32_t i = 0; i < s_count; ++i)
        if (!memcmp(s_seen[i], m, 64))
            return;
    if (s_count < 8)
        memcpy(s_seen[s_count++], m, 64);
}

reg32 setMatrices(FxEffect& fx, const x86::CPU& cpu, bool array, bool pointers, bool transpose)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = array ? arg(cpu, 3) : 1;
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < count; ++i)
        putMatrix(*p, i, pointers ? ld(data + 4 * i) : data + 64 * i, transpose);
    if (count > 1 && (fx.family() == FamilyBone || fx.family() == FamilyUcap))
        boneCheck(fx, reinterpret_cast<const float*>(p->v().data()), std::min<uint32_t>(count, p->v().size() / 64),
                  data);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 getMatrices(FxEffect& fx, const x86::CPU& cpu, bool array, bool pointers, bool transpose)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 data = arg(cpu, 2), count = array ? arg(cpu, 3) : 1;
    if (!p || !data)
        return D3DERR_INVALIDCALL;
    for (uint32_t i = 0; i < count; ++i)
        getMatrix(*p, i, pointers ? ld(data + 4 * i) : data + 64 * i, transpose);
    return D3D_OK;
}

reg32 SetMatrix(FxEffect& fx, const x86::CPU& cpu)                 { return setMatrices(fx, cpu, false, false, false); }
reg32 GetMatrix(FxEffect& fx, const x86::CPU& cpu)                 { return getMatrices(fx, cpu, false, false, false); }
reg32 SetMatrixArray(FxEffect& fx, const x86::CPU& cpu)            { return setMatrices(fx, cpu, true, false, false); }
reg32 GetMatrixArray(FxEffect& fx, const x86::CPU& cpu)            { return getMatrices(fx, cpu, true, false, false); }
reg32 SetMatrixPointerArray(FxEffect& fx, const x86::CPU& cpu)     { return setMatrices(fx, cpu, true, true, false); }
reg32 GetMatrixPointerArray(FxEffect& fx, const x86::CPU& cpu)     { return getMatrices(fx, cpu, true, true, false); }
reg32 SetMatrixTranspose(FxEffect& fx, const x86::CPU& cpu)        { return setMatrices(fx, cpu, false, false, true); }
reg32 GetMatrixTranspose(FxEffect& fx, const x86::CPU& cpu)        { return getMatrices(fx, cpu, false, false, true); }
reg32 SetMatrixTransposeArray(FxEffect& fx, const x86::CPU& cpu)   { return setMatrices(fx, cpu, true, false, true); }
reg32 GetMatrixTransposeArray(FxEffect& fx, const x86::CPU& cpu)   { return getMatrices(fx, cpu, true, false, true); }
reg32 SetMatrixTransposePointerArray(FxEffect& fx, const x86::CPU& cpu) { return setMatrices(fx, cpu, true, true, true); }
reg32 GetMatrixTransposePointerArray(FxEffect& fx, const x86::CPU& cpu) { return getMatrices(fx, cpu, true, true, true); }

reg32 SetTexture(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    if (!p)
        return D3DERR_INVALIDCALL;
    const reg32 texture = arg(cpu, 2);
    Object* o = texture ? lookup(texture) : nullptr;
    if (texture && !o)
        return D3DERR_INVALIDCALL;
    FxEffect::setTexture(*p, o);
    fx.shareParam(*p);
    return D3D_OK;
}

reg32 GetTexture(FxEffect& fx, const x86::CPU& cpu)
{
    FxParam* p = fx.param(arg(cpu, 1));
    const reg32 out = arg(cpu, 2);
    if (!p || !out)
        return D3DERR_INVALIDCALL;
    if (p->tex())
        p->tex()->addRef();
    st(out, p->tex() ? p->tex()->guest() : 0);
    return D3D_OK;
}

reg32 GetShader(FxEffect&, const x86::CPU& cpu)
{
    if (arg(cpu, 2))
        st(arg(cpu, 2), 0);             // no IDirect3D*Shader9 objects in the port
    return D3D_OK;
}

reg32 SetArrayRange(FxEffect&, const x86::CPU&)
{
    return D3D_OK;
}

// ---- Techniques and passes ----

reg32 GetPool(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    if (!out)
        return D3DERR_INVALIDCALL;
    if (fx.pool())
        fx.pool()->addRef();
    st(out, fx.pool() ? fx.pool()->guest() : 0);
    return D3D_OK;
}

reg32 SetTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    const int t = fx.technique(arg(cpu, 1));
    if (t < 0)
        return D3DERR_INVALIDCALL;
    fx.m_technique = uint32_t(t);
    // UCAP faces: technique 0 builds the colour from a PCA texture atlas (five tiles of DIFFUSEMAP and per-frame
    // colour weights), which cucap_v / world_f would show as a rainbow atlas (run 247); technique 2 ("main_1_1", the
    // PC's lowest) binds the plain face texture (HEIGHTMAP) to stage 0 and draws it: the pass states of that
    // technique are applied instead. Setting ucap_technique (default 2; -1 keeps the game's choice).
    static pf::LazyInt ucap_setting;
    const int ucap = ucap_setting.get("ucap_technique", 2);
    if (fx.family() == FamilyUcap && ucap >= 0 && uint32_t(ucap) < fx.m_techniques.size())
        fx.m_technique = uint32_t(ucap);
    // A queued SetTechnique ran: the game thread noted it when it queued the call (deferCall).
    if (!bridge::onQueueThread())
        fx.m_queuedTechnique = fx.m_technique;
    return D3D_OK;
}

reg32 GetCurrentTechnique(FxEffect& fx, const x86::CPU&)
{
    return HandleTechnique | fx.m_technique;
}

reg32 ValidateTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    return fx.technique(arg(cpu, 1)) >= 0 ? D3D_OK : D3DERR_INVALIDCALL;
}

// Every technique counts as valid; the next one after the handle (0: from the first).
reg32 FindNextValidTechnique(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 2);
    if (!out)
        return D3DERR_INVALIDCALL;
    const int t = arg(cpu, 1) ? fx.technique(arg(cpu, 1)) : -1;
    const uint32_t next = uint32_t(t + 1);
    st(out, next < fx.m_techniques.size() ? HandleTechnique | next : 0);
    return next < fx.m_techniques.size() ? D3D_OK : 1;     // S_FALSE
}

reg32 IsParameterUsed(FxEffect&, const x86::CPU&)
{
    return 1;
}

reg32 Begin(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    const uint32_t passes = fx.m_technique < fx.m_techniques.size()
                          ? uint32_t(fx.m_techniques[fx.m_technique].passes.size()) : 0;
    if (out)
        st(out, passes);
    fx.m_begun = true;
    fx.m_pass = 0xffffffff;
    return D3D_OK;
}

// ---- Pass states on the device ----
// Until the shaders are translated, a pass's draws use the fixed-function path; the pass still sets what that path
// can use: its render and texture stage states, and the textures (and sampler states) of the samplers its pixel
// shader reads. State positions are those of Wine's d3dx9 effect.c state table (as the Mac port's kit uses them).

// Positions 0..102: the D3DRENDERSTATETYPE at each.
const uint8_t FxRenderState[103] = {
    7,   8,   9,   14,  15,  16,  19,  20,  22,  23,  24,  25,  26,  27,  28,  29,
    34,  35,  36,  37,  38,  48,  52,  53,  54,  55,  56,  57,  58,  59,  60,  128,
    129, 130, 131, 132, 133, 134, 135, 198, 199, 200, 201, 202, 203, 204, 205, 136,
    137, 139, 140, 141, 142, 143, 145, 146, 147, 148, 151, 152, 154, 155, 166, 156,
    157, 158, 159, 160, 161, 162, 163, 165, 167, 168, 170, 171, 172, 173, 174, 175,
    176, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192,
    193, 194, 195, 206, 207, 208, 209,
};
// Positions 103..120: the D3DTEXTURESTAGESTATETYPE of each.
const uint8_t FxStageState[18] = { 1, 26, 2, 3, 4, 27, 5, 6, 28, 7, 8, 9, 10, 11, 22, 23, 24, 32 };
const uint32_t FxOpPixelShader = 147;
const uint32_t FxOpSamplerTexture = 164;
const uint32_t FxOpSamplerFirst = 165;
const uint32_t FxOpSamplerLast = 177;

WinApplication* s_fxApp = nullptr;
// Setting fx_commit_light (default on): CommitChanges skips the pass's constant states.
bool s_fxCommitLight = true;

// The sampler registers (register set 3) of a shader's constant table: register -> name.
std::vector<std::pair<uint32_t, std::string>> shaderSamplers(const std::vector<uint8_t>& code)
{
    std::vector<std::pair<uint32_t, std::string>> out;
    Reader r{ code.data(), code.size() };
    const uint32_t token = r.at(4);
    if (!r.ok || (token & 0xffff) != 0xfffe || r.at(8) != 0x42415443)    // comment block holding "CTAB"
        return out;
    const size_t base = 12;
    const uint32_t count = r.at(base + 12), info = r.at(base + 16);
    for (uint32_t i = 0; i < count && i < 256 && r.ok; ++i)
    {
        const size_t c = base + info + 20 * i;
        const uint32_t nameOffset = r.at(c), w = r.at(c + 4);
        if ((w & 0xffff) != 3 || !r.ok)
            continue;
        const size_t start = base + nameOffset;
        size_t end = start;
        while (end < code.size() && code[end])
            ++end;
        if (start < code.size())
            out.emplace_back(w >> 16, std::string(reinterpret_cast<const char*>(code.data()) + start, end - start));
    }
    return out;
}

// The parameter an object state names (a texture assignment), or null.
FxParam* namedParam(FxEffect& fx, const FxState& s)
{
    auto it = fx.m_objects.find(s.object());
    if (it == fx.m_objects.end() || it->second.param.empty())
        return nullptr;
    if (it->second.paramIndex == -2)
        it->second.paramIndex = fx.paramIndex(it->second.param);
    const int i = it->second.paramIndex;
    return i >= 0 ? &fx.m_params[size_t(i)] : nullptr;
}

void applyState(FxEffect& fx, Device& device, x86::CPU& cpu, const FxState& s, uint32_t stage)
{
    if (s.t.cls == ClassObject || s.value.size() < 4)
        return;
    if (!s.preshader.empty())
    {
        D3D_LOG_ONCE("d3dx9: pass states computed by preshaders are not evaluated yet");
        return;
    }
    uint32_t v;
    memcpy(&v, s.value.data(), 4);
    if (s.op < 103)
        device.SetRenderState(s_fxApp, cpu, FxRenderState[s.op], v);
    else if (s.op < 121)
    {
        if (s.index < 8)
            device.SetTextureStageState(s_fxApp, cpu, s.index, FxStageState[s.op - 103], v);
    }
    else if (s.op >= FxOpSamplerFirst && s.op <= FxOpSamplerLast)
    {
        const uint32_t to = stage != 0xffffffff ? stage : s.index;
        if (to < 16)
            device.SetSamplerState(s_fxApp, cpu, to, s.op - FxOpSamplerFirst + 1, v);
    }
    RC_USE(fx);
}

}

const char* g_fxPassName = nullptr;
const char* g_fxPassTechnique = nullptr;

namespace
{

// Fog of the world and car techniques (vs_1_1 oFog with D3DRS_FOGCOLOR = cvFogColour): cvFogValue, and cvFogColour
// with cfFogEnable in w. In the city the game sets (50, 0.02, 0.26, 2), enabled for ~93 % of world draws (run fog1):
// geometry beyond ~50 units takes 26 % of the blue-grey fog colour. Without it distant black stayed black.
// Setting fog (default on).
// Setting console_lighting (default on): the Xbox 360 lighting that the PC's WidescreenFix / FusionFix applies
// (GRAPHICS.ConsoleLighting, "LightingFix"): the in-game vector at 0xa6c204 gets power 1.35 (written at start-up,
// nfsc/main.cpp) and the brightness the effects' setters read from [0xa650e0] becomes 2.0 (007497b9), 1.9 for the
// normal-mapped world and water (00748a70). The PC with the mod (trace work/pctrace/spawn_low.trace): world t3
// (1.35, 2.0), worldnormalmap t3 / water (1.35, 1.9); vanilla Carbon (2.0, 1.0) on the same spot is 3x darker.
void consoleLighting(FxEffect& fx, Device* d)
{
    static pf::LazyBool console_setting;
    if (!console_setting.get("console_lighting", true))
        return;
    float pb[4];
    if (!fx.floatsOf("cvVertexPowerBrightness", pb, 4) || pb[0] != 1.35f)
        return;     // the front end's vector (0xa6c214) or no value: unchanged
    pb[1] = fx.m_consoleBrightness;
    fx.plainStore(d, CarbonPowerBrightness, pb, 4);
}

void storeFog(FxEffect& fx, Device* d)
{
    static pf::LazyBool fog_setting;
    float value[4] = {}, colour[4] = {}, enable[4] = {};
    fx.floatsOf("cvFogValue", value, 4);
    fx.floatsOf("cvFogColour", colour, 4);
    fx.floatsOf("cfFogEnable", enable, 1);
    colour[3] = fog_setting.get("fog", true) ? enable[0] : 0.0f;
    fx.plainStore(d, CarbonFogValue, value, 4);
    fx.plainStore(d, CarbonFogColour, colour, 4);
}

// Effects without a family draw through the fixed-function stand-in (their shaders are not translated), which can
// leave models or textures missing: each effect and technique is logged once when it first draws that way.
void logStandIn(const FxEffect& fx)
{
    static std::set<std::string> s_logged;
    const std::string technique = fx.m_technique < fx.m_techniques.size() ? fx.m_techniques[fx.m_technique].name
                                                                          : std::string("?");
    const std::string key = fx.name() + "/" + std::to_string(fx.m_technique);
    if (s_logged.size() < 256 && s_logged.insert(key).second)
        pf::logInfo("d3dx9: effect %s technique %u (%s) draws through the fixed-function stand-in", fx.name().c_str(),
                    unsigned(fx.m_technique), technique.c_str());
}

// Screen family pass: its program (m_screenVariant, the draw's EffectDraw::pass) and values. False: the stand-in.
//   IDI_SCREENEFFECT_FX (ps_2_0 tap filters, work/fx): t5 DownScaleForBloom 16 taps / 16 then rgb^3 * sat(a); t2
//   DownScale4x4 16 taps / 16; t3 DownScale2x2 4 taps / 4; t1 GaussBlur5x5 13 weighted taps; t0 TwoPassBlur 15. The
//   others (motion blur downscale, texture blends) keep the stand-in.
//   IDI_VISUALTREATMENT_FX t0: scene + bloom * cfBloomScale through the LUT, times vignette.z and
//   cvVisualTreatmentParams.x; t1 (depth of field, LUT on stage 5) the same without the LUT; other techniques show
//   the scene (cscreen). Setting post_effects (default on): off draws the visual treatment as cscreen did.
bool screenPass(FxEffect& fx, Device& device)
{
    static pf::LazyBool post_setting;
    const bool post = post_setting.get("post_effects", true);
    Device* d = &device;
    const uint32_t t = fx.m_technique;
    fx.m_screenVariant = 0;
    // t7 CombineReflectionColourAndHeadlightAlpha: the road reflection's colour with the headlight's luminance as
    // alpha, which the road reads its headlight from (Medium/High: road reflections on). Not a post effect.
    if (fx.nameKind() == FxNameScreenEffect && t == 7)
    {
        fx.m_screenVariant = 4;
        return true;
    }
    // IDI_RVMPIP_FX technique pip: the scene (MISCMAP1) with the mask's alpha (OPACITYMAP), both stages read from the
    // pass's pixel shader (the ps_1_1 and ps_2_0 passes differ). Its other techniques keep the stand-in.
    if (fx.nameKind() == FxNameRvmPip)
    {
        if (t >= fx.m_techniques.size() || fx.m_techniques[t].name != "pip"
            || fx.m_pass >= fx.m_techniques[t].passes.size())
            return false;
        int scene = -1, mask = -1;
        for (const std::pair<uint32_t, std::string>& s : fx.m_techniques[t].passes[fx.m_pass].samplers)
            if (s.first < render::MaxSamplers)
            {
                if (s.second == "MISCMAP1_SAMPLER")
                    scene = int(s.first);
                else if (s.second == "OPACITYMAP_SAMPLER")
                    mask = int(s.first);
            }
        if (scene < 0 || mask < 0)
            return false;
        fx.m_pipScene = uint8_t(scene);
        fx.m_pipMask = uint8_t(mask);
        fx.m_screenVariant = 5;
        D3D_LOG_ONCE("d3dx9: picture-in-picture inset draws with cpip_f");
        return true;
    }
    if (fx.nameKind() == FxNameScreenEffect)
    {
        uint32_t taps = 0;
        float weight = 0.0f, bright = 0.0f;
        switch (t)
        {
        case 5: taps = 16; weight = 1.0f / 16.0f; bright = 1.0f; break;
        case 2: taps = 16; weight = 1.0f / 16.0f; break;
        case 3: taps = 4; weight = 0.25f; break;
        case 1: taps = 13; break;
        case 0: taps = 15; break;
        default: return false;
        }
        if (!post)
            return false;
        float offsets[64], weights[64], mode[4] = { bright, 0.0f, 0.0f, 0.0f };
        fx.floatsOf("cavSampleOffsets", offsets, 64);
        if (weight > 0.0f)
            for (uint32_t i = 0; i < 64; ++i)
                weights[i] = i < taps * 4 ? weight : 0.0f;
        else
        {
            fx.floatsOf("cavSampleWeights", weights, 64);
            for (uint32_t i = taps * 4; i < 64; ++i)
                weights[i] = 0.0f;
        }
        fx.plainStore(d, CarbonSampleOffsets, offsets, 64);
        fx.plainStore(d, CarbonSampleWeights, weights, 64);
        fx.plainStore(d, CarbonTextureOffset, mode, 4);
        fx.m_screenVariant = 1;
        return true;
    }
    if (!post || (t != 0 && t != 1))
        return true;
    float vt[4] = { 1.0f, 0.0f, 0.0f, 0.0f }, bloom = 0.0f;
    if (!fx.floatsOf("cvVisualTreatmentParams", vt, 4))
        vt[0] = 1.0f;
    fx.floatsOf("cfBloomScale", &bloom, 1);
    const float params[4] = { vt[0], bloom, 0.0f, 1.0f };
    fx.plainStore(d, CarbonTextureOffset, params, 4);
    fx.m_screenVariant = t == 0 ? 2 : 3;
    static uint32_t s_draws = 0;
    if (s_draws++ % 600 == 0)
        pf::logInfo("d3dx9: visual treatment technique %u: params %.3f %.3f %.3f %.3f, bloom scale %.3f", unsigned(t),
                    vt[0], vt[1], vt[2], vt[3], bloom);
    return true;
}

// A family pass: its values into the effect's block, and the effect becomes the device's pass for the draws.
void applyFamily(FxEffect& fx, Device& device)
{
    g_fxPassName = fx.name().c_str();
    g_fxPassTechnique = fx.m_technique < fx.m_techniques.size() ? fx.m_techniques[fx.m_technique].name.c_str() : "?";
    if (fx.family() == FamilyNone || fx.block() == NoBlock)
    {
        logStandIn(fx);
        return;
    }
    if (fx.family() == FamilyScreen)
    {
        if (!screenPass(fx, device))
        {
            logStandIn(fx);
            return;
        }
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon screen effects draw with cscreen_f, cpost_f (bloom chain), cvt_f (visual "
                     "treatment)");
        return;
    }
    Device* d = &device;
    if (fx.family() == FamilyMask)
    {
        fx.paramStore(d, CarbonWvp, "WorldViewProj", 16);
        if (fx.m_fe)
            fx.paramStore(d, CarbonTextureOffset, "cvTextureOffset", 4);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon FE effects draw with cmask_v / cmask_f and cfe_v / cfe_f");
        return;
    }
    // IDI_SKY_FX technique 0 (vs_3_0 / ps_3_0, what the PC uses: work/pctrace): its own programs; technique 1
    // (vs_1_1) stays in the world family below.
    static pf::LazyBool carbonSky_setting;
    const bool carbonSky = carbonSky_setting.get("carbon_sky", true);
    const FxName kind = fx.nameKind();
    fx.m_skyProcedural = kind == FxNameSky && fx.m_technique == 0 && carbonSky;
    if (fx.m_skyProcedural)
    {
        float eye[4], time[4] = { 0, 0, 0, 0 };
        fx.paramStore(d, CarbonWvp, "WorldViewProj", 16);
        fx.paramStore(d, CarbonTextureOffset, "cfSkyFogFalloff", 4);
        fx.paramStore(d, CarbonFragmentScale, "cvFogColour", 4);
        fx.paramStore(d, CarbonPowerBrightness, "cvVertexPowerBrightness", 4);
        // Setting debug_fog: the sky's fog falloff and power/brightness every 300 sky commits.
        static pf::LazyBool s_skyFog_setting;
        static uint32_t s_skyCommits = 0;
        if (s_skyFog_setting.get("debug_fog", false) && s_skyCommits++ % 300 == 0)
        {
            float falloff[4] = {}, pbv[4] = {}, fogc[4] = {};
            fx.floatsOf("cfSkyFogFalloff", falloff, 4);
            fx.floatsOf("cvVertexPowerBrightness", pbv, 4);
            fx.floatsOf("cvFogColour", fogc, 4);
            pf::logInfo("debug_fog: sky falloff (%g, %g) power/brightness (%g, %g) fog colour (%g, %g, %g)",
                        double(falloff[0]), double(falloff[1]), double(pbv[0]), double(pbv[1]), double(fogc[0]),
                        double(fogc[1]), double(fogc[2]));
        }
        fx.floatsOf("cvLocalEyePos", eye, 3);
        eye[3] = 1.0f;
        fx.floatsOf("cfTimeTicker", time, 1);
        fx.plainStore(d, CarbonLocalEyePos, eye, 4);
        fx.plainStore(d, CarbonDiffuseMin, time, 4);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon sky technique 0 draws with csky_v / csky_f (setting carbon_sky)");
        return;
    }
    if (fx.family() == FamilyParticle)
    {
        // Techniques 0-2 (fuzzz, no_fuzzz): particles; 5-6: flares; 3-4 (streak_flares: motion streaks drawn with
        // the previous frame matrix too) keep the fixed-function stand-in.
        int kind = 0;
        if (fx.m_technique < fx.m_techniques.size())
        {
            FxTechnique& t = fx.m_techniques[fx.m_technique];
            if (t.particleKind < 0)
                t.particleKind = int8_t(t.name == "streak_flares" ? 2 : t.name == "flares" ? 1 : 0);
            kind = t.particleKind;
        }
        if (kind == 2)
            return;
        const bool flare = kind == 1;
        float offset[4] = { 0, 0, 0, 0 }, mode[4] = { 0, 0, 0, 0 };
        float ambient[4] = { 1, 1, 1, 1 };
        fx.paramStore(d, CarbonWvp, "WorldViewProj", 16);
        fx.paramStore(d, CarbonWorldView, "cmWorldView", 16);
        if (!flare)
        {
            fx.floatsOf("cvTextureOffset", offset, 4);
            fx.floatsOf("ambient_colour", ambient, 3);
            // ps_1_1 constant registers hold [-1, 1].
            for (int i = 0; i < 3; ++i)
                ambient[i] = ambient[i] < -1.0f ? -1.0f : ambient[i] > 1.0f ? 1.0f : ambient[i];
            ambient[3] = 1.0f;
        }
        mode[0] = flare ? 1.0e9f : 0.65f;
        mode[1] = flare ? 1.0f : 2.0f;
        fx.plainStore(d, CarbonTextureOffset, offset, 4);
        fx.plainStore(d, CarbonPowerBrightness, mode, 4);
        fx.plainStore(d, CarbonFragmentScale, ambient, 4);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon particles and flares draw with cparticle_v / cparticle_f (setting carbon_particles)");
        return;
    }
    if (fx.family() == FamilyUcap)
    {
        fx.paramStore(d, CarbonWvp, "WorldViewProj", 16);
        fx.paramStore(d, CarbonBones, "camBlendMatrices", 256);
        struct { const char* name; CarbonSlot slot; } const sets[] = {
            { "cavPcaWeightsX", CarbonPcaX }, { "cavPcaWeightsY", CarbonPcaY }, { "cavPcaWeightsZ", CarbonPcaZ } };
        for (const auto& s : sets)
            fx.paramStore(d, s.slot, s.name, 32);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon UCAP faces (IDI_UCAP_FX) draw with cucap_v / world_f (setting carbon_bones)");
        return;
    }
    if (fx.family() == FamilyBone)
    {
        // IDI_WORLDBONE_FX: WorldViewProj and camBlendMatrices (16 matrices, rows as stored: worldbone_v's bone() is
        // the vs's dp4 against the blended matrix). Colour 0.5 (harmonic[0] = 0.5, diffuse min 1 with alpha 0.5,
        // range 0) so world_f's texture * colour * 2 gives the texture: what technique 1 (ps_1_1: mov r0, t0) draws.
        float eye[4] = { 0, 0, 0, 1 }, harmonic[40] = {};
        const float min[4] = { 1.0f, 1.0f, 1.0f, 0.5f }, range[4] = { 0, 0, 0, 0 };
        harmonic[0] = harmonic[1] = harmonic[2] = harmonic[3] = 0.5f;
        fx.paramStore(d, CarbonWvp, "WorldViewProj", 16);
        boneCameraCheck(fx);
        fx.paramStore(d, CarbonBones, "camBlendMatrices", 256);
        fx.floatsOf("cvLocalEyePos", eye, 3);
        fx.plainStore(d, CarbonLocalEyePos, eye, 4);
        fx.plainStore(d, CarbonHarmonic, harmonic, 40);
        fx.plainStore(d, CarbonPowerBrightness, min, 4);     // PDiffuseMin
        fx.plainStore(d, CarbonFragmentScale, range, 4);     // PDiffuseRange
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon skinned meshes (IDI_WORLDBONE_FX) draw with worldbone_v / world_f (setting carbon_bones)");
        return;
    }
    if (fx.family() == FamilyCar)
    {
        fx.m_diffuseStage = 1;
        fx.m_envStage = 0xff;
        if (fx.m_technique < fx.m_techniques.size() && fx.m_pass < fx.m_techniques[fx.m_technique].passes.size())
        {
            FxPass& pass = fx.m_techniques[fx.m_technique].passes[fx.m_pass];
            if (pass.diffuseStage < 0 || !pass.samplersParsed)
            {
                uint8_t stage = 1, env = 0xff;
                for (const std::pair<uint32_t, std::string>& s : pass.samplers)
                {
                    if (s.second == "DIFFUSEMAP_SAMPLER" && s.first < render::MaxSamplers)
                        stage = uint8_t(s.first);
                    if (s.second == "ENVIROMAP_SAMPLER" && s.first < render::MaxSamplers)
                        env = uint8_t(s.first);
                }
                if (pass.samplersParsed)
                {
                    pass.diffuseStage = int8_t(stage);
                    pass.envStage = env == 0xff ? int8_t(-1) : int8_t(env);
                }
                fx.m_diffuseStage = stage;
                fx.m_envStage = env;
            }
            else
            {
                fx.m_diffuseStage = uint8_t(pass.diffuseStage);
                fx.m_envStage = pass.envStage < 0 ? 0xff : uint8_t(pass.envStage);
            }
            // setting car_envmap=off: no environment map (the car as before the reflection).
            static pf::LazyBool envmap_setting;
            if (!envmap_setting.get("car_envmap", true))
                fx.m_envStage = 0xff;
        }
        struct { const char* name; CarbonSlot slot; uint32_t n; } const params[] = {
            { "WorldViewProj", CarbonWvp, 16 }, { "cavHarmonicCoeff", CarbonHarmonic, 40 },
            { "cvLocalEyePos", CarbonLocalEyePos, 4 }, { "cvDiffuseMin", CarbonDiffuseMin, 4 },
            { "cvDiffuseRange", CarbonDiffuseRange, 4 }, { "cvPowers", CarbonPowers, 4 },
            { "cvClampAndScales", CarbonClampAndScales, 4 }, { "cvVinylScales", CarbonVinylScales, 4 },
            { "cvFlakes", CarbonTextureOffset, 4 }, { "cmWorldView", CarbonWorldView, 16 },
            { "cvEnvmapMin", CarbonEnvmapMin, 4 }, { "cvEnvmapRange", CarbonEnvmapRange, 4 } };
        for (const auto& p : params)
            fx.paramStore(d, p.slot, p.name, p.n);
        storeFog(fx, d);
        // cfEnvmapPullAmount (x); y: 1 with an environment map stage, else 0 (no reflection).
        float pull[4] = {};
        fx.floatsOf("cfEnvmapPullAmount", pull, 1);
        pull[1] = fx.m_envStage != 0xff ? 1.0f : 0.0f;
        // The PC's techniques differ in the reflection and highlights (work/fx car_t*p0, run on PC Low: t1 for the
        // body, t3 for the rest): t3 (ps_1_1) adds cube * oD1; t1 (vs_3_0/ps_3_0) 2 * cube * envColour (not clamped,
        // no pull) * (n.v < 0.15 ? 0.25 : 1) plus a highlight from object-space up, (cvSpecularMin + s *
        // cvSpecularRange) * s * (0.2, 0.15, 0.15), s = pow(n.h, cvPowers.y); t2 / t0 2 * cube * oD1 * (n.v < 0 ?
        // 0.25 : 1) * (1 - min(a, vinyl.z)) plus three highlights (cmLocalDirectionMatrix . R, colours
        // cmLocalColourMatrix) * (1 - min(a, vinyl.y)). Setting car_specular (default on): off draws all as t3.
        // Layout in the CarbonBones slot: ccar_v uSpec[9] (36 floats), then ccar_f uCarMode (4).
        static pf::LazyBool specular_setting;
        const uint32_t t = fx.m_technique;
        // IDI_CARNORMALMAP_FX (the tyres) orders its techniques by shader model differently: t0 ps_3_0 and t2 ps_2_0
        // (highlights like IDI_CAR_FX t0 / t2), t1 ps_1_1 (no environment map, no highlights: like IDI_CAR_FX t3).
        // It took IDI_CAR_FX t1's lowlod formula before (the "technique 1 without ENVIROMAP_SAMPLER" of 2026-12-08:
        // the log's technique was the tyres' t1, work/fx_dump.txt).
        const bool tyres = fx.nameKind() == FxNameCarNormalMap;
        const uint32_t kind = !specular_setting.get("car_specular", true) || t >= 3 ? 0
                            : tyres ? (t == 1 ? 0 : 2) : t == 1 ? 1 : 2;
        float spec[40] = {};
        fx.floatsOf("cvSpecularMin", spec, 4);
        fx.floatsOf("cvSpecularRange", spec + 4, 4);
        fx.floatsOf("cmLocalDirectionMatrix", spec + 8, 12);
        fx.floatsOf("cmLocalColourMatrix", spec + 20, 12);
        // car_t2p0_ps reads both matrices as constant registers: light i's direction is register c0+i, its colour
        // (c3.i, c4.i, c5.i). Registers hold a matrix's columns (column_major), so direction i is column i and
        // colour i is row i of the stored rows. ccar_v takes direction i = uSpec[2 + i] and colour i = column i of
        // uSpec[5..7]: transpose both 3x3 blocks (untransposed, the lights pointed wrong and with the wrong colours:
        // a yellow glare on the roof and boot on Medium, user 2026-12-15, runs y_norefl / y_sdvita).
        static pf::LazyBool transpose_setting;
        if (transpose_setting.get("car_light_transpose", true))
            for (int base : { 8, 20 })
                for (int r = 0; r < 3; ++r)
                    for (int c = r + 1; c < 3; ++c)
                        std::swap(spec[base + r * 4 + c], spec[base + c * 4 + r]);
        spec[32] = float(kind);
        spec[33] = kind == 1 ? 0.15f : kind == 2 ? 0.0f : -1.0f;
        spec[34] = kind == 1 ? 1.0f : 0.0f;
        spec[36] = kind == 0 ? 1.0f : 2.0f;
        spec[37] = kind == 2 ? 1.0f : 0.0f;
        static pf::LazyBool cube_setting;
        spec[38] = cube_setting.get("debug_car_cube", false) ? 1.0f : 0.0f;    // diagnostic: the cube lookup alone
        if (kind == 1)
            pull[0] = 0.0f;
        fx.plainStore(d, CarbonBones, spec, 40);
        {
            static uint32_t s_seen[2] = {};
            if (t < 32 && !(s_seen[tyres] & 1u << t))
            {
                s_seen[tyres] |= 1u << t;
                std::string names;
                if (t < fx.m_techniques.size() && fx.m_pass < fx.m_techniques[t].passes.size())
                    for (const std::pair<uint32_t, std::string>& smp : fx.m_techniques[t].passes[fx.m_pass].samplers)
                        names += " " + std::to_string(smp.first) + ":" + smp.second;
                pf::logInfo("d3dx9: %s technique %u (highlights %u, environment map stage %u), samplers%s",
                            fx.name().c_str(), unsigned(t), unsigned(kind), unsigned(fx.m_envStage), names.c_str());
            }
        }
        if (fx.m_envStage != 0xff)
            win32::d3d9::g_carCubeSampled = true;    // frame_natives: the cube faces are drawn (else skipped, black)
        fx.plainStore(d, CarbonEnvmapPull, pull, 4);
        device.setEffectPass(&fx);
        D3D_LOG_ONCE("d3dx9: Carbon car effect draws with ccar_v / ccar_f");
        return;
    }
    float offset[4] = {}, pb[4], scale[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    fx.paramStore(d, CarbonWvp, "WorldViewProj", 16);
    fx.paramStore(d, CarbonTextureOffset, "cvTextureOffset", 4);
    // IDI_WORLDREFLECT_FX declares cvVertexPowerBrightness but none of its shaders reads it: every technique uses
    // pow(colour, 1.3) * 2 (vs_1_1 / vs_2_0 / vs_3_0 defs). Taking the world's vector made the road far too dark
    // without console lighting (vanilla (2.0, 1.0): road beside the car luma 4 vs the PC's 32; run vanilla, PC trace
    // work/pctrace/vanilla_low.trace) and hid the bug with it (1.35, 2.0). Setting reflect_fixed_power (default on).
    static pf::LazyBool s_reflectFixed_setting;
    const bool reflectFixed = kind == FxNameWorldReflect && s_reflectFixed_setting.get("reflect_fixed_power", true);
    if (!reflectFixed && fx.paramStore(d, CarbonPowerBrightness, "cvVertexPowerBrightness", 4, false))
        consoleLighting(fx, d);
    else
    {
        // IDI_WORLDREFLECT_FX (all techniques): pow(colour, 1.3) * 2; IDI_WORLDPRELIT_FX: colour, then mul_x2.
        const bool reflect = kind == FxNameWorldReflect;
        pb[0] = reflect ? 1.3f : 1.0f;
        pb[1] = reflect ? 2.0f : 1.0f;
        pb[2] = pb[3] = 0.0f;
        // Every IDI_WORLDREFLECT_FX technique outputs alpha = a * a * 3 (vs_1_1 oD0.w, clamped): cworld_v /
        // cworldhl_v take w < 0 as that rule. The road's blended layers (wet / lit patches) were too faint with the
        // plain vertex alpha (setting reflect_alpha).
        static pf::LazyBool s_reflectAlpha_setting;
        if (reflect && s_reflectAlpha_setting.get("reflect_alpha", true))
            pb[3] = -3.0f;
        if (kind == FxNameWorldPrelit)
            scale[0] = 2.0f;
        // IDI_SKY_FX (vs_1_1): colour = (vertex rgb, 0.5).
        if (kind == FxNameSky)
        {
            pb[2] = 1.0f;
            pb[3] = 0.5f;
        }
        fx.plainStore(d, CarbonPowerBrightness, pb, 4);
    }
    // Setting debug_texoffset (diagnostic): every 2000 world commits, how many had a nonzero cvTextureOffset and
    // the last such value with its effect / technique (sliding road and building textures after a camera change).
    static pf::LazyBool s_debugOffset_setting;
    const bool s_debugOffset = s_debugOffset_setting.get("debug_texoffset", false);
    if (s_debugOffset)
    {
        fx.floatsOf("cvTextureOffset", offset, 4);
        static uint32_t s_commits = 0, s_nonzero = 0;
        static float s_last[4] = {};
        static const char* s_lastName = "";
        static uint32_t s_lastTechnique = 0;
        ++s_commits;
        if (offset[0] != 0.0f || offset[1] != 0.0f)
        {
            ++s_nonzero;
            memcpy(s_last, offset, sizeof(s_last));
            s_lastName = fx.name().c_str();
            s_lastTechnique = fx.m_technique;
        }
        if (s_commits >= 2000)
        {
            pf::logInfo("debug_texoffset: %u of %u world commits with a texture offset, last %s t%u (%g, %g, %g, %g)",
                        s_nonzero, s_commits, s_lastName, s_lastTechnique, double(s_last[0]), double(s_last[1]),
                        double(s_last[2]), double(s_last[3]));
            s_commits = s_nonzero = 0;
        }
    }
    // Setting debug_fog (diagnostic): every 3000 world commits, cvFogValue and cfFogEnable of the last commit and how
    // many had fog enabled (the fog the PC blends in with oFog / D3DRS_FOGCOLOR is not drawn yet).
    static pf::LazyBool s_debugFog_setting;
    if (s_debugFog_setting.get("debug_fog", false))
    {
        float fog[4] = {}, enable[4] = {};
        const bool hasFog = fx.floatsOf("cvFogValue", fog, 4);
        fx.floatsOf("cfFogEnable", enable, 1);
        static uint32_t s_commits = 0, s_enabled = 0;
        ++s_commits;
        if (hasFog && enable[0] != 0.0f)
            ++s_enabled;
        if (s_commits >= 3000 || (s_commits % 500 == 0 && hasFog && enable[0] != 0.0f))
        {
            pf::logInfo("debug_fog: %s t%u fog (%g, %g, %g, %g) enable %g; %u of %u commits fogged",
                        fx.name().c_str(), fx.m_technique, double(fog[0]), double(fog[1]), double(fog[2]),
                        double(fog[3]), double(enable[0]), s_enabled, s_commits);
            if (s_commits >= 3000)
                s_commits = s_enabled = 0;
        }
    }
    // Setting debug_tint (diagnostic): "NAME:T" paints the world draws of that effect and technique green (T * for
    // all), to see which pixels an effect covers; compare with the PC's draws of the same effect.
    {
        static const std::string s_tint = pf::Config::getString("debug_tint", "");
        if (!s_tint.empty())
        {
            const size_t colon = s_tint.find(':');
            const std::string name = s_tint.substr(0, colon);
            const std::string tech = colon == std::string::npos ? "*" : s_tint.substr(colon + 1);
            if (fx.name() == name && (tech == "*" || unsigned(atoi(tech.c_str())) == unsigned(fx.m_technique)))
                scale[1] = 1.0f;
        }
    }
    fx.plainStore(d, CarbonFragmentScale, scale, 4);
    storeFog(fx, d);
    // The projected headlight: the techniques the Vita preset selects (IDI_WORLD_FX / IDI_WORLDNORMALMAP_FX 3,
    // IDI_WORLDREFLECT_FX 5) add HEADLIGHT_SAMPLER_OLD (stage 1, projected by cmHeadlight1WVP) times
    // HEADLIGHT_CLIP_SAMPLER (stage 2) times headlight_colour_scale.x; cworldhl programs while the pass has them.
    float headlightWvp[16], headlight[4] = {};
    bool projects = false;
    if (fx.m_technique < fx.m_techniques.size() && fx.m_pass < fx.m_techniques[fx.m_technique].passes.size())
    {
        FxPass& pass = fx.m_techniques[fx.m_technique].passes[fx.m_pass];
        if (pass.headlight < 0 || !pass.samplersParsed)
        {
            for (const std::pair<uint32_t, std::string>& s : pass.samplers)
                projects |= s.first == 1 && s.second == "HEADLIGHT_SAMPLER_OLD";
            if (pass.samplersParsed)
                pass.headlight = projects ? 1 : 0;
        }
        else
            projects = pass.headlight != 0;
    }
    if (projects && fx.paramStore(d, CarbonHeadlightWvp, "cmHeadlight1WVP", 16, false))
    {
        fx.floatsOf("headlight_colour_scale", headlight, 4);
        static uint32_t s_commits = 0;
        static pf::LazyInt s_every_setting;
        const uint32_t s_every = uint32_t(s_every_setting.get("debug_headlight", 0));
        if ((s_commits++ == 0 || (s_every && s_commits % s_every == 0)) && fx.floatsOf("cmHeadlight1WVP", headlightWvp, 16))
            pf::logInfo("d3dx9: headlight (%s t%u): colour scale %g, projection row 0 (%.3f %.3f %.3f %.3f)",
                        fx.name().c_str(), unsigned(fx.m_technique), double(headlight[0]), double(headlightWvp[0]),
                        double(headlightWvp[1]), double(headlightWvp[2]), double(headlightWvp[3]));
    }
    else
        headlight[0] = 0.0f;
    fx.plainStore(d, CarbonHeadlight, headlight, 4);
    // Shader detail 2 (IDI_WORLDREFLECT_FX t0/t2/t3/t4): per-pixel road lighting, cworldrf programs (setting
    // road_lighting, default on). The arrays of t0/t2 (two headlights) give their first element.
    bool road = false;
    if (fx.m_technique < fx.m_techniques.size() && fx.m_pass < fx.m_techniques[fx.m_technique].passes.size())
    {
        FxPass& pass = fx.m_techniques[fx.m_technique].passes[fx.m_pass];
        if (pass.roadLighting < 0 || !pass.samplersParsed)
        {
            int found = 0;
            for (const std::pair<uint32_t, std::string>& s : pass.samplers)
                found |= (s.first == 1 && s.second == "MISCMAP1_SAMPLER" ? 1 : 0)
                       | (s.first == 2 && s.second == "NORMALMAP_SAMPLER" ? 2 : 0)
                       | (s.first == 3 && s.second == "HEADLIGHT_SAMPLER" ? 4 : 0);
            road = found == 7;
            if (pass.samplersParsed)
                pass.roadLighting = road ? 1 : 0;
        }
        else
            road = pass.roadLighting != 0;
    }
    static pf::LazyBool road_setting;
    road = road && road_setting.get("road_lighting", true);
    fx.m_roadLighting = road;
    if (road)
    {
        fx.paramStore(d, CarbonHlPosition, "cavWorldHeadlightPosition", 4);
        fx.paramStore(d, CarbonHlDirection, "cavWorldHeadlightDirection", 4);
        fx.paramStore(d, CarbonHlUp, "cavWorldHeadlightUpDirection", 4);
        float surface[4] = {};
        fx.floatsOf("cfSurfaceReflection", surface, 1);
        surface[1] = 1.0f;
        fx.plainStore(d, CarbonSurfaceReflection, surface, 4);
        D3D_LOG_ONCE("d3dx9: Carbon road lighting (shader detail 2) draws with cworldrf_v / cworldrf_f");
    }
    device.setEffectPass(&fx);
    D3D_LOG_ONCE("d3dx9: Carbon world effects draw with cworld_v / cworld_f (setting carbon_shaders)");
}

// full: BeginPass, every state of the pass. Otherwise CommitChanges: as D3DX, only what depends on parameters (the
// sampler textures and the family's constants); the pass's constant states are already on the device (run 151:
// re-applying them on every commit took ~5 % of the game thread).
void applyPass(FxEffect& fx, const x86::CPU& constCpu, bool full)
{
    if (!s_fxApp || !fx.device() || fx.device()->kind() != KindDevice || fx.m_technique >= fx.m_techniques.size())
        return;
    FxTechnique& technique = fx.m_techniques[fx.m_technique];
    if (fx.m_pass >= technique.passes.size())
        return;
    FxPass& pass = technique.passes[fx.m_pass];
    Device& device = *static_cast<Device*>(fx.device());
    x86::CPU& cpu = const_cast<x86::CPU&>(constCpu);
    static pf::LazyBool s_commitCache_setting;
    const bool s_commitCache = s_commitCache_setting.get("fx_commit_cache", true);
    if (!full && pass.samplersParsed && s_fxCommitLight && s_commitCache)
    {
        if (!pass.commitCached)
        {
            // The same sequence as the uncached path below, with the parameter lookups done once.
            pass.commitTextures.clear();
            for (const FxState& s : pass.states)
                if (s.op == FxOpSamplerTexture && s.index < 16)
                {
                    if (FxParam* texture = namedParam(fx, s))
                        pass.commitTextures.emplace_back(s.index, int(texture - fx.m_params.data()));
                }
            for (size_t k = 0; k < pass.samplers.size(); ++k)
            {
                const int i = pass.samplerParams[k];
                const uint32_t stage = pass.samplers[k].first;
                if (i < 0 || stage >= 16)
                    continue;
                int texture = -1;
                for (const FxState& ss : fx.m_params[size_t(i)].sampler)
                    if (ss.op == FxOpSamplerTexture)
                    {
                        if (FxParam* t = namedParam(fx, ss))
                            texture = int(t - fx.m_params.data());
                    }
                pass.commitTextures.emplace_back(stage, texture);
            }
            pass.commitCached = true;
        }
        for (const std::pair<uint32_t, int>& t : pass.commitTextures)
            device.SetTexture(s_fxApp, cpu, t.first, t.second >= 0 ? fx.m_params[size_t(t.second)].tex() : nullptr);
        applyFamily(fx, device);
        return;
    }
    if (!full && pass.samplersParsed && s_fxCommitLight)
    {
        for (const FxState& s : pass.states)
            if (s.op == FxOpSamplerTexture && s.index < 16)
            {
                if (FxParam* texture = namedParam(fx, s))
                    device.SetTexture(s_fxApp, cpu, s.index, texture->tex());
            }
        for (size_t k = 0; k < pass.samplers.size(); ++k)
        {
            const int i = pass.samplerParams[k];
            const uint32_t stage = pass.samplers[k].first;
            if (i < 0 || stage >= 16)
                continue;
            Object* texture = nullptr;
            for (const FxState& ss : fx.m_params[size_t(i)].sampler)
                if (ss.op == FxOpSamplerTexture)
                {
                    if (FxParam* t = namedParam(fx, ss))
                        texture = t->tex();
                }
            device.SetTexture(s_fxApp, cpu, stage, texture);
        }
        applyFamily(fx, device);
        return;
    }
    // Carbon sets stage 0 to DISABLE for its shader draws (run 28's dump: colour and alpha op 1), which the real
    // pixel shaders ignore; the fixed-function stand-in would then draw the vertex colour only (solid blocks for the
    // text). Until the shaders are translated, a pass draws texture x vertex colour.
    enum : DWORD { TssColorOp = 1, TssColorArg1 = 2, TssColorArg2 = 3, TssAlphaOp = 4, TssAlphaArg1 = 5,
                   TssAlphaArg2 = 6, TopModulate = 4, TaDiffuse = 0, TaTexture = 2 };
    device.SetTextureStageState(s_fxApp, cpu, 0, TssColorOp, TopModulate);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssColorArg1, TaTexture);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssColorArg2, TaDiffuse);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssAlphaOp, TopModulate);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssAlphaArg1, TaTexture);
    device.SetTextureStageState(s_fxApp, cpu, 0, TssAlphaArg2, TaDiffuse);
    if (!pass.compiledBuilt)
    {
        pass.compiled.clear();
        for (size_t k = 0; k < pass.states.size(); ++k)
        {
            const FxState& s = pass.states[k];
            if (s.t.cls != ClassObject && s.value.size() >= 4)
            {
                uint32_t v;
                memcpy(&v, s.value.data(), 4);
                if (!s.preshader.empty())
                    D3D_LOG_ONCE("d3dx9: pass states computed by preshaders are not evaluated yet");
                else if (s.op < 103)
                    pass.compiled.push_back({ 0, FxRenderState[s.op], 0, v });
                else if (s.op < 121)
                {
                    if (s.index < 8)
                        pass.compiled.push_back({ 1, FxStageState[s.op - 103], s.index, v });
                }
                else if (s.op >= FxOpSamplerFirst && s.op <= FxOpSamplerLast && s.index < 16)
                    pass.compiled.push_back({ 2, s.op - FxOpSamplerFirst + 1, s.index, v });
            }
            if ((s.op == FxOpSamplerTexture && s.index < 16) || (s.op == FxOpPixelShader && s.t.cls == ClassObject))
                pass.compiled.push_back({ 3, uint32_t(k), 0, 0 });
        }
        pass.compiledBuilt = true;
    }
    for (const FxPass::Compiled& c : pass.compiled)
    {
        if (c.kind == 0)
        {
            device.SetRenderState(s_fxApp, cpu, c.a, c.v);
            continue;
        }
        if (c.kind == 1)
        {
            device.SetTextureStageState(s_fxApp, cpu, c.b, c.a, c.v);
            continue;
        }
        if (c.kind == 2)
        {
            device.SetSamplerState(s_fxApp, cpu, c.b, c.a, c.v);
            continue;
        }
        const FxState& s = pass.states[c.a];
        if (s.op == FxOpSamplerTexture && s.index < 16)
        {
            if (FxParam* texture = namedParam(fx, s))
                device.SetTexture(s_fxApp, cpu, s.index, texture->tex());
        }
        if (s.op != FxOpPixelShader || s.t.cls != ClassObject)
            continue;
        auto code = fx.m_objects.find(s.object());
        if (code == fx.m_objects.end())
            continue;
        if (!pass.samplersParsed)
        {
            pass.samplers = shaderSamplers(code->second.data);
            pass.samplerParams.clear();
            for (const std::pair<uint32_t, std::string>& sampler : pass.samplers)
                pass.samplerParams.push_back(fx.paramIndex(sampler.second));
            pass.samplersParsed = true;
        }
        for (size_t k = 0; k < pass.samplers.size(); ++k)
        {
            const std::pair<uint32_t, std::string>& sampler = pass.samplers[k];
            const int i = pass.samplerParams[k];
            if (i < 0 || sampler.first >= 16)
                continue;
            FxParam& p = fx.m_params[size_t(i)];
            Object* texture = nullptr;
            for (const FxState& ss : p.sampler)
            {
                if (ss.op == FxOpSamplerTexture)
                {
                    if (FxParam* t = namedParam(fx, ss))
                        texture = t->tex();
                }
                else
                    applyState(fx, device, cpu, ss, sampler.first);
            }
            device.SetTexture(s_fxApp, cpu, sampler.first, texture);
        }
    }
    applyFamily(fx, device);
}

reg32 BeginPass(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 pass = arg(cpu, 1);
    if (fx.m_technique >= fx.m_techniques.size() || pass >= fx.m_techniques[fx.m_technique].passes.size())
        return D3DERR_INVALIDCALL;
    fx.m_pass = pass;
    if (bridge::dumpingFrame())
        pf::logInfo("dump: BeginPass %s technique %u %s pass %u", fx.name().c_str(), unsigned(fx.m_technique),
                    fx.m_techniques[fx.m_technique].name.c_str(), unsigned(pass));
    D3D_LOG_ONCE("d3dx9: effect passes begin (no shader translation yet: draws use the fixed-function path with the "
                 "passes' states and sampler textures)");
    applyPass(fx, cpu, true);
    return D3D_OK;
}

reg32 CommitChanges(FxEffect& fx, const x86::CPU& cpu)
{
    applyPass(fx, cpu, false);
    return D3D_OK;
}

reg32 EndPass(FxEffect& fx, const x86::CPU&)
{
    fx.m_pass = 0xffffffff;
    fx.leaveDevice();
    g_fxPassName = nullptr;
    return D3D_OK;
}

reg32 End(FxEffect& fx, const x86::CPU&)
{
    fx.m_pass = 0xffffffff;
    fx.leaveDevice();
    g_fxPassName = nullptr;
    fx.m_begun = false;
    return D3D_OK;
}

reg32 GetDevice(FxEffect& fx, const x86::CPU& cpu)
{
    const reg32 out = arg(cpu, 1);
    if (!out || !fx.device())
        return D3DERR_INVALIDCALL;
    fx.device()->addRef();
    st(out, fx.device()->guest());
    return D3D_OK;
}

reg32 Ok(FxEffect&, const x86::CPU&)
{
    return D3D_OK;
}

// ID3DXBaseEffect + ID3DXEffect of d3dx9_30, in vtable order (after IUnknown's three).
const FxEntry s_entries[] = {
    { "GetDesc", 2, GetDesc }, { "GetParameterDesc", 3, GetParameterDesc },
    { "GetTechniqueDesc", 3, GetTechniqueDesc }, { "GetPassDesc", 3, GetPassDesc },
    { "GetFunctionDesc", 3, nullptr }, { "GetParameter", 3, GetParameter },
    { "GetParameterByName", 3, GetParameterByName }, { "GetParameterBySemantic", 3, GetParameterBySemantic },
    { "GetParameterElement", 3, nullptr }, { "GetTechnique", 2, GetTechnique },
    { "GetTechniqueByName", 2, GetTechniqueByName }, { "GetPass", 3, GetPass }, { "GetPassByName", 3, GetPassByName },
    { "GetFunction", 2, GetFunction }, { "GetFunctionByName", 2, GetFunction },
    { "GetAnnotation", 3, GetAnnotation }, { "GetAnnotationByName", 3, GetAnnotationByName },
    { "SetValue", 4, SetValue }, { "GetValue", 4, GetValue }, { "SetBool", 3, SetBool }, { "GetBool", 3, GetBool },
    { "SetBoolArray", 4, SetBoolArray }, { "GetBoolArray", 4, GetBoolArray }, { "SetInt", 3, SetInt },
    { "GetInt", 3, GetInt }, { "SetIntArray", 4, SetIntArray }, { "GetIntArray", 4, GetIntArray },
    { "SetFloat", 3, SetFloat }, { "GetFloat", 3, GetFloat }, { "SetFloatArray", 4, SetFloatArray },
    { "GetFloatArray", 4, GetFloatArray }, { "SetVector", 3, SetVector }, { "GetVector", 3, GetVector },
    { "SetVectorArray", 4, SetVectorArray }, { "GetVectorArray", 4, GetVectorArray },
    { "SetMatrix", 3, SetMatrix }, { "GetMatrix", 3, GetMatrix }, { "SetMatrixArray", 4, SetMatrixArray },
    { "GetMatrixArray", 4, GetMatrixArray }, { "SetMatrixPointerArray", 4, SetMatrixPointerArray },
    { "GetMatrixPointerArray", 4, GetMatrixPointerArray }, { "SetMatrixTranspose", 3, SetMatrixTranspose },
    { "GetMatrixTranspose", 3, GetMatrixTranspose }, { "SetMatrixTransposeArray", 4, SetMatrixTransposeArray },
    { "GetMatrixTransposeArray", 4, GetMatrixTransposeArray },
    { "SetMatrixTransposePointerArray", 4, SetMatrixTransposePointerArray },
    { "GetMatrixTransposePointerArray", 4, GetMatrixTransposePointerArray },
    { "SetString", 3, nullptr }, { "GetString", 3, nullptr }, { "SetTexture", 3, SetTexture },
    { "GetTexture", 3, GetTexture }, { "GetPixelShader", 3, GetShader }, { "GetVertexShader", 3, GetShader },
    { "SetArrayRange", 4, SetArrayRange },
    { "GetPool", 2, GetPool }, { "SetTechnique", 2, SetTechnique }, { "GetCurrentTechnique", 1, GetCurrentTechnique },
    { "ValidateTechnique", 2, ValidateTechnique }, { "FindNextValidTechnique", 3, FindNextValidTechnique },
    { "IsParameterUsed", 3, IsParameterUsed }, { "Begin", 3, Begin }, { "BeginPass", 2, BeginPass },
    { "CommitChanges", 1, CommitChanges }, { "EndPass", 1, EndPass }, { "End", 1, End },
    { "GetDevice", 2, GetDevice }, { "OnLostDevice", 1, Ok }, { "OnResetDevice", 1, Ok },
    { "SetStateManager", 2, nullptr }, { "GetStateManager", 2, nullptr }, { "BeginParameterBlock", 1, nullptr },
    { "EndParameterBlock", 1, nullptr }, { "ApplyParameterBlock", 2, nullptr },
    { "DeleteParameterBlock", 2, nullptr }, { "CloneEffect", 3, nullptr }, { "SetRawValue", 5, nullptr },
};
const uint32_t EntryCount = sizeof(s_entries) / sizeof(s_entries[0]);
static_assert(sizeof(s_entries) / sizeof(s_entries[0]) == 76, "ID3DXEffect of d3dx9_30: 79 slots with IUnknown");

// Calls that can wait on the Direct3D queue (bridge::queueGuestCall): what their arguments point at.
enum DeferKind : uint8_t
{
    DeferNo,            // runs at once after a drain
    DeferAtOnce,        // reads only what the effect was created with: runs at once without a drain
    DeferValues,        // handle and values
    DeferTechnique,     // SetTechnique: notes the technique for Begin
    DeferBegin,         // Begin: stores the pass count now
    DeferPlain,         // no handle (BeginPass, CommitChanges, EndPass, End)
    Defer16,            // handle, pointer to 16 bytes
    Defer64,            // handle, pointer to 64 bytes
    DeferN4,            // handle, pointer, count of 4-byte elements
    DeferN16,
    DeferN64,
    DeferBytes          // handle, pointer, byte count
};
DeferKind s_deferKind[EntryCount] = {};
bool s_deferInit = false;

void initDeferKinds()
{
    static const struct { const char* name; DeferKind kind; } kinds[] = {
        { "SetValue", DeferBytes }, { "SetBool", DeferValues }, { "SetBoolArray", DeferN4 }, { "SetInt", DeferValues },
        { "SetIntArray", DeferN4 }, { "SetFloat", DeferValues }, { "SetFloatArray", DeferN4 },
        { "SetVector", Defer16 }, { "SetVectorArray", DeferN16 }, { "SetMatrix", Defer64 },
        { "SetMatrixArray", DeferN64 }, { "SetMatrixTranspose", Defer64 }, { "SetMatrixTransposeArray", DeferN64 },
        { "SetTexture", DeferValues }, { "SetTechnique", DeferTechnique }, { "Begin", DeferBegin },
        { "BeginPass", DeferPlain }, { "CommitChanges", DeferPlain }, { "EndPass", DeferPlain }, { "End", DeferPlain },
        { "GetTechnique", DeferAtOnce },
    };
    for (uint32_t i = 0; i < EntryCount; ++i)
        for (const auto& k : kinds)
            if (!strcmp(s_entries[i].name, k.name) && s_entries[i].method)
                s_deferKind[i] = k.kind;
    s_deferInit = true;
}

// A handle the queue can resolve later: a tag, or a name in the executable's image (not on a stack).
inline bool queueableHandle(reg32 h)
{
    return (h & 0xF0000000) == 0xF0000000 || h < 0x10000 || (h >= 0x00400000 && h < 0x00c2c000);
}

// Entry I without the queue check (the queue thread's run of a queued call).
template< uint32_t I >
void callDirect(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    const FxEntry& e = s_entries[I];
    FxEffect* fx = self(cpu);
    cpu.eax = fx ? e.method(*fx, cpu) : reg32(D3DERR_INVALIDCALL);
    cpu.esp += 4 + 4 * e.args;
}

// The side producer's queued techniques (HUD ahead, bridge::sideBegin): the effects' m_queuedTechnique is the main
// producer's, which records at the same time. A Begin of a technique the side did not set reads the effect's and
// notes it (assumed): the splice counts those the main producer changed since.
struct SideTechnique
{
    FxEffect* fx;
    uint32_t technique;     // set by the side's SetTechnique
    uint32_t assumed;       // read from the effect by a Begin before that
    bool set, read;
};
const uint32_t SideTechniqueSlots = 16;
SideTechnique s_sideTechniques[SideTechniqueSlots];
uint32_t s_sideTechniqueCount = 0;

SideTechnique* sideTechnique(FxEffect* fx)
{
    for (uint32_t i = 0; i < s_sideTechniqueCount; ++i)
        if (s_sideTechniques[i].fx == fx)
            return &s_sideTechniques[i];
    if (s_sideTechniqueCount == SideTechniqueSlots)
        return nullptr;
    SideTechnique& t = s_sideTechniques[s_sideTechniqueCount++];
    t = SideTechnique{ fx, 0, 0, false, false };
    return &t;
}

// Queues entry I when the calls of cpu wait on the queue and the call can; false: it runs at once.
template< uint32_t I >
bool deferCall(x86::CPU& cpu)
{
    const FxEntry& e = s_entries[I];
    const DeferKind kind = s_deferKind[I];
    if (kind == DeferNo)
        return false;
    if (kind == DeferAtOnce)
    {
        callDirect< I >(nullptr, cpu);
        return true;
    }
    FxEffect* fx = self(cpu);
    if (!fx)
        return false;
    const uint32_t count = e.args - 1;
    reg32 args[4] = {};
    for (uint32_t i = 0; i < count && i < 4; ++i)
        args[i] = arg(cpu, 1 + i);
    uint32_t blobArg = 0xff, blobBytes = 0;
    switch (kind)
    {
    case DeferBegin:
    {
        uint32_t t = fx->m_queuedTechnique;
        if (__builtin_expect(bridge::onSideProducer(), 0))
        {
            SideTechnique* side = sideTechnique(fx);
            if (!side)
                return false;   // the side stops: runs as the main producer
            if (side->set)
                t = side->technique;
            else if (!side->read)
            {
                side->read = true;
                side->assumed = t;
            }
        }
        const uint32_t passes = t < fx->m_techniques.size() ? uint32_t(fx->m_techniques[t].passes.size()) : 0;
        if (args[0])
            st(args[0], passes);
        args[0] = 0;
        break;
    }
    case DeferPlain:
        break;
    case DeferTechnique:
    {
        if (!queueableHandle(args[0]))
            return false;
        const int t = fx->technique(args[0]);
        if (t < 0)
            return false;
        uint32_t queued = uint32_t(t);
        static pf::LazyInt ucap_setting;
        const int ucap = ucap_setting.get("ucap_technique", 2);
        if (fx->family() == FamilyUcap && ucap >= 0 && uint32_t(ucap) < fx->m_techniques.size())
            queued = uint32_t(ucap);
        if (__builtin_expect(bridge::onSideProducer(), 0))
        {
            SideTechnique* side = sideTechnique(fx);
            if (!side)
                return false;
            side->technique = queued;
            side->set = true;
        }
        else
            fx->m_queuedTechnique = queued;
        break;
    }
    default:
        if (!queueableHandle(args[0]))
            return false;
        switch (kind)
        {
        case Defer16:   blobBytes = 16; break;
        case Defer64:   blobBytes = 64; break;
        case DeferN4:   blobBytes = 4 * args[2]; break;
        case DeferN16:  blobBytes = 16 * args[2]; break;
        case DeferN64:  blobBytes = 64 * args[2]; break;
        case DeferBytes: blobBytes = args[2]; break;
        default: break;
        }
        if (kind != DeferValues)
        {
            if (blobBytes > 16384)
                return false;
            blobArg = 1;
        }
        break;
    }
    bridge::queueGuestCall(&callDirect< I >, arg(cpu, 0), args, count, blobArg,
                           blobArg < count && args[1] ? g_guestBase + args[1] : nullptr, args[1] ? blobBytes : 0);
    cpu.eax = D3D_OK;
    cpu.esp += 4 + 4 * e.args;
    return true;
}

// The guest-callable method of entry I: stdcall, pops the return address and its arguments.
template< uint32_t I >
void call(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    bridge::gate(cpu);
    if (__builtin_expect(bridge::g_deferPending || bridge::deferringGuestCall(cpu.efs), 0))
    {
        if (bridge::deferringGuestCall(cpu.efs) && deferCall< I >(cpu))
            return;
        bridge::drain();
    }
    const FxEntry& e = s_entries[I];
    FxEffect* fx = self(cpu);
    if (!fx)
        cpu.eax = D3DERR_INVALIDCALL;
    else if (!e.method)
    {
        logOnce(e.name);
        cpu.eax = E_NOTIMPL_;
    }
    else
        cpu.eax = e.method(*fx, cpu);
    cpu.esp += 4 + 4 * e.args;
}

template< uint32_t... I >
struct Indices {};
template< uint32_t N, uint32_t... I >
struct MakeIndices : MakeIndices< N - 1, N - 1, I... > {};
template< uint32_t... I >
struct MakeIndices< 0, I... > { typedef Indices< I... > type; };

template< uint32_t... I >
void buildTable(WinApplication* app, Indices< I... >)
{
    static const MethodEntry table[] = {
        D3D_NAMED("QueryInterface", Object, QueryInterface), D3D_NAMED("AddRef", Object, AddRef),
        D3D_NAMED("Release", Object, Release),
        { s_entries[I].name, &call< I > }...
    };
    buildInterface(app, KindFxEffect, "ID3DXEffect", table, sizeof(table) / sizeof(table[0]));
}

}

void initFxInterfaces(WinApplication* app)
{
    initDeferKinds();
    s_fxApp = app;
    s_fxCommitLight = pf::Config::getBool("fx_commit_light", true);
    buildTable(app, MakeIndices< EntryCount >::type());
}

HRESULT createFxEffect(WinApplication* app, x86::CPU& cpu, reg32 device, reg32 resource, reg32 pool, reg32* effect)
{
    initInterfaces(app);
    const std::string name = resource > 0xffff ? guestString(resource, 63) : "#" + std::to_string(resource);
    // RT_RCDATA resource of NFSC.exe (the only module with effects).
    const reg32 info = kernel32::FindResourceA(app, cpu, 0, resource, 10);
    const reg32 data = info ? kernel32::LoadResource(app, cpu, 0, info) : 0;
    const reg32 size = info ? kernel32::SizeofResource(app, cpu, 0, info) : 0;
    if (!data || !size)
    {
        pf::logError("d3dx9: effect %s: no RCDATA resource of that name", name.c_str());
        return E_FAIL;
    }
    Object* d = lookup(device);
    Object* p = pool ? lookup(pool) : nullptr;
    FxEffect* fx = new FxEffect(d, p && p->kind() == KindEffectPool ? p : nullptr, name);
    if (!fx->parse(g_guestBase + data, size))
    {
        pf::logError("d3dx9: effect %s: %u bytes do not parse as fx_2_0", name.c_str(), unsigned(size));
        delete fx;
        return E_FAIL;
    }
    fx->joinPool();
    fx->describe();
    *effect = publish(app, fx);
    return D3D_OK;
}

namespace bridge
{

uint32_t sideTechniquesDiffer()
{
    uint32_t differs = 0;
    for (uint32_t i = 0; i < s_sideTechniqueCount; ++i)
        if (s_sideTechniques[i].read && s_sideTechniques[i].fx->m_queuedTechnique != s_sideTechniques[i].assumed)
            ++differs;
    return differs;
}

uint32_t sideTechniquesSplice()
{
    uint32_t differs = 0;
    for (uint32_t i = 0; i < s_sideTechniqueCount; ++i)
    {
        SideTechnique& t = s_sideTechniques[i];
        if (t.read && t.fx->m_queuedTechnique != t.assumed)
        {
            ++differs;
            static int s_logged = 0;
            if (s_logged < 8)
            {
                ++s_logged;
                pf::logInfo("d3d_defer: a side Begin assumed technique %u of effect %p, the ring has %u queued",
                            unsigned(t.assumed), static_cast<void*>(t.fx), unsigned(t.fx->m_queuedTechnique));
            }
        }
        if (t.set)
            t.fx->m_queuedTechnique = t.technique;
    }
    s_sideTechniqueCount = 0;
    return differs;
}

void sideTechniquesReset()
{
    s_sideTechniqueCount = 0;
}

}

}}

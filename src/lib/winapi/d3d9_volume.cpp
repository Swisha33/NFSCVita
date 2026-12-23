// IDirect3DVolumeTexture9: levels in guest memory, no GPU copy yet (GXM has no 3D textures). Carbon creates one
// for its colour-grading LUT (0073c1a0, filled by D3DXFillVolumeTexture with callback 0073c100) and loads a 32^3
// DDS volume from GLOBALB.BUN (0070f670). The visual treatment samples level 0 as a 2D atlas (atlas()).

#include <winapi/d3d9_internal.h>
#include <platform/config.h>
#include <platform/log.h>
#include <platform/gxm.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace win32 { namespace d3d9
{

uint32_t VolumeTexture::pixelBytes(DWORD format)
{
    switch (format)
    {
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:   return 4;
    case D3DFMT_A8:
    case D3DFMT_L8:         return 1;
    default:                return 0;
    }
}

uint32_t VolumeTexture::fullChain(UINT width, UINT height, UINT depth)
{
    UINT largest = width > height ? width : height;
    largest = largest > depth ? largest : depth;
    uint32_t levels = 1;
    while (largest > 1)
    {
        largest >>= 1;
        ++levels;
    }
    return levels;
}

VolumeTexture::VolumeTexture(Device* device, UINT width, UINT height, UINT depth, UINT levels, DWORD format,
                             DWORD usage, DWORD pool)
    :   Object(KindVolumeTexture), m_device(device), m_width(width), m_height(height), m_depth(depth),
        m_levels(levels), m_format(format), m_usage(usage), m_pool(pool)
{
    uint32_t bytes = 0;
    for (uint32_t l = 0; l < m_levels; ++l)
    {
        m_offsets.push_back(bytes);
        bytes += slicePitch(l) * this->depth(l);
    }
    m_locked.assign(m_levels, false);
    m_memory = MemMap::tryCreate(bytes, MemMap::Low, pf::perf::Alloc(0));
    if (m_memory)
        memset(g_guestBase + m_memory->getBlockStart(), 0, bytes);
}

VolumeTexture::~VolumeTexture()
{
    for (render::TextureStorage* atlas : m_atlas)
        if (atlas)
            pf::gxm::Device::get().release(atlas);
    delete m_memory;
}

x86::reg32 VolumeTexture::levelAddress(uint32_t level) const
{
    // Every writer (LockBox, D3DXFillVolumeTexture, the DDS loader) gets the texels from here.
    m_atlasDirty[0] = m_atlasDirty[1] = true;
    return m_memory->getBlockStart() + m_offsets[level];
}

bool VolumeTexture::paddedAtlas()
{
    static const bool s_padded = pf::Config::getBool("vt_padded_lut", false);
    return s_padded;
}

const render::TextureStorage* VolumeTexture::atlas() const
{
    return atlas(paddedAtlas());
}

// padded: the layout cvtlut_f reads; the other one is built too when debug_ab asks for it.
const render::TextureStorage* VolumeTexture::atlas(bool padded) const
{
    if (!m_atlasDirty[padded])
        return m_atlas[padded];
    if (!m_memory || pixelBytes(m_format) != 4)
        return nullptr;
    const uint32_t n = AtlasSize;
    if (!m_atlas[padded])
    {
        render::TextureDesc desc = {};
        desc.format = pf::texture::FormatARGB8888;
        desc.levels = 1;
        desc.width = uint16_t(padded ? (n + 2) * (n + 2) : n * n);
        desc.height = uint16_t(padded ? n + 2 : n);
        desc.linear = padded;    // no power of two
        m_atlas[padded] = pf::gxm::Device::get().createTexture(desc);
        if (!m_atlas[padded])
            return nullptr;
    }
    m_atlasDirty[padded] = false;
    const uint8_t* src = g_guestBase + m_memory->getBlockStart() + m_offsets[0];
    const uint32_t w = width(0), h = height(0), d = depth(0), row = rowPitch(0), slice = slicePitch(0);
    const bool opaque = m_format == D3DFMT_X8R8G8B8;
    std::vector<uint8_t> pixels(size_t(n) * n * n * 4);
    // Atlas texel (z * n + x, y) = volume texel (x, y, z); another size is resampled trilinearly at the centres.
    for (uint32_t z = 0; z < n; ++z)
        for (uint32_t y = 0; y < n; ++y)
            for (uint32_t x = 0; x < n; ++x)
            {
                uint8_t* out = &pixels[(size_t(y) * n * n + z * n + x) * 4];
                if (w == n && h == n && d == n)
                {
                    memcpy(out, src + z * slice + y * row + x * 4, 4);
                }
                else
                {
                    const uint32_t size[3] = { w, h, d };
                    const uint32_t at[3] = { x, y, z };
                    uint32_t i0[3], i1[3];
                    float f[3];
                    for (int a = 0; a < 3; ++a)
                    {
                        float p = (float(at[a]) + 0.5f) * float(size[a]) / float(n) - 0.5f;
                        p = p < 0.0f ? 0.0f : p > float(size[a] - 1) ? float(size[a] - 1) : p;
                        i0[a] = uint32_t(p);
                        i1[a] = i0[a] + 1 < size[a] ? i0[a] + 1 : i0[a];
                        f[a] = p - float(i0[a]);
                    }
                    for (int c = 0; c < 4; ++c)
                    {
                        float v = 0.0f;
                        for (int k = 0; k < 8; ++k)
                        {
                            const uint32_t tx = k & 1 ? i1[0] : i0[0], ty = k & 2 ? i1[1] : i0[1];
                            const uint32_t tz = k & 4 ? i1[2] : i0[2];
                            const float wgt = (k & 1 ? f[0] : 1.0f - f[0]) * (k & 2 ? f[1] : 1.0f - f[1])
                                            * (k & 4 ? f[2] : 1.0f - f[2]);
                            v += wgt * float(src[tz * slice + ty * row + tx * 4 + c]);
                        }
                        out[c] = uint8_t(v + 0.5f);
                    }
                }
                if (opaque)
                    out[3] = 255;
            }
    if (padded)
    {
        const uint32_t m = n + 2;
        std::vector<uint32_t> texels(size_t(m) * m * m);
        const uint32_t* const from = reinterpret_cast<const uint32_t*>(pixels.data());
        const auto inner = [n](uint32_t i) { return i == 0 ? 0 : std::min(i - 1, n - 1); };
        for (uint32_t y = 0; y < m; ++y)
            for (uint32_t z = 0; z < m; ++z)
                for (uint32_t x = 0; x < m; ++x)
                    texels[(size_t(y) * m + z) * m + x] = from[(size_t(inner(y)) * n + inner(z)) * n + inner(x)];
        pf::gxm::Device::get().writeTexture(m_atlas[padded], 0, 0, texels.data(), m * m * 4);
    }
    else
        pf::gxm::Device::get().writeTexture(m_atlas[padded], 0, 0, pixels.data(), n * n * 4);
    static int s_logged = 0;
    if (s_logged < 8)
    {
        ++s_logged;
        // How far the table is from "no change" (texel (r, g, b) = colour (r, g, b)), 0..255 per channel.
        double dev = 0.0;
        for (uint32_t z = 0; z < n; ++z)
            for (uint32_t y = 0; y < n; ++y)
                for (uint32_t x = 0; x < n; ++x)
                {
                    const uint8_t* t = &pixels[(size_t(y) * n * n + z * n + x) * 4];
                    const float e[3] = { float(z) * 255.0f / float(n - 1), float(y) * 255.0f / float(n - 1),
                                         float(x) * 255.0f / float(n - 1) };   // BGRA bytes: b = z, g = y, r = x
                    for (int c = 0; c < 3; ++c)
                        dev += fabsf(float(t[c]) - e[c]);
                }
        const uint8_t* mid = &pixels[(size_t(n / 2) * n * n + (n / 2) * n + n / 2) * 4];
        pf::logInfo("d3d9: volume %p %ux%ux%u (format %u) -> LUT atlas %ux%u, mean distance from identity %.1f, "
                    "centre texel BGRA %u %u %u %u", static_cast<const void*>(this), w, h, d, unsigned(m_format),
                    n * n, n, dev / (double(n) * n * n * 3), mid[0], mid[1], mid[2], mid[3]);
        // The grey diagonal: input grey (i + 0.5) / n * 255 -> output R G B.
        char line[512];
        int at = 0;
        for (uint32_t i = 0; i < n && at < int(sizeof(line)) - 24; i += 2)
        {
            const uint8_t* t = &pixels[(size_t(i) * n * n + i * n + i) * 4];
            at += snprintf(line + at, sizeof(line) - at, " %u:%u/%u/%u", unsigned((i * 2 + 1) * 255 / (2 * n)),
                           t[2], t[1], t[0]);
        }
        pf::logInfo("d3d9: LUT grey diagonal (in:R/G/B)%s", line);
    }
    return m_atlas[padded];
}

HRESULT VolumeTexture::GetDevice(WinApplication* app, x86::CPU& cpu, x86::reg32* device)
{
    RC_USE(app);
    RC_USE(cpu);
    if (!device)
        return D3DERR_INVALIDCALL;
    m_device->addRef();
    *device = m_device->guest();
    return D3D_OK;
}

DWORD VolumeTexture::SetPriority(WinApplication* app, x86::CPU& cpu, DWORD priority)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(priority);
    return 0;
}

DWORD VolumeTexture::GetPriority(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return 0;
}

void VolumeTexture::PreLoad(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
}

DWORD VolumeTexture::GetType(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return D3DRTYPE_VOLUMETEXTURE;
}

DWORD VolumeTexture::SetLOD(WinApplication* app, x86::CPU& cpu, DWORD lod)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(lod);
    return 0;
}

DWORD VolumeTexture::GetLOD(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return 0;
}

DWORD VolumeTexture::GetLevelCount(WinApplication* app, x86::CPU& cpu)
{
    RC_USE(app);
    RC_USE(cpu);
    return m_levels;
}

HRESULT VolumeTexture::GetLevelDesc(WinApplication* app, x86::CPU& cpu, UINT level, D3DVOLUME_DESC* desc)
{
    RC_USE(app);
    RC_USE(cpu);
    if (level >= m_levels || !desc)
        return D3DERR_INVALIDCALL;
    desc->Format = m_format;
    desc->Type = 2;             // D3DRTYPE_VOLUME
    desc->Usage = m_usage;
    desc->Pool = m_pool;
    desc->Width = width(level);
    desc->Height = height(level);
    desc->Depth = depth(level);
    return D3D_OK;
}

// No IDirect3DVolume9 objects: Carbon never asks for one (logged if it does).
HRESULT VolumeTexture::GetVolumeLevel(WinApplication* app, x86::CPU& cpu, UINT level, x86::reg32* volume)
{
    RC_USE(app);
    RC_USE(cpu);
    pf::logError("d3d9: IDirect3DVolumeTexture9::GetVolumeLevel(%u) not supported", level);
    if (volume)
        *volume = 0;
    return D3DERR_NOTAVAILABLE;
}

HRESULT VolumeTexture::LockBox(WinApplication* app, x86::CPU& cpu, UINT level, D3DLOCKED_BOX* locked,
                               const D3DBOX* box, DWORD flags)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(flags);
    if (level >= m_levels || !locked || m_locked[level])
        return D3DERR_INVALIDCALL;
    x86::reg32 bits = levelAddress(level);
    if (box)
    {
        if (box->Left >= box->Right || box->Right > width(level) || box->Top >= box->Bottom
            || box->Bottom > height(level) || box->Front >= box->Back || box->Back > depth(level))
            return D3DERR_INVALIDCALL;
        bits += box->Front * slicePitch(level) + box->Top * rowPitch(level) + box->Left * pixelBytes(m_format);
    }
    m_locked[level] = true;
    locked->RowPitch = LONG(rowPitch(level));
    locked->SlicePitch = LONG(slicePitch(level));
    locked->pBits = bits;
    return D3D_OK;
}

HRESULT VolumeTexture::UnlockBox(WinApplication* app, x86::CPU& cpu, UINT level)
{
    RC_USE(app);
    RC_USE(cpu);
    if (level >= m_levels || !m_locked[level])
        return D3DERR_INVALIDCALL;
    m_locked[level] = false;
    m_atlasDirty[0] = m_atlasDirty[1] = true;
    return D3D_OK;
}

HRESULT VolumeTexture::AddDirtyBox(WinApplication* app, x86::CPU& cpu, const D3DBOX* box)
{
    RC_USE(app);
    RC_USE(cpu);
    RC_USE(box);
    return D3D_OK;
}

HRESULT Device::CreateVolumeTexture(WinApplication* app, x86::CPU& cpu, UINT width, UINT height, UINT depth,
                                    UINT levels, DWORD usage, DWORD format, DWORD pool, x86::reg32* texture,
                                    x86::reg32 sharedHandle)
{
    RC_USE(cpu);
    RC_USE(sharedHandle);
    if (!texture || !width || !height || !depth || !VolumeTexture::pixelBytes(format)
        || (usage & D3DUSAGE_RENDERTARGET))
    {
        pf::logError("d3d9: CreateVolumeTexture %ux%ux%u format 0x%x usage 0x%x not supported", width, height, depth,
                     format, usage);
        return D3DERR_INVALIDCALL;
    }
    const uint32_t chain = VolumeTexture::fullChain(width, height, depth);
    VolumeTexture* t = new VolumeTexture(this, width, height, depth, levels == 0 || levels > chain ? chain : levels,
                                         format, usage, pool);
    if (!t->valid())
    {
        pf::logError("d3d9: out of guest memory for volume %ux%ux%u", width, height, depth);
        delete t;
        return D3DERR_OUTOFVIDEOMEMORY;
    }
    D3D_LOG_ONCE("d3d9: volume textures kept in guest memory, sampled as 2D LUT atlases (first %ux%ux%u, %u levels, "
                 "format %u)", width, height, depth, t->levels(), format);
    *texture = publish(app, t);
    return D3D_OK;
}

}}

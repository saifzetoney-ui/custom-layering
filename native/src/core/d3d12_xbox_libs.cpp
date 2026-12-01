// XboxBvhBuilder.dll and xg_xs.dll host imports. Port of those sections of
// src/d3d12x.rs. Both libraries ship with the title and never load here.
#include "core/d3d12_device.h"
#include "core/text.h"

namespace xc::d3d12x {

namespace {

constexpr const char* kBvhLibrary = "XboxBvhBuilder.dll";
constexpr const char* kXgLibrary = "xg_xs.dll";

// ---- XboxBvhBuilder ------------------------------------------------------------

// The caller allocates 0x18 bytes (site 0x142479430) and passes them as `this`.
struct XboxBvhBuilder {
    void* device;
    bool morton_64bit;
    bool flag;
};
static_assert(sizeof(XboxBvhBuilder) <= 0x18);

// XboxBvhBuilder::XboxBvhBuilder(ID3D12Device11*, bool)
XboxBvhBuilder* __stdcall bvh_ctor(XboxBvhBuilder* self, void* device, bool flag) {
    if (self) *self = {device, false, flag};
    return self;
}

// XboxBvhBuilder::~XboxBvhBuilder()
void __stdcall bvh_dtor(XboxBvhBuilder* self) {
    if (self) self->device = nullptr;
}

// XboxBvhBuilder::Set64BitMortonCodes(bool)
void __stdcall bvh_set_64bit_morton(XboxBvhBuilder* self, bool enabled) {
    if (self) self->morton_64bit = enabled;
}

// XboxBvhBuilder::GetRaytracingAccelerationStructurePrebuildInfo(inputs,
// D3D12XBOX_XDXR_STREAM_DESC*, info): forwarded to ID3D12Device5.
void __stdcall bvh_prebuild_info(XboxBvhBuilder* self, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS* inputs,
                                 const void*, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO* out) {
    if (!self || !inputs || !out || !self->device) return;
    ComPtr<ID3D12Device5> device5;
    if (FAILED(device(self->device).pc->QueryInterface(IID_PPV_ARGS(&device5)))) return;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
    device5->GetRaytracingAccelerationStructurePrebuildInfo(inputs, &info);
    *out = info;
}

// ---- xg_xs.dll -------------------------------------------------------------------

// HRESULT XGSuggestSwizzleMode(const XG_RESOURCE_DESC*, UINT flags, UINT* mode)
// (sites 0x140c4b3ce, 0x144eccca2). Writes 0x100, the linear/standard mode the
// title falls back to at 0x144eccb6a, since PC resource creation maps Xbox
// layouts to UNKNOWN.
HRESULT __stdcall xg_suggest_swizzle_mode(const void* desc, UINT, UINT* mode) {
    if (!desc || !mode) return E_POINTER;
    *mode = 0x100;
    return S_OK;
}

// XG_TEXTURE{1,2,3}D_DESC header (0x40 bytes, built at 0x144ecc7f0 and 0x144ecc9b0).
struct XgTexDesc {
    std::uint32_t dimension, width, height;
    std::uint16_t depth_or_array, mip_levels;
    std::uint32_t format;
};

struct XgMipLayout {
    std::uint64_t size_bytes, slice_2d_bytes, offset_bytes;
    std::uint32_t pitch_pixels, pitch_bytes, rows, row_bytes;
};

struct XgComputer {
    XgTexDesc desc;
    std::uint64_t total_size, base_alignment;
    std::vector<XgMipLayout> mips;
};

// Linear layout with 256-byte row pitch, 256-byte mip alignment and a 64 KiB
// total alignment.
XgComputer compute_xg_layout(const XgTexDesc& desc) {
    const auto [block_dim, block_bytes] = dxgi_format_block(desc.format);
    const std::size_t mip_count = std::clamp<std::uint16_t>(desc.mip_levels, 1, 15);
    const std::uint64_t slices = desc.dimension == 4 ? 1 : std::max<std::uint16_t>(desc.depth_or_array, 1);
    XgComputer computer{desc, 0, 65536, {}};
    std::uint64_t offset = 0;
    for (std::size_t m = 0; m < mip_count; ++m) {
        const std::uint32_t w = std::max(desc.width >> m, 1u), h = std::max(desc.height >> m, 1u);
        const std::uint64_t d = desc.dimension == 4 ? std::max<std::uint32_t>(desc.depth_or_array >> m, 1) : 1;
        const std::uint32_t bw = (w + block_dim - 1) / block_dim, bh = (h + block_dim - 1) / block_dim;
        const std::uint32_t row_bytes = bw * block_bytes;
        const std::uint32_t pitch_bytes = (row_bytes + 255) & ~255u;
        const std::uint32_t pitch_pixels = (pitch_bytes / block_bytes) * block_dim;
        const std::uint64_t slice_2d = std::uint64_t{pitch_bytes} * bh;
        const std::uint64_t mip_size = (slice_2d * d * slices + 255) & ~255ull;
        computer.mips.push_back({mip_size, slice_2d, offset, pitch_pixels, pitch_bytes,
                                 bh * static_cast<std::uint32_t>(d), row_bytes});
        offset += mip_size;
    }
    computer.total_size = (std::max<std::uint64_t>(offset, 4096) + 65535) & ~65535ull;
    return computer;
}

// Slot 2 (+0x10), GetResourceLayout(XG_RESOURCE_LAYOUT*) (sites 0x140979c9f,
// 0x145121a84). The struct is 0x1b38 bytes: a 0x18 header and 4 planes of
// 0x6c8 (a 0x38 header and 15 mips of 0x70).
HRESULT __stdcall xg_get_resource_layout(void* self, std::uint8_t* out) {
    if (!out) return E_POINTER;
    std::memset(out, 0, 0x1b38);
    const auto& computer = com::Object<XgComputer>::get(self).value;
    const auto put64 = [](std::uint8_t* at, std::uint64_t v) { std::memcpy(at, &v, 8); };
    const auto put32 = [](std::uint8_t* at, std::uint32_t v) { std::memcpy(at, &v, 4); };
    put64(out, computer.total_size);
    put64(out + 0x08, computer.base_alignment);
    put32(out + 0x10, static_cast<std::uint32_t>(computer.mips.size()));
    put32(out + 0x14, 1);                   // planes
    put64(out + 0x18, computer.total_size);  // plane[0].SizeBytes
    for (std::size_t i = 0; i < computer.mips.size(); ++i) {
        std::uint8_t* m = out + 0x50 + i * 0x70;
        const auto& mip = computer.mips[i];
        put64(m, mip.size_bytes);
        put64(m + 0x08, mip.slice_2d_bytes);
        put64(m + 0x10, mip.offset_bytes);
        put32(m + 0x18, mip.pitch_pixels);
        put32(m + 0x1c, mip.pitch_bytes);
    }
    return S_OK;
}

// Slot 5 (+0x28), address check at site 0x140979dad.
std::uint8_t __stdcall xg_validate_address(void*, const void* address, const void*) { return address != nullptr; }

// Slot 7 (+0x38), GetResourceSizeBytes() (site 0x140979d97).
std::uint64_t __stdcall xg_get_resource_size_bytes(void* self) {
    return com::Object<XgComputer>::get(self).value.total_size;
}

// Slot 8 (+0x40), CopyIntoSubresource (site 0x1416f71fb).
HRESULT __stdcall xg_copy_into_subresource(void* self, std::uint8_t* dest, UINT, UINT subresource, const std::uint8_t* src,
                                           UINT src_row_pitch, UINT) {
    if (!dest || !src) return E_POINTER;
    const auto& computer = com::Object<XgComputer>::get(self).value;
    const std::size_t mip_count = std::max<std::size_t>(computer.mips.size(), 1);
    const auto& mip = computer.mips[subresource % mip_count];
    const std::uint64_t slice_offset = std::uint64_t{subresource / mip_count} * mip.slice_2d_bytes;
    const std::size_t copy_bytes = std::min(mip.row_bytes, src_row_pitch);
    if (copy_bytes == 0) return S_OK;
    std::uint8_t* dst = dest + mip.offset_bytes + slice_offset;
    for (std::size_t row = 0; row < mip.rows; ++row)
        std::memcpy(dst + row * mip.pitch_bytes, src + row * src_row_pitch, copy_bytes);
    return S_OK;
}

// Slot 10 (+0x50), GetResourceTiling (site 0x140344283). The caller at
// 0x1403442af asserts (NumStandardMips + (NumPackedMips > 0)) < 7.
void __stdcall xg_get_resource_tiling(void* self, UINT* num_tiles, std::uint8_t* packed_mip_desc, UINT* tile_shape,
                                      UINT* num_subresource_tilings, UINT first_subresource,
                                      std::uint8_t* subresource_tilings) {
    const auto& computer = com::Object<XgComputer>::get(self).value;
    const auto [block_dim, block_bytes] = dxgi_format_block(computer.desc.format);
    std::uint32_t tile_w = 64, tile_h = 64;
    switch (block_bytes) {
        case 1: tile_w = 256, tile_h = 256; break;
        case 2: tile_w = 256, tile_h = 128; break;
        case 4: tile_w = 128, tile_h = 128; break;
        case 8: tile_w = 128, tile_h = 64; break;
    }
    const std::uint32_t tile_px_w = tile_w * block_dim, tile_px_h = tile_h * block_dim;
    struct Tiling {
        std::uint32_t width;
        std::uint16_t height, depth;
        std::uint32_t start;
    };
    std::vector<Tiling> tilings;
    std::uint32_t std_tiles_per_slice = 0;
    for (std::size_t m = 0; m < std::min<std::size_t>(computer.mips.size(), 5); ++m) {
        const std::uint32_t mw = std::max(computer.desc.width >> m, 1u), mh = std::max(computer.desc.height >> m, 1u);
        if (mw < tile_px_w || mh < tile_px_h) break;
        const std::uint32_t wt = (mw + tile_px_w - 1) / tile_px_w, ht = (mh + tile_px_h - 1) / tile_px_h;
        tilings.push_back({wt, static_cast<std::uint16_t>(ht), 1, std_tiles_per_slice});
        std_tiles_per_slice += wt * ht;
    }
    const std::size_t std_mips = tilings.size();
    const std::size_t packed_mips = computer.mips.size() - std_mips;
    const std::uint32_t packed_tiles = packed_mips > 0 ? 1 : 0;
    const std::uint32_t slices = std::max<std::uint16_t>(computer.desc.depth_or_array, 1);
    if (num_tiles) *num_tiles = slices * (std_tiles_per_slice + packed_tiles);
    if (packed_mip_desc) {
        packed_mip_desc[0] = static_cast<std::uint8_t>(std_mips);
        packed_mip_desc[1] = static_cast<std::uint8_t>(packed_mips);
        std::memcpy(packed_mip_desc + 4, &packed_tiles, 4);
        std::memcpy(packed_mip_desc + 8, &std_tiles_per_slice, 4);
    }
    if (tile_shape) {
        tile_shape[0] = tile_px_w;
        tile_shape[1] = tile_px_h;
        tile_shape[2] = 1;
    }
    if (num_subresource_tilings) {
        const std::size_t cap = *num_subresource_tilings, start = first_subresource;
        const std::size_t available = std::min(start < tilings.size() ? tilings.size() - start : 0, cap);
        *num_subresource_tilings = static_cast<UINT>(available);
        if (subresource_tilings)
            for (std::size_t i = 0; i < available; ++i) {
                const Tiling& t = tilings[start + i];
                std::uint8_t* entry = subresource_tilings + i * 12;
                std::memcpy(entry, &t.width, 4);
                std::memcpy(entry + 4, &t.height, 2);
                std::memcpy(entry + 6, &t.depth, 2);
                std::memcpy(entry + 8, &t.start, 4);
            }
    }
}

// Not IUnknown: slot 0 is AddRef and slot 1 Release (sites 0x14034428d,
// 0x1416f7233, 0x145121a8f).
const std::uintptr_t* xg_computer_vtable() {
    static const std::uintptr_t* table = com::vtable<XgComputer>(
        "XGTextureAddressComputer", 16,
        {{0, com::fn(&com::add_ref<XgComputer>)}, {1, com::fn(&com::release<XgComputer>)},
         {2, com::fn(&xg_get_resource_layout)}, {5, com::fn(&xg_validate_address)},
         {7, com::fn(&xg_get_resource_size_bytes)}, {8, com::fn(&xg_copy_into_subresource)},
         {10, com::fn(&xg_get_resource_tiling)}});
    return table;
}

// HRESULT XGCreateTextureComputer(const XG_TEXTURE_DESC*, XGTextureAddressComputer**)
// (sites 0x140344235, 0x140979c75, 0x1416f7141, 0x145121a5e).
HRESULT __stdcall xg_create_texture_computer(const std::uint8_t* desc, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!desc) return E_POINTER;
    XgTexDesc parsed;
    parsed.dimension = read32(desc);
    parsed.width = static_cast<std::uint32_t>(std::max<std::uint64_t>(read64(desc + 0x10), 1));
    parsed.height = std::max(read32(desc + 0x18), 1u);
    parsed.depth_or_array = std::max<std::uint16_t>(read16(desc + 0x1c), 1);
    parsed.mip_levels = std::max<std::uint16_t>(read16(desc + 0x1e), 1);
    parsed.format = read32(desc + 0x20);
    *out = com::Object<XgComputer>::create(xg_computer_vtable(), compute_xg_layout(parsed));
    return S_OK;
}

}  // namespace

std::vector<HostImport> xbox_library_imports() {
    return {
        {kBvhLibrary, "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z", com::fn(&bvh_ctor)},
        {kBvhLibrary, "??1XboxBvhBuilder@@QEAA@XZ", com::fn(&bvh_dtor)},
        {kBvhLibrary, "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z", com::fn(&bvh_set_64bit_morton)},
        {kBvhLibrary,
         "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_"
         "STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z",
         com::fn(&bvh_prebuild_info)},
        {kXgLibrary, "XGSuggestSwizzleMode", com::fn(&xg_suggest_swizzle_mode)},
        {kXgLibrary, "XGCreateTextureComputer", com::fn(&xg_create_texture_computer)},
    };
}

}  // namespace xc::d3d12x

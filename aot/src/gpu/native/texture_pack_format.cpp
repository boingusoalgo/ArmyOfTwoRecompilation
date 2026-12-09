// texture_pack_format.cpp - Fingerprints and DDS files of texture packs (see
// texture_pack.h). No runtime state: tools/texture_pack_test.cpp builds it.
#include "texture_pack.h"

#include <algorithm>
#include <cstring>

#include <rex/hash.h>

namespace xenos = rex::graphics::xenos;

namespace ao2::gpu::texture_pack
{
  namespace
  {
    constexpr uint32_t kMagic = 0x20534444; // "DDS "
    constexpr uint32_t kReferenceMax = 128;  // texels on the longer side of the fingerprinted level

    // DDS_HEADER flags and DDS_PIXELFORMAT flags.
    constexpr uint32_t kCaps = 0x1, kHeight = 0x2, kWidth = 0x4, kPitch = 0x8, kPixelFormat = 0x1000,
                       kMipMapCount = 0x20000, kLinearSize = 0x80000;
    constexpr uint32_t kPfAlphaPixels = 0x1, kPfAlpha = 0x2, kPfFourCC = 0x4, kPfRgb = 0x40, kPfLuminance = 0x20000;
    constexpr uint32_t kCapsComplex = 0x8, kCapsTexture = 0x1000, kCapsMipMap = 0x400000;
    constexpr uint32_t kCaps2Cubemap = 0x200, kCaps2Volume = 0x200000;

    constexpr uint32_t FourCC(char a, char b, char c, char d)
    {
      return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) |
             (uint32_t(uint8_t(d)) << 24);
    }

    struct PixelFormat
    {
      uint32_t size, flags, fourcc, bits, r, g, b, a;
    };
    struct Header
    {
      uint32_t size, flags, height, width, pitch_or_linear_size, depth, mip_count, reserved1[11];
      PixelFormat pf;
      uint32_t caps, caps2, caps3, caps4, reserved2;
    };
    struct HeaderDx10
    {
      uint32_t format, dimension, misc, array_size, misc2;
    };
    static_assert(sizeof(Header) == 124 && sizeof(HeaderDx10) == 20);

    // SRGB and TYPELESS spellings of a format: the same bits. The game does its
    // own gamma, so an sRGB file is read as UNORM.
    DXGI_FORMAT Canonical(DXGI_FORMAT f)
    {
      switch (f)
      {
      case DXGI_FORMAT_BC1_TYPELESS:
      case DXGI_FORMAT_BC1_UNORM_SRGB:
        return DXGI_FORMAT_BC1_UNORM;
      case DXGI_FORMAT_BC2_TYPELESS:
      case DXGI_FORMAT_BC2_UNORM_SRGB:
        return DXGI_FORMAT_BC2_UNORM;
      case DXGI_FORMAT_BC3_TYPELESS:
      case DXGI_FORMAT_BC3_UNORM_SRGB:
        return DXGI_FORMAT_BC3_UNORM;
      case DXGI_FORMAT_BC4_TYPELESS:
        return DXGI_FORMAT_BC4_UNORM;
      case DXGI_FORMAT_BC5_TYPELESS:
        return DXGI_FORMAT_BC5_UNORM;
      case DXGI_FORMAT_BC7_TYPELESS:
      case DXGI_FORMAT_BC7_UNORM_SRGB:
        return DXGI_FORMAT_BC7_UNORM;
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_B8G8R8X8_TYPELESS:
      case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8X8_UNORM;
      case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
      case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UNORM;
      default:
        return f;
      }
    }

    void Put(std::vector<uint8_t> &out, const void *p, size_t n)
    {
      const uint8_t *b = static_cast<const uint8_t *>(p);
      out.insert(out.end(), b, b + n);
    }

    // Box-filtered mips of an 8-bit four-channel image (straight alpha, as the
    // other replaced textures: colour weighted by alpha).
    void AddMips(DdsImage &img)
    {
      uint32_t count = 1;
      for (uint32_t w = img.width, h = img.height; w > 1 || h > 1; w = std::max(w / 2, 1u), h = std::max(h / 2, 1u))
      {
        ++count;
      }
      std::vector<uint8_t> top = std::move(img.data);
      if (!LayOut(img, count))
      {
        img.data = std::move(top);
        LayOut(img, 1);
        return;
      }
      std::memcpy(img.data.data(), top.data(), top.size());
      // Which byte is alpha: last for RGBA8 and BGRA8.
      for (uint32_t level = 1; level < count; ++level)
      {
        const DdsLevel &s = img.levels[level - 1];
        const DdsLevel &d = img.levels[level];
        const uint8_t *src = img.data.data() + s.offset;
        uint8_t *dst = img.data.data() + d.offset;
        for (uint32_t y = 0; y < d.height; ++y)
        {
          for (uint32_t x = 0; x < d.width; ++x)
          {
            float acc[4] = {};
            for (uint32_t k = 0; k < 4; ++k)
            {
              uint32_t sx = std::min(x * 2 + k % 2, s.width - 1), sy = std::min(y * 2 + k / 2, s.height - 1);
              const uint8_t *p = src + size_t(sy) * s.row_bytes + size_t(sx) * 4;
              float a = p[3] / 255.0f;
              acc[0] += p[0] * a;
              acc[1] += p[1] * a;
              acc[2] += p[2] * a;
              acc[3] += a;
            }
            uint8_t *o = dst + size_t(y) * d.row_bytes + size_t(x) * 4;
            for (uint32_t c = 0; c < 3; ++c)
            {
              o[c] = acc[3] > 0.0f ? uint8_t(std::min(acc[c] / acc[3], 255.0f) + 0.5f) : 0;
            }
            o[3] = uint8_t(acc[3] / 4.0f * 255.0f + 0.5f);
          }
        }
      }
    }
  } // namespace

  bool FormatLayout(DXGI_FORMAT format, uint32_t &block, uint32_t &block_bytes)
  {
    block = 1;
    switch (format)
    {
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
      block = 4;
      block_bytes = 8;
      return true;
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC7_UNORM:
      block = 4;
      block_bytes = 16;
      return true;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
      block_bytes = 4;
      return true;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
      block_bytes = 2;
      return true;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
      block_bytes = 1;
      return true;
    default:
      return false;
    }
  }

  bool LayOut(DdsImage &img, uint32_t level_count)
  {
    uint32_t block = 1, block_bytes = 0;
    if (!FormatLayout(img.format, block, block_bytes) || !img.width || !img.height || img.width > 16384 ||
        img.height > 16384 || !level_count || level_count > 15)
    {
      return false;
    }
    img.levels.resize(level_count);
    size_t offset = 0;
    for (uint32_t i = 0; i < level_count; ++i)
    {
      DdsLevel &l = img.levels[i];
      l.width = std::max(img.width >> i, 1u);
      l.height = std::max(img.height >> i, 1u);
      l.row_bytes = (l.width + block - 1) / block * block_bytes;
      l.rows = (l.height + block - 1) / block;
      l.offset = offset;
      offset += size_t(l.row_bytes) * l.rows;
    }
    img.data.assign(offset, 0);
    return true;
  }

  bool ParseDds(const uint8_t *file, size_t size, DdsImage &out, std::string *error)
  {
    auto fail = [&](const char *why) {
      if (error)
        *error = why;
      return false;
    };
    if (size < 4 + sizeof(Header))
      return fail("too small for a DDS file");
    uint32_t magic;
    std::memcpy(&magic, file, 4);
    if (magic != kMagic)
      return fail("not a DDS file");
    Header h;
    std::memcpy(&h, file + 4, sizeof(h));
    if (h.size != sizeof(Header) || h.pf.size != sizeof(PixelFormat))
      return fail("bad DDS header");
    if (h.caps2 & (kCaps2Cubemap | kCaps2Volume))
      return fail("cube maps and volume textures are not supported");
    size_t data_offset = 4 + sizeof(Header);
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    // Legacy uncompressed layouts that are turned into a DXGI one on load.
    enum class Expand
    {
      kNone,
      kOpaque32, // 32-bit without alpha: alpha byte set to 255
      kBgr24,    // 24-bit B,G,R -> BGRA8
      kRgb24,    // 24-bit R,G,B -> RGBA8
    } expand = Expand::kNone;
    const PixelFormat &pf = h.pf;
    if (pf.flags & kPfFourCC)
    {
      switch (pf.fourcc)
      {
      case FourCC('D', 'X', 'T', '1'):
        format = DXGI_FORMAT_BC1_UNORM;
        break;
      case FourCC('D', 'X', 'T', '2'):
      case FourCC('D', 'X', 'T', '3'):
        format = DXGI_FORMAT_BC2_UNORM;
        break;
      case FourCC('D', 'X', 'T', '4'):
      case FourCC('D', 'X', 'T', '5'):
        format = DXGI_FORMAT_BC3_UNORM;
        break;
      case FourCC('A', 'T', 'I', '1'):
      case FourCC('B', 'C', '4', 'U'):
        format = DXGI_FORMAT_BC4_UNORM;
        break;
      case FourCC('B', 'C', '4', 'S'):
        format = DXGI_FORMAT_BC4_SNORM;
        break;
      case FourCC('A', 'T', 'I', '2'):
      case FourCC('B', 'C', '5', 'U'):
        format = DXGI_FORMAT_BC5_UNORM;
        break;
      case FourCC('B', 'C', '5', 'S'):
        format = DXGI_FORMAT_BC5_SNORM;
        break;
      case FourCC('D', 'X', '1', '0'):
      {
        if (size < data_offset + sizeof(HeaderDx10))
          return fail("truncated DX10 header");
        HeaderDx10 x;
        std::memcpy(&x, file + data_offset, sizeof(x));
        data_offset += sizeof(x);
        if (x.dimension != 3 /* D3D10_RESOURCE_DIMENSION_TEXTURE2D */ || x.array_size > 1 || (x.misc & 0x4))
          return fail("only plain 2D textures are supported (no arrays or cube maps)");
        format = Canonical(DXGI_FORMAT(x.format));
        break;
      }
      default:
        return fail("unsupported compressed format (use BC1, BC2, BC3, BC4, BC5 or BC7)");
      }
    }
    else if (pf.flags & kPfRgb)
    {
      bool alpha = (pf.flags & kPfAlphaPixels) && pf.a;
      if (pf.bits == 32 && pf.r == 0xFF && pf.g == 0xFF00 && pf.b == 0xFF0000)
      {
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
        expand = alpha ? Expand::kNone : Expand::kOpaque32;
      }
      else if (pf.bits == 32 && pf.r == 0xFF0000 && pf.g == 0xFF00 && pf.b == 0xFF)
      {
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        expand = alpha ? Expand::kNone : Expand::kOpaque32;
      }
      else if (pf.bits == 24 && pf.r == 0xFF0000 && pf.g == 0xFF00 && pf.b == 0xFF)
      {
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
        expand = Expand::kBgr24;
      }
      else if (pf.bits == 24 && pf.r == 0xFF && pf.g == 0xFF00 && pf.b == 0xFF0000)
      {
        format = DXGI_FORMAT_R8G8B8A8_UNORM;
        expand = Expand::kRgb24;
      }
      else if (pf.bits == 16 && pf.r == 0xF800 && pf.g == 0x7E0 && pf.b == 0x1F)
      {
        format = DXGI_FORMAT_B5G6R5_UNORM;
      }
      else if (pf.bits == 16 && pf.r == 0x7C00 && pf.g == 0x3E0 && pf.b == 0x1F && alpha && pf.a == 0x8000)
      {
        format = DXGI_FORMAT_B5G5R5A1_UNORM;
      }
      else if (pf.bits == 16 && pf.r == 0xF00 && pf.g == 0xF0 && pf.b == 0xF && alpha && pf.a == 0xF000)
      {
        format = DXGI_FORMAT_B4G4R4A4_UNORM;
      }
      else
      {
        return fail("unsupported uncompressed layout (use RGBA8, BGRA8, BC1-BC5 or BC7)");
      }
    }
    else if ((pf.flags & kPfLuminance) && pf.bits == 8)
    {
      format = DXGI_FORMAT_R8_UNORM;
    }
    else if ((pf.flags & kPfLuminance) && pf.bits == 16 && pf.r == 0xFF && pf.a == 0xFF00)
    {
      format = DXGI_FORMAT_R8G8_UNORM;
    }
    else if ((pf.flags & kPfAlpha) && pf.bits == 8)
    {
      format = DXGI_FORMAT_R8_UNORM;
    }
    else
    {
      return fail("unsupported pixel format");
    }

    uint32_t levels = (h.flags & kMipMapCount) && h.mip_count ? h.mip_count : 1;
    out = {};
    out.format = format;
    out.width = h.width;
    out.height = h.height;
    // Mips past 1x1 (some tools write a fixed count) are dropped.
    uint32_t full = 1;
    for (uint32_t w = h.width, hh = h.height; w > 1 || hh > 1; w = std::max(w / 2, 1u), hh = std::max(hh / 2, 1u))
    {
      ++full;
    }
    levels = std::min(levels, full);
    if (!LayOut(out, levels))
      return fail("unsupported size or format");

    const uint8_t *src = file + data_offset;
    size_t available = size - data_offset;
    if (expand == Expand::kBgr24 || expand == Expand::kRgb24)
    {
      size_t need = 0;
      for (const DdsLevel &l : out.levels)
        need += size_t(l.width) * 3 * l.height;
      if (available < need)
        return fail("file is shorter than its header says");
      for (const DdsLevel &l : out.levels)
      {
        uint8_t *dst = out.data.data() + l.offset;
        for (size_t i = 0, n = size_t(l.width) * l.height; i < n; ++i)
        {
          dst[i * 4 + 0] = src[i * 3 + 0];
          dst[i * 4 + 1] = src[i * 3 + 1];
          dst[i * 4 + 2] = src[i * 3 + 2];
          dst[i * 4 + 3] = 255;
        }
        src += size_t(l.width) * 3 * l.height;
      }
    }
    else
    {
      if (available < out.data.size())
        return fail("file is shorter than its header says");
      std::memcpy(out.data.data(), src, out.data.size());
      if (expand == Expand::kOpaque32)
      {
        for (size_t i = 3; i < out.data.size(); i += 4)
          out.data[i] = 255;
      }
    }
    if (levels == 1 && full > 1 &&
        (out.format == DXGI_FORMAT_R8G8B8A8_UNORM || out.format == DXGI_FORMAT_B8G8R8A8_UNORM))
    {
      AddMips(out);
    }
    return true;
  }

  std::vector<uint8_t> SerializeDds(const DdsImage &img)
  {
    std::vector<uint8_t> out;
    uint32_t block = 1, block_bytes = 0;
    if (!FormatLayout(img.format, block, block_bytes) || img.levels.empty())
    {
      return out;
    }
    Header h = {};
    h.size = sizeof(Header);
    h.flags = kCaps | kHeight | kWidth | kPixelFormat | kMipMapCount;
    h.height = img.height;
    h.width = img.width;
    if (block > 1)
    {
      h.flags |= kLinearSize;
      h.pitch_or_linear_size = img.levels[0].row_bytes * img.levels[0].rows;
    }
    else
    {
      h.flags |= kPitch;
      h.pitch_or_linear_size = img.levels[0].row_bytes;
    }
    h.mip_count = uint32_t(img.levels.size());
    h.pf.size = sizeof(PixelFormat);
    h.caps = kCapsTexture | (img.levels.size() > 1 ? kCapsComplex | kCapsMipMap : 0);
    bool dx10 = false;
    switch (img.format)
    {
    case DXGI_FORMAT_BC1_UNORM:
      h.pf.flags = kPfFourCC;
      h.pf.fourcc = FourCC('D', 'X', 'T', '1');
      break;
    case DXGI_FORMAT_BC2_UNORM:
      h.pf.flags = kPfFourCC;
      h.pf.fourcc = FourCC('D', 'X', 'T', '3');
      break;
    case DXGI_FORMAT_BC3_UNORM:
      h.pf.flags = kPfFourCC;
      h.pf.fourcc = FourCC('D', 'X', 'T', '5');
      break;
    case DXGI_FORMAT_BC4_UNORM:
      h.pf.flags = kPfFourCC;
      h.pf.fourcc = FourCC('A', 'T', 'I', '1');
      break;
    case DXGI_FORMAT_BC5_UNORM:
      h.pf.flags = kPfFourCC;
      h.pf.fourcc = FourCC('A', 'T', 'I', '2');
      break;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
      h.pf.flags = kPfRgb | kPfAlphaPixels;
      h.pf.bits = 32;
      h.pf.r = 0xFF;
      h.pf.g = 0xFF00;
      h.pf.b = 0xFF0000;
      h.pf.a = 0xFF000000;
      break;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
      h.pf.flags = kPfRgb | kPfAlphaPixels;
      h.pf.bits = 32;
      h.pf.r = 0xFF0000;
      h.pf.g = 0xFF00;
      h.pf.b = 0xFF;
      h.pf.a = 0xFF000000;
      break;
    default:
      dx10 = true;
      h.pf.flags = kPfFourCC;
      h.pf.fourcc = FourCC('D', 'X', '1', '0');
      break;
    }
    out.reserve(4 + sizeof(Header) + sizeof(HeaderDx10) + img.data.size());
    Put(out, &kMagic, 4);
    Put(out, &h, sizeof(h));
    if (dx10)
    {
      HeaderDx10 x = {uint32_t(img.format), 3, 0, 1, 0};
      Put(out, &x, sizeof(x));
    }
    Put(out, img.data.data(), img.data.size());
    return out;
  }

  bool Eligible(const GuestTextureDesc &desc)
  {
    if (desc.dimension != xenos::DataDimension::k2DOrStacked || desc.depth_or_array_size != 1)
    {
      return false;
    }
    if (HostLevelWidth(desc, 0) < 8 || HostLevelHeight(desc, 0) < 8)
    {
      return false;
    }
    const HostTextureFormat &host = GetHostTextureFormat(desc.format);
    if (host.conversion == TextureConversion::kUnsupported)
    {
      return false;
    }
    switch (host.unorm)
    {
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
      return true;
    default:
      return false;
    }
  }

  uint32_t ReferenceLevel(const GuestTextureDesc &desc)
  {
    uint32_t last = desc.max_level - desc.min_level;
    for (uint32_t level = 0; level < last; ++level)
    {
      if (std::max(HostLevelWidth(desc, level), HostLevelHeight(desc, level)) <= kReferenceMax)
      {
        return level;
      }
    }
    return last;
  }

  namespace
  {
    bool ConvertLevel(const GuestTextureDesc &desc, uint32_t host_level, const uint8_t *base_data,
                      const uint8_t *mip_data, const DdsLevel &l, uint8_t *dst)
    {
      return ConvertGuestSubresource(desc, host_level, 0, base_data, mip_data, dst, l.row_bytes,
                                     l.row_bytes * l.rows, l.rows, l.row_bytes);
    }
  } // namespace

  uint64_t FingerprintFromData(const GuestTextureDesc &desc, const uint8_t *base_data, const uint8_t *mip_data)
  {
    const HostTextureFormat &host = GetHostTextureFormat(desc.format);
    uint32_t level = ReferenceLevel(desc);
    // The level alone, laid out as in a dump.
    DdsImage img;
    img.format = host.unorm;
    img.width = HostLevelWidth(desc, level);
    img.height = HostLevelHeight(desc, level);
    if (!LayOut(img, 1) || !ConvertLevel(desc, level, base_data, mip_data, img.levels[0], img.data.data()))
    {
      return 0;
    }
    struct
    {
      uint32_t version, format, width, height;
    } key = {1, uint32_t(desc.format), img.width, img.height};
    uint64_t h = XXH3_64bits(&key, sizeof(key));
    h = XXH3_64bits_withSeed(img.data.data(), img.data.size(), h);
    return h ? h : 1;
  }

  bool ConvertAllLevels(const GuestTextureDesc &desc, const uint8_t *base_data, const uint8_t *mip_data,
                        DdsImage &out)
  {
    const HostTextureFormat &host = GetHostTextureFormat(desc.format);
    out = {};
    out.format = host.unorm;
    out.width = HostLevelWidth(desc, 0);
    out.height = HostLevelHeight(desc, 0);
    if (!LayOut(out, desc.max_level - desc.min_level + 1))
    {
      return false;
    }
    for (uint32_t level = 0; level < out.levels.size(); ++level)
    {
      const DdsLevel &l = out.levels[level];
      if (!ConvertLevel(desc, level, base_data, mip_data, l, out.data.data() + l.offset))
      {
        return false;
      }
    }
    return true;
  }

  HostTextureFormat ReplacementFormat(DXGI_FORMAT file_format, const HostTextureFormat &original)
  {
    HostTextureFormat f;
    f.conversion = TextureConversion::kCopy;
    f.swizzle = original.swizzle;
    uint32_t block = 1, block_bytes = 0;
    FormatLayout(file_format, block, block_bytes);
    f.host_block = uint8_t(block);
    f.host_block_bytes = uint8_t(block_bytes);
    auto set = [&](DXGI_FORMAT resource, DXGI_FORMAT unorm, DXGI_FORMAT snorm) {
      f.resource = resource;
      f.unorm = unorm;
      f.snorm = snorm;
    };
    switch (file_format)
    {
    case DXGI_FORMAT_BC1_UNORM:
      set(DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_UNKNOWN);
      break;
    case DXGI_FORMAT_BC2_UNORM:
      set(DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_UNKNOWN);
      break;
    case DXGI_FORMAT_BC3_UNORM:
      set(DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_UNKNOWN);
      break;
    case DXGI_FORMAT_BC7_UNORM:
      set(DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_UNKNOWN);
      break;
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
      set(DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM);
      break;
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
      set(DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_SNORM);
      break;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
      set(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_SNORM);
      break;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
      set(DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_UNKNOWN);
      break;
    case DXGI_FORMAT_B8G8R8X8_UNORM:
      set(DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_UNKNOWN);
      break;
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_SNORM:
      set(DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_SNORM);
      break;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_SNORM:
      set(DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_SNORM);
      break;
    default: // B5G6R5, B5G5R5A1, B4G4R4A4: no typeless or signed sibling
      set(file_format, file_format, DXGI_FORMAT_UNKNOWN);
      break;
    }
    return f;
  }

  std::string FingerprintName(uint64_t fingerprint)
  {
    static const char kHex[] = "0123456789abcdef";
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i, fingerprint >>= 4)
    {
      s[size_t(i)] = kHex[fingerprint & 15];
    }
    return s;
  }

  uint64_t ParseFingerprintName(const std::string &stem)
  {
    if (stem.size() < 16)
    {
      return 0;
    }
    if (stem.size() > 16 && std::strchr("_-. ", stem[16]) == nullptr)
    {
      return 0;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < 16; ++i)
    {
      char c = stem[i];
      uint32_t d;
      if (c >= '0' && c <= '9')
        d = uint32_t(c - '0');
      else if (c >= 'a' && c <= 'f')
        d = uint32_t(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        d = uint32_t(c - 'A' + 10);
      else
        return 0;
      v = (v << 4) | d;
    }
    return v;
  }
} // namespace ao2::gpu::texture_pack

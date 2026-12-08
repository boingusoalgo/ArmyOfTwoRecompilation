// texture_pack_test.cpp - Checks texture pack fingerprints and DDS files
// (src/gpu/native/texture_pack_format.cpp).
//
// 1. The same picture stored linear and tiled has the same fingerprint, and a
//    changed texel changes it.
// 2. A dump (all levels, every eligible format) written as DDS and read back
//    gives the same format, size and bytes.
// 3. Legacy DDS layouts: 24-bit and alpha-less 32-bit files come back opaque,
//    a single-level RGBA8 file gets its mips.
// 4. Fingerprint file names.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/util.h>

#include "../src/gpu/native/texture_loader.h"
#include "../src/gpu/native/texture_pack.h"

namespace xenos = rex::graphics::xenos;
namespace pack = ao2::gpu::texture_pack;
using ao2::gpu::GuestTextureDesc;

namespace
{
  std::mt19937 g_rng(4242);
  uint32_t g_failures = 0;

  void Check(bool ok, const char *what)
  {
    if (!ok)
    {
      std::printf("FAILED: %s\n", what);
      ++g_failures;
    }
  }

  struct Texture
  {
    GuestTextureDesc desc;
    std::vector<uint8_t> base, mips;
  };

  bool MakeTexture(xenos::TextureFormat format, uint32_t w, uint32_t h, bool tiled, uint32_t max_level, Texture &out)
  {
    xenos::xe_gpu_texture_fetch_t f = {};
    f.type = xenos::FetchConstantType::kTexture;
    f.format = format;
    f.endianness = xenos::Endian::kNone;
    f.tiled = tiled;
    f.dimension = xenos::DataDimension::k2DOrStacked;
    f.packed_mips = 1;
    f.base_address = 0x100;
    f.mip_address = max_level ? 0x800 : 0;
    f.mip_max_level = max_level;
    const rex::graphics::FormatInfo *info = rex::graphics::FormatInfo::Get(format);
    uint32_t bw = info->block_width, bpb = info->bytes_per_block();
    uint32_t pitch_texels = (w + 31) & ~31u;
    if (!tiled)
    {
      uint32_t row_align_texels = std::max(256u / bpb, 1u) * bw;
      pitch_texels = (w + row_align_texels - 1) / row_align_texels * row_align_texels;
    }
    f.pitch = pitch_texels >> 5;
    f.size_2d.width = w - 1;
    f.size_2d.height = h - 1;
    if (!ao2::gpu::DescribeGuestTexture(f, out.desc))
    {
      return false;
    }
    out.base.assign(out.desc.base_size + 64, 0);
    out.mips.assign(out.desc.mip_size + 64, 0);
    return true;
  }

  uint32_t Log2(uint32_t v)
  {
    uint32_t r = 0;
    while ((1u << r) < v)
      ++r;
    return r;
  }

  // Writes block (bx, by) of a single-level texture's base.
  void PutBlock(Texture &t, uint32_t bx, uint32_t by, const uint8_t *block)
  {
    const rex::graphics::FormatInfo *info = rex::graphics::FormatInfo::Get(t.desc.format);
    uint32_t bpb = info->bytes_per_block();
    uint32_t pitch_blocks = t.desc.layout.base.row_pitch_bytes / bpb; // as the loader reads it
    size_t offset;
    if (t.desc.fetch.tiled)
    {
      offset = size_t(ao2::gpu::TiledOffset2D(int32_t(bx), int32_t(by), (pitch_blocks + 31) & ~31u, Log2(bpb)));
    }
    else
    {
      offset = size_t(by) * pitch_blocks * bpb + size_t(bx) * bpb;
    }
    std::memcpy(t.base.data() + offset, block, bpb);
  }

  void CheckFingerprints()
  {
    for (xenos::TextureFormat format :
         {xenos::TextureFormat::k_DXT1, xenos::TextureFormat::k_DXT4_5, xenos::TextureFormat::k_8_8_8_8})
    {
      const uint32_t w = 64, h = 64;
      Texture linear, tiled;
      if (!MakeTexture(format, w, h, false, 0, linear) || !MakeTexture(format, w, h, true, 0, tiled))
      {
        Check(false, "describe 64x64 texture");
        continue;
      }
      const rex::graphics::FormatInfo *info = rex::graphics::FormatInfo::Get(format);
      uint32_t bpb = info->bytes_per_block(), bw = info->block_width;
      std::vector<uint8_t> block(bpb);
      for (uint32_t by = 0; by < h / bw; ++by)
      {
        for (uint32_t bx = 0; bx < w / bw; ++bx)
        {
          for (uint8_t &b : block)
            b = uint8_t(g_rng());
          PutBlock(linear, bx, by, block.data());
          PutBlock(tiled, bx, by, block.data());
        }
      }
      Check(pack::Eligible(linear.desc), "64x64 texture eligible");
      uint64_t a = pack::FingerprintFromData(linear.desc, linear.base.data(), linear.mips.data());
      uint64_t b = pack::FingerprintFromData(tiled.desc, tiled.base.data(), tiled.mips.data());
      Check(a != 0 && a == b, "linear and tiled fingerprints match");
      block[0] ^= 0x5A;
      PutBlock(tiled, 3, 5, block.data());
      uint64_t c = pack::FingerprintFromData(tiled.desc, tiled.base.data(), tiled.mips.data());
      Check(c != 0 && c != b, "a changed block changes the fingerprint");
    }
  }

  bool SameImage(const pack::DdsImage &a, const pack::DdsImage &b)
  {
    if (a.format != b.format || a.width != b.width || a.height != b.height || a.levels.size() != b.levels.size())
      return false;
    return a.data == b.data;
  }

  void CheckDumpRoundTrip()
  {
    uint32_t checked = 0;
    for (uint32_t fi = 0; fi < 64; ++fi)
    {
      auto format = xenos::TextureFormat(fi);
      if (ao2::gpu::GetHostTextureFormat(format).conversion == ao2::gpu::TextureConversion::kUnsupported)
        continue;
      for (auto [w, h, levels] : {std::tuple{64u, 64u, 6u}, std::tuple{300u, 170u, 8u}, std::tuple{16u, 8u, 0u}})
      {
        Texture t;
        if (!MakeTexture(format, w, h, true, levels, t) || !pack::Eligible(t.desc))
          continue;
        for (uint8_t &b : t.base)
          b = uint8_t(g_rng());
        for (uint8_t &b : t.mips)
          b = uint8_t(g_rng());
        pack::DdsImage dumped, loaded;
        if (!pack::ConvertAllLevels(t.desc, t.base.data(), t.mips.data(), dumped))
        {
          std::printf("format %u %ux%u: dump failed\n", fi, w, h);
          ++g_failures;
          continue;
        }
        std::vector<uint8_t> file = pack::SerializeDds(dumped);
        std::string error;
        if (!pack::ParseDds(file.data(), file.size(), loaded, &error))
        {
          std::printf("format %u %ux%u: %s\n", fi, w, h, error.c_str());
          ++g_failures;
          continue;
        }
        // An RGBA8 dump with one level gets mips on load: compare the top only.
        if (dumped.levels.size() == 1 && loaded.levels.size() > 1)
        {
          loaded.levels.resize(1);
          loaded.data.resize(dumped.data.size());
        }
        if (!SameImage(dumped, loaded))
        {
          std::printf("format %u %ux%u: DDS round trip differs\n", fi, w, h);
          ++g_failures;
        }
        ++checked;
      }
    }
    std::printf("dump round trips: %u\n", checked);
    Check(checked > 20, "enough formats round-tripped");
  }

  // A legacy uncompressed DDS file by hand.
  std::vector<uint8_t> LegacyFile(uint32_t w, uint32_t h, uint32_t bits, uint32_t r, uint32_t g, uint32_t b,
                                  uint32_t a, const std::vector<uint8_t> &pixels)
  {
    uint32_t header[32] = {};
    header[0] = 0x20534444;
    header[1] = 124;
    header[2] = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000;
    header[3] = h;
    header[4] = w;
    header[5] = w * bits / 8;
    header[19] = 32;
    header[20] = 0x40 | (a ? 0x1 : 0);
    header[22] = bits;
    header[23] = r;
    header[24] = g;
    header[25] = b;
    header[26] = a;
    header[27] = 0x1000;
    std::vector<uint8_t> file(reinterpret_cast<uint8_t *>(header), reinterpret_cast<uint8_t *>(header) + 128);
    file.insert(file.end(), pixels.begin(), pixels.end());
    return file;
  }

  void CheckLegacy()
  {
    std::string error;
    pack::DdsImage img;
    // 24-bit BGR, 4x2.
    std::vector<uint8_t> bgr(4 * 2 * 3);
    for (size_t i = 0; i < bgr.size(); ++i)
      bgr[i] = uint8_t(i * 7);
    auto file = LegacyFile(4, 2, 24, 0xFF0000, 0xFF00, 0xFF, 0, bgr);
    Check(pack::ParseDds(file.data(), file.size(), img, &error), "24-bit DDS parses");
    Check(img.format == DXGI_FORMAT_B8G8R8A8_UNORM, "24-bit DDS becomes BGRA8");
    Check(img.levels.size() == 3, "single-level BGRA8 gets mips");
    Check(img.data[3] == 255 && img.data[4] == bgr[3] && img.data[7] == 255, "24-bit DDS is opaque");
    // 32-bit RGBX.
    std::vector<uint8_t> rgbx(8 * 8 * 4, 0);
    file = LegacyFile(8, 8, 32, 0xFF, 0xFF00, 0xFF0000, 0, rgbx);
    Check(pack::ParseDds(file.data(), file.size(), img, &error), "32-bit RGBX DDS parses");
    Check(img.format == DXGI_FORMAT_R8G8B8A8_UNORM && img.data[3] == 255, "RGBX DDS is opaque RGBA8");
    // Truncated.
    file.resize(file.size() - 1);
    Check(!pack::ParseDds(file.data(), file.size(), img, &error), "truncated DDS is refused");
  }

  void CheckNames()
  {
    uint64_t v = 0x0123456789ABCDEFull;
    std::string name = pack::FingerprintName(v);
    Check(name == "0123456789abcdef", "fingerprint name");
    Check(pack::ParseFingerprintName(name) == v, "name parses back");
    Check(pack::ParseFingerprintName("0123456789ABCDEF_wall_diffuse") == v, "name with a suffix");
    Check(pack::ParseFingerprintName("0123456789abcdefg") == 0, "17th hex-like letter refused");
    Check(pack::ParseFingerprintName("wall") == 0, "short name refused");
  }
} // namespace

int main()
{
  CheckFingerprints();
  CheckDumpRoundTrip();
  CheckLegacy();
  CheckNames();
  std::printf("texture pack: %s\n", g_failures ? "FAILED" : "ok");
  return g_failures ? 1 : 0;
}

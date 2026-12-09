// texture_pack.h - Texture dumping and replacement (upscaled texture packs).
//
// Every guest texture that can be replaced gets a fingerprint: a hash of its
// format and of the converted (untiled, host layout) texels of one small mip
// level (the first one that is at most 128 texels on a side). That level is
// the same whichever mips UE3 has streamed in, and whatever address or
// tiling the texture has, so one file matches the texture at every
// resolution it is shown at.
//
// Dumping (ao2_texture_dump) writes `<fingerprint>.dds` with all mips, in the
// host format the renderer uploads (BCn stays BCn, channels as stored).
// Loading (ao2_texture_pack) uses `<fingerprint>[_anything].dds` from the
// pack folder (subfolders too) in place of the guest's texture, at its own
// size and format, sampled through the guest's fetch constant (normalized
// coordinates, the same channel mapping). Files are read by worker threads
// (preloaded at start, or on first use); until a file is ready the guest's
// own texture is shown.
#pragma once

#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "texture_loader.h"

namespace ao2::gpu::texture_pack
{
  // ---- Format side (texture_pack_format.cpp, no runtime; tools/texture_pack_test.cpp) ----

  struct DdsLevel
  {
    uint32_t width = 0, height = 0;
    uint32_t row_bytes = 0, rows = 0; // rows of blocks (BCn) or texels
    size_t offset = 0;                // into DdsImage::data
  };

  struct DdsImage
  {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
    std::vector<DdsLevel> levels;
    std::vector<uint8_t> data; // every level, rows tightly packed
  };

  // Block size in texels (4 for BCn, 1 otherwise) and bytes per block; false
  // for a format packs cannot use.
  bool FormatLayout(DXGI_FORMAT format, uint32_t &block, uint32_t &block_bytes);

  // Fills img.levels for img.format/width/height and `level_count` levels and
  // sizes img.data. False for an unusable format or size.
  bool LayOut(DdsImage &img, uint32_t level_count);

  // A 2D texture (no cube, array or volume) in a format packs can use. RGB
  // files without alpha come back with opaque alpha; 24-bit ones as BGRA8.
  // Uncompressed RGBA8/BGRA8 files with a single level get box-filtered mips.
  bool ParseDds(const uint8_t *file, size_t size, DdsImage &out, std::string *error);

  // DDS file bytes. BC1-BC5 and RGBA8/BGRA8 use the legacy header that every
  // tool reads; other formats the DX10 extension.
  std::vector<uint8_t> SerializeDds(const DdsImage &img);

  // Whether a guest texture can be dumped or replaced: 2D, at least 8x8, a
  // colour format of 8 bits per channel or less (BCn, 8888, 565, ...).
  bool Eligible(const GuestTextureDesc &desc);

  // Host level (0 = desc.min_level) the fingerprint is taken from.
  uint32_t ReferenceLevel(const GuestTextureDesc &desc);

  // Fingerprint from the texture's base and mip data at host addresses; 0 if
  // it cannot be converted.
  uint64_t FingerprintFromData(const GuestTextureDesc &desc, const uint8_t *base_data, const uint8_t *mip_data);

  // All levels of slice 0 in the host format (its UNORM view), for a dump.
  bool ConvertAllLevels(const GuestTextureDesc &desc, const uint8_t *base_data, const uint8_t *mip_data,
                        DdsImage &out);

  // How a replacement in `file_format` is created and viewed: a typeless
  // resource where the format has one (so the SNORM view of a signed fetch
  // still exists), the original's channel swizzle.
  HostTextureFormat ReplacementFormat(DXGI_FORMAT file_format, const HostTextureFormat &original);

  // "0123456789abcdef"
  std::string FingerprintName(uint64_t fingerprint);
  // The fingerprint at the start of a file name stem (16 hex digits, then the
  // end or one of _ - . space), or 0.
  uint64_t ParseFingerprintName(const std::string &stem);

  // ---- Runtime side (texture_pack.cpp) ----

  bool PackEnabled();
  bool DumpEnabled();

  // Fingerprint of a texture in guest memory; 0 if not readable.
  uint64_t Fingerprint(const GuestTextureDesc &desc);

  // Starts reading the pack in the background (when ao2_texture_pack is on):
  // the folder is indexed, then every file is read and parsed into memory
  // ahead of use (ao2_texture_pack_preload, up to ao2_texture_pack_cache_mb),
  // so the render thread never waits on the disk. Called once by the renderer.
  void Start();

  // The pack's picture for `fingerprint`, without waiting: null with
  // `pending` set while the file is still being read (it is then read next,
  // ahead of the preload; ask again in a later frame), null without
  // `pending` if the pack has none or it is unusable (logged once).
  std::shared_ptr<const DdsImage> Get(uint64_t fingerprint, bool &pending);
  // ---- Level records (the renderer's per-level preload) ----
  //
  // Which fingerprints each level showed, in the order they first appeared:
  // `texture_levels\<level>.txt` next to the executable (ao2_texture_levels_dir),
  // one per line, and `levels\<level>.txt` in the pack folder if the pack
  // brings its own. Pack-independent: any pack's files for them can be used.

  // The renderer computed `fingerprint` for a texture of the current level
  // (render thread).
  void Used(uint64_t fingerprint);
  // The game went to `level`: the last level's new fingerprints are saved,
  // and this one's recorded fingerprints that the pack has are returned, in
  // first-use order (render thread; waits for the pack's index). An empty
  // name only saves the last level's record and records nothing until the
  // next level.
  std::vector<uint64_t> EnterLevel(const std::string &level);

  // The renderer could not create the texture from it: not tried again.
  void MarkUnusable(uint64_t fingerprint);

  // Writes the texture to the dump folder (in the background) unless it was
  // already dumped at this size or larger, or the pack replaces it.
  void Dump(uint64_t fingerprint, const GuestTextureDesc &desc);
} // namespace ao2::gpu::texture_pack

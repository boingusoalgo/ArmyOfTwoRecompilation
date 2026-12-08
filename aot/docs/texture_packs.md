# Texture packs (upscaled textures)

The native renderer can save the game's textures to files, and use edited
files (for example AI-upscaled ones) in their place. Code:
`src/gpu/native/texture_pack.*`, hooks in `renderer.cpp` (`CreatePackTexture`,
`DropPackTexture`, the reload path of `GetTextureSlow`).

## Settings

| Launcher (Graphics)  | Cvar                   | Folder (default)                          |
|----------------------|------------------------|-------------------------------------------|
| Upscaled textures    | `ao2_texture_pack`     | `ao2_texture_pack_dir`: `textures\` next to the game's executable |
| Dump textures        | `ao2_texture_dump`     | `ao2_texture_dump_dir`: `texture_dump\` next to the game's executable |

Both are read while the game runs; the pack folder is scanned once, the first
time a texture is looked up (restart the game after adding files). Results go
to `logs/gpu/native_gpu.log` (`texture pack:` / `texture dump:` lines, and one
line per replaced texture).

## Making a pack

1. Turn on **Dump textures** and play through the parts you want. Each texture
   is written once as `<fingerprint>.dds`, again only if it shows up larger
   (UE3 streams the top mips in later). Textures that change every frame
   (videos, pictures the CPU draws into) are not dumped.
2. Upscale the files. Keep the channels where they are: the dump holds the
   texels the way the GPU reads them, and the replacement is sampled with the
   same channel mapping (an 8888 texture can look red/blue swapped in an image
   viewer; leave it so). Normal maps (BC5 / ATI2) hold X and Y in red and green.
3. Save as DDS **with mips** (texconv: `-m 0`, the default): BC1/BC3/BC7 for
   colour, BC4 for one channel, BC5 for normal maps, or uncompressed RGBA8 /
   BGRA8 (those get box-filtered mips when the file has none). sRGB variants
   are read as UNORM, the game does its own gamma. Cube maps, arrays and
   volume textures are not replaced.
4. Put the files in `textures\` (subfolders are fine). The name must start
   with the 16 hex digits of the fingerprint; anything after `_`, `-`, `.` or
   a space is ignored (`0123456789abcdef_wall.dds`).
5. Turn on **Upscaled textures**. With both options on, only textures the
   pack does not have yet are dumped.

## Fingerprints

A fingerprint is a hash of the guest format and of the converted (untiled,
host layout) texels of the texture's first mip level that is at most 128
texels on a side (the smallest level the texture has, if none is). That
level is the same whatever the texture's address, tiling and streamed top
size, so one file covers the texture at every size it is shown at. Two
textures whose 128-texel levels are identical share a fingerprint.

The guest's memory stays watched: when the game writes over a replaced
texture, the renderer goes back to the guest's data and looks it up again.

## Limits

- Files are read on the render thread when a texture first appears: a large
  pack can cause short stutters while new areas load.
- A replacement is not counted against the game's own texture memory: 4x
  packs need much more video memory than the console had (BC7 at 2048x2048 is
  about 5.3 MB with mips).
- Formats with more than 8 bits per channel (float, 10-bit, depth) are not
  dumped or replaced.

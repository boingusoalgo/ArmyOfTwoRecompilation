# Texture packs (upscaled textures)

The native renderer can save the game's textures to files, and use edited
files (for example AI-upscaled ones) in their place. Code:
`src/gpu/native/texture_pack.*`, hooks in `renderer.cpp` (`CreatePackTexture`,
`DropPackTexture`, the reload path of `GetTextureSlow`).

## Settings

| Launcher (Graphics)  | Cvar                   | Folder (default)                          |
|----------------------|------------------------|-------------------------------------------|
| Texture pack         | `ao2_texture_pack`     | `ao2_texture_pack_dir`: `textures\` next to the game's executable |
| Preload texture pack | `ao2_texture_pack_preload` (on), `ao2_texture_pack_cache_mb` (0 = half the free memory) | |
| Dump textures        | `ao2_texture_dump`     | `ao2_texture_dump_dir`: `texture_dump\` next to the game's executable |

The launcher lists every folder in `texture_packs\` next to the game that
holds DDS files (and `textures\` itself, as "'textures' folder"), and passes
the chosen one as `--ao2_texture_pack_dir=texture_packs\<name>`. **Texture
packs folder: OPEN** creates and opens `texture_packs\`; the list is read
again whenever the launcher comes back to the front.

The pack folder is indexed when the renderer starts, on a thread of its own
(restart the game after adding files). Results go to `logs/gpu/native_gpu.log`
(`texture pack:` / `texture dump:` lines, and one line per replaced texture
with the time it took).

## Loading without stutter

The render thread never reads a pack file. Worker threads (2 to 4) index the
folder, then read and parse every file into memory in path order while the
game boots (preload), up to `ao2_texture_pack_cache_mb`. A texture the game
shows before its file is in memory is read next, ahead of the preload; until
then (usually a frame or two) the game's own texture is shown. Files past
the memory budget are read when first shown and not kept. The log says
`texture pack: preloaded N of M files (X MB) in S s` when the preload is done,
and `read on demand in N ms` for each file the renderer had to ask for.

## Per level in video memory

With `ao2_texture_pack_level_preload` (launcher: Texture pack loading = PER
LEVEL), the GPU thread watches GWorld's package (the level's name, `Shell` for
the menus), with the name of the map's first streaming level after a `+`
(a level started from a save or checkpoint is a package called `Checkpoint`
whatever the map). When it changes, on the loading screen:

1. The last level's record is saved: `texture_levels\<level>.txt` next to the
   game (`ao2_texture_levels_dir`) lists every fingerprint the level showed, in
   the order they first appeared (pack-independent, appended as new ones show
   up). A pack can bring its own records in `<pack>\levels\<level>.txt`.
2. Pack textures in video memory that the new level's record does not list are
   let go (a texture still on screen keeps its own until it goes).
3. The record's textures that the pack has are read (the workers, a window
   ahead) and created in video memory, in record order, up to
   `ao2_texture_pack_vram_mb` (0 = the system's budget for the game, less what
   the game uses besides them, less 2 GB). The GPU thread does this in one go,
   so the loading screen stays up a little longer; then a texture of the level
   gets its pack picture at once, with no read or upload.

A level's first visit has no record: its textures load as shown (above) and
are recorded for the next time. The log says
`texture pack: level <name>: N recorded textures in the pack, K kept from the
last level, L loaded (MB) in S s ... MB in video memory of MB allowed`.

## Creating textures during play

Creating the GPU texture from a file in memory takes a copy into the upload
buffer; at most 64 MB or 4 ms of pack textures are created per frame, the
rest the next frames. `hitch:` lines in the log count that time as `pack`.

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

- Preloading keeps the pack's files in system memory: a pack of 6 GB of DDS
  files takes 6 GB of RAM (with less free memory, the rest is read on use).
- A replacement is not counted against the game's own texture memory: 4x
  packs need much more video memory than the console had (BC7 at 2048x2048 is
  about 5.3 MB with mips).
- Formats with more than 8 bits per channel (float, 10-bit, depth) are not
  dumped or replaced.

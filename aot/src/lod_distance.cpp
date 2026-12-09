// lod_distance.cpp - The LOD distance setting (ao2_lod_distance, K = 1 to 4):
// UE3's texture streaming and static mesh LODs keep their detail K times
// farther away. The other parts of the setting are in the native renderer
// (a texture mip bias of -log2(K), SamplerDescriptor) and coop_lod.cpp
// (skeletal mesh LODs, sub_828A4EF0).
//
// Texture streaming (the 2007-era FStreamingManagerTexture; its settings are
// [TextureStreaming] in Xe-AO2Engine.ini): each update asks every handler how
// many mips a texture wants. The level handler sub_826F2D68 (r4 = texture,
// r5 = the views, f1 = the manager's fudge factor, r7 = the most allowed)
// takes, for every instance of the texture in the levels' TextureToInstances
// maps, texels = view ScreenSize * TexelFactor / (fudge * distance) and wants
// ceil(log2(texels)) + 1 mips. Dividing f1 by K wants log2(K) more mips at
// every distance. The fudge factor itself is the streamer's memory-pressure
// feedback (1.0 to 10.0, raised while the 169 MB pool has under 24 MB free),
// so a full pool still drops mips as before; writing it (manager +24) would
// be undone by its clamp. The cooked packages store every top mip, so the
// detail exists. Textures a texture pack replaces are drawn from the pack's
// file whatever UE3 has streamed: there only the mip bias matters.
//
// Static meshes: the FStaticMeshSceneProxy constructor makes one FLODInfo per
// LOD (sub_82954450: r3 = the LOD info, r4 = the component, r5 = the LOD);
// its +16 is the distance where the next LOD takes over (LODModels[i] +256 *
// LODDistanceRatio, or a share of LODMaxRange). It is scaled by K when the
// proxy is made, so a change applies from the next level load. Few meshes
// have LODs (18 of 281 in Training).
//
// Neither changes the simulation: both apply in online co-op too.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/ppc.h>

REXCVAR_DECLARE(double, ao2_lod_distance);

namespace
{
  // K, 1 when off or not a number.
  double LodDistance()
  {
    double d = REXCVAR_GET(ao2_lod_distance);
    return std::isfinite(d) ? std::clamp(d, 1.0, 4.0) : 1.0;
  }

  bool Plausible(uint32_t p)
  {
    return p >= 0x40000000 && p < 0x80000000 && !(p & 3);
  }
} // namespace

// Level texture streaming handler: GetWantedMips (see above).
extern "C" REX_FUNC(__imp__sub_826F2D68);
extern "C" REX_FUNC(sub_826F2D68)
{
  double k = LodDistance();
  if (k > 1.0 && ctx.f1.f64 > 0.0)
  {
    ctx.f1.f64 /= k;
  }
  __imp__sub_826F2D68(ctx, base);
}

// FStaticMeshSceneProxy's FLODInfo constructor (see above).
extern "C" REX_FUNC(__imp__sub_82954450);
extern "C" REX_FUNC(sub_82954450)
{
  uint32_t info = ctx.r3.u32;
  __imp__sub_82954450(ctx, base);
  double k = LodDistance();
  if (k > 1.0 && Plausible(info))
  {
    uint32_t v;
    std::memcpy(&v, base + info + 16, 4);
    float d = std::bit_cast<float>(std::byteswap(v));
    if (std::isfinite(d) && d > 0.0f)
    {
      v = std::byteswap(std::bit_cast<uint32_t>(float(d * k)));
      std::memcpy(base + info + 16, &v, 4);
    }
  }
}

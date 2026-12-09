// ui_scale.cpp - The size of the HUD (ao2_ui_scale).
//
// Wider than 16:9 the game renders fewer than 720 lines (aspect_ratio.cpp:
// 1264x528 at 43:18) and the HUD, drawn on that canvas in pixels (fonts,
// icons, the partner's picture), is ~1.36 times its console size next to the
// picture. The UI scenes (menus) were given a 720-line viewport; the HUD can be
// scaled here instead, by the player.
//
// AO2HUD.PostRender (script) draws the HUD items through the native
// DrawActiveGroup (sub_823A98A8, r3 = the HUD; its exec thunk sub_822FFE80): for
// every item of DrawGroups[ActiveDrawGroup] (+1228, +1240) that is not hidden,
// the item's Draw (vtable +272, r4 = HUD.Canvas +1012). The crosshair, health,
// ammo, aggro meter, command wheel, objectives, tutorials, partner picture,
// markers, sniper overlay, ... are all items.
//
// While DrawActiveGroup runs with a scale s other than 1, the items lay out in
// a virtual canvas of the screen's size / s and the canvas transform maps it
// back onto the screen multiplied by s:
// - UCanvas OrgX/OrgY/ClipX/ClipY (+72..+84) and SizeX/SizeY (+108, +112);
// - the AO2HUD's cached SizeX/SizeY/CenterX/CenterY (+1024..+1036) and safe
//   zones (SafeZoneLeft..SafeZoneFriendlyCenterY, +1784..+1804) are divided by s
//   (the safe zones' margins stay as many screen pixels);
// - RatioX/RatioY (+1040, +1044: SizeX / 1024, SizeY / 768) are left as they
//   are: items sized by them shrink too;
// - the FCanvas (UCanvas +116) transform on the top of its TransformStack
//   (FCanvas +16 data, +20 count, 64-byte matrices; FCanvas::Flush sub_82709100
//   draws the batched elements with it) gets its x and y rows multiplied by s,
//   after a Flush of what was batched before; flushed again and restored after.
//   Material tiles (FCanvas DrawTile with a material, sub_82709B90) are drawn
//   with a scene view the FCanvas keeps (+52), made again (sub_82704288) only
//   when the transform's translation moved: it is made again after each change.
// Whatever fills the screen (Clip-sized: fades, the sniper overlay, damage
// flashes) still fills it, an item at a fraction of the screen (the
// crosshair's viewport location, the centre) stays there, and an item at a
// corner stays at that corner, smaller. Canvas.Project (UCanvas::Project maps
// onto ClipX/ClipY) gives virtual pixels: world markers stay on their actors.
// All read every frame: a change applies at once.
//
// Not scaled: the split-screen mid bar, the actors' overlays
// (DrawActorOverlays: PostRenderFor) and the local messages, drawn by PostRender
// itself; the UI scenes (pause menu, options, button bars, subtitles of the
// UI), which keep their own 720-line layout.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

#include <rex/cvar.h>
#include <rex/ppc.h>

REXCVAR_DEFINE_DOUBLE(ao2_ui_scale, 1.0, "GPU",
                      "Size of the in-game HUD: 1 = as the game draws it, 0.75 = three quarters, 0.5 = half. "
                      "Items keep their corners; menus are not changed")
    .range(0.5, 1.5);

extern "C" REX_FUNC(sub_82709100); // FCanvas::Flush
extern "C" REX_FUNC(sub_82704288); // FCanvas: make the material tiles' scene view from the transform

namespace
{
  constexpr uint32_t kHudCanvas = 1012;      // HUD.Canvas
  constexpr uint32_t kItemHud = 76;          // AO2HudItem: its AO2HUD
  constexpr uint32_t kHudSize = 1024;        // HUD.SizeX, SizeY, CenterX, CenterY
  constexpr uint32_t kHudSafeZone = 1784;    // AO2HUD.SafeZoneLeft .. SafeZoneFriendlyCenterY (6 floats)
  constexpr uint32_t kCanvasOrg = 72;        // UCanvas.OrgX, OrgY, ClipX, ClipY
  constexpr uint32_t kCanvasSize = 108;      // UCanvas.SizeX, SizeY (int)
  constexpr uint32_t kCanvasFCanvas = 116;   // UCanvas.Canvas (FCanvas *)
  constexpr uint32_t kTransformData = 16;    // FCanvas.TransformStack
  constexpr uint32_t kTransformCount = 20;
  constexpr uint32_t kMatrixSize = 64;
  constexpr uint32_t kTileView = 52;         // FCanvas: the material tiles' scene view

  uint32_t LoadU32(const uint8_t *base, uint32_t addr)
  {
    uint32_t v;
    std::memcpy(&v, base + addr, 4);
    return std::byteswap(v);
  }

  void StoreU32(uint8_t *base, uint32_t addr, uint32_t value)
  {
    value = std::byteswap(value);
    std::memcpy(base + addr, &value, 4);
  }

  float LoadF32(const uint8_t *base, uint32_t addr)
  {
    return std::bit_cast<float>(LoadU32(base, addr));
  }

  void StoreF32(uint8_t *base, uint32_t addr, float value)
  {
    StoreU32(base, addr, std::bit_cast<uint32_t>(value));
  }

  // `count` floats at `addr` divided by `s`; their old values into `saved`.
  void Divide(uint8_t *base, uint32_t addr, int count, float s, uint32_t *saved)
  {
    for (int i = 0; i < count; ++i)
    {
      saved[i] = LoadU32(base, addr + i * 4);
      StoreF32(base, addr + i * 4, std::bit_cast<float>(saved[i]) / s);
    }
  }

  void Restore(uint8_t *base, uint32_t addr, int count, const uint32_t *saved)
  {
    for (int i = 0; i < count; ++i)
    {
      StoreU32(base, addr + i * 4, saved[i]);
    }
  }

  void Flush(PPCContext &ctx, uint8_t *base, uint32_t fcanvas)
  {
    PPCContext saved = ctx;
    ctx.r3.u64 = fcanvas;
    sub_82709100(ctx, base);
    ctx = saved;
  }

  // The material tiles' view follows the transform (if there is one; else it is made when needed).
  void RemakeTileView(PPCContext &ctx, uint8_t *base, uint32_t fcanvas)
  {
    if (!LoadU32(base, fcanvas + kTileView))
    {
      return;
    }
    PPCContext saved = ctx;
    ctx.r3.u64 = fcanvas;
    sub_82704288(ctx, base);
    ctx = saved;
  }
} // namespace

namespace ao2::ui_scale
{
  float Scale()
  {
    double s = REXCVAR_GET(ao2_ui_scale);
    return std::isfinite(s) ? float(std::clamp(s, 0.5, 1.5)) : 1.0f;
  }
} // namespace ao2::ui_scale

// AO2HUD::DrawActiveGroup (r3 = the HUD): every item of the active draw group.
extern "C" REX_FUNC(__imp__sub_823A98A8);
extern "C" REX_FUNC(sub_823A98A8)
{
  const float s = ao2::ui_scale::Scale();
  const uint32_t hud = ctx.r3.u32;
  const uint32_t canvas = hud ? LoadU32(base, hud + kHudCanvas) : 0;
  const uint32_t fcanvas = canvas ? LoadU32(base, canvas + kCanvasFCanvas) : 0;
  const uint32_t data = fcanvas ? LoadU32(base, fcanvas + kTransformData) : 0;
  const uint32_t count = fcanvas ? LoadU32(base, fcanvas + kTransformCount) : 0;
  if (std::fabs(s - 1.0f) < 0.001f || !data || count == 0 || count > 256)
  {
    __imp__sub_823A98A8(ctx, base);
    return;
  }
  const float clip_x = LoadF32(base, canvas + kCanvasOrg + 8), clip_y = LoadF32(base, canvas + kCanvasOrg + 12);
  if (!(clip_x > 1.0f && clip_y > 1.0f))
  {
    __imp__sub_823A98A8(ctx, base);
    return;
  }

  // What was batched before is drawn with the transform it was made for.
  Flush(ctx, base, fcanvas);
  const uint32_t top = data + (count - 1) * kMatrixSize;
  uint32_t matrix[8];
  for (int i = 0; i < 8; ++i) // rows x and y: v * M with v.x, v.y multiplied by s
  {
    matrix[i] = LoadU32(base, top + i * 4);
    StoreF32(base, top + i * 4, std::bit_cast<float>(matrix[i]) * s);
  }
  RemakeTileView(ctx, base, fcanvas);
  uint32_t org[4], size[2], hud_size[4], safe[6];
  Divide(base, canvas + kCanvasOrg, 4, s, org);
  for (int i = 0; i < 2; ++i)
  {
    size[i] = LoadU32(base, canvas + kCanvasSize + i * 4);
    StoreU32(base, canvas + kCanvasSize + i * 4, uint32_t(std::lround(double(int32_t(size[i])) / s)));
  }
  Divide(base, hud + kHudSize, 4, s, hud_size);
  Divide(base, hud + kHudSafeZone, 6, s, safe);

  __imp__sub_823A98A8(ctx, base);

  // The canvas may have been given another FCanvas meanwhile: only the one changed is restored.
  Flush(ctx, base, fcanvas);
  if (LoadU32(base, fcanvas + kTransformData) == data && LoadU32(base, fcanvas + kTransformCount) == count)
  {
    for (int i = 0; i < 8; ++i)
    {
      StoreU32(base, top + i * 4, matrix[i]);
    }
    RemakeTileView(ctx, base, fcanvas);
  }
  Restore(base, canvas + kCanvasOrg, 4, org);
  Restore(base, canvas + kCanvasSize, 2, size);
  Restore(base, hud + kHudSize, 4, hud_size);
  Restore(base, hud + kHudSafeZone, 6, safe);
}

// --- The partner's picture (PIP) ---------------------------------------------
// Its Draw (sub_823B0C68, r3 = the item, r4 = the Canvas) places it from the
// canvas' top right safe corner and sizes it by the canvas: in the virtual
// canvas it would keep its size. Both of its rectangles are scaled by s about
// that corner, A = (OrgX + ClipX - SafeZoneRight, OrgY + SafeZoneTop):
// - the frame with the picture, a UCanvas material tile (sub_8270A870);
// - the partner view's rectangle before it (sub_823AE580, x y w h f1-f4),
//   given to the renderer in screen pixels: it is also multiplied by s (out
//   of the virtual canvas), else the view was drawn as a black box elsewhere.
namespace
{
  thread_local bool t_pip = false; // in the PIP's Draw, scaled
  thread_local float t_pip_x = 0.0f, t_pip_y = 0.0f;

  // x y w h (f1-f4) about the anchor, times `out`.
  void ScalePipRect(PPCContext &ctx, float s, float out)
  {
    float x = float(ctx.f1.f64), y = float(ctx.f2.f64), w = float(ctx.f3.f64), h = float(ctx.f4.f64);
    ctx.f1.f64 = double((t_pip_x + (x - t_pip_x) * s) * out);
    ctx.f2.f64 = double((t_pip_y + (y - t_pip_y) * s) * out);
    ctx.f3.f64 = double(w * s * out);
    ctx.f4.f64 = double(h * s * out);
  }
} // namespace

// UAO2HudItem_PartnerPIP::Draw (r3 = the item, r4 = the Canvas).
extern "C" REX_FUNC(__imp__sub_823B0C68);
extern "C" REX_FUNC(sub_823B0C68)
{
  const float s = ao2::ui_scale::Scale();
  const uint32_t item = ctx.r3.u32, canvas = ctx.r4.u32;
  const uint32_t hud = item ? LoadU32(base, item + kItemHud) : 0;
  t_pip = std::fabs(s - 1.0f) >= 0.001f && canvas && hud;
  if (t_pip)
  {
    t_pip_x = LoadF32(base, canvas + kCanvasOrg) + LoadF32(base, canvas + kCanvasOrg + 8) -
              LoadF32(base, hud + kHudSafeZone + 4);
    t_pip_y = LoadF32(base, canvas + kCanvasOrg + 4) + LoadF32(base, hud + kHudSafeZone + 8);
  }
  __imp__sub_823B0C68(ctx, base);
  t_pip = false;
}

// The PIP's view rectangle (r3 = the item, r4 = on, x y w h f1-f4).
extern "C" REX_FUNC(__imp__sub_823AE580);
extern "C" REX_FUNC(sub_823AE580)
{
  if (t_pip)
  {
    const float s = ao2::ui_scale::Scale();
    ScalePipRect(ctx, s, s);
  }
  __imp__sub_823AE580(ctx, base);
}

// UCanvas material tile (canvas r3, material r4, x f1, y f2, width f3, height f4, u v ul vl f5-f8).
extern "C" REX_FUNC(__imp__sub_8270A870);
extern "C" REX_FUNC(sub_8270A870)
{
  if (t_pip)
  {
    ScalePipRect(ctx, ao2::ui_scale::Scale(), 1.0f);
  }
  __imp__sub_8270A870(ctx, base);
}

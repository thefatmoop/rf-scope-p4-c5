#pragma once
#include <stddef.h>
#include <stdint.h>
// Full portrait panel. Isotropic UI scaling preserves circles and glyphs.
namespace BoardGeometry {
constexpr int PANEL_WIDTH=720, PANEL_HEIGHT=1280;
constexpr int SCENE_WIDTH=720, SCENE_HEIGHT=1280, UI_WIDTH=412, UI_HEIGHT=733;
constexpr int TILE_ROWS=32, BANDS=40, SCENE_CENTER_Y=560;
constexpr uint64_t ALL_BANDS=(UINT64_C(1)<<BANDS)-1;
constexpr int SCENE_TOP=(PANEL_HEIGHT-SCENE_HEIGHT)/2;
constexpr size_t SCENE_OFFSET=size_t(SCENE_TOP)*PANEL_WIDTH;
constexpr size_t PANEL_PIXELS=size_t(PANEL_WIDTH)*PANEL_HEIGHT;
static_assert(SCENE_TOP==0 && (SCENE_OFFSET*2)%64==0 && TILE_ROWS*BANDS==PANEL_HEIGHT,
              "Scene pointer must retain framebuffer cache/DMA alignment");
constexpr uint64_t bandMask(int first,int last){
  return (UINT64_MAX>>(63-last))&(UINT64_MAX<<first);
}
}

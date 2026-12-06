#pragma once
#include <stddef.h>
#include <stdint.h>
#include "board_geometry.h"
struct TouchPoint { bool down; uint16_t x, y; };
// First GT911 contact at 0x814F: ID, X lo/hi, Y lo/hi, size lo/hi, reserved.
inline TouchPoint decodeTouchReport(const uint8_t *report,size_t length,bool pointsPresent) {
  if(!pointsPresent || !report || length<8)return {false,0,0};
  const uint16_t x=report[1]|(uint16_t(report[2])<<8);
  const uint16_t y=report[3]|(uint16_t(report[4])<<8);
  if(x>=BoardGeometry::PANEL_WIDTH || y<BoardGeometry::SCENE_TOP ||
     y>=BoardGeometry::SCENE_TOP+BoardGeometry::SCENE_HEIGHT)return {false,0,0};
  return {true,uint16_t(x*412u/720u),uint16_t((y-BoardGeometry::SCENE_TOP)*412u/720u)};
}

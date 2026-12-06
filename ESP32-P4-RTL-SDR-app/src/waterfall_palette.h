// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
namespace WaterfallPalette {
constexpr int COUNT=4;
inline const char *name(int id){const char *names[]={"SOLAR","ICE","EMBER","FLARE"};return names[std::clamp(id,0,COUNT-1)];}
inline const char *description(int id){const char *names[]={"BLUE / CYAN / YELLOW","BLACK / BLUE / WHITE","BLACK / BLUE / ORANGE","BLACK / BLUE / RED"};return names[std::clamp(id,0,COUNT-1)];}
inline uint16_t color(float value,int id){
  // Ordered intensity ramps. UI status colors are independent of RF colors.
  static constexpr uint8_t stops[COUNT][6][3]={
    {{0,0,0},{0,7,32},{4,38,112},{0,132,209},{139,207,112},{255,232,63}},
    {{0,0,0},{0,7,32},{4,38,112},{17,89,190},{104,179,245},{248,252,255}},
    {{0,0,0},{0,7,32},{4,38,112},{36,77,165},{224,91,24},{255,191,78}},
    {{0,0,0},{0,7,32},{4,38,112},{56,57,155},{186,39,64},{255,57,32}}
  };
  id=std::clamp(id,0,COUNT-1);value=std::clamp(value,0.0f,1.0f)*5;
  int a=std::min(int(value),4);float t=value-a;
  int r=stops[id][a][0]+t*(int(stops[id][a+1][0])-stops[id][a][0]);
  int g=stops[id][a][1]+t*(int(stops[id][a+1][1])-stops[id][a][1]);
  int b=stops[id][a][2]+t*(int(stops[id][a+1][2])-stops[id][a][2]);
  return uint16_t(((r&248)<<8)|((g&252)<<3)|(b>>3));
}
}

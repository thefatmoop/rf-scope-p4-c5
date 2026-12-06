#pragma once
#include <stdint.h>
// IDF's DMA ISR samples the requested buffer before calling our completion
// callback. A submission can race that sample. Two subsequent callbacks retire
// the previous request, but other free buffers can be rendered in the meantime.
struct ScanoutRetirement {
  uint32_t retireAt[3]{};
  int requested=0;
  bool writable(int index,uint32_t completed)const{
    return index!=requested&&int32_t(completed-retireAt[index])>=0;
  }
  void submitted(int index,uint32_t completed){
    retireAt[requested]=completed+2;requested=index;
  }
};

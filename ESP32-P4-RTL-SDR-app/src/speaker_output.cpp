// SPDX-License-Identifier: GPL-3.0-or-later
#include "speaker_output.h"
#include <Arduino.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <esp32-hal-i2c.h>

namespace SpeakerOutput {
namespace {
constexpr unsigned Amp=53,Codec=0x18,Block=240,WriteTimeoutMs=40;
static i2s_chan_handle_t channel=nullptr;
static int32_t *stereo=nullptr;
static std::atomic<bool> initialized{false},requestedMuted{true},ampOn{false};
static std::atomic<uint32_t> frameCount{0},writeCount{0},failureCount{0},lastWrite{0};
static std::atomic<bool> ampConfigured{false};

bool reg(uint8_t address,uint8_t value){
  const uint8_t bytes[]={address,value};
  // Arduino HAL serializes complete bus transactions with the same I2C0
  // mutex used by Wire. No Wire TX/RX buffers are shared with GT911 polling.
  return i2cWrite(0,Codec,bytes,sizeof(bytes),20)==ESP_OK;
}
bool codecBegin(){
  // 48 kHz audio, 12.288 MHz MCLK, Philips I2S slave, 32-bit stereo slots.
  // Register recipe derived from Espressif's es8311.c (Apache-2.0,
  // copyright2015-2022 Espressif Systems (Shanghai) CO LTD).
  if(!reg(0x00,0x1f))return false;
  vTaskDelay(pdMS_TO_TICKS(20));
  const uint8_t setup[][2]={
    {0x00,0x00},{0x00,0x80},
    {0x01,0x3f}, // MCLK pin, normal MCLK/BCLK polarity, clocks enabled
    {0x02,0x00},{0x03,0x10},{0x04,0x10},{0x05,0x00},
    {0x06,0x03},{0x07,0x00},{0x08,0xff}, // MCLK/256 LRCK, MCLK/4 BCLK
    {0x00,0x80},{0x09,0x10},{0x0a,0x10}, // slave,32-bit Philips format
    {0x0d,0x01},{0x0e,0x02},{0x12,0x00},{0x13,0x10},
    {0x1c,0x6a},{0x37,0x08},{0x32,0xff},{0x31,0x00}
  };
  for(const auto &pair:setup)if(!reg(pair[0],pair[1]))return false;
  return true;
}
void fail(){
  requestedMuted.store(true,std::memory_order_release);
  ampOn.store(false,std::memory_order_release);
  if(ampConfigured)digitalWrite(Amp,LOW);
  ++failureCount;
}
void release(){
  initialized=false;
  if(channel){i2s_channel_disable(channel);i2s_del_channel(channel);channel=nullptr;}
  if(stereo){heap_caps_free(stereo);stereo=nullptr;}
}
}

bool begin(){
  if(initialized.load(std::memory_order_acquire))return true;
  if(!ampConfigured){pinMode(Amp,OUTPUT);digitalWrite(Amp,LOW);ampConfigured=true;}
  mute(true);release();
  stereo=static_cast<int32_t*>(heap_caps_calloc(Block*2,sizeof(int32_t),MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA));
  if(!stereo){fail();return false;}
  i2s_chan_config_t config=I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0,I2S_ROLE_MASTER);
  config.dma_desc_num=4;config.dma_frame_num=Block;config.auto_clear=true;
  esp_err_t result=i2s_new_channel(&config,&channel,nullptr);
  if(result==ESP_OK){
    i2s_std_config_t standard{};
    standard.clk_cfg=I2S_STD_CLK_DEFAULT_CONFIG(SampleRate);
    standard.slot_cfg=I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,I2S_SLOT_MODE_STEREO);
    standard.gpio_cfg.mclk=GPIO_NUM_13;standard.gpio_cfg.bclk=GPIO_NUM_12;
    standard.gpio_cfg.ws=GPIO_NUM_10;standard.gpio_cfg.dout=GPIO_NUM_9;standard.gpio_cfg.din=I2S_GPIO_UNUSED;
    result=i2s_channel_init_std_mode(channel,&standard);
  }
  if(result==ESP_OK)result=i2s_channel_enable(channel);
  if(result!=ESP_OK||!codecBegin()){
    fail();release();Serial.printf("SPEAKER: ES8311/I2S initialization failed (%s)\n",esp_err_to_name(result));return false;
  }
  // Fill DMA with silence while the physical amp is disabled. No stale audio
  // or uninitialized DMA data can be heard when the first listen block starts.
  for(unsigned n=0;n<4;++n){
    size_t sent=0;
    if(i2s_channel_write(channel,stereo,Block*2*sizeof(int32_t),&sent,WriteTimeoutMs)!=ESP_OK||sent!=Block*2*sizeof(int32_t)){
      fail();release();Serial.println("SPEAKER: DMA priming failed");return false;
    }
  }
  initialized.store(true,std::memory_order_release);
  Serial.println("SPEAKER: ES8311 ready /48kHz /32-bit I2S /amp53 muted");
  return true;
}

void mute(bool value){
  requestedMuted.store(value,std::memory_order_release);
  if(value){
    ampOn.store(false,std::memory_order_release);
    if(ampConfigured)digitalWrite(Amp,LOW);
  }
  // Enabling is deferred until write() queues a valid, volume-scaled block.
}

bool write(const int16_t *mono,size_t frames){
  if(!initialized.load(std::memory_order_acquire)||!mono||!frames||frames>MaxFrames)return false;
  const uint32_t started=millis();size_t at=0;
  while(at<frames){
    const size_t count=std::min<size_t>(Block,frames-at);
    const bool silent=requestedMuted.load(std::memory_order_acquire);
    for(size_t i=0;i<count;++i){
      // Multiplication avoids undefined behavior from left-shifting a
      // negative signed PCM value. ES8311 consumes the high32-bit slot bits.
      const int32_t sample=silent?0:int32_t(mono[at+i])*65536;
      stereo[2*i]=stereo[2*i+1]=sample;
    }
    const uint32_t elapsed=millis()-started;
    if(elapsed>=WriteTimeoutMs){fail();return false;}
    size_t sent=0;const size_t bytes=count*2*sizeof(int32_t);
    const auto result=i2s_channel_write(channel,stereo,bytes,&sent,WriteTimeoutMs-elapsed);
    if(result!=ESP_OK||sent!=bytes){fail();return false;}
    at+=count;
    if(!silent&&!requestedMuted.load(std::memory_order_acquire)&&!ampOn.load(std::memory_order_acquire)){
      digitalWrite(Amp,HIGH);
      ampOn.store(true,std::memory_order_release);
      // Honor a concurrent immediate mute that arrived during the GPIO write.
      if(requestedMuted.load(std::memory_order_acquire)){digitalWrite(Amp,LOW);ampOn=false;}
    }
  }
  frameCount.fetch_add(frames,std::memory_order_relaxed);++writeCount;lastWrite=millis();
  return true;
}
bool ready(){return initialized.load(std::memory_order_acquire);}
Stats stats(){return {ready(),!ampOn.load(std::memory_order_acquire),frameCount.load(),writeCount.load(),failureCount.load(),lastWrite.load()};}
void diagnostics(){
  const auto s=stats();Serial.printf("SPEAKER: ready=%d muted=%d frames=%lu writes=%lu failures=%lu last=%lu\n",s.ready,s.muted,(unsigned long)s.frames,(unsigned long)s.writes,(unsigned long)s.failures,(unsigned long)s.lastWriteAt);
}
}

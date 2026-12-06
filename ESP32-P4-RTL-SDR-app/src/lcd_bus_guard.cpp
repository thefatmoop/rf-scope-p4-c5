#include "lcd_bus_guard.h"

#include <atomic>
#include <esp_attr.h>
#include <esp_intr_alloc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/task.h>
#include <hal/axi_icm_ll.h>
#include <hal/mipi_dsi_brg_ll.h>
#include <soc/interrupts.h>

namespace {
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "LCD interrupt counters must be lock free");
std::atomic<uint32_t> underruns{0},vsyncs{0},lastUnderrunTick{0};
std::atomic<bool> monitoring{false};
std::atomic<bool> scanoutExpected{true};
intr_handler_t bridgeHandler=nullptr;
void *bridgeArgument=nullptr;
portMUX_TYPE qosMux=portMUX_INITIALIZER_UNLOCKED;

void IRAM_ATTR bridgeInterrupt(void *) {
  // Read before the SDK handler clears these bits. Forward every event and
  // preserve its original argument, priority, acknowledgement and yielding.
  const uint32_t events=mipi_dsi_brg_ll_get_interrupt_status(&MIPI_DSI_BRIDGE);
  if(scanoutExpected.load(std::memory_order_acquire)&&(events&MIPI_DSI_BRG_LL_EVENT_UNDERRUN)){
    lastUnderrunTick.store(xTaskGetTickCountFromISR(),std::memory_order_relaxed);
    underruns.fetch_add(1,std::memory_order_release);
  }
  if(events&MIPI_DSI_BRG_LL_EVENT_VSYNC)vsyncs.fetch_add(1,std::memory_order_relaxed);
  bridgeHandler(bridgeArgument);
}
}

namespace LcdBusGuard {
void protectScanout() {
  portENTER_CRITICAL(&qosMux);
  // DW-GDMA port1 reads PSRAM; port0 writes the DSI bridge. These are the
  // ports selected by the SDK's dw_gdma_ll_*_set_*_master_port helpers.
  // AXI QoS is 4 bits. Leave CPU/cache/USB/H264 priorities unchanged.
  axi_icm_ll_set_dw_gdma_qos_arbiter_prio(1,0,15);
  axi_icm_ll_set_dw_gdma_qos_arbiter_prio(0,15,0);
  portEXIT_CRITICAL(&qosMux);
}

void begin() { protectScanout(); }

void setScanoutExpected(bool expected) {
  // Serialize the last register snapshot with clock shutdown. Once false is
  // published, the display owner may delete the bus and gate its APB clock.
  portENTER_CRITICAL(&qosMux);
  scanoutExpected.store(expected,std::memory_order_release);
  portEXIT_CRITICAL(&qosMux);
}

bool videoAllowed() {
  return !scanoutExpected.load(std::memory_order_acquire)||
         underruns.load(std::memory_order_acquire)==0;
}

Snapshot snapshot() {
  const uint32_t count=underruns.load(std::memory_order_acquire);
  portENTER_CRITICAL(&qosMux);
  const bool expected=scanoutExpected.load(std::memory_order_acquire);
  // An intentionally stopped DSI bus has no readable bridge registers.
  const uint32_t fifo=expected?mipi_dsi_brg_ll_get_fifo_depth(&MIPI_DSI_BRIDGE):0;
  const bool bridgeEnabled=expected&&MIPI_DSI_BRIDGE.en.dsi_en;
  const bool dpiEnabled=expected&&MIPI_DSI_BRIDGE.dpi_misc_config.dpi_en;
  portEXIT_CRITICAL(&qosMux);
  return {count,vsyncs.load(std::memory_order_relaxed),
    uint32_t(uint64_t(lastUnderrunTick.load(std::memory_order_relaxed))*1000/configTICK_RATE_HZ),
    fifo,
    AXI_ICM.mst_arqos_reg0.reg_gdma_mst2_arqos,
    AXI_ICM.mst_awqos_reg0.reg_gdma_mst1_awqos,
    monitoring.load(std::memory_order_acquire)&&expected,count!=0,
    bridgeEnabled,dpiEnabled};
}
}

// Link with --wrap=esp_intr_alloc. No extra interrupt is allocated and there
// is no SDK patch: only the DSI bridge registration gets the observing shim.
extern "C" esp_err_t __real_esp_intr_alloc(int,int,intr_handler_t,void *,intr_handle_t *);
extern "C" esp_err_t __wrap_esp_intr_alloc(int source,int flags,intr_handler_t handler,
                                         void *argument,intr_handle_t *result) {
  if(source!=ETS_DSI_BRIDGE_INTR_SOURCE||!handler)
    return __real_esp_intr_alloc(source,flags,handler,argument,result);
  bridgeHandler=handler;
  bridgeArgument=argument;
  const esp_err_t status=__real_esp_intr_alloc(source,flags,bridgeInterrupt,nullptr,result);
  monitoring.store(status==ESP_OK,std::memory_order_release);
  return status;
}

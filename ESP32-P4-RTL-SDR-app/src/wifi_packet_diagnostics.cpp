// Counters only: never retain packet payloads or client credentials.
#include <Arduino.h>
#include <esp_wifi_remote.h>
#include <esp_private/wifi.h>
#include <esp_netif.h>
#include <lwip/udp.h>
#include <atomic>

static std::atomic<void *> apChannel{nullptr};
static std::atomic<unsigned> rx{0},rxErrors{0},tx{0},txErrors{0},dhcpRx{0},dhcpTx{0},bindings{0},clears{0};
static bool dhcp(const void *data,size_t len){
  auto p=static_cast<const uint8_t *>(data);
  if(len<42||p[12]!=8||p[13]!=0||p[23]!=17)return false;
  size_t udp=14+(p[14]&15)*4;
  if(udp<34||len<udp+8)return false;
  unsigned source=(p[udp]<<8)|p[udp+1],dest=(p[udp+2]<<8)|p[udp+3];
  return (source==67&&dest==68)||(source==68&&dest==67);
}
extern "C" {
esp_err_t __real_esp_wifi_remote_channel_set(wifi_interface_t,void *,esp_remote_channel_tx_fn_t);
esp_err_t __wrap_esp_wifi_remote_channel_set(wifi_interface_t ifx,void *h,esp_remote_channel_tx_fn_t callback){
  if(ifx==WIFI_IF_AP)apChannel=h;
  return __real_esp_wifi_remote_channel_set(ifx,h,callback);
}
esp_err_t __real_esp_wifi_remote_channel_rx(void *,void *,void *,size_t);
esp_err_t __wrap_esp_wifi_remote_channel_rx(void *h,void *data,void *owned,size_t len){
  bool ap=h==apChannel.load();if(ap){++rx;if(dhcp(data,len))++dhcpRx;}
  auto result=__real_esp_wifi_remote_channel_rx(h,data,owned,len);
  if(ap&&result!=ESP_OK)++rxErrors;
  return result;
}
int __real_esp_wifi_internal_tx(wifi_interface_t,void *,uint16_t);
int __wrap_esp_wifi_internal_tx(wifi_interface_t ifx,void *data,uint16_t len){
  if(ifx==WIFI_IF_AP){++tx;if(dhcp(data,len))++dhcpTx;}
  auto result=__real_esp_wifi_internal_tx(ifx,data,len);
  if(ifx==WIFI_IF_AP&&result!=ESP_OK)++txErrors;
  return result;
}
esp_err_t __real_esp_wifi_internal_tx_by_ref(wifi_interface_t,void *,size_t,void *);
esp_err_t __wrap_esp_wifi_internal_tx_by_ref(wifi_interface_t ifx,void *data,size_t len,void *ref){
  if(ifx==WIFI_IF_AP){++tx;if(dhcp(data,len))++dhcpTx;}
  auto result=__real_esp_wifi_internal_tx_by_ref(ifx,data,len,ref);
  if(ifx==WIFI_IF_AP&&result!=ESP_OK)++txErrors;
  return result;
}
esp_err_t __real_esp_wifi_internal_reg_rxcb(wifi_interface_t,wifi_rxcb_t);
esp_err_t __wrap_esp_wifi_internal_reg_rxcb(wifi_interface_t ifx,wifi_rxcb_t fn){
  if(ifx==WIFI_IF_AP){if(fn)++bindings;else ++clears;}
  return __real_esp_wifi_internal_reg_rxcb(ifx,fn);
}
void rf_wifi_packet_diagnostics(){
  Serial.printf("AP PACKETS rx=%u rxErrors=%u tx=%u txErrors=%u dhcpRx=%u dhcpTx=%u bindings=%u clears=%u\n",
    rx.load(),rxErrors.load(),tx.load(),txErrors.load(),dhcpRx.load(),dhcpTx.load(),bindings.load(),clears.load());
  struct Snapshot {int apIndex=-1;unsigned count=0;struct {unsigned index,port;uint32_t ip;} rows[8];} snapshot;
  esp_netif_tcpip_exec([](void *ctx)->esp_err_t{
    auto &s=*static_cast<Snapshot *>(ctx);
    auto ap=esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if(ap)s.apIndex=esp_netif_get_netif_impl_index(ap);
    for(auto p=udp_pcbs;p&&s.count<8;p=p->next)if(p->local_port==67){
      s.rows[s.count++]={p->netif_idx,p->local_port,ip4_addr_get_u32(ip_2_ip4(&p->local_ip))};
    }
    return ESP_OK;
  },&snapshot);
  Serial.printf("AP DHCP sockets=%u apIndex=%d\n",snapshot.count,snapshot.apIndex);
  for(unsigned i=0;i<snapshot.count;++i)Serial.printf("AP DHCP socket index=%u port=%u ip=%s\n",snapshot.rows[i].index,snapshot.rows[i].port,IPAddress(snapshot.rows[i].ip).toString().c_str());
}
}

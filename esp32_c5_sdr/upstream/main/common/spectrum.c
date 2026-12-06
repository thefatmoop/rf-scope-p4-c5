/* Portable on-chip spectra for targets without a validated continuous backend.
 * Each frame is an independent snapshot. Frame indices use elapsed wall time,
 * and flag bit 3 explicitly marks the gaps between acquisitions. */
#include "spectrum.h"
#include "spectrum_dc.h"
#include "spectrum_stats.h"
#include "esp_cpu.h"
#include "burst_serial.h"
#include "dsps_fft2r.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../../../shared/rf_sweep.h"
#if CONFIG_IDF_TARGET_ESP32C5
#include "fft_r4_sc16.h"
#endif

#if CONFIG_IDF_TARGET_ESP32C61
#define MAX_FFT 1024u
#else
#define MAX_FFT 2048u
#endif
#define HEADER_BYTES 28u
#if CONFIG_IDF_TARGET_ESP32C2
/* Quiescent during RF capture; keep heap/stacks in the other SRAM banks. */
#define SPEC_STORAGE __attribute__((section(".c2_spectrum"),aligned(16)))
#elif CONFIG_IDF_TARGET_ESP32C5
/* The C5 extensions need the SRAM below the dump bank. The workspace lives in
 * the upper quarter of the dump bank, above every spectrum snapshot; longer
 * captures and continuous runs may overwrite it, so it is rebuilt per run. */
#define SPEC_STORAGE __attribute__((section(".c5_spectrum"),aligned(16)))
#define SPEC_REBUILD_WORKSPACE 1
#else
#define SPEC_STORAGE
#endif
static int16_t fft_data[2 * MAX_FFT] __attribute__((aligned(16))) SPEC_STORAGE;
static int16_t window[MAX_FFT] SPEC_STORAGE;
static float powers[MAX_FFT] SPEC_STORAGE;
static uint8_t frame[HEADER_BYTES + MAX_FFT + 4] SPEC_STORAGE;
static unsigned setup_n;
static bool ready;
spectrum_workspace_t spectrum_workspace(void) {
    setup_n=0;
    return (spectrum_workspace_t){fft_data,window,powers,frame};
}

static int16_t twiddles[MAX_FFT] __attribute__((aligned(16))) SPEC_STORAGE;
bool spectrum_fft_init(void) {
    if(!ready) ready=dsps_fft2r_init_sc16(twiddles,MAX_FFT)==ESP_OK;
    return ready;
}

static const unsigned rates[] = {
#if CONFIG_IDF_TARGET_ESP32H2
    0, 0, 0, 0, 0, 0, 16000000, 32000000, 10666667, 6400000
#elif CONFIG_IDF_TARGET_ESP32C3 || CONFIG_IDF_TARGET_ESP32C6
    80000000
#elif CONFIG_IDF_TARGET_ESP32 || CONFIG_IDF_TARGET_ESP32S2 || CONFIG_IDF_TARGET_ESP32C2
    80000000, 40000000, 0, 0, 0, 0, 16000000
#else
    80000000, 40000000, 20000000, 10000000, 8000000, 4000000
#if CONFIG_IDF_TARGET_ESP32C5
    ,2000000,8000000,16000000,26666667 /* NSPEC FIR profiles, not hardware dividers. */
#endif
#endif
};
static unsigned rate_hz(unsigned code) {
    return code < sizeof(rates)/sizeof(rates[0]) ? rates[code] : 0;
}
static bool send_text(const char *s) { return burst_serial_send(s, strlen(s)); }
static void put16(unsigned at, uint16_t v) { frame[at]=v; frame[at+1]=v>>8; }
static void put32(unsigned at, uint32_t v) { put16(at,v); put16(at+2,v>>16); }
static void put64(unsigned at, uint64_t v) { put32(at,v); put32(at+4,v>>32); }
static unsigned reverse(unsigned x, unsigned bits) {
    unsigned r=0; while(bits--) {r=(r<<1)|(x&1); x>>=1;} return r;
}
static int16_t clamp16(int32_t v) {return v>32767?32767:v< -32768?-32768:v;}

static void capabilities(void) {
    send_text("SPECINFO {\"continuous\":false,\"transports\":["
#if CONFIG_IDF_TARGET_ESP32C2
              "\"UART\""
#else
              "\"USB\",\"UART\""
#endif
              "],\"profiles\":[");
    bool first=true;
    for(unsigned r=0;r<sizeof(rates)/sizeof(rates[0]);r++) if(rates[r]
#if CONFIG_IDF_TARGET_ESP32C5
        && r<6
#endif
    ) {
        for(unsigned n=256;n<=MAX_FFT;n*=2) {
            char text[96];
            snprintf(text,sizeof(text),"%s[%u,%u,%u,1,1,%u]",first?"":",",rates[r],r,n,
#if CONFIG_IDF_TARGET_ESP32C61 || CONFIG_IDF_TARGET_ESP32C6 || CONFIG_IDF_TARGET_ESP32C3
                     n==256 && burst_serial_port()!=BURST_SERIAL_UART
#else
                     0u
#endif
            );
            send_text(text); first=false;
        }
    }
    send_text("]}\n");
}

bool spectrum_command(const char *line, unsigned frequency_mhz, spectrum_acquire_fn acquire) {
    unsigned dc_mode;char dc_extra;
    if(!strcmp(line,"DC?")){char text[16];snprintf(text,sizeof(text),"DC %u\n",spectrum_dc_mode);send_text(text);return true;}
    if(sscanf(line,"DC %u %c",&dc_mode,&dc_extra)==1 && dc_mode<2){spectrum_dc_mode=dc_mode;send_text("OK\n");return true;}
    if(!strcmp(line,"SPECINFO?")) {capabilities();return true;}
    bool narrow=false;
#if CONFIG_IDF_TARGET_ESP32C5
    narrow=!strncmp(line,"NSPEC ",6);
    if(narrow)++line;
#endif
    if(strncmp(line,"SPEC ",5)) return false;
    unsigned ms,stride,units,det,rate,n,stats=0; char extra;
    int fields=sscanf(line,"SPEC %u %u %u %u %u %u %u %c",&ms,&stride,&units,&det,&rate,&n,&stats,&extra);
    if((fields!=6 && fields!=7) || stats>1 || ms>86400000u || stride!=1 || !units || units>8 || det>1 ||
       !rate_hz(rate) || n<256 || n>MAX_FFT || (n&(n-1))
#if CONFIG_IDF_TARGET_ESP32C5
       || (narrow?(rate<6 || rate>9 || !((frequency_mhz>=2130&&frequency_mhz<=2730)||(frequency_mhz>=4790&&frequency_mhz<=5990))):rate>=6)
#endif
       ) {
        send_text("ERR spec_args\n");return true;
    }
#ifdef SPEC_REBUILD_WORKSPACE
    dsps_fft2r_deinit_sc16();ready=false;setup_n=0;
#endif
    spectrum_fft_init();
    if(!ready) {send_text("ERR spectrum_memory\n");return true;}
    if(setup_n!=n) {
        for(unsigned j=0;j<n;j++) window[j]=(int16_t)lrintf(16383.5f*(1-cosf(2*M_PI*j/n)));
        setup_n=n;
    }
    unsigned log2n=0;while((1u<<log2n)<n)log2n++;
    char text[192];
    snprintf(text,sizeof(text),"SPEC %u %u %u %u\n",n,rate_hz(rate),n,frequency_mhz);
    if(!send_text(text)) return true;
    int64_t start=esp_timer_get_time(),yield_at=start;
    uint32_t frames=0,ffts=0,status=0;uint64_t pairs=0;
    bool stopped=false;
    spectrum_dc_t dc={0};spectrum_stats_t telemetry;spectrum_stats_init(&telemetry);
    do {
        if(burst_serial_stop_requested()) {stopped=true;break;}
        memset(powers,0,n*sizeof(*powers));
        uint64_t index=(uint64_t)(esp_timer_get_time()-start)*rate_hz(rate)/1000000u;
        uint8_t gain=0;
        uint32_t busy_start=esp_cpu_get_cycle_count();
        for(unsigned u=0;u<units;u++) {
            const uint32_t *words; unsigned elapsed;
            if(!acquire(n,rate,&words,&elapsed)) {status=1;break;}
            if(!u) gain=words[0]>>20;
            for(unsigned j=0;j<n;j++) {
                int32_t i=((int32_t)(words[j]<<22)>>22), q=((int32_t)(words[j]<<12)>>22);
                fft_data[2*j]=clamp16((i*window[j])>>9);
                fft_data[2*j+1]=clamp16((q*window[j])>>9);
            }
            /* The ANSI kernel rounds correctly on all architectures. */
            dsps_fft2r_sc16_ansi(fft_data,n);
#if CONFIG_IDF_TARGET_ESP32C5
            // Fine tuning removes the raw LO DC before mixing. Do not notch
            // the new, digitally selected center (which contains real RF).
            extern int c5_spectrum_shift_khz;
            if(!c5_spectrum_shift_khz)
#endif
            spectrum_dc_apply(&dc,fft_data,n);
            for(unsigned j=0;j<n;j++) {
                float re=fft_data[2*j],im=fft_data[2*j+1],p=re*re+im*im;
                unsigned k=reverse(j,log2n);
                powers[k]=det?fmaxf(powers[k],p):powers[k]+p;
            }
            ffts++;pairs+=n;
        }
        if(status) break;
        memcpy(frame,"SPC1",4);put32(4,frames);put64(8,index);put32(16,n*units);
        put16(20,units);frame[22]=8|(det?1:0);frame[23]=gain;put16(24,0);
        frame[26]=log2n;frame[27]=2;
        for(unsigned j=0;j<n;j++) {
            float p=det?powers[j]:powers[j]/units;
            float db=p>1?20*log10f(p):0;
            frame[HEADER_BYTES+j]=db>=255?255:(uint8_t)(db+0.5f);
        }
        put32(HEADER_BYTES+n,esp_rom_crc32_le(0,frame,HEADER_BYTES+n));
        telemetry.busy+=(uint32_t)(esp_cpu_get_cycle_count()-busy_start);
        if(!burst_serial_send(frame,HEADER_BYTES+n+4)) {status=7;break;}
        frames++;
        if(stats)spectrum_stats_emit(&telemetry,n,rate_hz(rate),ffts,0,0,0,0,burst_serial_send);
        if(esp_timer_get_time()-yield_at>=20000) {vTaskDelay(1);yield_at=esp_timer_get_time();}
    } while(!ms || esp_timer_get_time()-start<(int64_t)ms*1000);
    snprintf(text,sizeof(text),"SPECEND %u 0 %u %"PRIu64" %"PRIi64" 0 0 %u 0 0 %u %u\n",
             (unsigned)status,(unsigned)ffts,pairs,esp_timer_get_time()-start,(unsigned)frames,(unsigned)ffts,stopped);
    send_text(text);return true;
}

#if CONFIG_IDF_TARGET_ESP32C5
// A complete, frequency-tagged panorama is emitted only after every hop succeeds.
// Reuse the normal Hann FFT and its normalization, preserving the fixed view.
static uint32_t sweep_thresholds[256];
static bool sweep_thresholds_ready;
static uint8_t sweep_encode(uint32_t power) {
    if(!power)return 0;
    unsigned lo=0,hi=255;
    while(lo<hi){unsigned mid=(lo+hi+1)/2;if(power>=sweep_thresholds[mid])lo=mid;else hi=mid-1;}
    return (uint8_t)lo;
}
bool spectrum_sweep_command(const char *line,spectrum_acquire_fn acquire,spectrum_tune_fn tune) {
    if(!strcmp(line,"P4SWEEP?")){send_text("P4SWEEP 1 2048 80000000 16000\n");return true;}
    if(strncmp(line,"P4SWEEP ",8))return false;
    unsigned center,width,n;int gain;char extra;
    if(sscanf(line,"P4SWEEP %u %u %d %u %c",&center,&width,&gain,&n,&extra)!=4 ||
       !rf_sweep_valid(center,width) || gain< -1 || gain>100 || n<256 || n>MAX_FFT || (n&(n-1))) {
        send_text("ERR sweep_args\n");return true;
    }
    rf_sweep_bin *map=malloc(RF_SWEEP_BINS*sizeof(*map));
    if(!map){send_text("ERR sweep_memory\n");return true;}
    for(unsigned x=0;x<RF_SWEEP_BINS;x++) {
        map[x]=rf_sweep_map(width,n,x);
        if(map[x].end<=map[x].first || map[x].end>n){free(map);send_text("ERR sweep_plan\n");return true;}
    }
    dsps_fft2r_deinit_sc16();ready=false;setup_n=0;
    for(unsigned j=0;j<n;j++)window[j]=(int16_t)lrintf(16383.5f*(1-cosf(2*M_PI*j/n)));
    setup_n=n;uint16_t *positions=(uint16_t *)twiddles;fft_r4_input_pos(positions,n);
    if(!sweep_thresholds_ready){
        for(unsigned j=1;j<256;j++)sweep_thresholds[j]=(uint32_t)ceil(pow(10.0,(j-0.5-71.422)/20.0));
        sweep_thresholds_ready=true;
    }
    char text[128];snprintf(text,sizeof(text),"P4SWEEP %u %u %d %u 2048\n",center,width,gain,n);
    bool sending=send_text(text),stopped=false;unsigned seq=0,status=0;
    int64_t yield_at=esp_timer_get_time();
    while(sending) {
        int64_t start=esp_timer_get_time();
        for(unsigned h=0;h<rf_sweep_hops(width);h++) {
            if(burst_serial_stop_requested()){stopped=true;break;}
            tune(rf_sweep_lo(center,width,h)/1000,gain);
            const uint32_t *words;unsigned elapsed;
            if(!acquire(n,0,&words,&elapsed)){status=1;break;}
            for(unsigned j=0;j<n;j++) {
                int32_t i=((int32_t)(words[j]<<22)>>22),q=((int32_t)(words[j]<<12)>>22);
                unsigned slot=2*positions[j];fft_data[slot]=clamp16((i*window[j])>>9);fft_data[slot+1]=clamp16((q*window[j])>>9);
            }
            fft_r4_sc16(fft_data,n);
            for(unsigned x=0;x<RF_SWEEP_BINS;x++)if(map[x].hop==h) {
                uint32_t peak=0;
                for(unsigned k=map[x].first;k<map[x].end;k++) {
                    unsigned j=(n/2+n-k)&(n-1);
                    int32_t re=fft_data[2*j],im=fft_data[2*j+1];uint32_t p=(uint32_t)(re*re)+(uint32_t)(im*im);if(p>peak)peak=p;
                }
                // Same half-dBFS encoding as the P4, including Hann coherent gain.
                frame[HEADER_BYTES+x]=sweep_encode(peak);
            }
            if(esp_timer_get_time()-yield_at>=20000){vTaskDelay(1);yield_at=esp_timer_get_time();}
        }
        if(stopped||status)break; // Never publish a partial/mixed panorama.
        memcpy(frame,"SWP1",4);put32(4,seq++);put32(8,center);put32(12,width);
        put32(16,(uint32_t)(esp_timer_get_time()-start));put16(20,rf_sweep_hops(width));
        frame[22]=1;frame[23]=0;put16(24,n);put16(26,RF_SWEEP_BINS);
        put32(HEADER_BYTES+RF_SWEEP_BINS,esp_rom_crc32_le(0,frame,HEADER_BYTES+RF_SWEEP_BINS));
        sending=burst_serial_send(frame,HEADER_BYTES+RF_SWEEP_BINS+4);
    }
    free(map);snprintf(text,sizeof(text),"SPECEND %u %u %u\n",status,seq,stopped);send_text(text);
    return true;
}
#endif

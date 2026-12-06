'use strict';

const $=id=>document.getElementById(id);

const gains=[-1,0,9,14,27,37,77,87,125,144,157,166,197,207,229,254,280,297,328,338,364,372,386,402,421,434,439,445,480,496];

const steps=[1000,10000,100000,1000000,25000000];

const stops=[[[0,0,0],[0,7,32],[4,38,112],[0,132,209],[139,207,112],[255,232,63]],[[0,0,0],[0,7,32],[4,38,112],[17,89,190],[104,179,245],[248,252,255]],[[0,0,0],[0,7,32],[4,38,112],[36,77,165],[224,91,24],[255,191,78]],[[0,0,0],[0,7,32],[4,38,112],[56,57,155],[186,39,64],[255,57,32]]];

const clamp=(v,lo,hi)=>Math.min(hi,Math.max(lo,v));

let state=null,ws=null,ready=false,connectionGeneration=0,retry=500,reconnectTimer=0,frequencyDirty=false;
let localTakeover=false,remoteOwnerBusy=false,manualReconnectBusy=false,remoteHealthPromise=null,leaving=false;
let otaBusy=false;
const otaDisabledControls=new Map();
let listenController=null,decodeController=null,p4ListenController=null,otaController=null;
let dataLinkMode=localStorage.getItem('rf-data-link')||'auto',rawTransport='none',rawRtc=null,rawStopPromise=Promise.resolve();
const useRowCodec=new URLSearchParams(location.search).get('wire')!=='plain';
const requestedChunkPayload=useRowCodec&&new URLSearchParams(location.search).get('chunk')!=='984'?1152:984;
if(!['auto','realtime','compatible'].includes(dataLinkMode))dataLinkMode='auto';
$('dataLink').value=dataLinkMode;

let jobs=[],busy=false,waiters=[],lastStateAt=0,ackPending=0,packetQueue=[],remoteGapUntil=0;

let viewEpoch=0,binsCount=1024,latest=null,held=null,records=[],pendingRecords=[],lastSequence=0,lastAt=0,advance=0,pendingGap=false;
const HISTORY_QUEUE_LIMIT=180,HISTORY_PAINT_BUDGET=6;
let pendingLive=null,lastLiveSequence=null,lastHistoryQueued=null,lastHistoryAccepted=null,lastLiveArrival=0,streamVersion=0,pendingConfigGap=false;
let liveCaptureToSendMs=0,liveReceiveToPaintMs=0,liveArrivalGapMs=0,lastPacketAt=0,maxPacketGapMs=0,packetBytes=0,historyOverflow=0;

let raw=null,gapRows=null,head=0,filled=0,columns=0,historyHeight=0,pending=null,pooled=null,rowImage=null,rowPixels=null;
let batchImage=null,batchPixels=null,unpaintedRows=0;

let lut=new Uint32Array(256),off=document.createElement('canvas'),offctx=off.getContext('2d',{alpha:false});

const waterfall=$('waterfall'),wf=waterfall.getContext('2d',{alpha:false});

const spectrum=$('spectrum'),sc=spectrum.getContext('2d',{alpha:false});

let hoverPoint=null;

function hideHover(){hoverPoint=null;$('hoverMarker').hidden=$('hoverFrequency').hidden=true;}

function updateHover(){

  if(!state||!hoverPoint)return;

  const box=spectrum.getBoundingClientRect(),x=hoverPoint.x-box.left,y=hoverPoint.y-box.top;

  if(!box.width||x<0||x>box.width||y<0||y>box.height){hideHover();return;}

  const label=$('hoverFrequency'),marker=$('hoverMarker');

  label.textContent=((state.center+(x/box.width-.5)*state.span)/1e6).toFixed(6)+' MHz';

  label.hidden=marker.hidden=false;marker.style.left=x+'px';

  label.style.left=clamp(x+12,4,Math.max(4,box.width-label.offsetWidth-4))+'px';

}

let specImage=null,specPixels=null,dirty=true,historyDirty=true,resizeTimer=0,lastPaint=0,frameCount=0,fpsAt=performance.now(),sourceFrames=0,sourceAt=performance.now(),sourceFps=0;

let displayRate=Number(localStorage.getItem('rf-rate'));

if(![15,25,30].includes(displayRate))displayRate=30;

$('displayRate').value=String(displayRate);

class PeakReadout {

  constructor(){this.clear();}

  clear(){this.valid=false;this.value=-120;this.binsCount=0;this.at=0;this.sequence=0;}

  update(record){

    const elapsed=(record.at-this.at)>>>0;

    const reset=!this.valid||this.binsCount!==record.data.length||record.gap||elapsed>(record.sweep?10000:200)||((record.sequence-this.sequence)>>>0)!==1;

    // Numeric text only: instant rise, 12 dB/s fall in capture time.

    // The graph, waterfall, and peak hold keep their original raw samples.

    let peak=0;for(const value of record.data)peak=Math.max(peak,value);

    const inputDb=peak*.5-120;

    this.value=reset?inputDb:Math.max(inputDb,this.value-elapsed*.012);

    this.valid=true;this.binsCount=record.data.length;this.at=record.at;this.sequence=record.sequence;

  }

}

const numericPeak=new PeakReadout();

function rtlSource(source){return source===0||source===4;}
function sourceControls(){

  const s3=state.source===1,lr=state.source===2,c5=state.source===3;

  function options(id,values,label){$(id).replaceChildren();for(const value of values){const o=document.createElement('option');o.value=value;o.textContent=label(value);$(id).append(o);}}

  options('gain',c5?[-1,...Array.from({length:11},(_,i)=>i*10)]:lr?[-1,...Array.from({length:13},(_,i)=>i+1)]:s3?[-1,...Array.from({length:83},(_,i)=>i)]:gains,v=>v<0?'AUTO':c5?v+'% / Calibrated gain range':lr?v+' / '+(v===1?'Lowest gain':v===13?'Highest gain':'Gain step'):s3?v+' / Gain index':(v/10).toFixed(1)+' dB');

  $('c5SweepControls').hidden=!c5;$('rtlGainControls').hidden=s3||lr||c5;$('lrGainNote').hidden=!lr;

  options('step',c5?[2,3,4]:(s3||lr)?[0,1,2,3,4]:[0,1,2,3],v=>steps[v]>=1e6?steps[v]/1e6+' MHz':steps[v]/1000+' kHz');

  options('span',c5?[1e6,5e6,10e6,20e6,40e6,80e6,160e6,320e6,600e6,1200e6]:lr?[25000,50000,100000]:s3?[1e6,2e6,5e6,10e6,20e6,40e6,60e6]:[25000,50000,100000,200000,500000,1e6,1.6e6,2e6,3.2e6,5e6,10e6,30e6],v=>v>=1e6?v/1e6+' MHz'+(((c5&&v>40e6)||(!s3&&!lr&&!c5&&v>3.2e6))?' / SWEEP':''):v/1000+' kHz');

  options('fft',(s3||lr||c5)?[256,512,1024,2048]:[256,512,1024,2048,4096],v=>v+' / '+({256:'Fast timing',512:'Fast',1024:'Balanced',2048:'Detailed',4096:'Fine detail'})[v]);

  $('measurementNote').textContent=state.source===4?'HamItUpV2: enable UP or UP+AMP on the converter. RF range 300 Hz–65 MHz. All frequencies are antenna RF; the SDR tunes RF + 125 MHz automatically. AMP is optional. Views extending outside this RF range include unsupported spectrum. ':c5?'C5: 2130–2730 or 4790–5990 MHz, experimental ranges; 100 kHz digital tuning preserves the calibrated RF path. AUTO or 0–100% in 10% steps of the calibrated gain table (not dB). Both bands: filtered 1/5/10/20 MHz views use 2/8/16/26.667 MS/s. 1 MHz gives 977 Hz/bin at 2048 FFT; 40 MHz uses native 80 MS/s. Snapshot FFTs have capture gaps; levels are relative dBFS.':lr?'LR2021: 125 kS/s I/Q, continuous 100-2700 MHz experimental tuning (W12 front-end sensitivity varies). AUTO or manual gain steps 1-13; RX boost and antenna routing follow the band: LF below 1500 MHz, HF from 1500 MHz. Coverage counts analyzed samples; capture gaps are marked. Levels are relative dBFS.':s3?'S3 coverage is the fraction of RF samples analyzed by FFT, not duty cycle. Gain is a PHY table index. Extended tuning (1850–2750 MHz) is experimental; sensitivity is best near 2.4 GHz. Levels are relative dBFS.':'Nooelec: 2 MHz displays a 2.4 MS/s capture. 3.2 MHz is full-width capture at 3.2 MS/s; filter edges and the center DC notch remain visible. Use a narrower view for listening/decoding. 5/10 MHz SWEEP for faster updates; 30 MHz for slower surveys. Each sweep stitches sequential captures at 2.048 MS/s; FFT up to 4096. Click a signal to focus at 1.6 MHz. Manual gain keeps hops comparable. Sweep timing is not continuous duty; short bursts can be missed. Auto Level fits recent signals once. Duty counts captured FFT windows above the threshold near the center, over up to five seconds. Values are relative dBFS, not calibrated dBm.';

}

function tuneLimit(value){value=clamp(value,state.minFrequency,state.maxFrequency);if(state.source===3){if(value>2730e6&&value<4790e6)value=value<3760e6?2730e6:4790e6;return Math.round(value/1e5)*1e5;}return !rtlSource(state.source)?Math.round(value/1000)*1000:Math.round(value);}





function paletteColor(value,id){const p=clamp(value,0,1)*5,a=Math.min(4,Math.floor(p)),t=p-a;

  const rgb=stops[id]||stops[1];

  const r=Math.floor(rgb[a][0]+t*(rgb[a+1][0]-rgb[a][0]))>>3;

  const g=Math.floor(rgb[a][1]+t*(rgb[a+1][1]-rgb[a][1]))>>2;

  const b=Math.floor(rgb[a][2]+t*(rgb[a+1][2]-rgb[a][2]))>>3;

  return (0xff000000|Math.floor(b*255/31)<<16|Math.floor(g*255/63)<<8|Math.floor(r*255/31))>>>0;

}

function rebuildPalette(){if(!state)return;for(let i=0;i<256;i++)lut[i]=paletteColor((i*.5-120-state.floor)/state.range,state.palette);

  for(const id of ['legend','palettePreview']){const canvas=$(id),ctx=canvas.getContext('2d'),im=ctx.createImageData(256,8),px=new Uint32Array(im.data.buffer);for(let y=0;y<8;y++)for(let x=0;x<256;x++)px[y*256+x]=paletteColor(x/255,state.palette);ctx.putImageData(im,0,0);}

  if(raw)unpaintedRows=historyHeight;

  historyDirty=dirty=true;

}

function resetHistory(){head=filled=0;advance=0;lastAt=lastSequence=0;pendingGap=false;if(raw)raw.fill(0);if(gapRows)gapRows.fill(0);if(pending)pending.fill(0);offctx.fillStyle='#000';offctx.fillRect(0,0,columns,historyHeight);unpaintedRows=0;historyDirty=true;}

function resetView(epoch,bins=binsCount){viewEpoch=epoch;binsCount=bins;records=[];pendingRecords=[];pendingLive=null;lastLiveSequence=lastHistoryQueued=lastHistoryAccepted=null;lastLiveArrival=0;latest=held=null;numericPeak.clear();allocateHistory();resetHistory();dirty=true;}

function allocateHistory(){columns=Math.max(1,Math.min(binsCount,waterfall.width));historyHeight=Math.max(1,waterfall.height);off.width=columns;off.height=historyHeight;offctx.imageSmoothingEnabled=false;raw=new Uint8Array(columns*historyHeight);gapRows=new Uint8Array(historyHeight);pending=new Uint8Array(columns);pooled=new Uint8Array(columns);rowImage=offctx.createImageData(columns,1);rowPixels=new Uint32Array(rowImage.data.buffer);batchImage=offctx.createImageData(columns,Math.min(32,historyHeight));batchPixels=new Uint32Array(batchImage.data.buffer);unpaintedRows=0;}

function resizePlots(){const dpr=Math.min(devicePixelRatio||1,2);
  for(const canvas of [spectrum,waterfall]){
    const bounds=canvas.getBoundingClientRect(),width=clamp(Math.round(bounds.width*dpr),1,4096),height=clamp(Math.round(bounds.height*dpr),1,canvas===waterfall?2048:700);
    if(canvas.width===width&&canvas.height===height&&(canvas===spectrum?specImage:raw))continue;
    canvas.width=width;canvas.height=height;
    if(canvas===spectrum){sc.imageSmoothingEnabled=false;specImage=sc.createImageData(width,height);specPixels=new Uint32Array(specImage.data.buffer);dirty=true;}
    else{wf.imageSmoothingEnabled=false;allocateHistory();resetHistory();if(state)for(const record of records)appendHistory(record);}
  }
  updateHover();

}

function pool(data,dest){if(data.length===dest.length){dest.set(data);return;}const ratio=data.length/dest.length;for(let x=0;x<dest.length;x++){const a=Math.floor(x*ratio),b=Math.max(a+1,Math.floor((x+1)*ratio));let peak=0;for(let i=a;i<b&&i<data.length;i++)peak=Math.max(peak,data[i]);dest[x]=peak;}}

function writeRow(values,gap){head=(head+historyHeight-1)%historyHeight;const start=head*columns;if(values)raw.set(values,start);else raw.fill(0,start,start+columns);gapRows[head]=(gap?1:0)|(values?0:2);

  filled=Math.min(historyHeight,filled+1);unpaintedRows=Math.min(historyHeight,unpaintedRows+1);historyDirty=true;

}

function appendHistory(record){if(!state||!columns)return;const elapsed=lastAt?(record.at-lastAt)>>>0:record.interval/1000;

  const gap=!!record.gap||(lastSequence&&((record.sequence-lastSequence)>>>0)!==1)||elapsed>(state.sweep?10000:200);

  lastAt=record.at;lastSequence=record.sequence;pool(record.data,pooled);for(let i=0;i<columns;i++)pending[i]=Math.max(pending[i],pooled[i]);pendingGap=pendingGap||gap;

  advance+=Math.min(elapsed,state.speed*1000)*historyHeight/(state.speed*1000);const count=Math.min(historyHeight,Math.floor(advance));advance-=Math.floor(advance);

  for(let i=0;i<count;i++)writeRow(gap&&i<count-1?null:pending,pendingGap);

  if(count){pending.fill(0);pendingGap=false;}if(gap)remoteGapUntil=performance.now()+5000;

}

function newerSequence(sequence,previous){return previous===null||((sequence-previous)>>>0)>0&&((sequence-previous)>>>0)<0x80000000;}

function acceptRecord(record,roles=6){if(state?.paused)return false;record.sweep=!!state?.sweep;
  if((roles&4)&&newerSequence(record.sequence,lastHistoryAccepted)){
    lastHistoryAccepted=record.sequence;records.push(record);while(records.length>4096||(records.length>1&&((record.at-records[0].at)>>>0)>41000))records.shift();appendHistory(record);
    if(state?.hold){if(!held||held.length!==record.data.length)held=record.data.slice();else for(let i=0;i<held.length;i++)held[i]=Math.max(held[i],record.data[i]);dirty=true;}
  }
  if(!(roles&2)||!newerSequence(record.sequence,lastLiveSequence))return false;
  lastLiveSequence=record.sequence;latest=record.data;numericPeak.update(record);sourceFrames++;dirty=true;
  liveCaptureToSendMs=record.captureToSendMs||0;liveReceiveToPaintMs=record.receivedAt===undefined?0:Math.max(0,performance.now()-record.receivedAt);
  return true;
}

function queueHistory(record){if(!newerSequence(record.sequence,lastHistoryQueued))return false;lastHistoryQueued=record.sequence;pendingRecords.push(record);
  if(pendingRecords.length>HISTORY_QUEUE_LIMIT){const lost=pendingRecords.length-HISTORY_QUEUE_LIMIT;pendingRecords.splice(0,lost);historyOverflow+=lost;pendingRecords[0].gap=true;remoteGapUntil=performance.now()+5000;}
  return true;
}

// RFSv4 rows are independently decodable after a lost packet or a retune.
// Reject an invalid batch before any of its rows enter the display history.
function unpackSpectrumRow(payload,bins){
  if(payload.length===bins)return payload;
  const data=new Uint8Array(bins);
  let pos=0;
  for(let first=0;first<bins;first+=32){
    const count=Math.min(32,bins-first),width=payload[pos++];
    if(width===8){
      if(pos+count>payload.length)return null;
      data.set(payload.subarray(pos,pos+count),first);pos+=count;continue;
    }
    if(width===undefined||width>7||pos+1+Math.ceil(count*width/8)>payload.length)return null;
    const minimum=payload[pos++];
    if(!width){data.fill(minimum,first,first+count);continue;}
    const mask=(1<<width)-1;
    let bits=0,available=0;
    for(let i=first;i<first+count;i++){
      if(available<width){bits|=payload[pos++]<<available;available+=8;}
      const value=minimum+(bits&mask);
      if(value>255)return null;
      data[i]=value;bits>>>=width;available-=width;
    }
    if(bits)return null;
  }
  return pos===payload.length?data:null;
}

function packedSpectrumRows(view,count,bins){
  const rows=[];
  let at=48;
  for(let i=0;i<count;i++){
    if(at+16>view.byteLength)return null;
    const length=view.getUint16(at+14,true);
    if(!length||length>bins||at+16+length>view.byteLength)return null;
    const data=unpackSpectrumRow(new Uint8Array(view.buffer,at+16,length),bins);
    if(!data)return null;
    rows.push({at,data});at+=16+length;
  }
  return at===view.byteLength?rows:null;
}

function consumePacket(buffer,receivedAt=performance.now()){const v=new DataView(buffer);if(buffer.byteLength<48||v.getUint32(0,true)!==0x31534652||![1,2,3,4].includes(v.getUint16(4,true)))return;

  const version=v.getUint16(4,true),epoch=v.getUint32(8,true),revision=v.getUint32(12,true),count=v.getUint16(32,true),bins=v.getUint16(30,true),flags=v.getUint16(34,true),sentAt=v.getUint32(36,true);

  if(!bins||bins>4096||!count||count>4||buffer.byteLength>48+count*(16+bins))return;
  if(version<4&&buffer.byteLength!==48+count*(16+bins))return;
  if(version===4&&v.getUint16(6,true)!==48)return;

  if(state&&revision<state.receiverRevision||epoch<viewEpoch)return;
  // Unordered raw data can beat its configuration TEXT message. Wait rather
  // than put a new receiver/frequency under an old axis, then mark the gap.
  if(!state||revision>state.receiverRevision||(Number.isFinite(state.epoch)&&epoch>state.epoch)){pendingConfigGap=true;return;}

  const packed=version===4?packedSpectrumRows(v,count,bins):null;
  if(version===4&&!packed)return;
  if(epoch!==viewEpoch||bins!==binsCount)resetView(epoch,bins);
  if(lastPacketAt)maxPacketGapMs=Math.max(maxPacketGapMs,receivedAt-lastPacketAt);lastPacketAt=receivedAt;packetBytes+=buffer.byteLength;streamVersion=version;
  const configGap=pendingConfigGap;let historyGap=!!flags||configGap;
  for(let i=0;i<count;i++){const at=packed?packed[i].at:48+i*(16+bins),rowFlags=v.getUint16(at+12,true),roles=version<3?6:rowFlags&6;if(!roles)continue;
    const captureAt=v.getUint32(at+4,true),age=(sentAt-captureAt)>>>0;
    const record={sequence:v.getUint32(at,true),at:captureAt,interval:v.getUint32(at+8,true),sweep:!!state?.sweep,gap:!!(rowFlags&1)||configGap,receivedAt,captureToSendMs:age<0x80000000?age:0,data:packed?packed[i].data:new Uint8Array(buffer,at+16,bins)};
    if(roles&4){if(historyGap)record.gap=true;if(queueHistory(record)){historyGap=false;pendingConfigGap=false;}}
    if((roles&2)&&newerSequence(record.sequence,lastLiveSequence)&&(!pendingLive||newerSequence(record.sequence,pendingLive.sequence))){pendingLive=record;liveArrivalGapMs=lastLiveArrival?receivedAt-lastLiveArrival:0;lastLiveArrival=receivedAt;}
  }

}

function pixel(x,y,color,width){specPixels[y*width+x]=color;}

// All calls join adjacent columns inside the plot. Split the original integer
// Bresenham line at its midpoint, retaining exactly the same staircase pixels.
function traceColumn(x,y0,y1,color,width,dashed=false){
  const distance=Math.abs(y1-y0),stride=y1>=y0?width:-width;
  const first=Math.max(1,(distance+1)>>1);
  let at=y0*width+x-1;
  if(!dashed||(x-1)%4<2)for(let i=0;i<first;i++,at+=stride)specPixels[at]=color;
  if(!dashed||x%4<2){
    at=distance?(y0*width+x+first*stride):(y1*width+x);
    const count=distance?distance+1-first:1;
    for(let i=0;i<count;i++,at+=stride)specPixels[at]=color;
  }
}

let spectrumRaster=null;
function drawSpectrum(){
  if(!specPixels||!state)return;
  const w=spectrum.width,h=spectrum.height,width=latest?Math.min(w,latest.length):0;
  let cache=spectrumRaster;
  const rebuild=!cache||cache.image!==specImage||cache.width!==width||cache.floor!==state.floor||
    cache.range!==state.range||cache.threshold!==state.threshold||cache.source!==state.source||
    cache.sweep!==state.sweep||cache.span!==state.span;
  if(rebuild){
    cache=spectrumRaster={image:specImage,width,floor:state.floor,range:state.range,threshold:state.threshold,
      source:state.source,sweep:state.sweep,span:state.span,top:0,bottom:h-1,
      current:new Uint8Array(width),peaks:new Uint8Array(width),y:new Uint16Array(256),bin:new Uint16Array(w)};
    for(let value=0;value<256;value++)cache.y[value]=clamp(Math.round(h-1-(value*.5-120-state.floor)*(h-1)/state.range),0,h-1);
    for(let x=0;x<w;x++)cache.bin[x]=Math.floor(x*width/w);
  }
  const peak='PEAK '+(state.receiver===2&&numericPeak.valid?numericPeak.value.toFixed(1)+' dBFS':'--');
  const label=$('peak');if(label.textContent!==peak)label.textContent=peak;
  if(!latest&&!rebuild)return;
  let current=latest,peaks=state.hold?held:null;
  if(current&&current.length!==width){pool(current,cache.current);current=cache.current;}
  if(peaks&&peaks.length!==width){pool(peaks,cache.peaks);peaks=cache.peaks;}
  let high=0,low=255;
  for(let i=0;i<width;i++){
    high=Math.max(high,current[i]);low=Math.min(low,current[i]);
    if(peaks){high=Math.max(high,peaks[i]);low=Math.min(low,peaks[i]);}
  }
  // Shading below both traces and the grid above both traces are unchanged.
  // Redraw the union of the previous and new ranges, including held peaks.
  const top=Math.min(cache.top,cache.y[high]),bottom=Math.max(cache.bottom,cache.y[low]);
  cache.top=cache.y[high];cache.bottom=cache.y[low];
  specPixels.fill(0xff0c0803,top*w,(bottom+1)*w);
  for(let k=0;k<=4;k++){const y=Math.round(k*(h-1)/4);if(y>=top&&y<=bottom)specPixels.fill(0xff2a2014,y*w,(y+1)*w);}
  for(let k=1;k<8;k++){const x=Math.round(k*w/8);if(x<w)for(let y=Math.ceil(top/5)*5;y<=bottom;y+=5)pixel(x,y,0xff2a2014,w);}
  if(current){
    let oldY=cache.y[current[0]];
    for(let x=0;x<w;x++){
      const y=cache.y[current[cache.bin[x]]];
      if(x%8===0)for(let i=y*w+x;i<(bottom+1)*w;i+=w)specPixels[i]=0xff422008;
      if(x)traceColumn(x,oldY,y,0xffffce83,w);
      oldY=y;
    }
    if(peaks){oldY=cache.y[peaks[0]];for(let x=1;x<w;x++){const y=cache.y[peaks[cache.bin[x]]];traceColumn(x,oldY,y,0xffaa8880,w,true);oldY=y;}}
  }
  if(rtlSource(state.source)&&!state.sweep){
    const threshold=clamp(Math.round(h-1-(state.threshold-state.floor)*(h-1)/state.range),0,h-1);
    if(threshold>=top&&threshold<=bottom)for(let x=0;x<w;x+=12)specPixels.fill(0xffa89c8a,threshold*w+x,threshold*w+Math.min(w,x+4));
    const half=Math.max(2,Math.round(5000*w/state.span));
    for(const x of [Math.round(w/2)-half,Math.round(w/2)+half])if(x>=0&&x<w)for(let y=Math.ceil(top/10)*10;y<=bottom;y+=10)pixel(x,y,0xff735324,w);
  }
  sc.putImageData(specImage,0,0,0,top,w,bottom-top+1);
}

function drawWaterfall(){
  if(!raw)return;
  let remaining=unpaintedRows,row=head;
  while(remaining){
    const limit=Math.min(remaining,historyHeight-row);
    let count=1;
    if(gapRows[row]&2){
      // A real capture gap can span an entire screen. Its empty rows all
      // share the floor colour and optional four-pixel loss marker.
      while(count<limit&&gapRows[row+count]===gapRows[row])count++;
      const zero=lut[0];offctx.fillStyle='rgb('+(zero&255)+','+(zero>>>8&255)+','+(zero>>>16&255)+')';
      offctx.fillRect(0,row,columns,count);
      if(gapRows[row]&1){offctx.fillStyle='#ffb545';offctx.fillRect(0,row,Math.min(4,columns),count);}
    }else{
      while(count<limit&&count<batchImage.height&&!(gapRows[row+count]&2))count++;
      const image=count===1?rowImage:batchImage,pixels=count===1?rowPixels:batchPixels;
      for(let r=0;r<count;r++){
        const offset=r*columns,src=(row+r)*columns;
        for(let x=0;x<columns;x++)pixels[offset+x]=lut[raw[src+x]];
        if(gapRows[row+r]&1)pixels.fill(0xff45b5ff,offset,offset+Math.min(4,columns));
      }
      offctx.putImageData(image,0,row,0,0,columns,count);
    }
    remaining-=count;row=(row+count)%historyHeight;
  }
  unpaintedRows=0;
  const tail=historyHeight-head;
  wf.drawImage(off,0,head,columns,tail,0,0,waterfall.width,tail);
  if(head)wf.drawImage(off,0,0,columns,head,0,tail,waterfall.width,head);
  historyDirty=false;
}

function axes(){if(!state)return;const axis=$('frequencyAxis');axis.replaceChildren();for(let i=0;i<5;i++){const label=document.createElement('span');label.textContent=((state.center-state.span/2+i*state.span/4)/1e6).toFixed(state.span<=100000?4:3);axis.append(label);}

  updateHover();

  $('powerAxis').replaceChildren();for(let i=0;i<5;i++){const label=document.createElement('span');label.textContent=Math.round(state.floor+state.range-i*state.range/4);$('powerAxis').append(label);}

  $('timeAxis').replaceChildren();for(let i=1;i<=3;i++){const label=document.createElement('span');label.style.top=(i*25)+'%';label.textContent=(state.speed*i/4).toFixed(1)+'s';$('timeAxis').append(label);}

  $('resolution').textContent=(state.sweep?'FFT '+Math.round(state.rate/state.fft)+' Hz / view '+Math.round(state.span/2048)+' Hz':Math.round(state.rate/state.fft)+' Hz/bin');$('historyLabel').textContent=state.speed+'s / SCREEN';$('floorLabel').textContent=state.floor;$('ceilingLabel').textContent=state.floor+state.range;

}

function notify(message){$('toast').textContent=message;$('toast').hidden=false;setTimeout(()=>$('toast').hidden=true,6000);}

function controlsReady(){return !otaBusy&&ready&&(rawTransport!=='rtc'||performance.now()-lastStateAt<=2500);}
function applyOtaBusyControls(){
  if(!otaBusy)return;
  for(const el of document.querySelectorAll('#reconnect,#dataLink,#wifiForm input,#wifiForm button,#networkList button,#startAP,#clientMode,#disableWifi,#confirmWifiOff,#wifiDialog .dialog-header button,#listenOpen,#decodeOpen,#listenPanel input,#listenPanel select,#listenPanel button,#decodePanel input,#decodePanel select,#decodePanel button')){
    if(!otaDisabledControls.has(el))otaDisabledControls.set(el,el.disabled);el.disabled=true;
  }
}
function enableControls(){const enabled=controlsReady();for(const el of document.querySelectorAll('#source,#controls button,#controls select,#tuneForm input,#peakHold,#clearHold,#levelsForm button,#levelsForm input')){if(el.id==='decodeOpen'||el.closest('#listenPanel')||el.closest('#decodePanel'))continue;el.disabled=!enabled;}for(const id of ['ifGain','rtlAgc'])$(id).disabled=!enabled||!rtlSource(state?.source)||state?.gain<0;$('thresholdInput').disabled=!enabled||!rtlSource(state?.source)||!!state?.sweep;$('duty').disabled=!enabled||state?.source!==1;for(const id of ['coverageNarrow','coverageFocus','coverageChannel','coverageWide'])$(id).disabled=!enabled||state?.source!==1;$('dataLink').disabled=otaBusy;applyOtaBusyControls();}

function acceptState(next){if(otaBusy||localTakeover)return;const previous=state;
  if(previous&&previous.token===next.token&&Number.isFinite(previous.uptime)&&Number.isFinite(next.uptime)&&next.uptime!==previous.uptime&&!newerSequence(next.uptime>>>0,previous.uptime>>>0))return;
  state=next;lastStateAt=performance.now();ready=true;retry=500;

  if(previous&&previous.token!==next.token){packetQueue=[];resetView(next.epoch);}

  if(!previous||previous.source!==state.source){sourceControls();frequencyDirty=false;}

  $('source').value=String(state.source);

  $('sourceNotice').hidden=!state.sourceFallback;

  $('sourceNotice').textContent=state.sourceFallback?'USB receiver unavailable. Nooelec settings restored. Connect the selected module and retry.':'';

  if(state.source!==1&&$('coverageDialog').open)$('coverageDialog').close();

  updateCoverage();
  $('sweepOpen').hidden=!rtlSource(state.source)&&state.source!==3;
  $('sweepOpen').dataset.active=String(!!state.sweep);
  $('sweepOpen').textContent=state.sweep?'SWEEP ON':'SWEEP';
  $('captureMode').dataset.sweep=String(!!state.sweep);
  $('captureMode').textContent=state.sweep?'SEQUENTIAL SWEEP / gaps between visits':rtlSource(state.source)?(state.span===3.2e6?'CONTINUOUS / FULL BAND · edge roll-off':'CONTINUOUS CAPTURE / one tuned window'):'SNAPSHOT CAPTURE / gaps between samples';
  if(previous&&previous.source!==state.source&&$('sweepDialog').open)$('sweepDialog').close();

  if(!previous&&!$('ssid').value)$('ssid').value=next.network.ssid;

  $('connectionText').textContent='CONNECTED';$('connectionDot').className='dot live';enableControls();

  if(state.epoch>viewEpoch)resetView(state.epoch);

  if(previous&&state.speed!==previous.speed){resetHistory();for(const record of records)appendHistory(record);}

  if(!previous||state.hold!==previous.hold||state.holdRevision!==previous.holdRevision)held=latest?.slice()||null;

  if(!frequencyDirty&&!busy)$('frequency').value=(state.center/1e6).toFixed(6);

  for(const id of ['span','gain','ifGain','rtlAgc','fft','speed','palette','step'])if(!busy&&!jobs.some(job=>id in job.patch))$(id).value=String(state[id]);

  if(rtlSource(state.source)&&state.gain<0){$('ifGain').value='265';$('rtlAgc').value='1';}

  $('gainNote').textContent=state.gain<0?'AUTO uses 26.5 dB IF + RTL AGC ON. Select a manual tuner gain to edit.':'IF and RTL AGC apply independently of tuner gain. More gain can raise noise or cause clipping.';

  $('pause').textContent=state.paused?'RESUME':'PAUSE';$('pause').setAttribute('aria-pressed',String(state.paused));$('peakHold').textContent=state.hold?'HOLD ON':'PEAK HOLD';$('peakHold').setAttribute('aria-pressed',String(state.hold));

  $('duty').textContent=state.sweep?'SWEEP '+(state.sweepMs?Math.round(state.sweepMs)+' ms':'--'):!rtlSource(state.source)?'COVERAGE '+(state.receiver===2&&state.appliedRevision>=state.receiverRevision&&state.coverage>=0?(state.coverage/10).toFixed(1)+'%':'--'):'DUTY '+(state.duty>=0?state.duty.toFixed(1)+'%':'--');$('thresholdLabel').textContent=state.sweep?'SEQUENTIAL SWEEP / NO DUTY':!rtlSource(state.source)?'SAMPLED SPECTRUM / NO DUTY':'+/-5 kHz / THR '+state.threshold;

  $('sampleRate').textContent=(state.rate/1e6).toFixed(3)+' MS/s';$('lcdFps').textContent=state.lcdStandby?'LCD STANDBY':state.lcdRemote?'LCD REMOTE NOTICE':'LCD '+state.lcdFps.toFixed(0)+' FPS';

  if(!previous||['center','span','rate','fft','speed','floor','range'].some(key=>state[key]!==previous[key]))axes();

  if(!previous||['palette','floor','range'].some(key=>state[key]!==previous[key]))rebuildPalette();

  updateNetwork();for(const waiter of [...waiters])if(commandApplied(waiter.id,waiter.radio)){waiter.resolve();waiters.splice(waiters.indexOf(waiter),1);}status(performance.now());listenController?.setState(next);decodeController?.setState(next);dirty=true;

}

function updateNetwork(){if(!state)return;const n=state.network;if(ready)$('connectionText').textContent=n.connected?n.ip:n.ap?n.apIp:n.enabled?'CONNECTING':'WI-FI OFF';if(wifiPageMode===null||wifiObservedMode!==n.mode){wifiPageMode=n.mode==='ap'?'ap':'client';$('ssid').value=n.savedSsid||n.ssid;}wifiObservedMode=n.mode;$('networkState').textContent=n.connected?'CONNECTED / '+n.ssid:n.mode==='ap'?'HOST AP':n.enabled?'CONNECTING':'WI-FI OFF';

  const address=n.connected?n.ip:n.apIp;$('deviceAddress').textContent=address?'http://'+address+'/':'No address yet';$('deviceAddress').href=address?'http://'+address+'/':'/';$('networkSignal').textContent=n.connected?n.rssi+' dBm / '+n.clients+' viewer'+(n.clients===1?'':'s'):'';

  $('scanNetworks').textContent=n.scanning?'SCANNING…':'SCAN NETWORKS';$('scanNetworks').disabled=n.scanning||n.mode!=='client';$('wifiForm').hidden=wifiPageMode==='ap';$('apInstructions').hidden=wifiPageMode!=='ap';$('startAP').setAttribute('aria-pressed',String(wifiPageMode==='ap'));$('clientMode').setAttribute('aria-pressed',String(wifiPageMode==='client'));$('disableWifi').textContent=n.enabled?'TURN WI-FI OFF':'TURN WI-FI ON';

  const signature=JSON.stringify(n.networks);if($('networkList').dataset.signature!==signature){$('networkList').dataset.signature=signature;$('networkList').replaceChildren();for(const network of n.networks||[]){if(!network.ssid)continue;const button=document.createElement('button');button.type='button';button.textContent=network.ssid+' / '+network.rssi+' dBm'+(network.secured?'':' / OPEN');button.onclick=()=>{$('ssid').value=network.ssid;$('password').value='';$('openNetwork').checked=!network.secured;};$('networkList').append(button);}}

  if(!$('wifiStatus').dataset.local)$('wifiStatus').textContent=n.message;
  applyOtaBusyControls();

}

async function request(path,body){if(otaBusy)throw Error('Firmware update in progress. Wait before changing settings.');if(!state||!controlsReady())throw Error('Waiting for current device status before changing settings.');const abort=new AbortController(),timer=setTimeout(()=>abort.abort(),6000);

  try{const response=await fetch(path,{method:'POST',headers:{'Content-Type':'application/json','X-RF-Token':state.token},body:JSON.stringify(body),signal:abort.signal});const result=await response.json();if(result.localTakeover){holdLocalControl();throw Error('Local control. Press RECONNECT to request remote viewing.');}if(!response.ok)throw Error(result.message||'Request failed');return result;}finally{clearTimeout(timer);}}

function commandApplied(id,radio){return state?.command>=id&&(!radio||(state.receiver===2&&state.appliedRevision>=state.receiverRevision));}

function waitApplied(id,radio){if(commandApplied(id,radio))return Promise.resolve();return new Promise((resolve,reject)=>waiters.push({id,radio,resolve,reject,until:performance.now()+12000}));}

function control(patch){return new Promise((resolve,reject)=>{if(!controlsReady()){const e=Error('Wait for current device status before changing settings.');notify(e.message);reject(e);return;}if(jobs.length>=8){const e=Error('Wait for the pending controls to apply.');notify(e.message);reject(e);return;}jobs.push({patch,source:state.source,resolve,reject});pump();});}

async function pump(){if(busy||!jobs.length)return;busy=true;const job=jobs.shift();$('actionStatus').textContent='APPLYING…';

  try{if(!('source' in job.patch)&&job.source!==state.source)throw Error('Receiver changed. Review the settings before applying them again.');const expectedSource=job.patch.source??job.source;const reply=await request('/api/control',job.patch);await waitApplied(reply.command,['source','center','span','gain','ifGain','rtlAgc','fft','threshold'].some(key=>key in job.patch));if(state.source!==expectedSource)throw Error('Receiver changed. Nooelec settings restored.');if('center' in job.patch&&!jobs.some(j=>'center' in j.patch)){frequencyDirty=false;$('frequency').value=(state.center/1e6).toFixed(6);}$('actionStatus').textContent='APPLIED';job.resolve();}

  catch(e){notify(e.name==='AbortError'?'Device response timed out; check the current settings.':e.message);$('actionStatus').textContent='CONTROL NOT CONFIRMED';job.reject(e);}

  finally{busy=false;pump();}}

const change=patch=>control(patch).catch(()=>{});

function disconnect(message){ready=false;listenController?.onTransport(0,'none');decodeController?.onTransport(0,'none');enableControls();$('connectionText').textContent=message;$('connectionDot').className='dot';for(const waiter of waiters)waiter.reject(Error('Connection lost; settings will refresh on reconnect.'));waiters=[];for(const job of jobs)job.reject(Error('Connection lost'));jobs=[];ackPending=0;packetQueue=[];pendingRecords=[];pendingLive=null;pendingConfigGap=false;lastLiveArrival=0;dirty=true;}

// A missing unreliable chunk discards one real row, never fabricates RF data.
// Fixed offsets prohibit overlaps; four partial rows bound memory to16.6KB.
class RawChunkAssembler{
  constructor(deliver){this.deliver=deliver;this.chunkPayload=984;this.rows=new Map();this.latest=null;this.gap=false;this.dropped=0;this.bytes=0;}
  expire(now=performance.now()){for(const [sequence,row] of this.rows)if(now-row.at>=120){this.rows.delete(sequence);this.dropped++;this.gap=true;}}
  push(buffer){const now=performance.now();this.expire(now);this.bytes+=buffer.byteLength||0;
    const stride=this.chunkPayload;
    if(!(buffer instanceof ArrayBuffer)||buffer.byteLength<17||buffer.byteLength>16+stride){this.gap=true;return;}
    const v=new DataView(buffer),sequence=v.getUint32(4,true),offset=v.getUint16(8,true),total=v.getUint16(10,true),index=v.getUint16(12,true),count=v.getUint16(14,true),length=buffer.byteLength-16;
    if(v.getUint32(0,true)!==0x31434652||total<64||total>4160||count!==Math.ceil(total/stride)||index>=count||offset!==index*stride||length!==Math.min(stride,total-offset)){this.gap=true;return;}
    if(!newerSequence(sequence,this.latest))return;
    let row=this.rows.get(sequence);if(!row){if(this.rows.size>=4){this.rows.delete(this.rows.keys().next().value);this.dropped++;this.gap=true;}row={data:new Uint8Array(total),seen:new Uint8Array(count),count:0,total,at:now};this.rows.set(sequence,row);}
    if(row.total!==total||row.seen.length!==count){this.rows.delete(sequence);this.dropped++;this.gap=true;return;}
    if(!row.seen[index]){row.data.set(new Uint8Array(buffer,16),offset);row.seen[index]=1;row.count++;}
    if(row.count!==count)return;this.rows.delete(sequence);const packet=new DataView(row.data.buffer);
    const version=packet.getUint16(4,true),bins=packet.getUint16(30,true),stored=version===4?packet.getUint16(62,true):bins;
    if(packet.getUint32(0,true)!==0x31534652||(version!==3&&version!==4)||packet.getUint16(32,true)!==1||packet.getUint32(48,true)!==sequence||!stored||stored>bins||bins>4096||64+stored!==total){this.dropped++;this.gap=true;return;}
    if(this.latest!==null&&((sequence-this.latest)>>>0)!==1)this.gap=true;this.latest=sequence;
    for(const [old] of this.rows)if(!newerSequence(old,sequence)){this.rows.delete(old);this.dropped++;this.gap=true;}
    if(this.gap){packet.setUint16(34,packet.getUint16(34,true)|1,true);this.gap=false;}
    this.deliver(row.data.buffer);
  }
}

class RawRealtimeLink{
  constructor(callbacks){Object.assign(this,callbacks);this.closed=false;this.failed=false;this.session=0;this.cursor=0;this.candidates=[];this.remoteCandidates=[];this.channel=null;this.pc=null;this.token='';this.failures=0;this.lastMessageAt=performance.now();this.lastStateAt=0;this.lastPing=0;this.assembler=new RawChunkAssembler(packet=>this.packet(packet));}
  async start(token){const Peer=window.RTCPeerConnection;if(!Peer){const error=Error('Realtime data is unavailable in this browser.');error.unsupported=true;throw error;}
    if(typeof token!=='string'||!token)throw Error('Missing device session token. Reload the viewer.');
    this.token=token;
    this.startup=setTimeout(()=>this.fail(Error('Realtime startup timed out.'),'startup'),5000);
    this.pc=new Peer({iceServers:[],iceCandidatePoolSize:0});this.channel=this.pc.createDataChannel('rf-raw',{ordered:false,maxRetransmits:0});this.channel.binaryType='arraybuffer';
    this.pc.onicecandidate=event=>{if(!this.closed&&event.candidate){if(this.candidates.length<32)this.candidates.push(event.candidate.candidate);this.sendCandidates();}};
    this.pc.onconnectionstatechange=()=>{if(this.pc.connectionState==='failed')this.fail(Error('Realtime connection failed.'),'peer-failed');};
    this.channel.onopen=()=>{if(this.closed)return;this.lastMessageAt=performance.now();Object.assign(document.body.dataset,{rawChannelOrdered:String(this.channel.ordered),rawChannelMaxRetransmits:String(this.channel.maxRetransmits)});this.open();};
    this.channel.onclose=()=>{if(!this.closed)this.fail(Error('Realtime link disconnected.'),'channel-close');};
    this.channel.onerror=event=>{if(!this.closed)this.fail(Error('Realtime data error'+(event?.error?.message?': '+event.error.message:'.')),'channel-error');};
    this.channel.onmessage=event=>{if(this.closed)return;this.lastMessageAt=performance.now();try{if(typeof event.data==='string'){const next=JSON.parse(event.data);if(!next||typeof next.token!=='string'||!next.token||!Number.isFinite(next.center))throw Error('Invalid device status');this.state(next);this.lastStateAt=performance.now();clearTimeout(this.startup);}else if(event.data instanceof ArrayBuffer&&event.data.byteLength>=4&&new DataView(event.data).getUint32(0,true)===0x31494652)listenController?.receiveIQ(event.data);else this.assembler.push(event.data);}catch(error){this.assembler.gap=true;}};
    this.maintenance=setInterval(()=>{if(this.closed)return;const now=performance.now();this.assembler.expire(now);
      if(this.channel?.readyState==='open'&&now-this.lastPing>=2000){try{this.channel.send('ping');this.lastPing=now;}catch(error){this.fail(error);}}
      if(this.channel?.readyState==='open'&&now-this.lastMessageAt>=6000)this.fail(Error('Realtime data stopped.'),'data-silence');
      Object.assign(document.body.dataset,{rawPartialRows:String(this.assembler.rows.size),rawDroppedRows:String(this.assembler.dropped),rawRtcBytes:String(this.assembler.bytes),rawChannelState:this.channel?.readyState||'',rawPeerState:this.pc?.connectionState||'',rawRtcMessageAgeMs:String(Math.round(now-this.lastMessageAt))});
    },50);
    const offer=await this.pc.createOffer();if(this.closed)return;await this.pc.setLocalDescription(offer);if(this.closed)return;
    const answer=await remoteJson('/api/raw-rtc',{type:'offer',sdp:this.pc.localDescription.sdp,rowCodec:useRowCodec?1:0,chunkPayload:requestedChunkPayload},this.token);if(!Number.isInteger(answer.session)||answer.session<=0)throw Error('Invalid realtime session');this.session=answer.session;
    // Configure the stride before polling for remote SDP opens the channel.
    this.assembler.chunkPayload=requestedChunkPayload===1152&&answer.rowCodec===1&&answer.chunkPayload===1152?1152:984;
    document.body.dataset.rawChunkPayload=String(this.assembler.chunkPayload);
    if(this.closed){remoteJson('/api/raw-rtc',{type:'stop',session:this.session},this.token,600).catch(()=>{});return;}
    this.sendCandidates();this.poll();
  }
  async sendCandidates(){if(this.closed||!this.session||this.sending)return;this.sending=true;
    try{while(!this.closed&&this.candidates.length){
      const candidate=this.candidates.shift();
      for(let attempt=0;attempt<3&&!this.closed;attempt++){
        try{await remoteJson('/api/raw-rtc',{type:'candidate',session:this.session,candidate},this.token);break;}
        catch(error){
          if(error.localTakeover){this.fail(error);return;}
          if(error.status&&error.status<500)break;
          if(attempt<2)await new Promise(resolve=>setTimeout(resolve,150*(attempt+1)));
        }
      }
    }}finally{this.sending=false;}
  }
  async poll(){if(this.closed)return;const session=this.session;try{const reply=await remoteJson('/api/raw-rtc?session='+session+'&after='+this.cursor);if(this.closed||session!==this.session)return;
      if(reply.localTakeover){const error=Error('Local control. Press RECONNECT.');error.localTakeover=true;throw error;}
      Object.assign(document.body.dataset,{rawRtcServerState:String(reply.state??''),rawRtcSendErrors:String(reply.sendErrors??0),rawRtcSkipped:String(reply.skipped??0)});
      if(reply.active===false)throw Error('Realtime session ended.');
      for(const message of reply.messages||[]){if(message.id<=this.cursor)continue;
        if(message.type==='answer'&&!this.pc.remoteDescription)await this.pc.setRemoteDescription({type:'answer',sdp:message.sdp});
        else if(message.type==='candidate'&&this.remoteCandidates.length<32)this.remoteCandidates.push(message.candidate);
        if(this.closed||session!==this.session)return;this.cursor=message.id;
      }
      // Trickle ICE events can precede the answer. Advance the cursor for both
      // and apply candidates once the browser knows the remote description.
      while(!this.closed&&this.pc.remoteDescription&&this.remoteCandidates.length){
        const candidate=this.remoteCandidates.shift();
        try{await this.pc.addIceCandidate({candidate,sdpMLineIndex:0});}
        catch(error){document.body.dataset.rawRtcCandidateError=error.message;}
      }
      if(this.closed)return;this.failures=0;
      // Unreliable state messages can be lost while RF data remains healthy.
      // Recover metadata through this bounded poll chain, never the RF clock.
      if(this.channel?.readyState==='open'&&performance.now()-this.lastStateAt>1500){
        const stateAt=this.lastStateAt,fresh=await remoteJson('/api/state',undefined,undefined,1300);
        if(this.closed||session!==this.session)return;
        if(fresh?.localTakeover){const error=Error('Local control. Press RECONNECT.');error.localTakeover=true;throw error;}
        if(!fresh||typeof fresh.token!=='string'||!fresh.token||!Number.isFinite(fresh.center))throw Error('Invalid device status');
        if(fresh.token!==this.token){this.fail(Error('Device restarted. Reconnect to refresh receiver status.'),'device-restarted');return;}
        // A channel status received during the HTTP request takes precedence.
        if(this.channel?.readyState==='open'&&this.lastStateAt===stateAt){this.state(fresh);this.lastStateAt=performance.now();clearTimeout(this.startup);}
      }
    }catch(error){if(this.closed)return;if(error.localTakeover){this.fail(error,'local-control');return;}document.body.dataset.rawRtcSignalError=error.message;if(this.channel?.readyState!=='open'&&++this.failures>=3){this.fail(error,'signaling');return;}}
    if(!this.closed)this.pollTimer=setTimeout(()=>this.poll(),this.channel?.readyState==='open'?2000:100);
  }
  fail(error,stage='setup'){if(this.closed||this.failed)return;this.failed=true;clearTimeout(this.startup);document.body.dataset.rawRtcFailureStage=stage;this.failure(error);}
  async stop(){if(this.closed)return;this.closed=true;clearTimeout(this.startup);clearTimeout(this.pollTimer);clearInterval(this.maintenance);this.channel?.close();this.pc?.close();this.assembler.rows.clear();
    if(this.session)try{await remoteJson('/api/raw-rtc',{type:'stop',session:this.session},this.token,600);}catch(error){}
  }
}

function setRawTransport(kind,message=''){rawTransport=kind;listenController?.onTransport(kind==='rtc'?rawRtc?.session||0:0,kind);decodeController?.onTransport(kind==='rtc'?rawRtc?.session||0:0,kind);document.body.dataset.rawTransport=kind;$('dataLinkStatus').textContent=message||(kind==='rtc'?'Realtime link':kind==='ws'?'Compatible link':kind==='rtc-connecting'?'Trying realtime link…':'');}
function stopRawRealtime(){const link=rawRtc;listenController?.onTransport(0,'none');decodeController?.onTransport(0,'none');rawRtc=null;if(link)rawStopPromise=Promise.allSettled([rawStopPromise,link.stop()]).then(()=>{});return rawStopPromise;}
function queueSpectrum(buffer,credit=false){if(otaBusy)return;if(packetQueue.length>=16){packetQueue=[];remoteGapUntil=performance.now()+5000;}packetQueue.push({buffer,receivedAt:performance.now()});if(credit)ackPending=Math.min(8,ackPending+1);}

// Read-only lease checks never clear local control. Only the explicit button
// submits resume, with a newly fetched per-boot token.
async function remoteJson(path,body,token,deadline=2500){const abort=new AbortController(),timer=setTimeout(()=>abort.abort(),deadline);
  try{const response=await fetch(path,{cache:'no-store',...(body===undefined?{}:{method:'POST',headers:{'Content-Type':'application/json','X-RF-Token':token},body:JSON.stringify(body),keepalive:body.type==='stop'}),signal:abort.signal});const result=await response.json();if(!response.ok){const error=Error(result.message||'Device request failed');error.localTakeover=!!result.localTakeover;error.status=response.status;throw error;}return result;}finally{clearTimeout(timer);}}

function remoteHealth(){if(!remoteHealthPromise){const pending=remoteJson('/api/remote').catch(error=>{if(error.localTakeover)return {localTakeover:true};throw error;});remoteHealthPromise=pending;pending.finally(()=>{if(remoteHealthPromise===pending)remoteHealthPromise=null;}).catch(()=>{});}return remoteHealthPromise;}

function holdLocalControl(){localTakeover=true;document.body.dataset.localTakeover='true';++connectionGeneration;clearTimeout(reconnectTimer);const socket=ws;ws=null;socket?.close();stopRawRealtime();setRawTransport('none');disconnect('LOCAL CONTROL');$('lcdFps').textContent='LCD LOCAL CONTROL';$('actionStatus').textContent='LOCAL CONTROL · PRESS RECONNECT';status(performance.now());}

function holdVideoOwner(){remoteOwnerBusy=true;++connectionGeneration;clearTimeout(reconnectTimer);const socket=ws;ws=null;socket?.close();stopRawRealtime();setRawTransport('none');disconnect('VIDEO VIEWER IN USE');$('lcdFps').textContent='LCD VIDEO SESSION';$('actionStatus').textContent='CLOSE H.264 VIEWER · THEN RECONNECT';status(performance.now());}

function setOtaBusy(value){
  const changed=otaBusy!==!!value;otaBusy=!!value;document.body.dataset.otaBusy=String(otaBusy);$('wifiDialog').setAttribute('aria-busy',String(otaBusy));
  if(otaBusy){
    // Invalidate in-flight negotiation/resume continuations before awaiting
    // speaker stops. The media itself is retired by beforeOtaStart below.
    if(changed)++connectionGeneration;clearTimeout(reconnectTimer);
    if($('wifiOffDialog').open)$('wifiOffDialog').close();
    $('wifiCaptureStatus').textContent='Firmware update owns the connection. Viewer and network changes are paused.';
  }else{
    for(const [element,disabled] of otaDisabledControls)element.disabled=disabled;otaDisabledControls.clear();
    // Ending an upload never resumes a remote viewer or clears local control.
    // The explicit Reconnect button obtains current status/token before resume.
    listenController?.render();p4ListenController?.render();decodeController?.render();
    if($('wifiDialog').open){$('wifiCaptureStatus').textContent='Update transfer ended. Press RECONNECT to resume viewing.';renewSettingsLease(settingsGeneration);}
    if(localTakeover){$('connectionText').textContent='VIEWER PAUSED';$('actionStatus').textContent='PRESS RECONNECT TO RESUME VIEWING';}
  }
  enableControls();updateNetwork();applyOtaBusyControls();status(performance.now());
}

async function beforeOtaStart(){
  try{
    await listenController?.stop('Firmware update selected.');await listenController?.whenIdle();
    await decodeController?.stop('Firmware update selected.');
  }finally{
    // Stop requests still have their original media ownership/generations above.
    // Once retired, the uploader remains a plain HTTP client with the boot token.
    // Even an interrupted audio-stop request must not leave media reconnecting.
    holdLocalControl();await stopRawRealtime();applyOtaBusyControls();
    $('connectionText').textContent='FIRMWARE UPDATE';$('actionStatus').textContent='VIEWER PAUSED · UPDATE IN WI-FI + DEVICE';
  }
}

function scheduleReconnect(generation){if(otaBusy||generation!==connectionGeneration||localTakeover||remoteOwnerBusy||manualReconnectBusy||leaving)return;clearTimeout(reconnectTimer);reconnectTimer=setTimeout(connect,retry+Math.random()*200);retry=Math.min(8000,retry*1.7);}

async function recoverStream(generation){if(otaBusy||generation!==connectionGeneration||localTakeover||remoteOwnerBusy||leaving)return;disconnect('RECONNECTING');try{const health=await remoteHealth();if(otaBusy||generation!==connectionGeneration)return;if(health.localTakeover){holdLocalControl();return;}if(health.owner==='video'){holdVideoOwner();return;}}catch(error){if(otaBusy||generation!==connectionGeneration)return;}scheduleReconnect(generation);}

async function connect(){clearTimeout(reconnectTimer);if(otaBusy||localTakeover||remoteOwnerBusy||manualReconnectBusy||leaving)return;const generation=++connectionGeneration;const previous=ws;ws=null;previous?.close();disconnect('CONNECTING');lastStateAt=performance.now();await stopRawRealtime();if(otaBusy||generation!==connectionGeneration||leaving)return;
  let health;
  try{health=await remoteHealth();if(otaBusy||generation!==connectionGeneration||leaving)return;if(health.localTakeover){holdLocalControl();return;}if(health.owner==='video'){holdVideoOwner();return;}}catch(error){if(!otaBusy&&generation===connectionGeneration){disconnect('RECONNECTING');scheduleReconnect(generation);}return;}
  if(dataLinkMode!=='compatible'){
    const link=new RawRealtimeLink({packet:buffer=>{if(generation===connectionGeneration&&!localTakeover)queueSpectrum(buffer);},state:next=>{if(generation===connectionGeneration&&!localTakeover)acceptState(next);},open:()=>{if(generation===connectionGeneration)setRawTransport('rtc');},failure:error=>realtimeFailed(generation,error)});rawRtc=link;setRawTransport('rtc-connecting');
    try{await link.start(health.token);}catch(error){await realtimeFailed(generation,error);}return;
  }
  openCompatible(generation);
}

async function realtimeFailed(generation,error){if(otaBusy||generation!==connectionGeneration||leaving)return;document.body.dataset.rawRtcLastError=error.message;document.body.dataset.rawFallbackReason=error.message;document.body.dataset.rawFallbackAtMs=String(Math.round(performance.now()));if(error.localTakeover){holdLocalControl();return;}await stopRawRealtime();if(otaBusy||generation!==connectionGeneration||leaving)return;
  try{const health=await remoteHealth();if(otaBusy||generation!==connectionGeneration)return;if(health.localTakeover){holdLocalControl();return;}if(health.owner==='video'){holdVideoOwner();return;}}catch(ignored){}
  if(otaBusy||generation!==connectionGeneration)return;
  if(dataLinkMode==='auto'){disconnect('COMPATIBLE LINK');setRawTransport('ws','Compatible link · realtime unavailable');openCompatible(generation);}
  else{setRawTransport('none','Realtime unavailable · choose Compatible or RECONNECT');disconnect('REALTIME UNAVAILABLE');if(!error.unsupported&&error.status!==409)scheduleReconnect(generation);}
}

function openCompatible(generation){if(otaBusy||generation!==connectionGeneration||localTakeover||remoteOwnerBusy||leaving)return;setRawTransport('ws',$('dataLinkStatus').textContent.startsWith('Compatible link')?$('dataLinkStatus').textContent:'Compatible link');
  const socket=new WebSocket((location.protocol==='https:'?'wss://':'ws://')+location.host+'/stream');ws=socket;socket.binaryType='arraybuffer';

  lastStateAt=performance.now();
  socket.onopen=()=>{if(!otaBusy&&generation===connectionGeneration){socket.send('live');if(useRowCodec)socket.send('pack1');}};

  socket.onmessage=event=>{if(otaBusy||generation!==connectionGeneration)return;try{if(typeof event.data==='string')acceptState(JSON.parse(event.data));else queueSpectrum(event.data,true);}catch(e){notify('Invalid stream response; reconnecting.');socket.close();}};

  socket.onerror=()=>socket.close();socket.onclose=()=>{if(otaBusy||generation!==connectionGeneration)return;ws=null;recoverStream(generation);};

}

async function manualReconnect(){if(otaBusy||manualReconnectBusy||leaving)return;manualReconnectBusy=true;$('reconnect').disabled=true;clearTimeout(reconnectTimer);const generation=++connectionGeneration,previous=ws;ws=null;previous?.close();disconnect('REQUESTING CONTROL');let resumed=false;
  try{await stopRawRealtime();if(remoteHealthPromise)await remoteHealthPromise.catch(()=>{});if(otaBusy||generation!==connectionGeneration)return;const fresh=await remoteJson('/api/state');if(otaBusy||generation!==connectionGeneration)return;await remoteJson('/api/remote',{resume:true},fresh.token);if(otaBusy||generation!==connectionGeneration)return;localTakeover=remoteOwnerBusy=false;document.body.dataset.localTakeover='false';$('actionStatus').textContent='';retry=500;resumed=true;}
  catch(error){if(otaBusy||generation!==connectionGeneration)return;if(error.localTakeover||localTakeover)holdLocalControl();else if(error.status===409||remoteOwnerBusy)holdVideoOwner();else disconnect('RECONNECT FAILED');notify(error.name==='AbortError'?'Reconnect timed out. Check the device, then press RECONNECT.':error.message);}
  finally{manualReconnectBusy=false;$('reconnect').disabled=otaBusy;}
  if(resumed&&!otaBusy)connect();
}
$('reconnect').onclick=manualReconnect;
$('dataLink').onchange=()=>{if(otaBusy)return;dataLinkMode=$('dataLink').value;localStorage.setItem('rf-data-link',dataLinkMode);if(!localTakeover&&!remoteOwnerBusy)connect();};

function status(now){if(otaBusy){$('liveStatus').textContent='FIRMWARE UPDATE';$('liveStatus').style.color='var(--amber)';$('waiting').hidden=false;$('waiting').textContent='Viewer paused for firmware update. Progress is in Wi-Fi + Device.';return;}if(localTakeover||remoteOwnerBusy){$('liveStatus').textContent=localTakeover?'LOCAL CONTROL':'VIDEO VIEWER IN USE';$('liveStatus').style.color='var(--amber)';$('waiting').hidden=false;$('waiting').textContent=localTakeover?'Local controls active. Press RECONNECT to request remote viewing.':'H.264 viewer in use. Close it, then press RECONNECT.';return;}if(!state)return;const statusStale=now-lastStateAt>2500,stale=statusStale&&rawTransport!=='rtc',gap=state.gaps||now<remoteGapUntil,rfTimeout=state.sweep?Math.max(2500,(state.sweepMs||0)*2+500):1000,rfStale=!lastLiveArrival||now-lastLiveArrival>rfTimeout,radioStale=state.rowAge>rfTimeout;
  const label=!ready||stale?'DISCONNECTED':state.capturePaused?'CAPTURE PAUSED':state.paused?'PAUSED':state.receiver===1?'TUNING':state.receiver<0?'RECOVERING SDR':state.receiver!==2||radioStale?'WAITING FOR SDR':rfStale?'LINK STARVED':statusStale?'STATUS DELAY':state.gaps?'SAMPLE GAP':now<remoteGapUntil?'LINK GAP':state.sweep?'SWEEP':'LIVE';$('liveStatus').textContent=label;$('liveStatus').style.color=gap||rfStale||statusStale?'var(--amber)':'var(--cyan)';
  if(rawTransport==='rtc')enableControls();

  const text=!ready?'Connection lost. Retrying…':state.capturePaused?(state.settingsMenuOpen?'SDR capture paused while settings are open.':'SDR capture paused.'):state.paused?'':state.receiver===1?'Tuning receiver…':state.receiver<0?'Restoring SDR samples automatically…':state.receiver!==2||radioStale?'Waiting for SDR samples…':rfStale?'Waiting for fresh spectrum over the link…':'';$('waiting').hidden=!text;$('waiting').textContent=text;

  if(state.unix){const date=new Date((state.unix+(now-lastStateAt)/1000)*1000);$('clock').textContent=date.toLocaleTimeString();}else $('clock').textContent='UP '+Math.floor(state.uptime/60000)+'m';

  $('streamStats').textContent=(rawTransport==='rtc'?'Realtime':rawTransport==='ws'?'Compatible':'Connecting')+' · '+binsCount+' bins / '+waterfall.width+' × '+waterfall.height+' px / '+sourceFps.toFixed(0)+' live updates/s · history '+pendingRecords.length+'/'+HISTORY_QUEUE_LIMIT+' · capture→send '+Math.round(liveCaptureToSendMs)+' ms · receive→canvas '+Math.round(liveReceiveToPaintMs)+' ms · render p95 '+renderTiming.p95.toFixed(1)+' ms · live gap '+Math.round(liveArrivalGapMs)+' ms · '+Math.round(packetBytes/1024)+' KiB received';
  Object.assign(document.body.dataset,{renderP95Ms:renderTiming.p95.toFixed(2),renderMaxMs:renderTiming.max.toFixed(2),streamVersion:String(streamVersion),liveArrivalAgeMs:lastLiveArrival?String(Math.round(now-lastLiveArrival)):'',liveCaptureToSendMs:String(Math.round(liveCaptureToSendMs)),liveReceiveToPaintMs:String(Math.round(liveReceiveToPaintMs)),liveArrivalGapMs:String(Math.round(liveArrivalGapMs)),maxPacketGapMs:String(Math.round(maxPacketGapMs)),historyQueued:String(pendingRecords.length),historyOverflow:String(historyOverflow),packetBytes:String(packetBytes)});

}

function animate(now){requestAnimationFrame(animate);for(const waiter of [...waiters])if(now>waiter.until){waiter.reject(Error('Control was not confirmed. Check device connection.'));waiters.splice(waiters.indexOf(waiter),1);}

  const period=1000/displayRate,elapsed=now-lastPaint;if(elapsed<period-.5)return;

  // Preserve cadence on 75/120/144 Hz monitors instead of rounding every

  // frame's delay up to a whole requestAnimationFrame interval.

  lastPaint+=Math.max(1,Math.floor((elapsed+.5)/period))*period;

  const frameStarted=performance.now();
  for(const packet of packetQueue)consumePacket(packet.buffer||packet,packet.receivedAt);packetQueue=[];
  // Credit consumed packets before CPU raster work. The sender still has a
  // bounded window and hidden tabs do not accrue permission for new rows.
  if(ackPending&&ws?.readyState===WebSocket.OPEN&&!document.hidden){if(streamVersion>=3){ws.send('next '+ackPending);ackPending=0;}else while(ackPending>0){ws.send('next');ackPending--;}}

  // The graph gets the newest captured LIVE row immediately. Historical rows
  // retain capture order/timestamps and have a separate bounded paint budget.
  const live=pendingLive;let presentedLive=false;if(live){presentedLive=acceptRecord(live,2);pendingLive=null;}
  for(let i=0;i<HISTORY_PAINT_BUDGET&&pendingRecords.length;i++)acceptRecord(pendingRecords.shift(),4);

  if(dirty||historyDirty){
    if(dirty)drawSpectrum();if(historyDirty)drawWaterfall();dirty=false;
    const submitted=performance.now();renderTiming.samples[renderTiming.count++%120]=submitted-frameStarted;
    if(presentedLive){frameCount++;if(Number.isFinite(live.receivedAt))liveReceiveToPaintMs=Math.max(0,submitted-live.receivedAt);}
  }

  if(now-fpsAt>=1000){renderTiming.update();$('browserFps').textContent=Math.round(frameCount*1000/(now-fpsAt))+' FPS';frameCount=0;fpsAt=now;sourceFps=sourceFrames*1000/(now-sourceAt);sourceFrames=0;sourceAt=now;status(now);}

}

const renderTiming={
  samples:new Float32Array(120),count:0,p95:0,max:0,
  update(){
    if(!this.count)return;
    const sorted=this.samples.slice(0,Math.min(this.count,this.samples.length)).sort();
    this.p95=sorted[Math.ceil(sorted.length*.95)-1];this.max=sorted[sorted.length-1];
  }
};


$('frequency').addEventListener('input',()=>{frequencyDirty=true;$('frequencyError').textContent='';});

$('tuneForm').onsubmit=event=>{event.preventDefault();const text=$('frequency').value.trim();if(!/^\d+(\.\d{1,6})?$/.test(text)){ $('frequencyError').textContent='Enter MHz with up to 6 decimals.';return;}const center=Math.round(Number(text)*1e6);if(!state)return;if(center<state.minFrequency||center>state.maxFrequency){$('frequencyError').textContent='Supported range: '+state.minFrequency/1e6+'–'+state.maxFrequency/1e6+' MHz.';return;}change({center:tuneLimit(center)});};

function stepTune(direction){if(!state)return;const value=Number($('frequency').value);const center=tuneLimit(Math.round((Number.isFinite(value)?value:state.center/1e6)*1e6)+direction*steps[Number($('step').value)]);frequencyDirty=true;$('frequency').value=(center/1e6).toFixed(6);change({center});}

$('tuneDown').onclick=()=>stepTune(-1);$('tuneUp').onclick=()=>stepTune(1);

for(const id of ['source','span','gain','ifGain','rtlAgc','fft','speed','palette','step'])$(id).onchange=()=>change(id==='span'&&state.source===3&&Number($(id).value)===1200e6?{center:5390e6,span:1200e6}:{[id]:Number($(id).value)});

$('pause').onclick=()=>state&&change({paused:!state.paused});$('peakHold').onclick=()=>state&&change({hold:!state.hold});$('clearHold').onclick=()=>change({clearHold:true});

$('sweepOpen').onclick=()=>{
  if(!ready||!state||![0,3,4].includes(state.source))return;
  const source=state.source,rtl=rtlSource(source),container=$('sweepWidths');container.replaceChildren();
  const widths=rtl?[5e6,10e6,30e6]:[80e6,160e6,320e6,600e6,1200e6];
  for(const span of [...widths,rtl?1.6e6:40e6]){
    const sweep=widths.includes(span),button=document.createElement('button');button.type='button';
    button.textContent=sweep?span/1e6+' MHz / SWEEP':rtl?'1.6 MHz / CONTINUOUS CAPTURE':'40 MHz / FOCUSED SNAPSHOTS';
    button.setAttribute('aria-pressed',String(state.span===span));
    button.onclick=()=>{if(!ready||state.source!==source){$('sweepDialog').close();return;}$('sweepDialog').close();change(!rtl&&span===1200e6?{center:5390e6,span}:{span});};
    container.append(button);
  }
  $('sweepDialog').showModal();
};

$('sweep24').onclick=()=>change({center:2430e6,span:600e6});

$('sweep58').onclick=()=>change({center:5390e6,span:1200e6});

$('sweepFocus').onclick=()=>change({span:40e6});

$('displayRate').onchange=()=>{displayRate=Number($('displayRate').value);localStorage.setItem('rf-rate',displayRate);};

let pointerStart=null;spectrum.addEventListener('pointerdown',event=>pointerStart={x:event.clientX,y:event.clientY});spectrum.addEventListener('pointerup',event=>{if(!state||!pointerStart||Math.hypot(event.clientX-pointerStart.x,event.clientY-pointerStart.y)>8)return;const box=spectrum.getBoundingClientRect();change({center:tuneLimit(state.center+((event.clientX-box.left)/box.width-.5)*state.span),...(state.sweep?{span:rtlSource(state.source)?1.6e6:40e6}:{})});pointerStart=null;});

$('mobileControls').onclick=()=>{const open=$('controls').classList.toggle('open');$('mobileControls').setAttribute('aria-expanded',String(open));};

function updateCoverage(){

  if(!state)return;

  const live=state.source===1&&state.receiver===2&&state.appliedRevision>=state.receiverRevision&&state.coverage>=0;

  $('coverageReadout').textContent=(live?(state.coverage/10).toFixed(1)+'% analyzed':'Measuring…')+' / '+state.rate/1e6+' MS/s FFT input / FFT '+state.fft;

  for(const [id,span] of [['coverageNarrow',1e6],['coverageFocus',10e6],['coverageChannel',20e6],['coverageWide',60e6]])$(id).setAttribute('aria-pressed',String(state.span===span));

}

$('duty').onclick=()=>{if(state?.source!==1)return;updateCoverage();$('coverageStatus').textContent='';$('coverageDialog').showModal();};

for(const [id,span] of [['coverageNarrow',1e6],['coverageFocus',10e6],['coverageChannel',20e6],['coverageWide',60e6]])$(id).onclick=async()=>{

  $('coverageStatus').textContent='Applying bandwidth…';

  try{await control({span});$('coverageStatus').textContent='Bandwidth applied. FFT size preserved.';}catch(e){$('coverageStatus').textContent=e.message;}

};

$('levelsOpen').onclick=()=>{if(!state)return;$('floorInput').value=state.floor;$('rangeInput').value=state.range;$('thresholdInput').value=state.threshold;$('thresholdInput').disabled=!rtlSource(state.source)||!!state.sweep;$('levelsTitle').textContent=(!rtlSource(state.source)||state.sweep)?'COLOR LEVELS':'LEVELS + DUTY';brightAt();$('levelsStatus').textContent='';$('levelsDialog').showModal();};

function brightAt(){$('brightAt').textContent=(Number($('floorInput').value)+Number($('rangeInput').value))+' dBFS';}

$('floorInput').oninput=$('rangeInput').oninput=brightAt;

$('levelsForm').onsubmit=async event=>{event.preventDefault();try{await control({floor:Number($('floorInput').value),range:Number($('rangeInput').value),...(rtlSource(state.source)&&!state.sweep?{threshold:Number($('thresholdInput').value)}:{})});$('levelsStatus').textContent='Levels applied. History preserved.';}catch(e){$('levelsStatus').textContent=e.message;}};

for(const [id,patch] of [['autoLevel',{autoLevel:true}],['resetLevels',{resetLevels:true}]])$(id).onclick=async()=>{try{await control(patch);$('floorInput').value=state.floor;$('rangeInput').value=state.range;brightAt();$('levelsStatus').textContent='Color scale updated. History preserved.';}catch(e){$('levelsStatus').textContent=e.message;}};

let wifiPageMode=null,wifiObservedMode=null;

function openWifi(){if(state){wifiPageMode=state.network.mode==='ap'?'ap':'client';$('ssid').value=state.network.ssid;$('password').value='';$('openNetwork').checked=false;$('wifiStatus').dataset.local='';updateNetwork();}$('wifiDialog').showModal();startSettingsLease();otaController?.setOpen(true);}

let settingsSession=0,settingsTimer=0,settingsBusy=false,settingsGeneration=0,settingsLeaseToken=null;
function settingsToken(){return otaController?.authorizationToken(state?.token)||state?.token;}
async function renewSettingsLease(generation){
  if(otaBusy||settingsBusy||!$('wifiDialog').open||generation!==settingsGeneration)return;
  settingsBusy=true;
  try{
    const token=settingsToken();if(settingsLeaseToken&&settingsLeaseToken!==token)settingsSession=0;
    const answer=await remoteJson('/api/settings-menu',{open:true,session:settingsSession},token,2500);
    if(generation!==settingsGeneration||!$('wifiDialog').open){await remoteJson('/api/settings-menu',{open:false,session:answer.session},settingsToken(),2500);return;}
    settingsSession=answer.session;settingsLeaseToken=token;
    $('wifiCaptureStatus').textContent=answer.pauseApplied?'SDR capture paused while settings are open.':'Pausing SDR capture…';
  }catch(error){if(error.status===409)settingsSession=0;$('wifiCaptureStatus').textContent='Capture pause not confirmed. '+error.message;}
  finally{settingsBusy=false;if($('wifiDialog').open&&generation!==settingsGeneration)renewSettingsLease(settingsGeneration);}
}
function startSettingsLease(){const generation=++settingsGeneration;clearInterval(settingsTimer);renewSettingsLease(generation);settingsTimer=setInterval(()=>renewSettingsLease(generation),4000);}
function closeSettingsLease(){++settingsGeneration;clearInterval(settingsTimer);const session=settingsSession;settingsSession=0;otaController?.setOpen(false);if(session)fetch('/api/settings-menu',{method:'POST',headers:{'Content-Type':'application/json','X-RF-Token':settingsToken()||''},body:JSON.stringify({open:false,session}),keepalive:true}).catch(()=>{});}
$('wifiDialog').addEventListener('close',closeSettingsLease);
$('wifiDialog').addEventListener('cancel',event=>{if(otaBusy)event.preventDefault();});
// Controllers periodically render their own controls. Capture-phase guards
// also stop queued clicks/submits while those controls are being retired.
for(const type of ['click','input','change','submit'])document.addEventListener(type,event=>{
  if(otaBusy&&event.target.closest?.('#reconnect,#dataLink,#wifiForm,#networkList,#startAP,#clientMode,#disableWifi,#confirmWifiOff,#deviceAddress,#wifiDialog .dialog-header,#listenOpen,#decodeOpen,#listenPanel,#decodePanel')){event.preventDefault();event.stopImmediatePropagation();}
},true);
window.addEventListener('pagehide',closeSettingsLease);
window.addEventListener('focus',()=>{if($('wifiDialog').open)renewSettingsLease(settingsGeneration);});
document.addEventListener('visibilitychange',()=>{if(!document.hidden&&$('wifiDialog').open)renewSettingsLease(settingsGeneration);});
$('wifiOpen').onclick=openWifi;

$('aiOpen').onclick=()=>location.assign('/ai');

$('password').onfocus=()=>{$('password').type='text';};

$('password').oninput=()=>{$('password').type='text';};

$('password').onblur=()=>{$('password').type='password';};

$('wifiForm').onsubmit=async event=>{event.preventDefault();$('wifiStatus').dataset.local='1';const ssid=$('ssid').value,password=$('password').value,open=$('openNetwork').checked;const bytes=new TextEncoder();if(!ssid||bytes.encode(ssid).length>32){$('wifiStatus').textContent='Network names must be 1–32 bytes.';return;}if(!open&&password&&(bytes.encode(password).length<8||bytes.encode(password).length>63)){$('wifiStatus').textContent='Passwords must be 8–63 bytes.';return;}

  if(!open&&!password&&ssid!==state?.network.savedSsid){$('wifiStatus').dataset.local='1';$('wifiStatus').textContent='Enter the password, or explicitly select that this network has no password.';return;}

  const payload={ssid,enabled:true};if(open||password||ssid!==state?.network.savedSsid)payload.password=open?'':password;

  $('password').type='password';$('password').value='';

  try{const answer=await request('/api/wifi',payload);$('password').value='';$('wifiStatus').textContent=answer.message;$('wifiStatus').dataset.local='';}catch(e){$('wifiStatus').dataset.local='1';$('wifiStatus').textContent=e.message;}};

$('scanNetworks').onclick=async()=>{try{await request('/api/scan',{});$('wifiStatus').textContent='Scanning nearby networks…';$('wifiStatus').dataset.local='';}catch(e){$('wifiStatus').textContent=e.message;}};

$('startAP').onclick=async()=>{wifiPageMode='ap';updateNetwork();try{const answer=await request('/api/wifi',{enabled:true,setupAP:true});$('wifiStatus').dataset.local='1';$('wifiStatus').textContent=answer.message;}catch(e){$('wifiStatus').textContent=e.message;}};

$('clientMode').onclick=()=>{if(otaBusy)return;wifiPageMode='client';$('ssid').value=state?.network.savedSsid||'';$('password').value='';$('openNetwork').checked=false;updateNetwork();$('wifiStatus').dataset.local='1';$('wifiStatus').textContent='Choose the network and password, then SAVE + CONNECT. Switching modes changes the device address.';};

async function setWifiEnabled(enabled){try{await request('/api/wifi',{enabled});$('wifiStatus').textContent=enabled?'Wi-Fi starting.':'Wi-Fi is turning off. Turn it back on from the LCD.';}catch(e){$('wifiStatus').textContent=e.message;}}

$('disableWifi').onclick=()=>{if(!state)return;if(state.network.enabled)$('wifiOffDialog').showModal();else setWifiEnabled(true);};

$('confirmWifiOff').onclick=()=>{$('wifiOffDialog').close();setWifiEnabled(false);};

document.addEventListener('visibilitychange',()=>{if(!document.hidden)dirty=true;});

document.addEventListener('keydown',event=>{if(event.target.closest('input,select,textarea,dialog,button,a,summary,[contenteditable="true"]'))return;if(event.code==='Space'){event.preventDefault();$('pause').click();}else if(event.key==='ArrowLeft'){event.preventDefault();stepTune(-1);}else if(event.key==='ArrowRight'){event.preventDefault();stepTune(1);}});

window.addEventListener('online',()=>{if(!otaBusy&&!ready&&!localTakeover&&!remoteOwnerBusy)connect();});

window.addEventListener('pagehide',()=>{leaving=true;clearTimeout(reconnectTimer);connectionGeneration++;ws?.close();stopRawRealtime();});

// Browser Back can restore a cached viewer whose socket was closed on exit.

window.addEventListener('pageshow',event=>{if(event.persisted){leaving=false;connect();}});

// A half-open connection must recover even when no close event arrives.

setInterval(()=>{if(otaBusy||localTakeover||remoteOwnerBusy||manualReconnectBusy||leaving)return;const age=performance.now()-lastStateAt;

  if(ready&&age>2500&&rawTransport!=='rtc')disconnect('RECONNECTING');

  // A lost Wi-Fi link can leave close() waiting for the TCP close handshake.

  // Retire that generation explicitly instead of waiting minutes for onclose.

  if(ws&&ws.readyState!==WebSocket.CLOSED&&age>8000)connect();

},1000);

setInterval(()=>{if(otaBusy||!ready||localTakeover||remoteOwnerBusy||manualReconnectBusy||leaving)return;const generation=connectionGeneration;remoteHealth().then(health=>{if(generation!==connectionGeneration)return;if(health.localTakeover)holdLocalControl();else if(health.owner==='video')holdVideoOwner();}).catch(()=>{});},2000);

const decodeMarkers=[spectrum,waterfall].map(canvas=>{const wrapper=canvas.parentElement,band=document.createElement('div'),carrier=document.createElement('div'),label=document.createElement('span');band.className='decode-passband';carrier.className='decode-carrier';label.className='decode-band-label';band.setAttribute('aria-hidden','true');carrier.setAttribute('aria-hidden','true');band.append(label);wrapper.append(band,carrier);band.hidden=carrier.hidden=true;return {wrapper,band,carrier,label};});
function updateDecodeOverlay(selection){if(!state)return;selection=selection||decodeController?.selection();if(!selection)return;const left=state.center-state.span/2,half=selection.bandwidth/2;for(const {wrapper,band,carrier,label}of decodeMarkers){const width=wrapper.getBoundingClientRect().width,a=(selection.frequencyHz-half-left)/state.span*width,b=(selection.frequencyHz+half-left)/state.span*width,x=(selection.frequencyHz-left)/state.span*width;band.hidden=carrier.hidden=!selection.visible;wrapper.classList.toggle('decode-selecting',selection.visible);band.style.left=Math.round(clamp(a,0,width))+'px';band.style.width=Math.max(1,Math.round(clamp(b,0,width)-clamp(a,0,width)))+'px';carrier.style.left=Math.round(clamp(x,0,width))+'px';band.dataset.valid=String(selection.valid);label.textContent=selection.bandwidth>=1e6?(selection.bandwidth/1e6).toFixed(1)+' MHz':(selection.bandwidth/1000).toLocaleString(undefined,{maximumFractionDigits:4})+' kHz';}}
let decodeDrag=null;
function decodePointerFrequency(event,wrapper){const box=wrapper.getBoundingClientRect(),half=decodeController.bandwidth/2,low=state.center-state.span/2+half,high=state.center+state.span/2-half;return decodeController.mode==='adsb'?1090000000:Math.round(low<=high?clamp(state.center+((event.clientX-box.left)/box.width-.5)*state.span,low,high):state.center);}
for(const {wrapper}of decodeMarkers){wrapper.addEventListener('pointerdown',event=>{if(!decodeController?.open||!state||performance.now()-decodeController.stateAt>2500||event.button>0||!rtlSource(state.source))return;event.preventDefault();event.stopImmediatePropagation();decodeDrag={pointer:event.pointerId,wrapper,original:decodeController.frequencyHz};wrapper.setPointerCapture?.(event.pointerId);decodeController.setFrequency(decodePointerFrequency(event,wrapper),false);},true);wrapper.addEventListener('pointermove',event=>{if(!decodeDrag||decodeDrag.pointer!==event.pointerId)return;event.preventDefault();event.stopImmediatePropagation();decodeController.setFrequency(decodePointerFrequency(event,decodeDrag.wrapper),false);},true);for(const kind of ['pointerup','pointercancel'])wrapper.addEventListener(kind,event=>{if(!decodeDrag||decodeDrag.pointer!==event.pointerId)return;event.preventDefault();event.stopImmediatePropagation();const drag=decodeDrag;decodeDrag=null;drag.wrapper.releasePointerCapture?.(event.pointerId);decodeController.setFrequency(kind==='pointercancel'?drag.original:decodeController.frequencyHz,kind!=='pointercancel');},true);if(window.ResizeObserver)new ResizeObserver(()=>updateDecodeOverlay()).observe(wrapper);}
const selectRealtime=()=>{if(otaBusy)return;$('dataLink').value='realtime';$('dataLink').onchange();};
if(window.RfDecodeController)decodeController=new window.RfDecodeController({request:(path,body)=>remoteJson(path,body,state?.token,3000),beforeStart:async()=>{listenController?.stop('Decoder selected.');await listenController?.whenIdle();$('listenPanel').open=false;listenController?.render();},onOpen:open=>{pointerStart=null;if(decodeDrag){decodeDrag.wrapper.releasePointerCapture?.(decodeDrag.pointer);decodeDrag=null;}if(open){listenController?.stop('Decoder selected.');$('listenPanel').open=false;listenController?.render();$('controls').classList.remove('open');$('mobileControls').setAttribute('aria-expanded','false');}requestAnimationFrame(()=>{resizePlots();updateDecodeOverlay();});},onSelection:updateDecodeOverlay,selectContinuousView:frequency=>{if(decodeController.mode==='adsb')change({source:0,center:1090000000,span:1600000});else if(rtlSource(state?.source))change({center:tuneLimit(frequency||state.center),span:100000});},selectRealtime});
if(window.RfListenController)listenController=new window.RfListenController({request:(path,body)=>remoteJson(path,body,state?.token,3000),beforeStart:async()=>{await decodeController?.stop('Listening selected.');decodeController?.close();},selectContinuousView:frequency=>{if(rtlSource(state?.source))change({center:tuneLimit(frequency||state.center),span:listenController?.mode==='wfm'?200000:100000});},selectRealtime,spectrum,waterfall});
if(window.RfP4ListenController&&listenController){
  p4ListenController=new window.RfP4ListenController({request:(path,body)=>remoteJson(path,body,state?.token,3500),getSelection:()=>listenController.selection(),beforeStart:async()=>{listenController.stopRemote('P4 audio selected.');await listenController.whenIdle();await decodeController?.stop('P4 audio selected.');decodeController?.close();},onChange:()=>listenController.render()});
  listenController.attachP4(p4ListenController);
}
if(window.RfOtaController)otaController=new window.RfOtaController({getToken:()=>state?.token,onBusy:setOtaBusy,beforeStart:beforeOtaStart});
const openListen=$('listenOpen').onclick;$('listenOpen').onclick=()=>{decodeController?.close();openListen?.();};
spectrum.addEventListener('pointermove',event=>{if(event.pointerType==='touch')return;hoverPoint={x:event.clientX,y:event.clientY};updateHover();});
spectrum.addEventListener('pointerleave',hideHover);
spectrum.addEventListener('pointercancel',hideHover);
window.addEventListener('blur',hideHover);
new ResizeObserver(()=>{clearTimeout(resizeTimer);resizeTimer=setTimeout(resizePlots,100);}).observe(document.querySelector('.plots'));
enableControls();resizePlots();connect();requestAnimationFrame(animate);if(location.pathname==='/wifi')openWifi();

// Read-only diagnostics for browser validation; never substitutes for real samples.

window.rfScopeDiagnostics=()=>({connected:ready,localTakeover,remoteOwnerBusy,manualReconnectBusy,epoch:viewEpoch,bins:binsCount,records:records.length,historyRows:filled,columns,height:historyHeight,sourceFps,state,queued:packetQueue.length,historyQueued:pendingRecords.length,historyOverflow,renderP95Ms:renderTiming.p95,renderMaxMs:renderTiming.max,streamVersion,packetBytes,liveCaptureToSendMs,liveReceiveToPaintMs,liveArrivalGapMs,liveArrivalAgeMs:lastLiveArrival?performance.now()-lastLiveArrival:null,maxPacketGapMs,smoothing:wf.imageSmoothingEnabled||sc.imageSmoothingEnabled||offctx.imageSmoothingEnabled});


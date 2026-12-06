/* SPDX-License-Identifier: GPL-3.0-or-later
 * Independent Mode S extended-squitter decoder. No upstream source copied.
 * Protocol cross-check: https://github.com/antirez/dump1090 (BSD-3-Clause).
 * RFA1 contains complete bounded preamble candidate bursts, not continuous IQ.
 * CRC24 rejection is mandatory; there is no bit correction or guessed aircraft.
 */
(function(root,factory){
  'use strict';
  const api=factory();root.RFDecodeADSB=api;
  if(typeof module==='object'&&module.exports)module.exports=api;
  if(typeof WorkerGlobalScope!=='undefined'&&root instanceof WorkerGlobalScope){
    const decoder=new api.Decoder({result:result=>root.postMessage(result)});
    root.onmessage=event=>{
      const message=event.data||{};
      try{
        if(message.type==='configure')decoder.configure(message);
        else if(message.type==='adsb'){
          let view=null;
          if(message.buffer instanceof ArrayBuffer)view=new DataView(message.buffer);
          else if(ArrayBuffer.isView(message.buffer))view=new DataView(message.buffer.buffer,message.buffer.byteOffset,message.buffer.byteLength);
          const sequence=message.sequence??(view&&view.byteLength>=16?view.getUint32(12,true):message.seq);
          const generation=message.generation??(view&&view.byteLength>=12?view.getUint32(8,true):decoder.generation);
          const configId=message.configId??decoder.configId;
          try{if(generation===decoder.generation&&configId===decoder.configId)decoder.process(message.buffer,message.receivedAt);}
          finally{root.postMessage({type:'processed',sequence,seq:sequence,generation,configId});}
        }else if(message.type==='reset')decoder.reset();
        else if(message.type==='stop')decoder.stop();
      }catch(error){root.postMessage({type:'error',generation:decoder.generation,configId:decoder.configId,message:String(error.message||error)});}
    };
  }
})(typeof globalThis!=='undefined'?globalThis:this,function(){
  'use strict';
  const MAGIC=0x31414652,HEADER_BYTES=40,SAMPLES_PER_FRAME=264,FRAME_BYTES=568,RATE=2048000,FREQUENCY=1090000000;
  const CHARSET='#ABCDEFGHIJKLMNOPQRSTUVWXYZ#####_###############0123456789######';
  const newer=(value,previous)=>previous===null||(((value-previous)>>>0)>0&&((value-previous)>>>0)<0x80000000);
  function crc24(bytes){
    let crc=0;
    for(const byte of bytes){crc^=byte<<16;
      for(let bit=0;bit<8;bit++)crc=((crc<<1)^((crc&0x800000)?0xfff409:0))&0xffffff;
    }
    return crc;
  }
  function bits(bytes,start,length){
    let value=0;for(let n=0;n<length;n++){const index=start+n;value=value*2+((bytes[index>>>3]>>>(7-(index&7)))&1);}return value;
  }
  function decodeHex(hex){
    if(typeof hex!=='string'||!/^[0-9a-f]{28}$/i.test(hex))return null;
    const bytes=Uint8Array.from(hex.match(/../g),value=>parseInt(value,16)),df=bytes[0]>>>3;
    if((df!==17&&df!==18)||crc24(bytes)!==0)return null;
    const address=hex.slice(2,8).toUpperCase(),typeCode=bytes[4]>>>3;
    const result={protocol:'ADS-B',df,typeCode,address,hex:hex.toUpperCase(),crc:'CRC24 OK'};
    if(df===17){result.icao=address;result.addressType='ICAO';}
    else{result.controlField=bytes[0]&7;result.addressType='DF18 CF '+result.controlField;}
    const labels=[(df===17?'ICAO ':'Address ')+address];
    if(typeCode>=1&&typeCode<=4){
      let callsign='';for(let n=0;n<8;n++)callsign+=CHARSET[bits(bytes,40+n*6,6)]||'#';
      // Reserved symbols are retained as? rather than invented callsign letters.
      result.callsign=callsign.replace(/_/g,' ').replace(/#/g,'?').trim();
      result.category=bits(bytes,37,3);labels.push(result.callsign||'Identification');
    }else if((typeCode>=9&&typeCode<=18)||(typeCode>=20&&typeCode<=22)){
      const altitude=bits(bytes,40,12);result.altitudeSource=typeCode<=18?'barometric':'GNSS';
      if(typeCode<=18&&(altitude&16)){
        result.altitudeFeet=(((altitude&0xfe0)>>>1)|(altitude&15))*25-1000;
        labels.push(result.altitudeFeet+' ft');
      }else labels.push(result.altitudeSource+' position');
      // No map position is claimed from one CPR message. A valid even/odd pair
      // and airborne/surface reference rules are required for global position.
      result.cprOdd=!!bits(bytes,53,1);result.cprLatitude=bits(bytes,54,17);result.cprLongitude=bits(bytes,71,17);
    }else if(typeCode===19){
      const subtype=bits(bytes,37,3);result.subtype=subtype;
      if(subtype===1||subtype===2){
        const rawEW=bits(bytes,46,10),rawNS=bits(bytes,57,10),factor=subtype===2?4:1;
        if(rawEW&&rawNS){
          const ew=(rawEW-1)*factor*(bits(bytes,45,1)?-1:1),ns=(rawNS-1)*factor*(bits(bytes,56,1)?-1:1);
          result.groundSpeedKnots=Math.round(Math.hypot(ew,ns));result.trackDegrees=(Math.atan2(ew,ns)*180/Math.PI+360)%360;
          labels.push(result.groundSpeedKnots+' kt / '+Math.round(result.trackDegrees)+' deg');
        }
      }
      const rawVertical=bits(bytes,69,9);
      if(rawVertical)result.verticalRateFeetPerMinute=(rawVertical-1)*64*(bits(bytes,68,1)?-1:1);
      if(labels.length===1)labels.push('Velocity');
    }else labels.push('DF'+df+' / TC'+typeCode);
    result.text=labels.join(' / ');return result;
  }
  function parseFrame(buffer){
    if(ArrayBuffer.isView(buffer))buffer=buffer.buffer.slice(buffer.byteOffset,buffer.byteOffset+buffer.byteLength);
    if(!(buffer instanceof ArrayBuffer)||buffer.byteLength!==FRAME_BYTES)return null;
    const view=new DataView(buffer);
    if(view.getUint32(0,true)!==MAGIC||view.getUint16(4,true)!==1||view.getUint16(6,true)!==HEADER_BYTES||
       view.getUint32(16,true)!==RATE||view.getUint32(20,true)!==SAMPLES_PER_FRAME)return null;
    const center=view.getUint32(32,true);
    if(center!==FREQUENCY)return null;
    const power=new Float64Array(SAMPLES_PER_FRAME);
    for(let n=0;n<power.length;n++)power[n]=view.getUint16(HEADER_BYTES+n*2,true);
    return {generation:view.getUint32(8,true),sequence:view.getUint32(12,true),rate:RATE,firstSample:view.getUint32(24,true),
      flags:view.getUint32(28,true),centerHz:center,revision:view.getUint32(36,true),power};
  }
  function integrate(power,start,length){
    let total=0;
    while(length>1e-9){const index=Math.floor(start),part=Math.min(length,index+1-start);
      if(index<0||index>=power.length)return NaN;total+=power[index]*part;start+=part;length-=part;}
    return total;
  }
  const overlap=(a,b,c,d)=>Math.max(0,Math.min(b,d)-Math.max(a,c));
  function ppmSequence(power,start,period){
    const half=period/2,pulses=[0,1,3.5,4.5];
    let sx=0,sy=0,sxx=0,sxy=0,count=0;
    // Fit baseline and pulse power to the known preamble. Sampling-bin overlap
    // accounts for the RTL analog/sample filter's partial pulse energy.
    for(let n=Math.floor(start);n<Math.floor(start+8*period);n++){
      if(n<0||n>=power.length)return null;let x=0;
      for(const time of pulses)x+=overlap(n,n+1,start+time*period,start+time*period+half);
      sx+=x;sy+=power[n];sxx+=x*x;sxy+=x*power[n];count++;
    }
    const denominator=count*sxx-sx*sx;if(denominator<=0)return null;
    const amplitude=(count*sxy-sx*sy)/denominator,baseline=(sy-amplitude*sx)/count;
    if(amplitude<64)return null;
    let previous=[0,0];const path=new Uint8Array(112*2);
    for(let bit=0;bit<112;bit++){
      const begin=start+(8+bit)*period,end=begin+period,current=[Infinity,Infinity];
      for(let value=0;value<2;value++)for(let old=0;old<2;old++){
        let cost=previous[old];const pulse=begin+(value?0:half),oldPulse=begin-period+(old?0:half);
        // A bin straddling two symbols depends on both symbol choices. A
        // two-state maximum-likelihood path avoids a half-sample timing notch
        // where independent first-half/second-half decisions are ambiguous.
        for(let n=Math.floor(begin);n<Math.floor(end);n++){
          if(n<0||n>=power.length)return null;
          const fraction=overlap(n,n+1,pulse,pulse+half)+(bit?overlap(n,n+1,oldPulse,oldPulse+half):0);
          const residual=(power[n]-baseline)/amplitude-fraction;cost+=residual*residual;
        }
        if(cost<current[value]){current[value]=cost;path[bit*2+value]=old;}
      }
      previous=current;
    }
    const bytes=new Uint8Array(14);let value=previous[1]<previous[0]?1:0;
    for(let bit=111;bit>=0;bit--){if(value)bytes[bit>>>3]|=1<<(7-(bit&7));value=path[bit*2+value];}
    return bytes;
  }
  function decodeFrame(buffer){
    const frame=parseFrame(buffer);if(!frame)return null;
    const power=frame.power,samplesPerUs=frame.rate/1e6,half=samplesPerUs*.5,candidates=[];
    // Four sample pretrigger plus a one-bin coarse-gate uncertainty. Search
    // actual-rate sub-sample timing, never assume2.000 MS/s or truncate clock.
    for(let start=2;start<=7;start+=1/32){
      let high=0,minimum=Infinity;
      for(const time of [0,1,3.5,4.5]){const p=integrate(power,start+time*samplesPerUs,half);high+=p;minimum=Math.min(minimum,p);}
      const low=integrate(power,start+.5*samplesPerUs,half)+integrate(power,start+1.5*samplesPerUs,2*samplesPerUs)+
        integrate(power,start+4*samplesPerUs,half)+integrate(power,start+5*samplesPerUs,3*samplesPerUs);
      if(high*3<=low*1.6||minimum*6<=low*.8||high<half*256)continue;
      candidates.push({start,score:high*3-low});
    }
    candidates.sort((a,b)=>b.score-a.score);
    // Multiple timing hypotheses are permitted; none may become a result
    // without a complete112-bit extended-squitter CRC. No bit-flip repair.
    for(const candidate of candidates){
      const bytes=new Uint8Array(14);let confidence=0;
      for(let bit=0;bit<112;bit++){
        const start=candidate.start+(8+bit)*samplesPerUs;
        const a=integrate(power,start,half),b=integrate(power,start+half,half);
        if(!Number.isFinite(a+b))break;
        if(a>b)bytes[bit>>>3]|=1<<(7-(bit&7));confidence+=Math.abs(a-b)/(a+b+1);
      }
      const hex=Array.from(bytes,value=>value.toString(16).padStart(2,'0')).join(''),decoded=decodeHex(hex);
      const sequence=decoded?null:ppmSequence(power,candidate.start,samplesPerUs);
      const validated=decoded||(sequence&&decodeHex(Array.from(sequence,value=>value.toString(16).padStart(2,'0')).join('')));
      if(!validated)continue;
      return {...validated,generation:frame.generation,sequence:frame.sequence,revision:frame.revision,
        firstSample:frame.firstSample,frequencyHz:FREQUENCY,confidence:confidence/112};
    }
    return null;
  }
  class Decoder {
    constructor(options={}){this.result=options.result||(()=>{});this.clock=options.clock||(()=>Date.now());this.enabled=false;this.generation=0;this.configId=0;this.revision=0;this.sequence=null;}
    configure(options={}){
      this.enabled=options.enabled!==false;this.generation=Number(options.generation)>>>0;this.configId=Number(options.configId)>>>0;
      this.revision=Number(options.revision)>>>0;this.sequence=null;
    }
    reset(){this.sequence=null;}
    stop(){this.enabled=false;this.reset();}
    process(buffer,receivedAt){
      if(!this.enabled)return null;
      const frame=parseFrame(buffer);if(!frame||frame.generation!==this.generation||
        (this.revision&&frame.revision!==this.revision)||!newer(frame.sequence,this.sequence))return null;
      this.sequence=frame.sequence;
      if(Number.isFinite(receivedAt)&&this.clock()-receivedAt>250)return null;
      const decoded=decodeFrame(buffer);if(!decoded)return null;
      const message={...decoded,type:'decode',protocol:'ADS-B',configId:this.configId};this.result(message);return message;
    }
  }
  return {MAGIC,HEADER_BYTES,SAMPLES_PER_FRAME,FRAME_BYTES,RATE,crc24,decodeHex,parseFrame,decodeFrame,Decoder};
});

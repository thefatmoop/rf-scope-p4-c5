/* SPDX-License-Identifier: GPL-3.0-or-later
 * Independent browser worker: contiguous RFI1 complex IQ is required. Spectrum
 * magnitudes (including C5/S3 snapshots) cannot supply these demodulators.
 * POCSAG framing/BCH/character order: ITU-R M.584-2, Annex1 sections1–2:
 * https://www.itu.int/dms_pubrec/itu-r/rec/m/R-REC-M.584-2-199711-I!!PDF-E.pdf
 * Original implementation; no third-party decoder source or CDN is used.
 */
(function(root,factory){
  'use strict';
  const api=factory();
  if(typeof module==='object'&&module.exports)module.exports=api;
  if(typeof WorkerGlobalScope!=='undefined'&&root instanceof WorkerGlobalScope){
    const engine=new api.Engine({clock:()=>Date.now(),result:message=>root.postMessage(message),status:message=>root.postMessage(message)});
    root.onmessage=event=>{
      const message=event.data||{};
      try{
        if(message.type==='configure')engine.configure(message);
        else if(message.type==='iq')engine.process(message.buffer,message.receivedAt);
        else if(message.type==='reset')engine.reset(message.reason||'reset');
        else if(message.type==='stop')engine.stop();
      }catch(error){root.postMessage({type:'error',generation:engine.generation,configId:engine.configId,message:String(error.message||error).slice(0,160)});}
      finally{
        // The controller allows at most two packets in flight. Always retire
        // one, including stale/rejected/malformed IQ, so its queue stays bounded.
        if(message.type==='iq'){
          let sequence=null;
          if(message.buffer instanceof ArrayBuffer&&message.buffer.byteLength>=16)sequence=new DataView(message.buffer).getUint32(12,true);
          root.postMessage({type:'processed',generation:message.generation??engine.generation,configId:message.configId??engine.configId,sequence});
        }
      }
    };
  }
})(typeof globalThis!=='undefined'?globalThis:this,function(){
  'use strict';
  const MAGIC=0x31494652,HEADER=40,SYNC=0x7cd215d8,IDLE=0x7a89c197;
  const MAX_WORDS=64,MAX_RESULTS_PER_SECOND=8,RAW_BITS=128;
  const clamp=(n,lo,hi)=>Math.max(lo,Math.min(hi,n));
  const newer=(value,previous)=>previous===null||((value-previous)>>>0)>0&&((value-previous)>>>0)<0x80000000;
  function popcount(value){value>>>=0;value-=value>>>1&0x55555555;value=(value&0x33333333)+(value>>>2&0x33333333);return((value+(value>>>4)&0x0f0f0f0f)*0x01010101)>>>24;}
  function remainder(word){let value=word>>>1;for(let bit=30;bit>=10;--bit)if(value&(1<<bit))value=(value^(0x769<<(bit-10)))>>>0;return value&1023;}
  const syndrome=word=>remainder(word)|(popcount(word)%2)<<10;
  const corrections=new Map([[0,{mask:0,bits:0}]]);
  for(let a=0;a<32;a++){
    const mask=(1<<a)>>>0;corrections.set(syndrome(mask),{mask,bits:1});
    for(let b=a+1;b<32;b++){const pair=(mask^(1<<b))>>>0;corrections.set(syndrome(pair),{mask:pair,bits:2});}
  }
  function decodeCodeword(value){
    const correction=corrections.get(syndrome(value));if(!correction)return null;
    const word=(value^correction.mask)>>>0;
    return syndrome(word)===0?{word,correctedBits:correction.bits}:null;
  }
  function parsePacket(buffer){
    if(!(buffer instanceof ArrayBuffer)||buffer.byteLength<HEADER)throw Error('Invalid IQ packet');
    const view=new DataView(buffer),rate=view.getUint32(16,true),count=view.getUint32(20,true);
    if(view.getUint32(0,true)!==MAGIC||view.getUint16(4,true)!==1||view.getUint16(6,true)!==HEADER||![32000,64000].includes(rate)||count<1||count>1024||buffer.byteLength!==HEADER+count*4)throw Error('Invalid RFI1 dimensions');
    const carrier=view.getUint32(32,true)+view.getUint32(36,true)*4294967296;
    if(!Number.isSafeInteger(carrier))throw Error('Invalid RFI1 carrier');
    return{view,rate,count,carrier,generation:view.getUint32(8,true),sequence:view.getUint32(12,true),sampleCounter:view.getUint32(24,true),flags:view.getUint32(28,true)};
  }
  function lowpass(count,cutoff,rate){
    const taps=new Float64Array(count),middle=(count-1)/2;let sum=0;
    for(let n=0;n<count;n++){const x=2*cutoff/rate*(n-middle),sinc=Math.abs(x)<1e-10?1:Math.sin(Math.PI*x)/(Math.PI*x),window=.42-.5*Math.cos(2*Math.PI*n/(count-1))+.08*Math.cos(4*Math.PI*n/(count-1));taps[n]=2*cutoff/rate*sinc*window;sum+=taps[n];}
    for(let n=0;n<count;n++)taps[n]/=sum;return taps;
  }
  class ChannelFilter{
    constructor(rate,bandwidth){this.taps=lowpass(33,Math.min(rate*.45,bandwidth*.48),rate);this.i=new Float64Array(66);this.q=new Float64Array(66);this.index=-1;this.outI=this.outQ=0;}
    push(i,q){
      if(++this.index===33)this.index=0;this.i[this.index]=this.i[this.index+33]=i;this.q[this.index]=this.q[this.index+33]=q;
      const start=this.index+33;let re=0,im=0;
      for(let k=0;k<33;k++){re+=this.taps[k]*this.i[start-k];im+=this.taps[k]*this.q[start-k];}this.outI=re;this.outQ=im;
    }
  }
  // Transition-directed second-order symbol clock. Integrating the middle of
  // each symbol reduces noise; fractional phase/frequency survive IQ packets.
  // No frame/byte alignment is inferred for generic FSK or GFSK.
  class SymbolClock{
    constructor(rate,baud,gaussian,emit){
      this.nominal=baud/rate;this.step=this.nominal;this.phase=0;this.emit=emit;this.sum=0;this.count=0;this.sent=false;this.previous=null;this.previousValue=0;
      this.filtered=0;this.alpha=1-Math.exp(-2*Math.PI*baud*(gaussian?.8:1.2)/rate);
    }
    push(value){
      this.filtered+=this.alpha*(value-this.filtered);const sign=this.filtered<0?1:0;
      this.phase+=this.step;
      if(this.phase>=1){
        // At a non-integer samples/symbol ratio the next sample can jump from
        // below .8 straight into the next symbol. Retire that symbol once.
        if(!this.sent&&this.count)this.emit(this.sum/this.count);
        this.phase-=1;this.sum=0;this.count=0;this.sent=false;
      }
      if(this.previous!==null&&sign!==this.previous){
        // Interpolate the zero crossing instead of quantizing an edge to the
        // next input sample. This matters near9600baud at32k samples/second.
        const fraction=clamp(this.previousValue/(this.previousValue-this.filtered),0,1);
        let error=this.phase-this.step*(1-fraction);if(error>.5)error-=1;else if(error<-.5)error+=1;
        this.phase-=.18*error;this.step=clamp(this.step-.0005*error*this.nominal,this.nominal*.98,this.nominal*1.02);
      }
      this.previous=sign;this.previousValue=this.filtered;
      if(this.phase>=.25&&this.phase<.8){this.sum+=this.filtered;this.count++;}
      if(this.phase>=.8&&!this.sent){this.sent=true;this.emit(this.count?this.sum/this.count:this.filtered);}
    }
  }
  function messageText(bits,numeric){
    const width=numeric?4:7,table='0123456789?U -)(';let text='';
    for(let n=0;n+width<=bits.length;n+=width){
      let value=0;for(let k=0;k<width;k++)value|=bits[n+k]<<k;
      if(numeric)text+=table[value];
      else if(value===0||value===3||value===4)break;
      else if(value===9||value===10||value===13)text+=' ';
      else text+=value>=32&&value<127?String.fromCharCode(value):'\uFFFD';
    }
    return text.trim().slice(0,512);
  }
  class Pocsag{
    constructor(baud,polarity,emit,event){this.baud=baud;this.polarity=polarity;this.emit=emit;this.event=event;this.reset();}
    reset(){this.shift=0;this.total=0;this.previous=null;this.alternating=0;this.preambleAt=-1000;this.locked=false;this.invert=false;this.word=0;this.wordBits=0;this.slot=0;this.active=null;this.validWords=0;this.trusted=false;this.pending=[];}
    finish(truncated=false){
      const active=this.active;this.active=null;if(!active||!active.words)return;
      const numeric=messageText(active.bits,true),alpha=messageText(active.bits,false),standard=active.function===0||active.function===3;
      const text=active.function===0?numeric:alpha;if(!text)return;
      const result={protocol:'POCSAG',baud:this.baud,address:active.address,function:active.function,encoding:active.function===0?'numeric':standard?'alphanumeric':'unspecified (alpha preview)',text,
        alphaText:alpha,numericText:numeric,hex:active.hex.join(' '),crc:'BCH+parity OK',correctedBits:active.correctedBits,codewords:active.words+1,truncated,polarity:this.invert?'invert':'normal'};
      if(this.trusted)this.emit(result);else if(this.pending.length<8)this.pending.push(result);
    }
    acceptWord(raw){
      if(this.slot===16){
        if(popcount((raw^SYNC)>>>0)>2){this.active=null;this.pending=[];this.locked=false;this.event('sync-lost');return;}
        this.slot=0;return;
      }
      const decoded=decodeCodeword(raw);
      if(!decoded){this.active=null;this.pending=[];this.locked=false;this.event('bad-codeword');return;}
      const word=decoded.word;this.validWords++;
      if(word===IDLE)this.finish();
      else if(!(word&0x80000000)){
        this.finish();this.active={address:((word>>>13)<<3)|(this.slot>>>1),function:word>>>11&3,bits:[],hex:[],words:0,correctedBits:decoded.correctedBits};
      }else if(this.active){
        const active=this.active;active.words++;active.correctedBits+=decoded.correctedBits;
        active.hex.push((word>>>11&0xfffff).toString(16).padStart(5,'0').toUpperCase());
        for(let bit=30;bit>=11;bit--)active.bits.push(word>>>bit&1);
        if(active.words>=MAX_WORDS)this.finish(true);
      }
      this.slot++;
      // A late join with no reversal preamble requires an entire valid batch
      // before publishing. An isolated sync-shaped noise burst is insufficient.
      if(!this.trusted&&this.slot===16){this.trusted=true;for(const result of this.pending)this.emit(result);this.pending=[];}
    }
    push(rawBit){
      const bit=rawBit&1;this.total++;
      this.alternating=this.previous!==null&&bit!==this.previous?this.alternating+1:0;this.previous=bit;
      if(this.alternating>=32)this.preambleAt=this.total;
      this.shift=((this.shift<<1)|bit)>>>0;
      if(this.locked){
        this.word=((this.word<<1)|(bit^this.invert))>>>0;
        if(++this.wordBits===32){this.acceptWord(this.word);this.wordBits=0;this.word=0;}
        return;
      }
      if(this.total<32)return;
      const normal=popcount((this.shift^SYNC)>>>0),inverted=popcount((this.shift^(~SYNC))>>>0),limit=this.total-this.preambleAt<=40?2:0;
      const invert=this.polarity==='invert'?true:this.polarity==='normal'?false:inverted<normal;
      if((invert?inverted:normal)>limit)return;
      this.locked=true;this.invert=invert;this.wordBits=0;this.word=0;this.slot=0;this.active=null;this.validWords=0;this.trusted=this.total-this.preambleAt<=40;this.pending=[];this.event('pocsag-sync');
    }
  }
  class Engine{
    constructor(callbacks={}){
      this.result=callbacks.result||(()=>{});this.onStatus=callbacks.status||(()=>{});this.clock=callbacks.clock||(()=>Date.now());this.enabled=false;this.generation=0;this.configId=0;
      this.rate=0;this.samples=0;this.gaps=0;this.rejected=0;this.decoded=0;this.resultDrops=0;this.statusAt=-Infinity;this.windowAt=-Infinity;this.windowResults=0;this.sequence=null;this.expectedCounter=null;this.carrier=null;
    }
    configure(options={}){
      const mode=options.mode||'pocsag',polarity=options.polarity==='inverted'?'invert':options.polarity||'auto',baud=options.baud==='auto'?'auto':Number(options.baud??1200),bandwidth=Number(options.bandwidth??12500);
      const generation=Number(options.generation??0),configId=Number(options.configId??0);
      if(!['pocsag','fsk','gfsk'].includes(mode)||!['auto','normal','invert'].includes(polarity))throw Error('Invalid decoder mode or polarity');
      if(mode==='pocsag'?baud!=='auto'&&![512,1200,2400].includes(baud):!Number.isFinite(baud)||baud<100||baud>9600)throw Error('Invalid decoder baud rate');
      if(!Number.isFinite(bandwidth)||bandwidth<1000||bandwidth>30000||![generation,configId].every(v=>Number.isInteger(v)&&v>=0&&v<=0xffffffff))throw Error('Invalid decoder settings');
      this.mode=mode;this.baud=baud;this.bandwidth=bandwidth;this.polarity=polarity;this.generation=generation>>>0;this.configId=configId>>>0;this.enabled=true;this.rate=0;this.mismatchGeneration=null;
      this.samples=this.gaps=this.rejected=this.decoded=this.resultDrops=0;this.windowAt=-Infinity;this.windowResults=0;this.reset('configure');this.status('configure',true);
      return{mode,baud,bandwidth,polarity,generation:this.generation,configId:this.configId};
    }
    stop(){this.enabled=false;this.reset('stop');this.status('stop',true);}
    reset(reason='reset'){
      this.sequence=null;this.expectedCounter=null;this.carrier=null;this.fmI=this.fmQ=0;this.haveFm=false;this.center=0;this.power=0;this.signalDb=-120;this.raw=[];this.rawOffset=0;this.rawCount=0;
      this.codecs=[];this.clocks=[];this.recent=[];
      if(this.rate){
        this.channel=new ChannelFilter(this.rate,this.bandwidth);this.dcAlpha=1-Math.exp(-1/(this.rate*.1));this.powerAlpha=1-Math.exp(-1/(this.rate*.02));
        const bauds=this.baud==='auto'?[512,1200,2400]:[this.baud];
        for(const baud of bauds){
          const codec=this.mode==='pocsag'?new Pocsag(baud,this.polarity,value=>this.emit(value),event=>this.status(event)):null;
          if(codec)this.codecs.push(codec);
          this.clocks.push(new SymbolClock(this.rate,baud,this.mode==='gfsk',value=>{
            const bit=value<0?1:0;
            if(codec)codec.push(bit);
            else{
              // Generic normal polarity means positive deviation = 1. There is
              // no universal protocol polarity, whitening, CRC or frame rule.
              this.raw.push((bit^1)^(this.polarity==='invert'?1:0));
              if(this.raw.length===RAW_BITS)this.finishRaw();
            }
          }));
        }
      }
      this.status(reason);
    }
    status(reason,force=false){
      const now=this.clock();if(!force&&now-this.statusAt<250)return;this.statusAt=now;
      this.onStatus({type:'status',generation:this.generation,configId:this.configId,state:!this.enabled?'stopped':this.mode!=='pocsag'?'raw':this.codecs.some(codec=>codec.locked)?'synchronized':'searching',reason,
        mode:this.mode,baud:this.baud,signalDb:this.signalDb,samples:this.samples,gaps:this.gaps,rejected:this.rejected,decoded:this.decoded,resultDrops:this.resultDrops,frequencyHz:this.carrier});
    }
    emit(value){
      const now=this.clock();if(now-this.windowAt>=1000){this.windowAt=now;this.windowResults=0;}
      if(this.windowResults>=MAX_RESULTS_PER_SECOND){this.resultDrops++;return;}
      const key=value.protocol==='POCSAG'?value.address+':'+value.function+':'+value.text+':'+value.baud:null;
      if(key&&this.recent.some(item=>item.key===key&&now-item.at<2000))return;
      if(key){this.recent.push({key,at:now});if(this.recent.length>8)this.recent.shift();}
      this.windowResults++;this.decoded++;
      this.result({type:'decode',generation:this.generation,configId:this.configId,frequencyHz:this.carrier,signalDb:this.signalDb,at:now,...value});
    }
    finishRaw(){
      const bits=this.raw.join('');let hex='';
      for(let n=0;n<RAW_BITS;n+=8)hex+=(n?' ':'')+parseInt(bits.slice(n,n+8),2).toString(16).padStart(2,'0').toUpperCase();
      this.raw=[];const offset=this.rawOffset;this.rawOffset+=RAW_BITS;this.rawCount++;
      if(this.signalDb<-75)return;
      this.emit({protocol:this.mode.toUpperCase(),baud:this.baud,text:'Unframed bits: '+bits,bits,hex,bitCount:RAW_BITS,bitOffset:offset,framed:false,crc:'unchecked',encoding:'raw bits; arbitrary MSB-first byte packing',polarity:this.polarity==='invert'?'invert':'normal'});
    }
    process(buffer,receivedAt){
      if(!this.enabled)return false;const packet=parsePacket(buffer);
      if(packet.generation!==this.generation){this.rejected++;if(newer(packet.generation,this.generation)&&this.mismatchGeneration!==packet.generation){this.mismatchGeneration=packet.generation;this.reset('new-generation');}return false;}
      if(this.mismatchGeneration!==null){this.rejected++;return false;}
      if(Number.isFinite(receivedAt)&&this.clock()-receivedAt>250){this.rejected++;this.gaps++;this.reset('late-packet');return false;}
      if(this.sequence!==null&&!newer(packet.sequence,this.sequence)){this.rejected++;return false;}
      if(packet.rate!==this.rate){this.rate=packet.rate;this.reset('sample-rate');}
      if(packet.flags&3||this.sequence!==null&&((packet.sequence-this.sequence)>>>0)!==1||this.expectedCounter!==null&&packet.sampleCounter!==this.expectedCounter||this.carrier!==null&&this.carrier!==packet.carrier){this.gaps++;this.reset('iq-gap');}
      this.sequence=packet.sequence;this.expectedCounter=(packet.sampleCounter+packet.count)>>>0;this.carrier=packet.carrier;
      const view=packet.view;
      for(let n=0;n<packet.count;n++){
        this.channel.push(view.getInt16(HEADER+4*n,true)/32768,view.getInt16(HEADER+4*n+2,true)/32768);
        const i=this.channel.outI,q=this.channel.outQ,power=i*i+q*q;this.power+=this.powerAlpha*(power-this.power);
        if(this.haveFm&&power>1e-12){
          const frequency=Math.atan2(this.fmI*q-this.fmQ*i,this.fmI*i+this.fmQ*q);
          this.center+=this.dcAlpha*(frequency-this.center);const baseband=frequency-this.center;
          for(const clock of this.clocks)clock.push(baseband);
        }else if(!this.haveFm){this.haveFm=true;}
        this.fmI=i;this.fmQ=q;
      }
      this.samples+=packet.count;this.signalDb=10*Math.log10(Math.max(this.power,1e-12));this.status('receiving');return true;
    }
  }
  return{Engine,parsePacket,decodeCodeword,SYNC,IDLE,MAX_WORDS,MAX_RESULTS_PER_SECOND,RAW_BITS};
});

/* SPDX-License-Identifier: GPL-3.0-or-later
 * Isolated listening DSP. Spectrum/waterfall samples never pass through here.
 * RFI1 carries already-tuned complex signed I16/Q16 at32k samples/second.
 * SSB AGC lookahead follows the receiver design principle in Gqrx's CAgc
 * (Moe Wheatley): https://github.com/gqrx-sdr/gqrx/blob/master/src/dsp/agc_impl.cpp
 * This implementation is independent; no Gqrx source is copied.
 */
(function(root,factory){
  'use strict';
  const api=factory();
  if(typeof module==='object'&&module.exports)module.exports=api;
  if(typeof WorkerGlobalScope!=='undefined'&&root instanceof WorkerGlobalScope){
    // Document and worker performance.now() can have different time origins.
    // Queue freshness uses the same epoch clock as the controller's receiveAt.
    const engine=new api.Engine({clock:()=>Date.now(),audio:message=>root.postMessage(message,[message.samples.buffer]),reset:message=>root.postMessage(message)});
    root.onmessage=event=>{
      const message=event.data||{};
      try{
        if(message.type==='configure')engine.configure(message);
        else if(message.type==='iq')engine.process(message.buffer,message.receivedAt);
        else if(message.type==='reset')engine.reset(message.reason||'reset');
        else if(message.type==='stop')engine.stop();
      }catch(error){root.postMessage({type:'error',generation:engine.generation,configId:engine.configId,message:String(error.message||error)});}
    };
  }
})(typeof globalThis!=='undefined'?globalThis:this,function(){
  'use strict';
  const OUTPUT_RATE=48000,PCM_FRAMES=960,MAGIC=0x31494652,HEADER=40,MAX_CONCEAL_MS=150;
  const clamp=(value,low,high)=>Math.max(low,Math.min(high,value));
  const newer=(value,previous)=>previous===null||(((value-previous)>>>0)>0&&((value-previous)>>>0)<0x80000000);
  const sinc=value=>Math.abs(value)<1e-10?1:Math.sin(Math.PI*value)/(Math.PI*value);
  const blackman=(index,count)=>.42-.5*Math.cos(2*Math.PI*index/(count-1))+.08*Math.cos(4*Math.PI*index/(count-1));

  function lowpass(count,cutoff,rate){
    const coefficients=new Float64Array(count),center=(count-1)/2;
    let sum=0;
    for(let n=0;n<count;n++){const value=2*cutoff/rate*sinc(2*cutoff/rate*(n-center))*blackman(n,count);coefficients[n]=value;sum+=value;}
    for(let n=0;n<count;n++)coefficients[n]/=sum;
    return coefficients;
  }

  class ComplexFir{
    constructor(real,imaginary=null,decimation=1){
      this.real=real;this.imaginary=imaginary;this.size=real.length;this.decimation=decimation;
      this.i=new Float64Array(this.size*2);this.q=new Float64Array(this.size*2);this.index=-1;this.phase=0;
      this.outI=0;this.outQ=0;
    }
    clearHistory(){this.i.fill(0);this.q.fill(0);this.index=-1;this.outI=this.outQ=0;}
    push(i,q){
      if(++this.index===this.size)this.index=0;
      this.i[this.index]=this.i[this.index+this.size]=i;this.q[this.index]=this.q[this.index+this.size]=q;
      if(++this.phase<this.decimation)return false;this.phase=0;
      let real=0,imaginary=0;const start=this.index+this.size,hr=this.real,hi=this.imaginary,historyI=this.i,historyQ=this.q;
      if(hi){for(let k=0;k<this.size;k++){const a=historyI[start-k],b=historyQ[start-k];real+=hr[k]*a-hi[k]*b;imaginary+=hr[k]*b+hi[k]*a;}}
      else{for(let k=0;k<this.size;k++){real+=hr[k]*historyI[start-k];imaginary+=hr[k]*historyQ[start-k];}}
      this.outI=real;this.outQ=imaginary;return true;
    }
  }

  function sidebandFir(bandwidth,rate,sign){
    const low=100,high=bandwidth,centerFrequency=sign*(low+high)/2;
    const real=lowpass(161,(high-low)/2,rate),imaginary=new Float64Array(real.length),delay=(real.length-1)/2;
    for(let n=0;n<real.length;n++){
      const phase=2*Math.PI*centerFrequency*(n-delay)/rate,value=real[n];
      real[n]=value*Math.cos(phase);imaginary[n]=value*Math.sin(phase);
    }
    return new ComplexFir(real,imaginary);
  }

  // Fixed rational phases retain exact sample count and history at packet
  // boundaries. The FIR also provides anti-imaging and voice-band lowpass.
  class Resampler{
    constructor(rate,cutoff,emit){
      this.rate=rate;this.emit=emit;this.size=96;this.history=new Float64Array(this.size*2);this.index=-1;
      this.inputIndex=0;this.nextTick=0;this.step=rate===16000?1:2;this.coefficients=[];
      const delay=(this.size-1)/2;
      for(let phase=0;phase<3;phase++){
        const values=new Float64Array(this.size);let sum=0;
        for(let k=0;k<this.size;k++){
          const value=2*cutoff/rate*sinc(2*cutoff/rate*(k+phase/3-delay))*blackman(k,this.size);
          values[k]=value;sum+=value;
        }
        for(let k=0;k<this.size;k++)values[k]/=sum;
        this.coefficients.push(values);
      }
    }
    push(value){
      if(++this.index===this.size)this.index=0;
      this.history[this.index]=this.history[this.index+this.size]=value;
      const boundary=(this.inputIndex+1)*3,start=this.index+this.size;
      while(this.nextTick<boundary){
        const phase=this.nextTick-this.inputIndex*3,coefficients=this.coefficients[phase];let output=0;
        for(let k=0;k<this.size;k++)output+=coefficients[k]*this.history[start-k];
        this.emit(output);this.nextTick+=this.step;
      }
      this.inputIndex++;
    }
    clearHistory(){this.history.fill(0);this.index=-1;}
    outputCount(inputSamples){return Math.max(0,Math.ceil(((this.inputIndex+inputSamples)*3-this.nextTick)/this.step));}
  }

  function parsePacket(buffer){
    if(!(buffer instanceof ArrayBuffer)||buffer.byteLength<HEADER)throw Error('Invalid IQ packet');
    const view=new DataView(buffer),version=view.getUint16(4,true),header=view.getUint16(6,true);
    const rate=view.getUint32(16,true),count=view.getUint32(20,true);
    if(view.getUint32(0,true)!==MAGIC||version!==1||header!==HEADER||![32000,64000].includes(rate)||count<1||count>1024||buffer.byteLength!==HEADER+count*4)throw Error('Invalid RFI1 dimensions');
    const carrier=view.getUint32(32,true)+view.getUint32(36,true)*4294967296;
    return {view,generation:view.getUint32(8,true),sequence:view.getUint32(12,true),rate,count,
      sampleCounter:view.getUint32(24,true),flags:view.getUint32(28,true),carrier};
  }

  class Engine{
    constructor(callbacks={}){
      this.audio=callbacks.audio||(()=>{});this.onReset=callbacks.reset||(()=>{});this.clock=callbacks.clock||(()=>typeof performance!=='undefined'?performance.now():Date.now());
      this.enabled=false;this.generation=0;this.configId=0;this.rate=0;this.sequence=null;this.expectedCounter=null;this.rejected=0;this.gaps=0;this.mismatchGeneration=null;
    }
    configure(options={}){
      const mode=options.mode||'usb';if(!['usb','lsb','nfm','am'].includes(mode))throw Error('Invalid demodulation mode');
      const bandwidth=Number(options.bandwidth??(mode==='nfm'?12500:mode==='am'?10000:2400));
      const squelch=Number(options.squelch??-100),generation=Number(options.generation??0),configId=Number(options.configId??0);
      if(!Number.isFinite(bandwidth)||!Number.isFinite(squelch)||!Number.isInteger(generation)||generation<0||generation>0xffffffff||!Number.isInteger(configId)||configId<0||configId>0xffffffff)throw Error('Invalid listening settings');
      this.mode=mode;this.bandwidth=clamp(bandwidth,mode==='nfm'?6000:mode==='am'?4000:1200,mode==='nfm'?25000:mode==='am'?12000:6000);
      this.squelch=clamp(squelch,-100,0);this.deemphasis=[50,75].includes(Number(options.deemphasis))?Number(options.deemphasis):0;
      this.useAgc=options.agc!==false;this.generation=generation>>>0;this.configId=configId>>>0;this.enabled=true;this.rate=0;this.sequence=null;this.expectedCounter=null;this.mismatchGeneration=null;
      this.reset('configure');
      return {mode:this.mode,bandwidth:this.bandwidth,squelch:this.squelch,generation:this.generation,configId:this.configId};
    }
    stop(){this.enabled=false;this.reset('stop');}
    reset(reason='reset',missingSamples=0){
      this.sequence=null;this.expectedCounter=null;this.packetMeta=null;this.power=0;this.agcPower=0;this.gain=1;
      this.gate=this.squelch<=-100;this.hang=0;this.hpPrevious=0;this.hpValue=0;this.deemphasisValue=0;
      this.fmI=0;this.fmQ=0;this.haveFm=false;this.fade=0;this.muteFrames=288;
      this.concealing=false;this.concealStart=0;this.concealPosition=0;this.concealFadeFrames=0;this.lastOutputValue=0;
      this.output=new Float32Array(PCM_FRAMES);this.outputAt=0;this.squelched=true;this.signalDb=-120;
      if(this.rate)this.buildFilters();
      this.onReset({type:'reset',generation:this.generation,configId:this.configId,reason,missingSamples,missingMs:this.rate?missingSamples*1000/this.rate:0,silence:true,flush:true});
    }
    conceal(missingSamples){
      // The caller bounds this to150ms. No gap-sized arrays or old packet
      // replay: advance the existing exact sample phases with silent input.
      const decimation=this.front?this.front.decimation:1,phase=this.front?this.front.phase:0;
      const outputFrames=this.resampler.outputCount(Math.floor((phase+missingSamples)/decimation));
      const tail=Math.min(240,this.outputAt);
      for(let n=0;n<tail;n++)this.output[this.outputAt-tail+n]*=tail>1?(tail-1-n)/(tail-1):0;
      this.concealStart=this.outputAt?0:this.lastOutputValue;
      this.concealFadeFrames=Math.min(240,outputFrames);this.concealPosition=0;
      if(this.front)this.front.clearHistory();this.channel.clearHistory();this.resampler.clearHistory();
      if(this.ssbDelay){this.ssbDelay.fill(0);this.ssbDelayAt=0;}
      this.hpPrevious=this.hpValue=this.deemphasisValue=this.fmI=this.fmQ=0;this.haveFm=false;
      this.onReset({type:'reset',generation:this.generation,configId:this.configId,reason:'iq-gap-concealed',missingSamples,
        missingMs:missingSamples*1000/this.rate,insertedFrames:outputFrames,silence:true,concealed:true,flush:false});
      this.concealing=true;
      for(let n=0;n<missingSamples;n++)this.demodulate(0,0);
      this.concealing=false;this.fade=0;this.muteFrames=288;
    }
    buildFilters(){
      if(this.mode==='nfm'||this.mode==='am'){
        this.processingRate=32000;
        this.front=this.rate===64000?new ComplexFir(lowpass(63,13000,this.rate),null,2):null;
        this.channel=new ComplexFir(lowpass(129,this.bandwidth/2,32000));
      }else{
        this.processingRate=16000;
        this.front=new ComplexFir(lowpass(this.rate===64000?127:63,6000,this.rate),null,this.rate/16000);
        this.channel=sidebandFir(this.bandwidth,16000,this.mode==='usb'?1:-1);
      }
      const rate=this.processingRate;
      // Detect level changes15ms ahead of the SSB audio. This bounded delay
      // changes latency, never sample count; every reset also clears its history.
      this.ssbDelay=this.mode==='nfm'?null:new Float64Array(Math.round(rate*.015));this.ssbDelayAt=0;
      this.powerAlpha=1-Math.exp(-1/(rate*.02));this.attack=1-Math.exp(-1/(rate*.003));this.release=1-Math.exp(-1/(rate*.4));
      this.hpAlpha=Math.exp(-2*Math.PI*(this.mode==='nfm'?150:70)/rate);
      this.deemphasisAlpha=this.deemphasis?1-Math.exp(-1/(rate*this.deemphasis*1e-6)):1;
      this.deviation=this.bandwidth>=20000?5000:2500;
      const cutoff=this.mode==='am'?Math.min(5500,this.bandwidth*.45):this.mode==='nfm'?Math.min(3600,Math.max(1800,this.bandwidth*.32)):Math.min(7200,this.bandwidth+350);
      this.resampler=new Resampler(rate,cutoff,value=>this.emit(value));
    }
    emit(value){
      if(this.concealing){
        const remaining=Math.max(0,this.concealFadeFrames-++this.concealPosition);
        value=this.concealFadeFrames?this.concealStart*remaining/this.concealFadeFrames:0;
      }else{
        let target=this.gate?1:0;
        if(this.muteFrames>0){this.muteFrames--;target=0;}
        this.fade+=clamp(target-this.fade,-1/240,1/240);
        value=Number.isFinite(value)?clamp(value*this.fade,-.98,.98):0;
      }
      this.lastOutputValue=value;
      this.output[this.outputAt++]=value;
      if(this.outputAt===PCM_FRAMES){
        const samples=this.output,metadata=this.packetMeta||{};
        this.audio({type:'audio',samples,rate:OUTPUT_RATE,generation:this.generation,configId:this.configId,...metadata,
          signalDb:this.signalDb,agcGain:this.gain,squelched:!this.gate});
        this.output=new Float32Array(PCM_FRAMES);this.outputAt=0;
      }
    }
    demodulate(i,q){
      if(this.front){if(!this.front.push(i,q))return;i=this.front.outI;q=this.front.outQ;}
      this.channel.push(i,q);i=this.channel.outI;q=this.channel.outQ;
      const power=i*i+q*q;this.power+=this.powerAlpha*(power-this.power);this.signalDb=10*Math.log10(Math.max(this.power,1e-12));
      if(this.squelch<=-100)this.gate=true;
      else if(this.signalDb>this.squelch+(this.gate?-2:2)){this.gate=true;this.hang=Math.round(this.processingRate*.12);}
      else if(this.hang>0)this.hang--;else this.gate=false;
      let audio;
      if(this.mode==='nfm'){
        audio=this.haveFm?Math.atan2(this.fmI*q-this.fmQ*i,this.fmI*i+this.fmQ*q)*this.processingRate/(2*Math.PI*this.deviation)*.35:0;
        this.fmI=i;this.fmQ=q;this.haveFm=true;
        if(this.deemphasis){this.deemphasisValue+=this.deemphasisAlpha*(audio-this.deemphasisValue);audio=this.deemphasisValue;}
      }else{
        this.agcPower+=(power>this.agcPower?this.attack:this.release)*(power-this.agcPower);
        const wanted=this.useAgc?clamp(.2/Math.sqrt(Math.max(this.agcPower*(this.mode==='am'?1:.5),1e-12)),.05,200):1;
        // The detector already smooths attack; do not add a second attack lag
        // after it. Gain recovery remains slow so voice pauses do not pump.
        if(wanted<this.gain)this.gain=wanted;else this.gain+=this.release*(wanted-this.gain);
        const delayed=this.ssbDelay[this.ssbDelayAt];this.ssbDelay[this.ssbDelayAt]=this.mode==='am'?Math.sqrt(power):i;
        if(++this.ssbDelayAt===this.ssbDelay.length)this.ssbDelayAt=0;
        audio=delayed*this.gain;
      }
      this.hpValue=this.hpAlpha*(this.hpValue+audio-this.hpPrevious);this.hpPrevious=audio;
      this.resampler.push(this.hpValue);
    }
    process(buffer,receivedAt){
      if(!this.enabled)return false;
      const packet=parsePacket(buffer);
      if(packet.generation!==this.generation){
        this.rejected++;
        if(newer(packet.generation,this.generation)&&this.mismatchGeneration!==packet.generation){this.mismatchGeneration=packet.generation;this.reset('new-generation');}
        return false;
      }
      // Once a future radio generation has appeared, old-generation packets
      // stay muted until the controller confirms settings with configure.
      if(this.mismatchGeneration!==null){this.rejected++;return false;}
      if(Number.isFinite(receivedAt)&&this.clock()-receivedAt>250){this.rejected++;this.gaps++;this.reset('late-packet');return false;}
      if(this.sequence!==null&&!newer(packet.sequence,this.sequence)){this.rejected++;return false;}
      if(this.rate!==packet.rate){this.rate=packet.rate;this.reset('sample-rate');}
      const missing=this.expectedCounter===null?0:(packet.sampleCounter-this.expectedCounter)>>>0;
      if((packet.flags&3)||(this.sequence!==null&&((packet.sequence-this.sequence)>>>0)!==1)||(this.expectedCounter!==null&&packet.sampleCounter!==this.expectedCounter)){
        this.gaps++;
        // Gap1 may describe a filter/partial-input reset without losing any
        // published IQ time. An established exact counter needs no queue flush
        // or inserted samples; unknown RF loss is explicitly marked HardGap2.
        const knownZero=missing===0&&(packet.flags&1)!==0;
        if(!(packet.flags&2)&&this.expectedCounter!==null&&(missing>0||knownZero)&&missing<=this.rate*MAX_CONCEAL_MS/1000)this.conceal(missing);
        else this.reset('iq-gap',missing<0x80000000?missing:0);
      }
      this.sequence=packet.sequence;this.expectedCounter=(packet.sampleCounter+packet.count)>>>0;
      this.packetMeta={sequence:packet.sequence,sampleCounter:packet.sampleCounter,carrierHz:packet.carrier};
      const view=packet.view;
      for(let sample=0,at=HEADER;sample<packet.count;sample++,at+=4)this.demodulate(view.getInt16(at,true)/32768,view.getInt16(at+2,true)/32768);
      return true;
    }
    // Test/offline analysis helper; normal worker delivery always uses20ms.
    drain(){return this.output.slice(0,this.outputAt);}
  }
  return {Engine,parsePacket,OUTPUT_RATE,PCM_FRAMES};
});

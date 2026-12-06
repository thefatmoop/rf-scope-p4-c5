// Optional browser-only listening. The receiver display and spectrum renderer
// remain independent; no audio context or worker exists until a user starts it.
(function(){
  'use strict';
  const clamp=(n,a,b)=>Math.min(b,Math.max(a,n));
  const newer=(n,p)=>p===null||((n-p)>>>0)>0&&((n-p)>>>0)<0x80000000;
  const nativeWidths={usb:3000,lsb:3000,nfm:12500,am:10000,wfm:200000};
  const bands={usb:[1800,2400,3000,4000],lsb:[1800,2400,3000,4000],nfm:[6000,12500,25000],wfm:[200000],am:[4000,6000,8000,10000,12000]};
  class AudioQueue{
    constructor(context){this.context=context;this.gain=context.createGain();this.gain.gain.value=0;this.gain.connect(context.destination);this.continuityGain=context.createGain();this.continuityGain.gain.value=1;this.continuityGain.connect(this.gain);this.sources=new Set();this.fading=new Set();this.times=new Map();this.nextTime=0;this.seamJoin=0;this.volume=.02;this.muted=false;this.resets=0;this.maxQueuedMs=0;this.targetMs=150;this.underruns=0;this.overruns=0;this.droppedChunks=0;this.droppedSamples=0;this.overrunReasons={};this.lastDropReason='';this.hardResets=0;this.lowWaterEvents=0;this.targetRises=0;this.targetFalls=0;this.resetReasons={};this.lastResetReason='';this.lastTroubleAt=context.currentTime;this.lastTargetChangeAt=context.currentTime;this.lastLowWaterAt=-Infinity;this.maxSources=0;}
    async resume(){await this.context.resume();if(this.context.state!=='running')throw Error('Audio is suspended. Press LISTEN again.');}
    setVolume(value,muted){this.volume=clamp(value,0,1);this.muted=muted;const now=this.context.currentTime;this.gain.gain.cancelScheduledValues(now);this.gain.gain.setTargetAtTime(muted?0:this.volume,now,.008);}
    release(source){this.sources.delete(source);this.fading.delete(source);this.times.delete(source);try{source.disconnect?.();}catch(error){}}
    prune(now){for(const source of [...this.sources,...this.fading])if((this.times.get(source)?.end??Infinity)<=now)this.release(source);}
    flush(reason='hard-reset'){const now=this.context.currentTime;this.resets++;this.lastTroubleAt=now;this.lastResetReason=reason;this.resetReasons[reason]=(this.resetReasons[reason]||0)+1;if(reason==='underrun')this.underruns++;if(['hard-reset','hard-gap','stale-iq'].includes(reason))this.hardResets++;
      this.continuityGain.gain.cancelScheduledValues(now);this.continuityGain.gain.setValueAtTime(1,now);this.seamJoin=0;
      try{this.gain.gain.cancelScheduledValues(now);this.gain.gain.setValueAtTime(this.gain.gain.value,now);this.gain.gain.linearRampToValueAtTime(0,now+.005);}catch(error){}
      for(const source of [...this.fading]){try{source.stop(now);}catch(error){}this.release(source);}
      for(const source of [...this.sources]){const time=this.times.get(source),playing=time&&time.start<=now&&time.end>now;try{source.stop(playing?now+.006:now);}catch(error){}this.sources.delete(source);if(playing&&this.fading.size===0){this.fading.add(source);this.times.set(source,{start:now,end:now+.006});}else this.release(source);}this.nextTime=0;
    }
    trouble(now,amount){this.lastTroubleAt=now;const next=Math.min(200,this.targetMs+amount);if(next!==this.targetMs){this.targetMs=next;this.targetRises++;this.lastTargetChangeAt=now;}}
    adapt(now,lead){if(lead<.06){this.lastTroubleAt=now;if(now-this.lastLowWaterAt>=1){this.lastLowWaterAt=now;this.lowWaterEvents++;this.trouble(now,10);}}
      else if(this.targetMs>150&&now-this.lastTroubleAt>=20&&now-this.lastTargetChangeAt>=5){this.targetMs=Math.max(150,this.targetMs-5);this.targetFalls++;this.lastTargetChangeAt=now;}
    }
    drop(samples,reason,now){this.overruns++;this.droppedChunks++;this.droppedSamples+=samples.length;this.lastDropReason=reason;this.overrunReasons[reason]=(this.overrunReasons[reason]||0)+1;this.lastTroubleAt=now;
      // Preserve every scheduled sample. One fade surrounds the future splice,
      // independently of volume; repeated dropped chunks share the same join.
      if(this.nextTime&&this.seamJoin!==this.nextTime){const join=this.nextTime;this.seamJoin=join;this.continuityGain.gain.setValueAtTime(1,Math.max(now,join-.004));this.continuityGain.gain.linearRampToValueAtTime(0,join);this.continuityGain.gain.linearRampToValueAtTime(1,join+.004);}return false;
    }
    push(samples,rate){if(this.context.state!=='running'||!(samples instanceof Float32Array)||!samples.length||samples.length>4800||rate!==48000)return false;
      const now=this.context.currentTime,duration=samples.length/rate;this.prune(now);
      if(this.nextTime&&this.nextTime<now){this.trouble(now,25);this.flush('underrun');}
      else if(this.nextTime)this.adapt(now,this.nextTime-now);
      if(this.nextTime&&this.nextTime+duration-now>.3500001)return this.drop(samples,'overrun-time',now);
      if(this.sources.size+this.fading.size>=18)return this.drop(samples,'overrun-nodes',now);
      const metering=!document.hidden&&document.getElementById('listenPanel')?.open;
      const level=metering?window.RfAudioMeter?.measure(samples):null;if(metering&&window.RfAudioMeter&&!level)return false;
      const first=!this.nextTime;if(first)this.nextTime=now+this.targetMs/1000;
      const buffer=this.context.createBuffer(1,samples.length,rate);buffer.copyToChannel(samples,0);
      const source=this.context.createBufferSource();source.buffer=buffer;source.connect(this.continuityGain);this.sources.add(source);this.times.set(source,{start:this.nextTime,end:this.nextTime+duration,level});source.onended=()=>this.release(source);this.maxSources=Math.max(this.maxSources,this.sources.size+this.fading.size);
      if(first){this.gain.gain.cancelScheduledValues(now);this.gain.gain.setValueAtTime(0,this.nextTime);this.gain.gain.linearRampToValueAtTime(this.muted?0:this.volume,this.nextTime+.01);}
      source.start(this.nextTime);this.nextTime+=duration;this.maxQueuedMs=Math.max(this.maxQueuedMs,(this.nextTime-now)*1000);return true;
    }
    get queuedMs(){return Math.max(0,(this.nextTime-this.context.currentTime)*1000);}
    get level(){if(this.context.state!=='running')return null;const now=this.context.currentTime;for(const source of this.sources){const t=this.times.get(source);if(t&&t.start<=now&&now<t.end)return t.level||null;}return null;}
  }
  class ListenController{
    constructor({request,beforeStart,selectContinuousView,selectRealtime,spectrum,waterfall}){
      this.request=request;this.beforeStart=beforeStart;this.idleWaiters=[];this.selectContinuousView=selectContinuousView;this.selectRealtime=selectRealtime;this.plots=[spectrum,waterfall];this.$=id=>document.getElementById(id);
      this.state=null;this.stateAt=0;this.kind='none';this.session=0;this.serverSession=0;this.generation=0;this.configId=0;this.operation=0;this.enabled=false;this.desired=false;this.waiting=false;
      this.frequencyHz=0;this.serverFrequency=0;this.mode='usb';this.bandwidth=2400;this.volume=.02;this.squelch=-100;this.muted=false;this.worker=null;this.audio=null;this.lastIQAt=0;this.lastGoodIQAt=0;this.startedAt=0;this.lastSequence=null;this.iqPackets=0;this.iqGaps=0;this.pcmChunks=0;this.pcmSamples=0;this.pcmNonzeroChunks=0;this.scheduledChunks=0;this.statusFloor=null;this.message='';this.lastStopReason='';this.lastWorkerResetReason='';this.lastWorkerMissingMs=0;this.maxWorkerMissingMs=0;this.softGapResets=0;this.signalDb=null;this.squelched=false;this.bounds=null;
      this.pendingCommand=null;this.requestBusy=false;this.drag=null;this.markers=[];
      this.$('listenToggle').onclick=()=>this.desired||this.enabled?this.stopRemote('Listening off.'):this.start();
      this.$('listenMode').onchange=()=>{this.mode=this.$('listenMode').value;this.bandwidth=this.p4?.active?nativeWidths[this.mode]:this.mode==='wfm'?200000:this.mode==='nfm'?12500:this.mode==='am'?10000:2400;this.bandOptions();this.configure();this.p4?.render();this.render();};
      this.$('listenBandwidth').onchange=()=>{if(this.p4?.active){this.bandOptions();this.render();return;}this.bandwidth=Number(this.$('listenBandwidth').value);this.configure();this.render();};
      this.$('listenVolume').oninput=()=>{this.volume=Number(this.$('listenVolume').value)/100;this.audio?.setVolume(this.volume,this.muted);this.render();};
      this.$('listenSquelch').oninput=()=>{this.squelch=Number(this.$('listenSquelch').value);clearTimeout(this.squelchTimer);this.squelchTimer=setTimeout(()=>this.configure(),100);this.render();};
      this.$('listenMute').onclick=()=>{this.muted=!this.muted;this.audio?.setVolume(this.volume,this.muted);this.render();};
      this.$('listenFrequency').onchange=()=>this.commitFrequency(this.$('listenFrequency').value);
      this.$('listenFrequency').onkeydown=event=>{if(event.key==='Enter'){event.preventDefault();this.commitFrequency(event.target.value);}};
      this.$('listenContinuous').onclick=async()=>{await this.stop('Choose LISTEN again after continuous capture is ready.');this.selectContinuousView?.(this.frequencyHz||this.state?.center);};
      this.$('listenRealtime').onclick=async()=>{this.stopRemote('Choose Listen on Remote after the realtime link connects.');await this.whenIdle();this.selectRealtime?.();};
      this.$('listenOpen').onclick=()=>{this.$('listenPanel').open=!this.$('listenPanel').open;this.render();};
      this.$('listenPanel').addEventListener('toggle',()=>{if(!this.$('listenPanel').open)this.p4?.stop('Listen panel closed.');this.render();});
      for(const canvas of this.plots){const wrapper=canvas.parentElement,band=document.createElement('div'),carrier=document.createElement('div');band.className='listen-passband';carrier.className='listen-carrier';band.setAttribute('aria-hidden','true');carrier.setAttribute('aria-hidden','true');wrapper.append(band,carrier);this.markers.push({wrapper,band,carrier});
        wrapper.addEventListener('pointerdown',event=>this.pointerDown(event,wrapper),true);wrapper.addEventListener('pointermove',event=>this.pointerMove(event,wrapper),true);wrapper.addEventListener('pointerup',event=>this.pointerUp(event,false),true);wrapper.addEventListener('pointercancel',event=>this.pointerUp(event,true),true);
        if(window.ResizeObserver)new window.ResizeObserver(()=>this.updateOverlay()).observe(wrapper);
      }
      if(window.location&&typeof URLSearchParams!=='undefined'){const preset=new URLSearchParams(window.location.search);if(Object.prototype.hasOwnProperty.call(bands,preset.get('listenMode'))){this.mode=preset.get('listenMode');this.bandwidth=this.mode==='wfm'?200000:this.mode==='am'?10000:this.mode==='nfm'?12500:2400;}const v=preset.get('volume');if(v!==null&&/^\d{1,3}$/.test(v))this.volume=clamp(Number(v)/100,0,1);this.$('listenVolume').value=String(Math.round(this.volume*100));}
      if(window.RfAudioMeter)this.meter=new window.RfAudioMeter.View(()=>this.audioLevel(),()=>this.$('listenPanel').open);
      this.bandOptions();this.render();this.timer=setInterval(()=>this.tick(),250);
    }
    bandOptions(){const select=this.$('listenBandwidth');this.bandTargetNative=!!this.p4?.active;if(this.bandTargetNative)this.bandwidth=nativeWidths[this.mode];select.replaceChildren();for(const value of this.bandTargetNative?[this.bandwidth]:bands[this.mode]){const option=document.createElement('option');option.value=String(value);option.textContent=(value/1000).toFixed(value%1000?1:0)+' kHz';select.append(option);}select.value=String(this.bandwidth);}
    availability(){const s=this.state;if(!s)return 'Connect to the receiver to listen.';if(![0,4].includes(s.source))return 'Listening is available with the Nooelec receiver.';if(s.listen?.available===false)return 'Listening resources are unavailable on the device.';if(s.sweep)return 'Sweep visits are not continuous. Choose a continuous view to listen.';if(this.mode==='wfm')return 'Use Listen P4 for WFM (FM broadcast). Remote audio supports AM, NFM, USB and LSB.';if(s.rate>1024000)return 'Listening needs 500 kHz or narrower. Choose a listening view.';if(s.capturePaused)return 'Close the settings menu to resume capture before listening.';if(s.paused)return 'Resume the receiver before starting LISTEN.';if(s.receiver!==2||s.appliedRevision<s.receiverRevision)return 'Wait for live receiver samples.';if(performance.now()-this.stateAt>2500)return 'Waiting for current receiver status.';if(this.kind!=='rtc'||!this.session)return 'Listening requires a realtime data link.';if(!this.passbandFits())return 'Move the complete listen passband inside the displayed window.';return '';}
    passband(){const f=this.frequencyHz,b=this.p4?.active?nativeWidths[this.mode]:this.bandwidth;return this.mode==='usb'?[f,f+b]:this.mode==='lsb'?[f-b,f]:[f-b/2,f+b/2];}
    passbandFits(){if(!this.state||!this.frequencyHz)return false;const [a,b]=this.passband(),lo=this.state.center-this.state.span/2,hi=this.state.center+this.state.span/2;return a>=lo&&b<=hi&&(this.p4?.active||!this.bounds||this.frequencyHz>=this.bounds.min&&this.frequencyHz<=this.bounds.max);}
    setState(next){const previous=this.state;this.state=next;this.p4?.setState(next.localSpeaker,next);this.stateAt=performance.now();if(!this.frequencyHz||(previous&&next.source!==previous.source))this.frequencyHz=Math.round(next.center);if(previous&&(next.receiverRevision!==previous.receiverRevision||next.source!==previous.source||next.rate!==previous.rate))this.bounds=null;
      if(!!next.capturePaused!==!!previous?.capturePaused){this.audio?.flush('maintenance');if(next.capturePaused){this.message='Audio paused while settings are open.';}else if(this.enabled){this.startedAt=performance.now();this.maintenanceResumingUntil=this.startedAt+3000;this.lastIQAt=this.lastGoodIQAt=0;this.configure();}}
      if(next.receiver===2)this.maintenanceResumingUntil=0;
      const maintenanceWaiting=!!next.capturePaused||performance.now()<(this.maintenanceResumingUntil||0);
      if(this.desired&&previous&&(next.source!==previous.source||next.receiverRevision!==previous.receiverRevision||next.rate!==previous.rate||next.paused||next.sweep||next.receiver!==2&&!maintenanceWaiting))this.stopRemote('Receiver settings changed. Press LISTEN again.');
      const status=next.listen,stamp=(status?.uptime??next.uptime)>>>0;
      if(status&&this.enabled&&!this.waiting&&(this.statusFloor===null||stamp===this.statusFloor||newer(stamp,this.statusFloor))){
        if(Number.isFinite(status.minFrequency)&&Number.isFinite(status.maxFrequency))this.bounds={min:status.minFrequency,max:status.maxFrequency};
        if(status.enabled===false&&(!Number.isFinite(status.generation)||status.generation===this.generation||newer(status.generation>>>0,this.generation))){const reason=typeof status.reason==='string'?status.reason.trim().slice(0,160):'';this.stopRemote((reason?reason.replace(/[.!?]+$/,''):'Listen channel stopped on the device')+'. Press LISTEN again.');}
        else if(status.enabled&&status.generation!==this.generation&&newer(status.generation>>>0,this.generation))this.stopRemote('Listen channel changed on the device. Press LISTEN again.');
      }
      if(this.desired&&!maintenanceWaiting&&this.availability())this.stopRemote(this.availability());this.render();
    }
    onTransport(session,kind){if(this.session!==session||this.kind!==kind){this.stopRemote('Data link changed. Press LISTEN again.');this.bounds=null;}this.session=Number(session)||0;this.kind=kind;this.render();}
    async start(){const reason=this.availability();if(reason){this.message=reason;this.render();return;}const operation=++this.operation;this.desired=true;this.waiting=true;this.message='Starting browser audio...';
      try{if(!this.audio){const Context=window.AudioContext||window.webkitAudioContext;if(!Context)throw Error('This browser does not provide audio playback.');let context;try{context=new Context({latencyHint:'interactive',sampleRate:48000});}catch(error){context=new Context({latencyHint:'interactive'});}this.audio=new AudioQueue(context);context.onstatechange=()=>{if(this.enabled&&context.state!=='running')this.stopRemote('Browser audio paused. Press LISTEN again.');};}
        // Keep resume in this direct user-gesture call, before any HTTP await.
        const resumed=this.audio.resume();this.audio.setVolume(this.volume,this.muted);this.render();await resumed;if(operation!==this.operation||!this.desired)return;
        await this.p4?.stop('Remote audio selected.');await this.p4?.whenIdle();await this.beforeStart?.();if(operation!==this.operation||!this.desired)return;this.queueCommand(true,operation);
      }catch(error){if(operation===this.operation)this.stopRemote(error.message);}
    }
    whenIdle(){const remote=!this.requestBusy&&!this.pendingCommand?Promise.resolve():new Promise(resolve=>this.idleWaiters.push(resolve));return Promise.all([remote,this.p4?.whenIdle()]);}
    queueCommand(enabled,operation=this.operation){const session=enabled?this.session:this.serverSession;if(!session)return;if(enabled)this.serverSession=session;this.pendingCommand={enabled,session,frequencyHz:this.frequencyHz,generation:this.generation,operation};if(!this.requestBusy)this.drainCommands();}
    async disableConfirmed(session,generation){if(!generation){const status=await this.request('/api/listen');if(!status.enabled||status.session!==session)return;generation=status.generation;}if(generation)await this.request('/api/listen',{enabled:false,session,generation});}
    async drainCommands(){this.requestBusy=true;try{while(this.pendingCommand){const command=this.pendingCommand;this.pendingCommand=null;try{
          if(!command.enabled){await this.disableConfirmed(command.session,command.generation);continue;}
          const reply=await this.request('/api/listen',{enabled:true,session:command.session,frequencyHz:command.frequencyHz});
          if(command.operation!==this.operation||!this.desired||command.session!==this.session){if(reply.enabled)await this.disableConfirmed(command.session,reply.generation);continue;}
          if(!reply.enabled||!Number.isInteger(reply.generation)||reply.rate!==32000)throw Error('The listen stream was not confirmed.');
          this.serverSession=command.session;this.generation=reply.generation>>>0;this.frequencyHz=this.serverFrequency=Math.round(reply.frequencyHz);this.statusFloor=Number.isFinite(reply.uptime)?reply.uptime>>>0:null;
          if(Number.isFinite(reply.minFrequency)&&Number.isFinite(reply.maxFrequency))this.bounds={min:reply.minFrequency,max:reply.maxFrequency};
          this.enabled=true;this.waiting=false;this.startedAt=performance.now();this.lastIQAt=this.lastGoodIQAt=0;this.lastSequence=null;this.message='Waiting for listen samples...';this.configure();this.render();
        }catch(error){if(command.enabled&&command.operation===this.operation&&this.desired)this.stopRemote(error.name==='AbortError'?'Listen request timed out. Press LISTEN to retry.':error.message);if(command.enabled)try{await this.disableConfirmed(command.session,0);}catch(ignored){}}
      }}finally{this.requestBusy=false;for(const resolve of this.idleWaiters.splice(0))resolve();this.render();}}
    configure(){if(this.p4?.active){this.p4.configure();return;}this.audio?.flush('configuration');if(!this.enabled)return;if(this.mode==='wfm'){this.stopRemote('Use Listen P4 for WFM.');return;}if(!this.passbandFits()){this.stopRemote('Move the complete passband inside the view, then LISTEN.');return;}try{if(!this.worker){const worker=new Worker('/listen-dsp.js');this.worker=worker;worker.onmessage=event=>{if(this.worker===worker)this.workerMessage(event.data);};worker.onerror=()=>{if(this.worker===worker)this.stopRemote('Audio processor stopped. Press LISTEN to retry.');};}
      this.configId=(this.configId+1)>>>0;this.worker.postMessage({type:'configure',mode:this.mode,bandwidth:this.bandwidth,squelch:this.squelch,deemphasis:this.mode==='nfm'?75:0,generation:this.generation,configId:this.configId});}catch(error){this.stopRemote('Audio processor unavailable. Press LISTEN to retry.');}
    }
    workerMessage(message){if(this.state?.capturePaused||!this.enabled||this.waiting||message.generation!==this.generation||message.configId!==this.configId)return;
      if(message.type==='error'){this.stopRemote(message.message||message.error||'Audio processing failed.');return;}
      if(message.type==='reset'){this.lastWorkerResetReason=String(message.reason||'reset').slice(0,80);this.lastWorkerMissingMs=Number.isFinite(message.missingMs)?Math.max(0,message.missingMs):0;this.maxWorkerMissingMs=Math.max(this.maxWorkerMissingMs,this.lastWorkerMissingMs);if(message.flush!==false)this.audio?.flush(message.reason==='configure'?'configuration':message.reason==='late-packet'?'stale-iq':'hard-gap');else this.softGapResets=(this.softGapResets+1)>>>0;return;}if(message.type!=='audio')return;
      this.signalDb=message.signalDb;this.squelched=!!message.squelched;
      if(message.samples instanceof Float32Array){this.pcmChunks=(this.pcmChunks+1)>>>0;this.pcmSamples=(this.pcmSamples+message.samples.length)>>>0;let nonzero=false;for(const probe of [0,1,7,31,97,263,509,message.samples.length-1])if(Math.abs(message.samples[Math.min(probe,message.samples.length-1)])>1e-7)nonzero=true;if(nonzero)this.pcmNonzeroChunks=(this.pcmNonzeroChunks+1)>>>0;}
      if(this.audio?.push(message.samples,message.rate))this.scheduledChunks=(this.scheduledChunks+1)>>>0;
    }
    receiveIQ(buffer){if(this.state?.capturePaused||!this.enabled||!this.desired||this.waiting||this.drag||!this.worker||!(buffer instanceof ArrayBuffer)||buffer.byteLength<40)return;
      const v=new DataView(buffer),count=v.getUint32(20,true),generation=v.getUint32(8,true),sequence=v.getUint32(12,true),carrier=v.getUint32(32,true)+v.getUint32(36,true)*4294967296;
      if(v.getUint32(0,true)!==0x31494652||v.getUint16(4,true)!==1||v.getUint16(6,true)!==40||generation!==this.generation||v.getUint32(16,true)!==32000||count<1||count>1024||buffer.byteLength!==40+count*4||carrier!==this.serverFrequency||!newer(sequence,this.lastSequence))return;
      const gap=!!(v.getUint32(28,true)&1)||(this.lastSequence!==null&&((sequence-this.lastSequence)>>>0)!==1);if(gap)this.iqGaps++;
      this.lastSequence=sequence;this.lastIQAt=this.lastGoodIQAt=performance.now();this.iqPackets++;this.message='';try{this.worker.postMessage({type:'iq',buffer,receivedAt:Date.now()},[buffer]);}catch(error){this.stopRemote('Audio input stopped. Press LISTEN to retry.');}
    }
    stopRemote(reason='Listening off.'){const wasActive=this.desired||this.enabled||this.waiting;this.operation++;this.desired=false;this.enabled=false;this.waiting=false;this.lastIQAt=this.lastGoodIQAt=0;this.lastSequence=null;this.audio?.flush('stop');if(this.worker){try{this.worker.postMessage({type:'stop'});}catch(error){}this.worker.terminate();this.worker=null;}this.message=this.lastStopReason=reason;
      const operation=this.operation;if(this.audio?.context.suspend)setTimeout(()=>{if(operation===this.operation&&!this.desired)this.audio.context.suspend().catch(()=>{});},10);
      if(wasActive&&this.serverSession)this.queueCommand(false);this.render();
    }
    stop(reason='Listening off.'){this.stopRemote(reason);this.p4?.stop(reason);return this.whenIdle();}
    selection(){return {mode:this.mode,frequencyHz:this.frequencyHz,squelch:this.squelch};}
    attachP4(controller){this.p4=controller;controller.onSelection=selection=>{if(this.desired||this.drag)return;const bandwidth=nativeWidths[selection.mode],squelch=Number.isInteger(selection.squelch)?selection.squelch:this.squelch,frequencyHz=Math.round(selection.frequencyHz);if(this.mode===selection.mode&&this.frequencyHz===frequencyHz&&this.squelch===squelch&&this.bandwidth===bandwidth)return;this.mode=selection.mode;this.frequencyHz=frequencyHz;this.squelch=squelch;this.bandwidth=bandwidth;this.bandOptions();this.$('listenSquelch').value=String(this.squelch);};if(this.state)controller.setState(this.state.localSpeaker,this.state);this.render();}
    commitFrequency(text){if(!/^\d+(\.\d{1,6})?$/.test(String(text).trim())){this.message='Enter carrier MHz with up to six decimals.';this.render();return;}this.setFrequency(Math.round(Number(text)*1e6),true);}
    setFrequency(frequency,commit){if(!Number.isFinite(frequency))return;if(commit&&performance.now()-this.stateAt>2500){if(this.enabled)this.frequencyHz=this.serverFrequency;this.message='Waiting for current receiver status before tuning.';this.render();return;}this.frequencyHz=Math.round(frequency);if(commit&&this.enabled&&!this.waiting&&this.frequencyHz===this.serverFrequency){this.render();return;}this.audio?.flush('carrier-change');this.updateOverlay();
      if(commit&&this.p4?.active)this.p4.configure();
      if(commit&&this.desired){if(!this.passbandFits()){this.stopRemote('Move the complete listen passband inside the view.');return;}this.operation++;this.waiting=true;this.queueCommand(true);}
      this.render();
    }
    pointerFrequency(event,wrapper){const box=wrapper.getBoundingClientRect(),half=this.state.span/2;let low=this.state.center-half,high=this.state.center+half;if(this.p4?.active){const margin=this.mode==='usb'||this.mode==='lsb'?3000:nativeWidths[this.mode]/2;low+=margin;high-=margin;}else if(this.mode==='usb')high-=this.bandwidth;else if(this.mode==='lsb')low+=this.bandwidth;else{low+=this.bandwidth/2;high-=this.bandwidth/2;}if(this.bounds&&!this.p4?.active){low=Math.max(low,this.bounds.min);high=Math.min(high,this.bounds.max);}const f=this.state.center+((clamp(event.clientX-box.left,0,box.width)/box.width)-.5)*this.state.span;return Math.round(low<=high?clamp(f,low,high):this.state.center);}
    pointerDown(event,wrapper){if(!this.state||![0,4].includes(this.state.source)||!(this.enabled||this.p4?.active||this.$('listenPanel').open)||event.button>0)return;event.preventDefault();event.stopImmediatePropagation();if(performance.now()-this.stateAt>2500)return;this.drag={pointer:event.pointerId,wrapper,original:this.frequencyHz};wrapper.setPointerCapture?.(event.pointerId);this.audio?.flush('selection');this.setFrequency(this.pointerFrequency(event,wrapper),false);}
    pointerMove(event,wrapper){if(!this.drag||this.drag.pointer!==event.pointerId)return;event.preventDefault();event.stopImmediatePropagation();this.setFrequency(this.pointerFrequency(event,this.drag.wrapper),false);}
    pointerUp(event,cancelled){if(!this.drag||this.drag.pointer!==event.pointerId)return;event.preventDefault();event.stopImmediatePropagation();const drag=this.drag;this.drag=null;drag.wrapper.releasePointerCapture?.(event.pointerId);if(cancelled){this.frequencyHz=drag.original;this.configure();this.render();return;}this.setFrequency(this.frequencyHz,true);}
    updateOverlay(){if(!this.state)return;const visible=[0,4].includes(this.state.source)&&(this.enabled||this.p4?.active||this.$('listenPanel').open),[low,high]=this.passband(),left=this.state.center-this.state.span/2;
      for(const {wrapper,band,carrier} of this.markers){const width=wrapper.getBoundingClientRect().width,x=(this.frequencyHz-left)/this.state.span*width,a=(low-left)/this.state.span*width,b=(high-left)/this.state.span*width;
        band.hidden=carrier.hidden=!visible;wrapper.classList.toggle('listen-selecting',visible);band.style.left=Math.round(clamp(a,0,width))+'px';band.style.width=Math.max(1,Math.round(clamp(b,0,width)-clamp(a,0,width)))+'px';carrier.style.left=Math.round(clamp(x,0,width))+'px';band.dataset.valid=String(this.passbandFits());band.dataset.active=String(this.enabled||!!this.p4?.enabled);
      }
    }
    tick(){const now=performance.now();if(this.state?.capturePaused){this.render();return;}if(this.desired&&now-this.stateAt>2500&&(!this.enabled||now-(this.lastGoodIQAt||this.startedAt)>3000))this.stopRemote('Receiver status and listen samples are delayed. Press LISTEN again when ready.');
      if(this.enabled&&this.lastIQAt&&now-this.lastIQAt>400){this.audio?.flush('stale-iq');this.lastIQAt=0;this.startedAt=now;this.message='Waiting for fresh listen samples...';this.configure();}
      if(this.enabled&&!this.lastIQAt&&performance.now()-this.startedAt>3000)this.stopRemote('No listen samples arrived. Press LISTEN to retry.');
      this.render();
    }
    audioLevel(){
      const p4=this.p4,s=p4?.status,now=performance.now();
      if(p4?.unknown)return {state:'stale',label:'P4 status unavailable.'};
      if(s?.enabled||p4?.waiting){
        if(this.state?.capturePaused||s?.maintenancePaused)return {state:'paused',label:'P4 · paused'};
        if(p4.waiting||!s?.ready)return {state:'buffering',label:'P4 · buffering'};
        // Reuse the normal 500 ms status packets. Never add meter polling.
        if(now-p4.stateAt>1200||!s.audioLevelValid||!Number.isFinite(s.audioLevelAgeMs)||s.audioLevelAgeMs>300)return {state:'stale',label:'P4 · waiting for audio'};
        const state=s.reason==='Squelched'?'squelched':s.volume===0?'muted':'live';
        return {state,label:'P4 · '+(state==='muted'?'muted':state==='squelched'?'squelched':'decoded audio'),rmsDb:s.audioRmsDb,peakDb:s.audioPeakDb};
      }
      if(!this.desired&&!this.enabled)return {state:'off',label:'Audio off.'};
      if(this.state?.capturePaused||this.state?.paused)return {state:'paused',label:'Remote · paused'};
      const level=this.audio?.level;
      if(this.waiting||!level)return {state:'buffering',label:'Remote · buffering'};
      const state=this.squelched?'squelched':this.muted||this.volume===0?'muted':'live';
      return {...level,state,label:'Remote · '+(state==='muted'?'muted':state==='squelched'?'squelched':'decoded audio')};
    }
    render(){if(this.bandTargetNative!==!!this.p4?.active||this.p4?.active&&this.bandwidth!==nativeWidths[this.mode])this.bandOptions();const now=performance.now(),metadataFresh=!!this.state&&now-this.stateAt<=2500,iqLive=this.enabled&&this.lastGoodIQAt&&now-this.lastGoodIQAt<=400,reason=this.availability();this.$('listenOpen').setAttribute('aria-expanded',String(this.$('listenPanel').open));this.$('listenToggle').disabled=!!reason&&!this.desired;this.$('listenToggle').textContent=this.desired?'Stop Remote':this.mode==='wfm'?'Remote unavailable for WFM':'Listen on Remote';this.$('listenToggle').title=reason||'Play audio on this browser';this.$('listenStatus').dataset.blocked=String(!!reason&&!this.desired);this.$('listenVolume').disabled=this.$('listenMute').disabled=this.mode==='wfm';this.$('listenToggle').setAttribute('aria-pressed',String(this.desired));this.$('listenToggle').dataset.state=this.waiting?'pending':this.enabled?'on':'off';this.$('listenSummaryStatus').textContent=this.p4?.active?'P4':this.desired?(this.waiting?'TUNING':this.mode.toUpperCase()):'OFF';
      for(const id of ['listenFrequency','listenMode','listenBandwidth','listenSquelch','listenContinuous','listenRealtime'])this.$(id).disabled=!metadataFresh;
      this.$('listenBandwidth').disabled=!metadataFresh||!!this.p4?.active;
      this.$('listenStatus').textContent=this.state?.capturePaused?'Audio paused while settings are open.':this.drag?'Release to tune the listen channel.':!metadataFresh&&iqLive?'Receiver status delayed; audio continues. Controls paused.':reason||this.message||(this.desired?'Browser audio active.':'Select a channel, then LISTEN.');
      if(document.activeElement!==this.$('listenFrequency'))this.$('listenFrequency').value=(this.frequencyHz/1e6).toFixed(6);this.$('listenMode').value=this.mode;this.$('listenVolumeValue').textContent=Math.round(this.volume*100)+'%';this.$('listenSquelchValue').textContent=this.squelch+' dBFS';this.$('listenMute').textContent=this.muted?'UNMUTE REMOTE':'MUTE REMOTE';this.$('listenMute').setAttribute('aria-pressed',String(this.muted));
      this.$('listenContinuous').textContent=this.mode==='wfm'?'200 kHz WFM VIEW':'100 kHz NARROW VIEW';this.$('listenContinuous').hidden=!([0,4].includes(this.state?.source)&&(this.state.sweep||this.state.rate>256000||this.mode==='wfm'&&(this.state.rate>256000||!this.passbandFits())));this.$('listenRealtime').hidden=this.mode==='wfm'||!this.state||![0,4].includes(this.state.source)||this.kind==='rtc'||!!this.state.sweep;this.$('listenSignal').textContent=!this.enabled?'':(Number.isFinite(this.signalDb)?'RF '+this.signalDb.toFixed(1)+' dBFS · ':'')+(this.squelched?'Squelched · ':'')+'Buffer '+Math.round(this.audio?.queuedMs||0)+' ms';this.meter?.tick();this.updateOverlay();
      Object.assign(document.body.dataset,{listenEnabled:String(this.enabled),listenWaiting:String(this.waiting),listenFrequencyHz:String(this.frequencyHz),listenGeneration:String(this.generation),listenMode:this.mode,listenIQPackets:String(this.iqPackets),listenIQGaps:String(this.iqGaps),listenPCMChunks:String(this.pcmChunks),listenPCMSamples:String(this.pcmSamples),listenPCMNonzeroChunks:String(this.pcmNonzeroChunks),listenScheduledChunks:String(this.scheduledChunks),listenAudioContext:this.audio?.context.state||'not-created',listenAudioQueuedMs:String(Math.round(this.audio?.queuedMs||0)),listenAudioTargetMs:String(this.audio?.targetMs||150),listenAudioResets:String(this.audio?.resets||0),listenAudioUnderruns:String(this.audio?.underruns||0),listenAudioOverruns:String(this.audio?.overruns||0),listenAudioDroppedChunks:String(this.audio?.droppedChunks||0),listenAudioDroppedSamples:String(this.audio?.droppedSamples||0),listenAudioOverrunReasons:JSON.stringify(this.audio?.overrunReasons||{}),listenAudioLastDrop:this.audio?.lastDropReason||'',listenAudioHardResets:String(this.audio?.hardResets||0),listenAudioLowWaterEvents:String(this.audio?.lowWaterEvents||0),listenAudioTargetRises:String(this.audio?.targetRises||0),listenAudioTargetFalls:String(this.audio?.targetFalls||0),listenAudioResetReasons:JSON.stringify(this.audio?.resetReasons||{}),listenAudioLastReset:this.audio?.lastResetReason||'',listenAudioMaxSources:String(this.audio?.maxSources||0),listenWorkerLastReset:this.lastWorkerResetReason,listenWorkerMissingMs:String(this.lastWorkerMissingMs),listenWorkerMaxMissingMs:String(this.maxWorkerMissingMs),listenSoftGapResets:String(this.softGapResets),listenLastStopReason:this.lastStopReason,listenMetadataFresh:String(metadataFresh),listenStateAgeMs:this.state?String(Math.round(now-this.stateAt)):'',listenIQAgeMs:this.lastGoodIQAt?String(Math.round(now-this.lastGoodIQAt)):''});
    }
  }
  ListenController.AudioQueue=AudioQueue;window.RfListenController=ListenController;
})();

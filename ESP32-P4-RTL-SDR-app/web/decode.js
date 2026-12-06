// Device-owned decoding. This page edits settings and displays bounded results;
// no browser worker, IQ connection, or audio processor is involved. Decoded
// payloads are untrusted text. Losing the browser never stops the P4 decoder.
(function(){
  'use strict';
  const MODES=['pocsag','flex','aprs','same','dtmf','fsk','gfsk','adsb','lora'],DATA_MODES=['aprs','same','dtmf'],MAX_RESULTS=200,POLL_MS=500;
  const FREQUENCY_GUIDES={
    pocsag:'Paging: 150–174, 450–470 or 929–932 MHz.\nConfirm the channel uses POCSAG; some paging signals use FLEX.',
    flex:'U.S. paging: 929–932 MHz.\nLocal tested channel: 929.613 MHz, 6400 bit/s. Start with AUTO and 25 kHz.',
    aprs:'North America: 144.390 MHz.\n1200-baud APRS packets arrive in short bursts; activity varies locally.',
    same:'NOAA weather: 162.400–162.550 MHz, in 25 kHz steps.\nPeoria: 162.475 MHz (WXJ71). Headers appear during alerts and tests.',
    dtmf:'Try FM voice channels within 144–148 or 420–450 MHz.\nNo single DTMF frequency; keypad tones appear only when sent.',
    fsk:'No fixed channel. Look for known telemetry near 433 MHz or in 902–928 MHz.\nSet the correct baud rate; this mode outputs raw bits.',
    gfsk:'No fixed channel. Look for known sub-GHz device channels near 433 MHz or in 902–928 MHz.\nSet the correct baud rate; this mode outputs raw bits.',
    adsb:'1090.000 MHz: aircraft ADS-B / Mode S.\nThis decoder uses 1090 MHz; 978 MHz UAT is a different signal.',
    lora:'U.S.: 902–928 MHz. Europe: 863–870 MHz.\nOnly 7.8/15.6 kHz LoRa fits this decoder; 125/250/500 kHz channels do not.'
  };
  const bounded=(value,limit=512)=>String(value??'').slice(0,limit);
  const pagerText=protocol=>protocol==='POCSAG'||protocol==='FLEX';
  const uint=value=>Number.isInteger(value)&&value>=0&&value<=0xffffffff;
  const newer=(value,previous)=>previous===null||(((value-previous)>>>0)>0&&((value-previous)>>>0)<0x80000000);
  const settingsIds=['decodeMode','decodeFrequency','decodeBandwidth','decodeBaud','decodePolarity','decodeSf'];
  const sameSettings=(a,b)=>!!a&&!!b&&['enabled','mode','frequencyHz','bandwidth','baud','polarity','sf','receiverRevision'].every(key=>a[key]===b[key]);
  class DecodeController{
    constructor({request,beforeStart,onOpen,onSelection,selectContinuousView,selectRealtime}={}){
      Object.assign(this,{request,beforeStart,onOpen,onSelection,selectContinuousView,selectRealtime});this.$=id=>document.getElementById(id);
      this.baudLabel=this.$('decodeBaudLabel')||document.querySelector?.('label[for="decodeBaud"]');
      this.state=null;this.stateAt=0;this.deviceStatus=null;this.generation=0;this.lastUptime=null;
      this.enabled=false;this.desired=false;this.waiting=false;this.open=false;this.destroyed=false;
      this.mode='pocsag';this.frequencyHz=0;this.serverFrequency=0;this.bandwidth=25000;this.baud=0;this.polarity='auto';this.sf=7;
      this.preview=false;this.draftDirty=false;this.draftVersion=0;this.operation=0;this.handoffs=0;this.bounds=null;
      this.requestBusy=false;this.pendingCommand=null;this.activeCommand=null;this.pendingClear=false;this.pollPending=false;this.nextPollAt=0;this.idleWaiters=[];
      this.cursor=0;this.lastSequence=null;this.results=[];this.totalResults=0;this.resultsDirty=false;this.missedMessages=false;
      this.iqPackets=0;this.iqGaps=0;this.message='';this.lastStopReason='';this.networkError=false;this.kind='none';this.session=0;
      this.$('decodeOpen').onclick=()=>this.setOpen(!this.open);
      if(this.$('decodeClose'))this.$('decodeClose').onclick=()=>this.close();
      this.$('decodeToggle').onclick=()=>this.desired||this.enabled||this.waiting?this.stop():this.start();
      this.$('decodeMode').onchange=()=>this.setMode(this.$('decodeMode').value);
      for(const id of ['decodeBaud','decodeBandwidth','decodePolarity','decodeSf'])if(this.$(id))this.$(id).onchange=()=>this.changeParameters();
      this.$('decodeFrequency').onchange=()=>this.commitFrequency(this.$('decodeFrequency').value);
      this.$('decodeFrequency').onkeydown=event=>{if(event.key==='Enter'){event.preventDefault();this.commitFrequency(event.target.value);}};
      this.$('decodeClear').onclick=()=>this.clear();this.$('decodeExport').onclick=()=>this.export();
      if(this.$('decodeContinuous'))this.$('decodeContinuous').onclick=async()=>{await this.stop('Select START after capture is ready.');this.selectContinuousView?.(this.frequencyHz||this.state?.center);};
      this.bandOptions();this.renderResults();this.render();this.timer=setInterval(()=>this.tick(),250);
    }
    setOpen(open){
      if(this.destroyed)return;const closing=this.open&&!open;this.open=!!open;if(closing)this.stop('Decoding off.');
      this.$('decodePanel').hidden=!this.open;if(this.$('decodeConsole'))this.$('decodeConsole').hidden=!this.open;
      document.body.classList.toggle('decode-open',this.open);this.onOpen?.(this.open);
      if(this.open){this.pollPending=true;this.drain();}this.render();
    }
    close(){this.setOpen(false);}
    touchDraft(){this.draftDirty=true;++this.draftVersion;}
    setMode(mode){
      if(!MODES.includes(mode)||mode===this.mode||this.destroyed)return;
      const previous=this.mode;if(this.desired||this.enabled||this.waiting)this.stop('Decoder changed. Select START when ready.');
      this.mode=mode;this.bandwidth=mode==='adsb'?1600000:mode==='lora'?15625:['pocsag','flex',...DATA_MODES].includes(mode)?25000:12500;
      if(mode==='flex'||DATA_MODES.includes(mode))this.baud=0;
      if(DATA_MODES.includes(mode))this.polarity='auto';
      if(mode==='adsb')this.frequencyHz=1090000000;else if(previous==='adsb'&&this.state)this.frequencyHz=Math.round(this.state.center);
      if(['fsk','gfsk'].includes(mode)&&this.baud===0)this.baud=1200;
      this.touchDraft();this.message='';this.bandOptions();this.render();
    }
    bandOptions(){
      const select=this.$('decodeBandwidth');select.replaceChildren();
      for(const value of this.mode==='adsb'?[1600000]:this.mode==='lora'?[7812.5,15625]:this.mode==='flex'||DATA_MODES.includes(this.mode)?[12500,25000]:[6250,12500,25000]){
        const option=document.createElement('option');option.value=String(value);option.textContent=value>=1e6?(value/1e6).toFixed(1)+' MHz capture':(value/1000).toLocaleString(undefined,{maximumFractionDigits:4})+' kHz';select.append(option);
      }
      select.value=String(this.bandwidth);
    }
    parameterError(){
      if(this.mode==='adsb')return this.frequencyHz===1090000000?'':'ADS-B uses 1090 MHz.';
      if(this.mode==='lora')return ![7812.5,15625].includes(this.bandwidth)||![7,8,9].includes(this.sf)?'LoRa: 7.8125 / 15.625 kHz, SF7–9.':'';
      if(DATA_MODES.includes(this.mode))return this.baud!==0||this.polarity!=='auto'||![12500,25000].includes(this.bandwidth)?'Use fixed protocol settings and a 12.5 or 25 kHz channel.':'';
      if(this.mode==='flex'&&(this.baud!==0||![12500,25000].includes(this.bandwidth)))return 'FLEX: automatic rate, 12.5 or 25 kHz channel.';
      if(this.mode==='pocsag'&&![0,512,1200,2400].includes(this.baud))return 'POCSAG baud: 0 AUTO, 512, 1200 or 2400.';
      if(!['pocsag','flex'].includes(this.mode)&&(!Number.isInteger(this.baud)||this.baud<100||this.baud>9600))return 'Baud must be 100–9600.';
      if(![6250,12500,25000].includes(this.bandwidth))return 'Choose a supported channel bandwidth.';
      if(!['auto','normal','invert'].includes(this.polarity))return 'Choose a valid polarity.';return '';
    }
    availability(){
      if(this.destroyed)return 'Decoder page is closed.';const s=this.state;if(!s)return 'Connect to the receiver.';
      if(![0,4].includes(s.source))return 'Use Nooelec IQ. ESP32 receivers provide spectrum snapshots.';
      if(s.sweep)return 'Choose continuous capture to decode.';if(this.deviceStatus?.available===false)return 'Device decoder resources are unavailable.';
      if(this.mode==='adsb'){
        if(s.source!==0)return 'ADS-B needs the direct Nooelec receiver.';
        if(this.deviceStatus?.adsbAvailable===false)return 'ADS-B capture resources are unavailable.';
        if(s.rate!==2048000||s.center!==1090000000||s.span!==1600000)return 'Choose the 1090 MHz capture below.';
      }else{
        if(this.mode==='lora'?this.deviceStatus?.loraAvailable===false:this.mode==='flex'?this.deviceStatus?.flexAvailable!==true:DATA_MODES.includes(this.mode)?this.deviceStatus?.dataAvailable!==true:this.deviceStatus?.narrowAvailable===false)return 'Selected decoder resources are unavailable.';
        if(s.rate>1024000)return 'Choose 500 kHz or narrower to decode.';
      }
      if(s.paused)return 'Resume the receiver first.';if(s.receiver!==2||s.appliedRevision<s.receiverRevision)return 'Wait for live receiver samples.';
      if(performance.now()-this.stateAt>3000)return 'Waiting for current receiver status.';
      return this.parameterError()||(!this.passbandFits()?'Keep the decode channel inside the displayed window.':'');
    }
    passbandFits(){
      if(!this.state||!Number.isSafeInteger(this.frequencyHz))return false;
      if(this.mode==='adsb')return this.frequencyHz===1090000000&&this.state.center===1090000000&&this.state.rate===2048000&&this.state.span===1600000;
      const half=this.bandwidth/2;return this.frequencyHz-half>=this.state.center-this.state.span/2&&this.frequencyHz+half<=this.state.center+this.state.span/2;
    }
    selection(){return {visible:this.open&&[0,4].includes(this.state?.source),frequencyHz:this.frequencyHz,bandwidth:this.bandwidth,enabled:this.enabled,valid:this.passbandFits()};}
    setState(next){
      if(!next||this.destroyed)return;
      if(uint(next.uptime)&&this.lastUptime!==null&&next.uptime!==this.lastUptime&&!newer(next.uptime,this.lastUptime)){
        this.generation=0;this.cursor=0;this.lastSequence=null;this.results=[];this.totalResults=0;this.resultsDirty=true;this.deviceStatus=null;
      }
      if(uint(next.uptime))this.lastUptime=next.uptime;const previous=this.state;this.state=next;this.stateAt=performance.now();
      if(!this.frequencyHz||previous&&previous.source!==next.source&&!this.draftDirty)this.frequencyHz=Math.round(next.center);
      if(next.decode&&typeof next.decode==='object')this.adoptStatus(next.decode);this.render();
    }
    onTransport(session,kind){this.session=Number(session)||0;this.kind=kind;this.render();}
    settings(){return {enabled:true,mode:this.mode,frequencyHz:this.frequencyHz,bandwidth:this.bandwidth,baud:this.baud,polarity:this.polarity,sf:this.sf,receiverRevision:this.state?.receiverRevision};}
    async start(){
      if(this.destroyed||this.desired||this.waiting)return;const reason=this.availability();if(reason){this.message=reason;this.render();return;}
      const operation=++this.operation;this.desired=true;this.waiting=true;this.message='Starting on device…';++this.handoffs;this.render();
      try{
        await this.beforeStart?.();if(this.destroyed||operation!==this.operation||!this.desired)return;
        const changed=this.availability();if(changed){this.desired=false;this.waiting=false;this.message=changed;return;}
        this.pendingCommand={type:'enable',operation,draftVersion:this.draftVersion,settings:this.settings()};this.drain();
      }catch(error){if(operation===this.operation){this.desired=false;this.waiting=false;this.message=bounded(error.message||'Cannot start the device decoder.',160);}}
      finally{--this.handoffs;this.resolveIdle();this.render();}
    }
    whenIdle(){if(!this.requestBusy&&!this.pendingCommand&&!this.pendingClear&&!this.handoffs)return Promise.resolve();return new Promise(resolve=>this.idleWaiters.push(resolve));}
    resolveIdle(){if(this.requestBusy||this.pendingCommand||this.pendingClear||this.handoffs)return;for(const resolve of this.idleWaiters.splice(0))resolve();}
    async drain(){
      if(this.requestBusy||this.destroyed)return;this.requestBusy=true;
      try{for(;;){
        if(this.destroyed)break;
        if(this.pendingCommand){
          const command=this.pendingCommand;this.pendingCommand=null;this.activeCommand=command;
          try{
            if(command.type==='enable'&&!this.generation){
              const current=await this.request('/api/decode?after='+(this.cursor>>>0));if(this.destroyed)break;
              if(!current?.status||!uint(current.status.generation))throw Error('Read device decoder status before starting.');
              this.adoptStatus(current.status);if(Array.isArray(current.results))this.acceptResults(current.results);
              if(command.operation!==this.operation)continue;
            }
            const body=command.type==='enable'?{...command.settings,...(this.generation?{generation:this.generation}:{})}:{enabled:false,...(command.generation?{generation:command.generation}:{})};
            const reply=await this.request('/api/decode',body);if(this.destroyed)break;
            const status=reply?.status;if(!status||typeof status.enabled!=='boolean'||!uint(status.generation))throw Error('Device decoder status was not confirmed.');
            if(command.operation!==this.operation){
              if(command.type==='enable'&&status.enabled&&!this.desired)this.pendingCommand={type:'stop',operation:this.operation,generation:status.generation};
              continue;
            }
            this.waiting=false;this.message='';this.networkError=false;
            if(command.type==='enable'&&command.draftVersion===this.draftVersion)this.draftDirty=false;
            this.adoptStatus(status,{command:true});this.pollPending=true;
          }catch(error){
            if(command.operation===this.operation){this.waiting=false;this.message=bounded(error.message||'Device request failed.',160)+' Checking device status…';this.networkError=true;}
            this.pollPending=true;
          }finally{this.activeCommand=null;}
          continue;
        }
        if(this.pendingClear){
          this.pendingClear=false;
          try{
            const reply=await this.request('/api/decode',{clear:true});if(this.destroyed)break;if(!reply?.status)throw Error('Log clear was not confirmed.');
            this.results=[];this.totalResults=0;this.lastSequence=null;this.resultsDirty=true;if(uint(reply.status.latestSequence))this.cursor=reply.status.latestSequence;
            this.missedMessages=false;this.adoptStatus(reply.status);this.message='Device log cleared.';
          }catch(error){this.message=bounded(error.message||'Cannot clear the device log.',160);}continue;
        }
        if(this.pollPending){
          this.pollPending=false;this.nextPollAt=performance.now()+POLL_MS;
          try{
            const reply=await this.request('/api/decode?after='+(this.cursor>>>0));if(this.destroyed)break;
            if(!reply?.status||!Array.isArray(reply.results))throw Error('Invalid device decoder response.');
            this.adoptStatus(reply.status);this.acceptResults(reply.results);if(uint(reply.next)&&(this.cursor===0||newer(reply.next,this.cursor)))this.cursor=reply.next;
            if(this.networkError){this.message='';this.networkError=false;}
            if(reply.missed){this.missedMessages=true;this.message='Older messages expired from the device log.';}if(reply.more)this.nextPollAt=performance.now();
          }catch(error){this.message=bounded(error.message||'Device decoder is temporarily unreachable.',160);this.networkError=true;}
          if(this.pendingCommand||this.pendingClear)continue;break;
        }
        break;
      }}finally{this.requestBusy=false;this.resolveIdle();this.render();}
    }
    adoptStatus(status,{command=false}={}){
      if(!status||typeof status!=='object'||!uint(status.generation))return false;const generation=status.generation>>>0;
      if(this.generation&&generation!==this.generation&&!newer(generation,this.generation))return false;
      this.deviceStatus={...status};this.generation=generation;this.iqPackets=uint(status.inputPackets)?status.inputPackets:0;this.iqGaps=uint(status.inputGaps)?status.inputGaps:0;
      if(command||!this.waiting&&!this.pendingCommand&&!this.handoffs){this.enabled=!!status.enabled;this.desired=this.enabled;}
      if(Number.isSafeInteger(status.frequencyHz))this.serverFrequency=status.frequencyHz;
      if(!this.draftDirty&&!this.preview){
        const previous=this.mode;if(MODES.includes(status.mode))this.mode=status.mode;
        if(Number.isSafeInteger(status.frequencyHz)&&status.frequencyHz>0)this.frequencyHz=status.frequencyHz;
        if(Number.isFinite(status.bandwidth)&&status.bandwidth>0)this.bandwidth=status.bandwidth;
        if(Number.isInteger(status.baud)&&status.baud>=0)this.baud=status.baud;
        if(['auto','normal','invert'].includes(status.polarity))this.polarity=status.polarity;if(Number.isInteger(status.sf))this.sf=status.sf;
        if(previous!==this.mode)this.bandOptions();
      }
      if(!status.enabled&&!this.waiting)this.lastStopReason=bounded(status.reason||'Decoding off.',160);return true;
    }
    stop(reason='Decoding off.'){
      if(this.destroyed)return this.whenIdle();const wasActive=this.desired||this.enabled||this.waiting||!this.deviceStatus||this.deviceStatus.enabled;
      ++this.operation;this.desired=false;this.enabled=false;this.waiting=!!wasActive;this.preview=false;this.message=this.lastStopReason=bounded(reason,160);
      if(wasActive){this.pendingCommand={type:'stop',operation:this.operation,generation:this.generation};this.drain();}
      this.render();this.resolveIdle();return this.whenIdle();
    }
    configure(){
      if(!this.enabled&&!this.desired)return;const error=this.availability();if(error){this.message='Not applied: '+error;this.render();return;}
      const settings=this.settings();if([this.pendingCommand,this.activeCommand].some(command=>command?.type==='enable'&&sameSettings(command.settings,settings)))return;
      const operation=++this.operation;this.desired=true;this.waiting=true;this.message='Updating device decoder…';
      this.pendingCommand={type:'enable',operation,draftVersion:this.draftVersion,settings};this.drain();this.render();
    }
    changeParameters(){
      this.baud=this.mode==='flex'||DATA_MODES.includes(this.mode)?0:Number(this.$('decodeBaud').value);this.bandwidth=Number(this.$('decodeBandwidth').value);this.polarity=DATA_MODES.includes(this.mode)?'auto':this.$('decodePolarity').value;this.sf=Number(this.$('decodeSf')?.value)||7;
      this.touchDraft();this.message=this.parameterError();if(!this.message&&(this.enabled||this.desired))this.configure();this.render();
    }
    commitFrequency(text){if(!/^\d+(\.\d{1,6})?$/.test(String(text).trim())){this.message='Enter MHz with up to six decimals.';this.render();return;}this.setFrequency(Math.round(Number(text)*1e6),true);}
    setFrequency(frequency,commit=true){
      const value=Math.round(frequency);if(!Number.isSafeInteger(value)||value<0||this.destroyed)return;
      if(this.mode==='adsb'&&value!==1090000000){this.message='ADS-B uses 1090 MHz.';this.render();return;}
      const changed=value!==this.frequencyHz;this.frequencyHz=value;this.preview=!commit&&value!==this.serverFrequency;if(changed)this.touchDraft();
      if(commit&&(this.enabled||this.desired)&&value!==this.serverFrequency)this.configure();else if(commit)this.preview=false;this.render();
    }
    receiveIQ(){return false;}
    receiveADSB(){return false;}
    tick(){if(this.destroyed)return;if((this.open||this.enabled||this.desired)&&performance.now()>=this.nextPollAt&&!this.requestBusy){this.pollPending=true;this.drain();}this.render();}
    clear(){if(this.destroyed)return Promise.resolve();this.pendingClear=true;this.drain();return this.whenIdle();}
    acceptResults(messages){
      for(const message of messages){
        if(!message||!uint(message.sequence)||!uint(message.generation)||!newer(message.sequence,this.lastSequence))continue;
        const protocol=String(message.protocol||'').toUpperCase();if(!['POCSAG','FLEX','APRS','SAME','DTMF','FSK','GFSK','ADS-B','LORA'].includes(protocol))continue;
        if(!Number.isSafeInteger(message.frequencyHz)||message.frequencyHz<0||!uint(message.at))continue;
        const entry={sequence:message.sequence,generation:message.generation,at:message.at,protocol,frequencyHz:message.frequencyHz,text:bounded(message.text),hex:bounded(message.hex,1024),crc:bounded(message.crc,80),truncated:message.truncated===true};
        if(typeof message.verified==='boolean')entry.verified=message.verified;
        for(const key of ['baud','function','correctedBits','sf','cr','payloadLength'])if(Number.isSafeInteger(message[key])&&message[key]>=0)entry[key]=message[key];
        if(Number.isSafeInteger(message.address)&&message.address>=0||typeof message.address==='string')entry.address=typeof message.address==='string'?bounded(message.address,32):message.address;
        if(protocol==='FLEX'){
          if(typeof message.addressText==='string'&&/^\d{1,20}$/.test(message.addressText))entry.address=message.addressText;
          for(const [key,max] of Object.entries({levels:4,symbolRate:3200,phase:3,cycle:15,frame:127,messageType:7,fiw:0xffffffff,biw:0xffffffff,vector:0xffffffff}))if(uint(message[key])&&message[key]<=max&&(key!=='levels'||[2,4].includes(message[key])))entry[key]=message[key];
          for(const key of ['supported','fragmented','longAddress'])if(typeof message[key]==='boolean')entry[key]=message[key];
        }
        for(const key of ['bandwidth','snrDb','cfoHz'])if(Number.isFinite(message[key]))entry[key]=message[key];
        if(Number.isSafeInteger(message.unixMs)&&message.unixMs>0)entry.unixMs=message.unixMs;
        this.lastSequence=message.sequence;this.results.push(entry);if(this.results.length>MAX_RESULTS)this.results.shift();++this.totalResults;this.resultsDirty=true;
      }
    }
    uptimeText(ms){return 'UP '+[Math.floor(ms/3600000),Math.floor(ms/60000)%60,Math.floor(ms/1000)%60].map(value=>String(value).padStart(2,'0')).join(':')+'.'+String(ms%1000).padStart(3,'0');}
    renderResults(){
      const list=this.$('decodeResults');list.replaceChildren();
      for(const entry of this.results){
        const item=document.createElement('li'),time=entry.unixMs?new Date(entry.unixMs).toLocaleTimeString():this.uptimeText(entry.at),meta=[time,entry.protocol,(entry.frequencyHz/1e6).toFixed(6)+' MHz'];
        if(entry.protocol==='LORA')meta.push('SF'+(entry.sf||'?'));else if(entry.protocol!=='ADS-B'&&entry.baud>0)meta.push(entry.baud+(entry.protocol==='FLEX'?' bit/s':' baud'));
        if(entry.protocol==='FLEX'){
          if(entry.levels)meta.push(entry.levels+'-FSK');
          if(entry.longAddress)meta.push('LONG ADDR');
          if(entry.phase!==undefined)meta.push('PHASE '+'ABCD'[entry.phase]);
          if(entry.cycle!==undefined&&entry.frame!==undefined)meta.push('C'+entry.cycle+'/F'+entry.frame);
          if(entry.supported===false)meta.push('UNSUPPORTED TYPE');if(entry.fragmented)meta.push('FRAGMENT');
        }
        if(entry.address!==undefined)meta.push('addr '+entry.address);if(entry.function!==undefined)meta.push('fn '+entry.function);if(entry.correctedBits)meta.push(entry.correctedBits+' corrected');
        if(['FSK','GFSK'].includes(entry.protocol))meta.push('unframed / unchecked');else if(entry.crc)meta.push(entry.crc);if(entry.truncated)meta.push('TRUNCATED');
        item.textContent=meta.join(' · ')+(entry.text?'\n'+entry.text:'')+(entry.hex&&!pagerText(entry.protocol)?'\nHEX '+entry.hex:'');list.append(item);
      }
      this.$('decodeResultCount').textContent=this.results.length+(this.totalResults>this.results.length?' / '+this.totalResults:'');this.resultsDirty=false;
    }
    export(){
      if(!this.results.length)return;
      const results=this.results.map(entry=>{if(!pagerText(entry.protocol))return entry;const {hex,...message}=entry;return message;});
      const blob=new Blob([JSON.stringify({format:'rf-scope-decode-v2',processing:'ESP32-P4',exportedAt:new Date().toISOString(),note:'at is device uptime in milliseconds. POCSAG/FLEX payloads are decoded text without hex dumps. FSK/GFSK is unframed and unchecked. Truncated verified prefixes are marked.',results},null,2)],{type:'application/json'});
      const url=URL.createObjectURL(blob),link=document.createElement('a');link.href=url;link.download='rf-scope-decode-'+new Date().toISOString().replace(/[:.]/g,'-')+'.json';link.click();setTimeout(()=>URL.revokeObjectURL(url),1000);
    }
    renderSignal(){
      const output=this.$('decodeSignal');if(!output)return;const status=this.deviceStatus;
      const flex=this.mode==='flex',data=DATA_MODES.includes(this.mode);
      output.hidden=!['pocsag','flex',...DATA_MODES].includes(this.mode)||status?.mode!==this.mode||status.available!==true||(flex?status.flexAvailable!==true:data?status.dataAvailable!==true:status.narrowAvailable===false)||!status.enabled;
      if(output.hidden){output.textContent='';return;}
      const count=value=>uint(value)?value:0,synchronized=status.synchronized===true&&!this.networkError;
      if(data){
        const signal=Number.isFinite(status.signalDb)&&status.signalDb>-120&&status.signalDb<=12?status.signalDb.toFixed(1).replace('-','−'):'—';
        output.textContent=(this.networkError?'STATUS STALE':'MONITORING')+' · '+signal+' dBFS\nRESULTS '+count(status.decoded);
        output.classList.toggle('synchronized',false);output.title='Native P4 processing uses an unfiltered, unsquelched channel independent of speaker volume. APRS requires an AX.25 FCS. SAME uses valid format and repeated-header agreement; DTMF is dual-tone detection. Neither SAME nor DTMF has a packet CRC. Signal is current; results accumulate since START.';return;
      }
      if(flex){
        const rate=[1600,3200,6400].includes(status.detectedBaud)?' '+status.detectedBaud:'';
        const levels=[2,4].includes(status.flexLevels)?' / '+status.flexLevels+'-FSK':'';
        const signal=Number.isFinite(status.signalDb)&&status.signalDb>-120&&status.signalDb<=12?status.signalDb.toFixed(1).replace('-','−'):'—';
        output.textContent=[(this.networkError?'STATUS STALE':synchronized?'SYNC'+rate+levels:'HUNT')+' · '+signal+' dBFS','FRAMES '+count(status.flexFrames)+' · BCH ERR '+count(status.bchErrors),'FIW '+count(status.flexFiwErrors)+' · PARITY '+count(status.flexParityErrors)+' · VECTOR '+count(status.flexVectorErrors)].join('\n');
        output.classList.toggle('synchronized',synchronized);output.title='FLEX rate and 2/4-FSK levels come from validated synchronization. HUNT/SYNC and signal are current; frame and error counters accumulate since START. Frames and syncs are not decoded pages. Unsupported types: '+count(status.flexUnsupported)+'. Only DECODED contains accepted message results; fragments are marked and not silently joined.';return;
      }
      const baud=[512,1200,2400].includes(status.detectedBaud)?' '+status.detectedBaud:'';
      const signal=Number.isFinite(status.signalDb)&&status.signalDb>-120&&status.signalDb<=12?status.signalDb.toFixed(1).replace('-','−'):'—';
      const offset=Number.isFinite(status.frequencyOffsetHz)&&Math.abs(status.frequencyOffsetHz)<=16000?Math.round(status.frequencyOffsetHz):null;
      const near=Number.isInteger(status.nearSyncMinBits)&&status.nearSyncMinBits>=0&&status.nearSyncMinBits<32?'BEST '+status.nearSyncMinBits+'/32':'';
      const details=[offset===null?'':('BIAS '+(offset<0?'−':'+')+Math.abs(offset)+' Hz'),near].filter(Boolean);
      output.textContent=[(this.networkError?'STATUS STALE':synchronized?'SYNC'+baud:'HUNT')+' · '+signal+' dBFS','BCH '+count(status.codewords)+' OK / '+count(status.bchErrors)+' BAD',...(details.length?[details.join(' · ')]:[])].join('\n');
      output.classList.toggle('synchronized',synchronized);output.title='HUNT/SYNC and signal are current. BCH counts and BEST sync-word distance accumulate since START; BEST is not current lock or a decoded page. AUTO totals combine the 512, 1200 and 2400 baud paths. BCH OK includes corrected codewords. BIAS is the current 100 ms discriminator mean, not a retained or calibrated carrier offset.';
    }
    render(){
      if(this.destroyed)return;const reason=this.availability(),active=this.desired||this.enabled||this.waiting,fresh=!!this.state&&performance.now()-this.stateAt<=3000;
      const guide=this.$('decodeFrequencyGuide');
      if(guide){const hint=(FREQUENCY_GUIDES[this.mode]||'Choose a decoder for frequency suggestions.')+(this.state?.source===4?'\nUse direct Nooelec for these VHF/UHF examples.':'');if(guide.textContent!==hint)guide.textContent=hint;}
      this.$('decodeOpen').setAttribute('aria-expanded',String(this.open));this.$('decodeOpen').setAttribute('aria-pressed',String(this.open));this.$('decodeToggle').textContent=active?'STOP':'START';this.$('decodeToggle').disabled=!!reason&&!active;this.$('decodeToggle').setAttribute('aria-pressed',String(active));
      this.$('decodeSummaryStatus').textContent=active?(this.waiting?'WAIT':String(this.deviceStatus?.mode||this.mode).toUpperCase()):'OFF';this.$('decodeStatus').textContent=this.message||(!active?reason:'')||(active?(this.deviceStatus?.reason||'Decoding on P4.'):this.mode==='lora'?'Narrow LoRa: 7.8/15.6 kHz, SF7–9.':'Select a channel, then START.');
      this.renderSignal();
      const values={decodeMode:this.mode,decodeFrequency:(this.frequencyHz/1e6).toFixed(6),decodeBandwidth:String(this.bandwidth),decodeBaud:String(this.baud),decodePolarity:this.polarity,decodeSf:String(this.sf)};
      for(const id of settingsIds)if(this.$(id)&&document.activeElement!==this.$(id))this.$(id).value=values[id];
      this.$('decodeFrequency').disabled=!fresh||this.mode==='adsb';this.$('decodePolarity').disabled=this.mode==='adsb'||this.mode==='lora'||DATA_MODES.includes(this.mode);this.$('decodeBaud').disabled=this.mode==='flex'||this.$('decodePolarity').disabled;this.$('decodeBaud').min=['pocsag','flex',...DATA_MODES].includes(this.mode)?'0':'100';this.$('decodeBaud').placeholder=['pocsag','flex'].includes(this.mode)?'0 = AUTO':'';this.$('decodeBaud').title=this.mode==='pocsag'?'0 = AUTO; 512, 1200 or 2400 baud':this.mode==='flex'?'FLEX rate is detected automatically':'Known symbol rate, 100–9600 baud';
      if(this.baudLabel)this.baudLabel.hidden=this.mode==='flex';if(this.$('decodeAutoRate'))this.$('decodeAutoRate').hidden=this.mode!=='flex';
      this.$('decodeDigitalSettings')?.classList.toggle('auto-rate',this.mode==='flex');
      if(this.baudLabel?.firstChild?.nodeType===3)this.baudLabel.firstChild.textContent=this.mode==='pocsag'?'BAUD / 0=AUTO':'BAUD';
      if(this.$('decodeDigitalSettings'))this.$('decodeDigitalSettings').hidden=this.mode==='adsb'||this.mode==='lora'||DATA_MODES.includes(this.mode);if(this.$('decodeLoraSettings'))this.$('decodeLoraSettings').hidden=this.mode!=='lora';this.$('decodeExport').disabled=!this.results.length;
      if(this.$('decodeContinuous')){this.$('decodeContinuous').hidden=this.mode==='adsb'?(!this.state||this.state.source===0&&this.state.center===1090000000&&this.state.rate===2048000&&this.state.span===1600000):!([0,4].includes(this.state?.source)&&(this.state.sweep||this.state.rate>1024000));this.$('decodeContinuous').textContent=this.mode==='adsb'?'1090 MHz CAPTURE':'100 kHz CAPTURE';}
      if(this.$('decodeRealtime'))this.$('decodeRealtime').hidden=true;if(this.resultsDirty)this.renderResults();
      Object.assign(document.body.dataset,{decodeEnabled:String(this.enabled),decodeWaiting:String(this.waiting),decodeMode:this.mode,decodeFrequencyHz:String(this.frequencyHz),decodeGeneration:String(this.generation),decodeIQPackets:String(this.iqPackets),decodeIQGaps:String(this.iqGaps),decodeWorkerPending:'0',decodeResults:String(this.results.length),decodeLastStopReason:this.lastStopReason,decodeProcessing:'device'});this.onSelection?.(this.selection());
    }
    destroy(){if(this.destroyed)return;this.destroyed=true;++this.operation;clearInterval(this.timer);this.pendingCommand=null;this.pendingClear=false;this.pollPending=false;this.resolveIdle();}
  }
  window.RfDecodeController=DecodeController;
})();

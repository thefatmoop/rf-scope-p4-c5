// Native speaker control. No audio, I/Q worker, realtime session, or browser
// lifetime is required for playback; confirmed firmware state is authoritative.
(function(){
  'use strict';
  const modes=['am','nfm','wfm','lsb','usb'];
  const half={am:5000,nfm:6250,wfm:100000,lsb:3000,usb:3000};
  const newer=(a,b)=>a===b||((a-b)>>>0)>0&&((a-b)>>>0)<0x80000000;
  class P4ListenController{
    constructor({request,getSelection,beforeStart,onChange}){
      this.request=request;this.getSelection=getSelection;this.beforeStart=beforeStart;this.onChange=onChange;this.$=id=>document.getElementById(id);
      this.status=null;this.receiver=null;this.stateAt=0;this.volume=1;this.enabled=false;this.desired=false;this.waiting=false;this.unknown=false;this.editing=false;this.operation=0;this.pending=0;this.chain=Promise.resolve();this.message='P4 speaker off.';
      this.$('listenP4Toggle').onclick=()=>this.active||this.unknown?this.stop():this.start();
      this.$('listenP4Volume').value='1';
      this.$('listenP4Volume').oninput=()=>{this.volume=Math.min(100,Math.max(0,Number(this.$('listenP4Volume').value)||0));this.configure();this.render();};
      this.render();
    }
    get active(){return this.enabled||this.desired||this.waiting;}
    selection(){const s=this.getSelection();return {frequencyHz:Math.round(s.frequencyHz),mode:s.mode,squelch:Math.round(s.squelch),volume:this.volume};}
    availability(){const s=this.receiver,q=this.selection();if(!s)return 'Waiting for receiver status.';if(performance.now()-this.stateAt>2500||this.unknown)return 'Refresh P4 status before starting.';if(![0,4].includes(s.source))return 'P4 listening needs the Nooelec receiver.';if(this.status?.available===false)return 'P4 audio unavailable.';if(s.sweep)return 'Select continuous capture for audio.';if(s.paused&&!this.status?.maintenancePaused)return 'Resume capture first.';if(s.receiver!==2||s.appliedRevision<s.receiverRevision)return 'Waiting for receiver samples.';if(!Object.hasOwn(half,q.mode))return 'Select an audio mode.';if(s.rate>256000)return 'P4 audio needs a narrow capture for steady playback. Choose the narrow-view shortcut.';const h=half[q.mode];if(q.frequencyHz-h<s.center-s.span/2||q.frequencyHz+h>s.center+s.span/2)return q.mode==='wfm'?'WFM needs its complete 200 kHz channel in view.':'Move the complete audio channel inside the view.';return '';}
    accept(reply){if(!reply||!Number.isInteger(reply.generation)||typeof reply.enabled!=='boolean')throw Error('Invalid P4 speaker status.');if(this.status&&!newer(reply.generation>>>0,this.status.generation>>>0))return false;
      const wasEnabled=this.enabled;this.status={...reply};this.unknown=false;this.enabled=!!reply.enabled&&!!reply.browser;this.desired=this.enabled;
      if(wasEnabled&&!this.enabled)this.message=reply.enabled?'P4 speaker controlled locally.':'P4 stopped: '+String(reply.reason||'Off').slice(0,120);
      if(!this.editing&&reply.browser&&Number.isInteger(reply.volume))this.volume=Math.min(100,Math.max(0,reply.volume));
      if(this.enabled&&!this.editing){const mode=typeof reply.mode==='string'?reply.mode:modes[reply.mode];if(mode&&Number.isFinite(reply.frequencyHz))this.onSelection?.({mode,frequencyHz:reply.frequencyHz,squelch:reply.squelch});}
      return true;
    }
    setState(status,receiver){const reboot=this.receiver&&Number.isFinite(receiver.uptime)&&receiver.uptime<this.receiver.uptime;this.receiver=receiver;this.stateAt=performance.now();if(reboot){this.status=null;this.enabled=this.desired=false;this.unknown=false;this.operation++;}if(status&&!this.pending){try{this.accept(status);}catch(error){this.message=error.message;}}this.render();}
    whenIdle(){return this.chain;}
    async start(){const why=this.availability();if(why){this.message=why;this.render();return;}const op=++this.operation;this.desired=true;this.waiting=true;this.message='Starting P4 audio...';this.render();
      try{await this.beforeStart?.();if(op!==this.operation||!this.desired)return;await this.enqueue(true,op,this.selection());}catch(error){if(op===this.operation){this.waiting=false;this.desired=this.enabled;this.message=error.message;this.render();}}
    }
    configure(){if(!this.active)return;this.editing=true;clearTimeout(this.configTimer);this.configTimer=setTimeout(()=>{if(!this.active)return;const why=this.availability();if(why){this.stop(why,true);return;}const op=++this.operation;this.desired=true;this.waiting=true;this.enqueue(true,op,this.selection());},100);}
    stop(reason='P4 speaker off.',keepSelection=false){clearTimeout(this.configTimer);this.editing=keepSelection;const was=this.active||this.unknown;const op=++this.operation;this.desired=false;this.waiting=was;this.message=reason;this.render();if(was)return this.enqueue(false,op);return this.chain;}
    enqueue(enabled,op,selection){const requestedMessage=this.message;this.pending++;this.chain=this.chain.catch(()=>{}).then(async()=>{
      try{
        const current=await this.request('/api/local-listen');this.accept(current);
        // STOP, a new selection, and local controls win over queued old starts.
        if(op!==this.operation)return;
        if(!enabled&&(!current.enabled||!current.browser)){this.enabled=this.desired=false;return;}
        const revision=this.receiver?.receiverRevision??current.receiverRevision;
        const body={enabled,generation:current.generation,receiverRevision:revision,...(enabled?selection:{})};
        const reply=await this.request('/api/local-listen',body);this.accept(reply);
        if(op!==this.operation&&reply.enabled&&reply.browser){
          // A late accepted enable is retired before processing any newer start.
          this.accept(await this.request('/api/local-listen',{enabled:false,generation:reply.generation,receiverRevision:reply.receiverRevision??revision}));
        }else if(op===this.operation)this.message=reply.enabled?(reply.reason||'P4 audio active.'):enabled?'P4 stopped: '+(reply.reason||'Off'):requestedMessage;
      }catch(error){
        // Never retry an ambiguous enable: ask what actually happened. Audio
        // deliberately continues through browser/Wi-Fi loss until explicit STOP.
        try{this.accept(await this.request('/api/local-listen'));this.message='P4 status confirmed after interrupted request.';}
        catch(ignored){this.unknown=true;this.message='P4 status unknown. Audio may continue; reconnect to stop it.';}
        if(!this.unknown&&!enabled&&this.enabled)this.message='P4 stop was not confirmed. Press Stop P4 to retry.';
      }finally{this.pending--;if(op===this.operation){this.waiting=false;this.desired=this.enabled;this.editing=false;if(this.status&&!this.unknown)this.accept(this.status);}this.render();}
    });return this.chain;}
    render(){const button=this.$('listenP4Toggle'),why=this.availability();button.textContent=this.active||this.unknown?'Stop P4':'Listen P4';button.disabled=!!why&&!this.active&&!this.unknown;button.setAttribute('aria-pressed',String(this.enabled));button.dataset.state=this.unknown?'unknown':this.waiting?'pending':this.enabled?'on':'off';this.$('listenP4VolumeValue').textContent=this.volume+'%';if(document.activeElement!==this.$('listenP4Volume'))this.$('listenP4Volume').value=String(this.volume);
      this.$('listenP4Volume').disabled=this.waiting;const reason=this.status?.reason||'';this.$('listenP4Status').textContent=this.waiting?'Updating P4 speaker...':this.unknown?this.message:this.enabled?(this.status?.maintenancePaused?'P4 audio paused while settings are open.':reason+(this.status?.queuedMs?' / '+this.status.queuedMs+' ms queued':'')):why||this.message;
      Object.assign(document.body.dataset,{listenP4Enabled:String(this.enabled),listenP4Waiting:String(this.waiting),listenP4Unknown:String(this.unknown),listenP4Generation:String(this.status?.generation||0),listenP4Volume:String(this.volume),listenP4QueuedMs:String(this.status?.queuedMs||0)});this.onChange?.();
    }
  }
  window.RfP4ListenController=P4ListenController;
})();

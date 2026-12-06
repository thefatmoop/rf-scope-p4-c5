/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Offline, application-only A/B OTA. Works over plain HTTP without WebCrypto. */
(function(root){'use strict';
const K=new Uint32Array([0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2]);
const rotate=(v,n)=>(v>>>n)|(v<<(32-n));
function sha256(input){
  const bytes=input instanceof Uint8Array?input:new Uint8Array(input),length=bytes.length;
  const padded=new Uint8Array(Math.ceil((length+9)/64)*64);padded.set(bytes);padded[length]=128;
  const view=new DataView(padded.buffer);view.setUint32(padded.length-8,Math.floor(length/0x20000000));view.setUint32(padded.length-4,(length*8)>>>0);
  const h=new Uint32Array([0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19]),w=new Uint32Array(64);
  for(let offset=0;offset<padded.length;offset+=64){
    for(let i=0;i<16;i++)w[i]=view.getUint32(offset+i*4);
    for(let i=16;i<64;i++){const x=w[i-15],y=w[i-2];w[i]=(w[i-16]+(rotate(x,7)^rotate(x,18)^(x>>>3))+w[i-7]+(rotate(y,17)^rotate(y,19)^(y>>>10)))>>>0;}
    let[a,b,c,d,e,f,g,z]=h;
    for(let i=0;i<64;i++){const t1=(z+(rotate(e,6)^rotate(e,11)^rotate(e,25))+((e&f)^(~e&g))+K[i]+w[i])>>>0,t2=((rotate(a,2)^rotate(a,13)^rotate(a,22))+((a&b)^(a&c)^(b&c)))>>>0;z=g;g=f;f=e;e=(d+t1)>>>0;d=c;c=b;b=a;a=(t1+t2)>>>0;}
    const values=[a,b,c,d,e,f,g,z];for(let i=0;i<8;i++)h[i]=(h[i]+values[i])>>>0;
  }
  return Array.from(h,x=>x.toString(16).padStart(8,'0')).join('');
}
const wait=ms=>new Promise(resolve=>setTimeout(resolve,ms));
function acceptedOffset(status,size,chunk){
  const offset=status?.offset;if(!Number.isSafeInteger(offset)||offset<0||offset>size||(offset!==size&&offset%chunk))throw Error('Device returned an invalid upload offset. Current firmware remains protected.');return offset;
}
class RfOtaController {
  constructor(options={}){
    this.getToken=options.getToken||(()=>null);this.beforeStart=options.beforeStart||(()=>{});this.onBusy=options.onBusy||(()=>{});this.fetch=options.fetch||root.fetch.bind(root);
    this.elements={};for(const id of ['otaFile','otaStart','otaCancel','otaProgress','otaStatus','otaDetails','otaRollback'])this.elements[id]=root.document?.getElementById(id);
    this.busy=false;this.cancelled=false;this.open=false;this.status=null;this.pollTimer=0;
    this.elements.otaStart?.addEventListener('click',()=>this.start());this.elements.otaCancel?.addEventListener('click',()=>this.cancel());this.elements.otaRollback?.addEventListener('click',()=>this.rollback());
    this.elements.otaFile?.addEventListener('change',()=>this.render());this.render();
  }
  text(value){if(this.elements.otaStatus)this.elements.otaStatus.textContent=value;}
  authorizationToken(appToken){return this.refreshedToken&&appToken===this.staleToken?this.refreshedToken:appToken;}
  async request(action,extra={},options={}){
    const controller=new AbortController(),timer=setTimeout(()=>controller.abort(),options.timeout||15000);
    const appToken=await this.getToken();
    const token=this.authorizationToken(appToken);
    try{
      if(!token)throw Error('Waiting for device status. Reconnect and retry.');
      const headers={'X-RF-Token':token};let method='GET',path='/api/ota',body;
      if(options.chunk){method='PUT';path+='/chunk';Object.assign(headers,options.headers);body=options.chunk;}
      else if(action){method='POST';headers['Content-Type']='application/json';body=JSON.stringify({action,...extra});}
      const response=await this.fetch(path,{method,headers,body,cache:'no-store',signal:controller.signal});
      let status;try{status=await response.json();}catch{throw Error('Device response interrupted; resynchronizing.');}
      if(status?.protocol!==1)throw Error('This firmware does not support the protected updater.');
      this.status=status;this.render();if(!response.ok){const error=Error(status.message||'Update request failed');error.status=response.status;error.ota=status;throw error;}return status;
    }finally{clearTimeout(timer);}
  }
  async refresh(){try{return await this.request();}catch(error){if(!this.busy)this.text(error.message);throw error;}}
  setOpen(open){this.open=!!open;clearTimeout(this.pollTimer);if(this.open){this.refresh().catch(()=>{});this.poll();}}
  poll(){clearTimeout(this.pollTimer);if(!this.open)return;this.pollTimer=setTimeout(async()=>{if(!this.busy)await this.refresh().catch(()=>{});this.poll();},2500);}
  render(){
    const s=this.status,e=this.elements,staged=['armed','receiving','validating','ready'].includes(s?.phase);
    if(e.otaStart)e.otaStart.disabled=this.busy||!e.otaFile?.files?.length||(!s?.available&&!staged);
    if(e.otaFile)e.otaFile.disabled=this.busy;
    if(e.otaCancel){e.otaCancel.disabled=!(this.busy||staged);e.otaCancel.hidden=!(this.busy||staged);}
    if(e.otaRollback){e.otaRollback.disabled=this.busy||!s?.canRollback;e.otaRollback.hidden=!s?.canRollback;}
    if(e.otaProgress){e.otaProgress.max=s?.size||1;e.otaProgress.value=s?.offset||0;e.otaProgress.hidden=!this.busy&&!staged&&s?.phase!=='rebooting';}
    if(s){if(!this.busy)this.text(s.message);if(e.otaDetails)e.otaDetails.textContent=`v${s.currentVersion||''}${s.currentBuild?` · ${s.currentBuild}`:''} · ${s.currentSlot||''}${s.currentElfSHA256?` · ${s.currentElfSHA256.slice(0,12)}`:''}${s.pendingVerify?' · checking boot health':''}${s.size?` · ${Math.floor((s.offset||0)*100/s.size)}%`:''}`;}
  }
  setBusy(value){this.busy=value;this.onBusy(value);this.render();}
  async synchronize(hash,size,chunk){
    const s=await this.request();if(s.sha256!==hash||s.size!==size)throw Error('Upload session changed. Select the same file and restart.');acceptedOffset(s,size,chunk);return s;
  }
  async start(){
    if(this.busy)return;const file=this.elements.otaFile?.files?.[0];if(!file)return;
    this.cancelled=false;this.setBusy(true);
    try{
      await this.beforeStart();this.text('Checking application file…');await wait(0);
      const bytes=new Uint8Array(await file.arrayBuffer());
      const max=this.status?.maxSize||0x600000;
      if(bytes.length<288||bytes.length>max||bytes[0]!==0xe9||new DataView(bytes.buffer).getUint16(12,true)!==0x12)throw Error('Select the RF Scope ESP32-P4 application .bin, not a merged/factory image.');
      const hash=sha256(bytes);if(this.cancelled)throw Error('Update cancelled.');
      let s;for(let attempt=0;;attempt++){try{s=await this.request('start',{size:bytes.length,sha256:hash});break;}catch(error){if(error.status||attempt>=4)throw error;this.text('Connection interrupted; resuming update session…');await wait(400+attempt*300);}}
      const chunk=s.chunkSize;if(chunk!==16384)throw Error('Unsupported update chunk size.');let offset=acceptedOffset(s,bytes.length,chunk),failures=0;
      while(offset<bytes.length){
        if(this.cancelled)throw Error('Update cancelled.');const part=bytes.subarray(offset,Math.min(bytes.length,offset+chunk));
        this.text(`Uploading ${Math.floor(offset*100/bytes.length)}% · current firmware protected`);
        try{
          s=await this.request(null,{}, {chunk:part,headers:{'Content-Type':'application/octet-stream','X-OTA-Session':s.session,'X-OTA-Offset':String(offset),'X-OTA-SHA256':sha256(part)}});
          const next=acceptedOffset(s,bytes.length,chunk);if(next<=offset)throw Error('Device did not commit the chunk.');offset=next;failures=0;
        }catch(error){
          if(this.cancelled)throw error;if(error.status===422&&error.ota?.phase==='error')throw error;
          if(++failures>8)throw Error('Connection remains unavailable. Current firmware retained. Reconnect, select the same file and resume.');
          this.text('Connection interrupted; checking committed bytes…');await wait(Math.min(2500,300*failures));
          try{s=await this.synchronize(hash,bytes.length,chunk);offset=acceptedOffset(s,bytes.length,chunk);}catch(sync){if(sync.status===401||sync.status===403)throw sync;}
        }
      }
      if(this.cancelled)throw Error('Update cancelled.');this.text('Verifying complete image and recovery slot…');
      for(let attempt=0;;attempt++){
        try{s=await this.request('finish',{session:s.session}, {timeout:60000});break;}catch(error){if(error.status||attempt>=3)throw error;s=await this.synchronize(hash,bytes.length,chunk);if(s.phase==='ready')break;await wait(500);}
      }
      if(this.cancelled)throw Error('Update cancelled.');this.text('Verified. Restarting into protected trial boot…');
      // A lost restart response is expected when the device reboots quickly.
      try{await this.request('reboot',{session:s.session}, {timeout:12000});}catch(error){if(error.status)throw error;}
      await this.waitForBoot();
    }catch(error){this.lastResult=error.message||'Update interrupted. Current firmware retained.';}
    finally{this.setBusy(false);if(this.lastResult){this.text(this.lastResult);this.lastResult='';}}
  }
  async freshStatus(){
    // Session tokens change on reboot. Obtain a fresh token using existing
    // read-only status, rather than repeatedly sending a stale upload token.
    const abort=new AbortController(),timer=setTimeout(()=>abort.abort(),5000);
    try{const r=await this.fetch('/api/state',{cache:'no-store',signal:abort.signal}),state=await r.json();if(!r.ok||!state.token)throw Error('Device reconnecting');
      // Exclusive OTA intentionally closes the viewer, so its cached state
      // cannot supply the new boot token until the user explicitly reconnects.
      this.staleToken=await this.getToken();this.refreshedToken=state.token;
      const response=await this.fetch('/api/ota',{headers:{'X-RF-Token':state.token},cache:'no-store',signal:abort.signal});const status=await response.json();if(!response.ok||status.protocol!==1)throw Error('Device reconnecting');this.status=status;this.render();return status;
    }finally{clearTimeout(timer);}
  }
  async waitForBoot(){
    const started=Date.now();await wait(1800);
    while(Date.now()-started<155000){
      try{const s=await this.freshStatus();if(s.recovered){this.text('Previous firmware restored automatically after failed boot checks.');return;}if(s.available&&!s.pendingVerify&&s.phase!=='rebooting'){this.text('Update complete. Firmware passed boot health checks.');return;}this.text(s.pendingVerify?'Reconnected · checking display, controls and network…':'Waiting for protected restart…');}catch{this.text('Restarting · reconnecting to device…');}
      await wait(1500);
    }
    throw Error('Device not reachable yet. The unconfirmed update automatically rolls back. Reconnect to the normal Wi-Fi or RF Scope setup AP.');
  }
  async cancel(){
    this.cancelled=true;this.text('Cancelling update…');try{await this.request('cancel');this.text('Update cancelled. Current firmware retained.');}catch{this.text('Cancel pending. No incomplete image can boot; the session expires automatically.');}this.render();
  }
  async rollback(){if(this.busy)return;this.setBusy(true);try{await this.beforeStart();await this.request('rollback');this.text('Restarting previous firmware…');await this.waitForBoot();}catch(error){this.text(error.message);}finally{this.setBusy(false);}}
}
root.RfOtaController=RfOtaController;
if(typeof module==='object'&&module.exports)module.exports={RfOtaController,sha256,acceptedOffset};
})(typeof window==='object'?window:globalThis);

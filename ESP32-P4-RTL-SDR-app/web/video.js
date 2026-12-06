// SPDX-License-Identifier: GPL-3.0-or-later
'use strict';
const $=id=>document.getElementById(id),video=$('video'),screen=$('screen');
const MAX_MSE_QUEUE=12; // Absorb a bounded TCP retransmission burst on the client.
let ws=null,media=null,source=null,url=null,queue=[],generation=0,retryTimer=0,watchdog=0;
let pendingFrame=null,timeline=[],presentations=0,noticeUntil=0,clockOffset=0,clockError=Infinity,frameInterval=.05,failed=false;
let mediaTicks=0,fragmentSequence=0,activeRecord=null,awaitingKey=true,lastSync=0,firstArrival=0,firstShown=0,stallAt=0,stalls=0,stallMs=0,lastUnderflow=0,jitterTarget=.12,lastSeek=0,statsAt=0;
let fetches=new Set(),clockReady=false,bestRtt=Infinity,controlPromise=null,playerMode='mse',rtc=null,rtcSession=0,rtcTimer=0,rtcTimeout=0,rtcFrames=new Map(),rtcCandidates=[],rtcStatsAt=0,autoFailed=false,rtcPending=[],rtcPosting=false,rtcSentBase=null,rtcStopPromise=null;
let receiveAges=[],shownAges=[];
let rtcOfferId=0,rtcCandidateId=0,rtcStatsTimer=0;
let autoPlayback=null;
const median=a=>a.length?[...a].sort((a,b)=>a-b)[Math.floor(a.length/2)]:0;
let state=null,lastSequence=0,lastArrival=0,lastPresented=0,baseAt=null,sample=0,started=0,received=0,frames=0,lastFrame=null,bufferOp=null,live=false,clickBusy=false;
let streamMime=null;
let frameCallbackId=0,frameCallbackGeneration=0,presentationErrors=0;
let healthTimer=0,videoHealthPromise=null,localBlocked=false,lcdMode='standby',lcdBusy=false,resumeBusy=false,lastLcdPostAt=0;
let lastFrameAppendAt=0,continuousAppendAt=0,decoderGraceUntil=0;
function status(text){$('status').textContent=text;}
function notice(text){noticeUntil=performance.now()+1800;status(text);}
function overlay(text){$('overlay').hidden=!text;$('overlay').textContent=text;}
function fail(text){if(failed||localBlocked)return;failed=true;video.dataset.lastError=text;status('RECONNECTING');overlay(text+' Reconnecting…');if(ws){ws.onclose=null;ws.close();}clearTimeout(retryTimer);retryWhenAllowed(generation);}
function cleanup(){
  ++generation;if(frameCallbackId&&video.cancelVideoFrameCallback)video.cancelVideoFrameCallback(frameCallbackId);frameCallbackId=frameCallbackGeneration=0;clearTimeout(retryTimer);clearTimeout(healthTimer);clearInterval(watchdog);clearTimeout(rtcTimer);clearTimeout(rtcTimeout);stopRtc();for(const c of fetches)c.abort();fetches.clear();if(ws){ws.onclose=null;ws.close();ws=null;}
  video.pause();video.srcObject=null;video.removeAttribute('src');video.load();if(url)URL.revokeObjectURL(url);url=null;source=media=null;queue=[];bufferOp=null;activeRecord=null;live=false;lastSequence=0;lastPresented=0;
}
function ack(record){if(record?.credited)return;if(record)record.credited=true;if((!record||record.gen===generation)&&ws?.readyState===WebSocket.OPEN)ws.send('next');}
function sync(){if(ws?.readyState===WebSocket.OPEN&&performance.now()-lastSync>250){ws.send('sync');lastSync=performance.now();}}
function resync(){awaitingKey=true;for(const item of queue)if(item.frame)ack(item.record);queue=queue.filter(item=>!item.frame);sync();}
function pump(){
  if(!source||bufferOp||source.updating||!queue.length)return;
  // Keep at most one fragment in addition to init. A credit is returned only
  // after the fragment has been consumed by Media Source.
  const item=queue.shift();bufferOp=item.frame?'frame':'init';activeRecord=item.record||null;
  if(item.frame){const r=item.record;r.time=mediaTicks/90000;item.data=AvcMux.fragment(item.list,++fragmentSequence,mediaTicks,r.key,r.duration);mediaTicks+=r.duration;timeline.push(r);timeline=timeline.slice(-180);}
  try{source.appendBuffer(item.data);if(item.frame){const time=performance.now();if(!lastFrameAppendAt||time-lastFrameAppendAt>500){continuousAppendAt=time;decoderGraceUntil=time+1000;}lastFrameAppendAt=time;}}catch(e){bufferOp=null;fail('Video buffer error: '+e.message);ws?.close();}
}
function bufferEnded(gen){
  if(gen!==generation)return;
  const finished=bufferOp,r=activeRecord;bufferOp=null;activeRecord=null;
  if(finished==='frame'){ack(r);if(r?.jump&&video.buffered.length)video.currentTime=r.time;catchUp();}pump();
}
function prune(){
  // updating may become false before its queued updateend event is dispatched.
  // Keep ownership until that event; a timer must never overwrite a frame's
  // pending credit with a removal operation. Prune in batches, not every tick.
  if(!source||bufferOp||source.updating||queue.length||!source.buffered.length||video.currentTime-source.buffered.start(0)<10)return;
  bufferOp='remove';try{source.remove(0,video.currentTime-5);}catch{bufferOp=null;}
}
function catchUp(){
  if(!video.buffered.length)return;
  const end=video.buffered.end(video.buffered.length-1),start=video.buffered.start(video.buffered.length-1);
  // MSE needs enough future frames to leave HAVE_CURRENT_DATA. Seeking on
  // small Wi-Fi jitter repeatedly flushes its decoder and destroys shown FPS.
  const target=Math.max(jitterTarget,Math.min(.75,frameInterval*(frameInterval>.1?1.5:3))),lag=end-video.currentTime;
  if(!video.seeking&&performance.now()-lastSeek>400&&(video.currentTime<start||lag>Math.max(.5,target+.25))){video.currentTime=Math.max(start,end-target);lastSeek=performance.now();}
  // Drain modest backlog without repeatedly flushing the decoder with seeks.
  video.playbackRate=lag>target+.05?1.05:lag<target*.5?.98:1;
  if(media?.readyState==='open'&&media.setLiveSeekableRange)media.setLiveSeekableRange(start,end);
  if(video.paused)video.play().catch(()=>{status('TAP DISPLAY TO START VIDEO');});
}
async function connect(){
  if(localBlocked){showLocalControl();return;}
  cleanup();overlay('Connecting to the P4 hardware encoder…');status('CONNECTING');const gen=generation;video.dataset.sessions=String(Number(video.dataset.sessions||0)+1);
  failed=false;state=null;receiveAges=[];shownAges=[];frameInterval=.05;pendingFrame=null;timeline=[];presentations=0;noticeUntil=0;baseAt=null;sample=0;received=frames=0;started=performance.now();lastArrival=0;lastFrame=null;bufferOp=null;streamMime=null;mediaTicks=fragmentSequence=0;awaitingKey=true;firstArrival=firstShown=stallAt=stalls=stallMs=lastUnderflow=lastSeek=statsAt=0;jitterTarget=.12;clockReady=false;clockError=bestRtt=Infinity;
  const selection=$('transport')?.value||'mse';
  if(!autoFailed){delete video.dataset.rtcFallback;delete video.dataset.playbackFallback;$('status').title='';}
  videoHealthPromise=monitorVideoHealth(gen);
  // /api/video supplies the control token and clock too. Don't compete with
  // the first keyframe by fetching the full receiver state on a second socket.
  controlPromise=videoHealthPromise;
  if(video.dataset.lastError)video.dataset.lastRetryReason=video.dataset.lastError;
  delete video.dataset.lastError;
  if(selection!=='mse'&&!(selection==='auto'&&autoFailed)){startRtc(gen,selection==='auto');return;}
  if(rtcStopPromise)await rtcStopPromise;
  if(gen===generation&&!localBlocked)startMse(gen);
}
async function loadControls(gen){
  for(let attempt=0;attempt<3;attempt++){try{const c=new AbortController();fetches.add(c);const timer=setTimeout(()=>c.abort(),1200),at=performance.now();try{const r=await fetch('/api/state',{cache:'no-store',signal:c.signal});if(!r.ok)throw Error('Controls unavailable');const value=await r.json(),end=performance.now();if(gen!==generation)return;state=value;calibrate(value.uptime,at,end);return value;}finally{clearTimeout(timer);fetches.delete(c);}}catch{if(gen!==generation)return;}}
  if(gen===generation)notice('VIDEO LIVE · CONTROLS RECONNECTING');return null;
}
function calibrate(deviceAt,sent,end){const rtt=end-sent;if(rtt<bestRtt){bestRtt=rtt;clockOffset=deviceAt-(sent+end)/2;clockError=rtt/2;clockReady=true;}}
function showLocalControl(message){
  status('LOCAL CONTROL · PRESS RECONNECT');overlay(message||'The local touchscreen has control. Press RECONNECT to request remote video again.');
}
function holdLocalControl(message){
  if(!localBlocked){localBlocked=true;cleanup();}failed=true;live=false;video.dataset.localTakeover='true';showLocalControl(message);
}
async function videoHealth(gen){
  const controller=new AbortController();fetches.add(controller);const timer=setTimeout(()=>controller.abort(),1200),sent=performance.now();
  try{const r=await fetch('/api/video',{cache:'no-store',signal:controller.signal});if(!r.ok)throw Error('Display status unavailable');const data=await r.json();if(gen!==generation)return null;
    const token=r.headers?.get('X-RF-Token');if(token)state={token};
    if(Number.isFinite(data.now))calibrate(data.now,sent,performance.now());
    video.dataset.localTakeover=String(!!data.localTakeover);video.dataset.displayRemoteActive=String(!!data.displayRemoteActive);
    if(['mirror','notice','standby'].includes(data.lcdMode)&&!lcdBusy&&sent>=lastLcdPostAt){lcdMode=data.lcdMode;if($('lcdMode'))$('lcdMode').value=lcdMode;video.dataset.lcdMode=lcdMode;}
    if(data.localTakeover)holdLocalControl(data.message);return data;
  }finally{clearTimeout(timer);fetches.delete(controller);}
}
async function monitorVideoHealth(gen){
  // The session poll already checks physical takeover throughout negotiation.
  // Keep the first SDP/keyframe clear of competing HTTP status requests.
  let value=null;if(!(rtc&&rtcSession&&!firstShown)){try{value=await videoHealth(gen);}catch{}}
  if(gen===generation&&!localBlocked)healthTimer=setTimeout(()=>monitorVideoHealth(gen),rtcSession?3500:1500);
  return value;
}
async function retryWhenAllowed(gen){
  if(gen!==generation||localBlocked||document.hidden)return;
  try{const health=await videoHealth(gen);if(gen!==generation||localBlocked||!health)return;retryTimer=setTimeout(()=>{if(gen===generation&&!localBlocked&&!document.hidden)connect();},500);}
  catch{if(gen===generation&&!localBlocked)retryTimer=setTimeout(()=>retryWhenAllowed(gen),1500);}
}
async function postVideo(body,gen){
  if(!state?.token)throw Error('Controls are reconnecting. Try again shortly.');
  const r=await fetch('/api/video',{method:'POST',headers:{'Content-Type':'application/json','X-RF-Token':state.token},body:JSON.stringify(body),signal:AbortSignal.timeout(2000)}),data=await r.json();
  if(gen!==generation)throw Error('Display session changed.');
  if(data.localTakeover&&body.resume!==true){holdLocalControl(data.message);throw Error(data.message||'Local control is active.');}
  if(!r.ok)throw Error(data.message||'Display setting could not be applied.');return data;
}
async function manualReconnect(){
  if(resumeBusy)return;resumeBusy=true;const gen=generation;if($('reconnect'))$('reconnect').disabled=true;status('REQUESTING REMOTE CONTROL');
  try{const auth=await loadControls(gen);if(gen!==generation)return;if(!auth?.token)throw Error('Device controls are unavailable. Press RECONNECT to retry.');await postVideo({resume:true},gen);if(gen!==generation)return;
    localBlocked=false;failed=false;autoFailed=false;video.dataset.localTakeover='false';connect();
  }catch(e){if(gen===generation){if(localBlocked)showLocalControl(e.message);else{status('RECONNECT FAILED');overlay(e.message+' Press RECONNECT to retry.');}}}
  finally{resumeBusy=false;if($('reconnect'))$('reconnect').disabled=false;}
}
async function setLcdMode(){
  if(lcdBusy)return;const gen=generation,selected=$('lcdMode').value,previous=lcdMode;
  if(!['mirror','notice','standby'].includes(selected))return;lcdBusy=true;
  try{if(!state?.token)await loadControls(gen);if(gen!==generation)return;await postVideo({lcd:selected},gen);if(gen!==generation)return;lcdMode=selected;lastLcdPostAt=performance.now();video.dataset.lcdMode=selected;notice('LOCAL LCD UPDATED');}
  catch(e){if(gen===generation){$('lcdMode').value=previous;if(localBlocked)showLocalControl();else notice(e.message);}}
  finally{lcdBusy=false;}
}
function startMse(gen){
  playerMode='mse';video.dataset.transport='mse';video.srcObject=null;lastFrameAppendAt=continuousAppendAt=decoderGraceUntil=0;
  if(!window.MediaSource){fail('This browser does not support H.264 Media Source playback.');return;}
  media=new MediaSource();url=URL.createObjectURL(media);video.src=url;armFrames(gen,true);
  let socketAt=0;
  setTimeout(()=>{if(gen===generation&&playerMode==='mse'&&!socketAt&&!firstArrival&&!failed)fail('Video connection did not open.');},6500);
  media.addEventListener('sourceopen',()=>{
    if(gen!==generation)return;
    armFrames(gen,true);
    ws=new WebSocket(`ws://${location.host}/video-stream`);ws.binaryType='arraybuffer';
    ws.onopen=()=>{if(gen!==generation)return;socketAt=performance.now();status('WAITING FOR KEYFRAME');overlay('Waiting for the first H.264 picture…');};
    ws.onmessage=e=>{
      if(gen!==generation||typeof e.data==='string')return;
      const v=new DataView(e.data);if(v.byteLength<24||v.getUint32(0,true)!==0x31564652){fail('Invalid video packet.');ws.close();return;}
      const sequence=v.getUint32(4,true),at=v.getUint32(8,true),flags=v.getUint16(20,true),key=!!(flags&1),width=v.getUint16(16,true),height=v.getUint16(18,true),fps=v.getUint16(22,true);
      if(flags&~3||![[720,1280],[1280,720]].some(d=>d[0]===width&&d[1]===height)||fps<1||fps>60){fail('Invalid video format.');return;}
      $('surface').classList.toggle('portrait',!!(v.getUint16(20,true)&2));
      const arrival=performance.now();if(lastArrival&&arrival-lastArrival>500){continuousAppendAt=0;decoderGraceUntil=arrival+1000;}lastArrival=arrival;if(!firstArrival)firstArrival=lastArrival;const record={gen,sequence,at,captureAt:at,key,arrival:lastArrival,credited:false};received+=v.byteLength;frames++;
      const list=AvcMux.nals(new Uint8Array(e.data,24));
      if(!list.some(n=>[1,5].includes(n[0]&31))||key!==list.some(n=>(n[0]&31)===5)){fail('Invalid H.264 frame.');return;}
      const gap=lastSequence&&((sequence-lastSequence)>>>0)!==1;lastSequence=sequence;
      // TCP may deliver valid reference pictures after a retransmission. Keep
      // decoding in-order pictures through brief delay; dropping one would
      // invalidate every dependent picture and provoke another large IDR.
      if(clockReady){const age=lastArrival+clockOffset-at;receiveAges.push(age);receiveAges=receiveAges.slice(-90);if(baseAt!==null&&age>Math.max(5000,clockError*4)){resync();ack(record);return;}}
      if(gap&&!key){resync();ack(record);return;}if(awaitingKey&&!key){sync();ack(record);return;}
      if(baseAt===null){
        const sps=list.find(n=>(n[0]&31)===7),pps=list.find(n=>(n[0]&31)===8);if(!key||!sps||sps.length<4||!pps){sync();ack(record);return;}
        streamMime='video/mp4; codecs="avc1.'+[...sps.slice(1,4)].map(n=>n.toString(16).padStart(2,'0')).join('')+'"';
        if(!MediaSource.isTypeSupported(streamMime)){fail('This browser cannot decode the encoder H.264 profile.');return;}
        try{source=media.addSourceBuffer(streamMime);media.duration=Infinity;source.mode='segments';source.addEventListener('error',()=>{if(gen===generation)fail('The browser rejected an encoded video frame.');});source.addEventListener('updateend',()=>bufferEnded(gen));}
        catch(e){fail(e.message);return;}
        video.dataset.mseCodec=streamMime;baseAt=at;frameInterval=1/fps;queue.push({data:AvcMux.init(sps,pps,width,height),frame:false});
      }
      if(awaitingKey){record.jump=!!pendingFrame;awaitingKey=false;}
      const delta=pendingFrame?((at-pendingFrame.at)>>>0)/1000:Math.max(.15,1/fps);if(pendingFrame&&delta>0&&delta<1.5)frameInterval=frameInterval*.8+delta*.2;
      record.duration=Math.round(Math.max(.01,Math.min(1,delta||frameInterval))*90000);pendingFrame={at};
      if(queue.filter(i=>i.frame).length>=MAX_MSE_QUEUE){resync();ack(record);return;}
      queue.push({frame:true,list,record});pump();updateStats();
    };
    ws.onerror=()=>status('CONNECTION ERROR');
    ws.onclose=e=>{if(gen!==generation)return;live=false;video.dataset.closeCode=String(e.code);if(!failed)fail('Video disconnected.');};
    let lastPlayhead=video.currentTime,lastPlayheadAt=performance.now(),lastPaintRecovery=0;
    watchdog=setInterval(()=>{if(gen!==generation||failed)return;const time=performance.now(),age=time-(lastArrival||started);live=!!firstShown&&time-lastPresented<1000&&age<1000;
      const playhead=video.currentTime;if(!video.seeking&&time-lastSeek>300&&playhead-lastPlayhead>.005)lastPlayheadAt=time;lastPlayhead=playhead;
      const supplied=!!lastFrameAppendAt&&time-lastFrameAppendAt<=500&&age<=500;if(!supplied)continuousAppendAt=0;else if(!continuousAppendAt)continuousAppendAt=time;
      if(!firstArrival&&socketAt&&time-socketAt>10500){fail('No keyframe arrived from the P4.');return;}
      if(firstArrival&&!firstShown&&time-firstArrival>5000){fail('The browser could not present the first picture.');return;}
      if(firstShown&&age>5000){fail('Video connection stalled.');return;}
      if(firstShown&&age<750&&time-lastPresented>1800&&!document.hidden){
        if(time-lastPaintRecovery>1000){lastPaintRecovery=time;armFrames(gen,true);video.play().catch(()=>{});}
        if(supplied&&time>=decoderGraceUntil&&time-continuousAppendAt>=3000&&time-lastPresented>3000&&time-lastPlayheadAt>3000){fail('Video decoder stalled.');return;}
      }
      if(lastUnderflow&&time-lastUnderflow>20000)jitterTarget=Math.max(.12,jitterTarget-.002);
      catchUp();prune();updateStats();},200);
  },{once:true});
}
// The visitor wants current playback speed. Including ICE negotiation or an
// earlier outage in every FPS reading hides both a recovery and a new freeze.
let rateSamples=[],rateGeneration=-1,rateTransport='';
function updateStats(){
  const time=performance.now();if(time-statsAt<200)return;statsAt=time;
  const previous=rateSamples.at(-1);
  if(rateGeneration!==generation||rateTransport!==playerMode||previous&&(frames<previous.f||presentations<previous.p||received<previous.b)){
    rateSamples=[];rateGeneration=generation;rateTransport=playerMode;
  }
  rateSamples.push({t:time,f:frames,p:presentations,b:received});
  while(rateSamples.length>1&&rateSamples[1].t<=time-3000)rateSamples.shift();
  const first=rateSamples[0],secs=Math.max(.2,(time-first.t)/1000);
  $('stats').textContent=`${((frames-first.f)/secs).toFixed(1)} encoded / ${((presentations-first.p)/secs).toFixed(1)} shown FPS · ${((received-first.b)*8/secs/1e6).toFixed(2)} Mb/s · 1280 × 720 · latency ${clockReady&&shownAges.length?'~'+Math.round(median(shownAges))+' ms':'measuring'}`;
  video.dataset.bufferOperation=bufferOp||'idle';video.dataset.queuedFragments=String(queue.filter(i=>i.frame).length);
  video.dataset.firstFrameMs=String(firstArrival?Math.round(firstArrival-started):0);video.dataset.firstPresentedMs=String(firstShown?Math.round(firstShown-started):0);
  video.dataset.stalls=String(stalls);video.dataset.stallMs=String(Math.round(stallMs+(stallAt?time-stallAt:0)));
  video.dataset.latencyMs=String(Math.round(median(shownAges)));video.dataset.clockErrorMs=String(clockReady?Math.round(clockError):0);
  video.dataset.receiveMs=String(Math.round(median(receiveAges)));video.dataset.presentedSequence=String(lastFrame?.sequence||0);
  video.dataset.mappingAgeMs=lastFrame?String(Math.round(time-lastFrame.arrival)):'';
  video.dataset.appendAgeMs=lastFrameAppendAt?String(Math.round(time-lastFrameAppendAt)):'';
  video.dataset.continuousAppendMs=continuousAppendAt?String(Math.round(time-continuousAppendAt)):'0';
  video.dataset.decoderGraceMs=String(Math.round(Math.max(0,decoderGraceUntil-time)));
}
function presented(meta){
  if(failed)return;++presentations;lastPresented=performance.now();
  if(!firstShown){firstShown=lastPresented;if(playerMode==='mse'&&!state?.token){const gen=generation;setTimeout(()=>{if(gen===generation&&!state?.token)loadControls(gen);},2000);}}
  if(stallAt){stallMs+=lastPresented-stallAt;stallAt=0;}
  if(playerMode==='rtc'){
    if(autoPlayback?.observe(lastPresented,true))return;
    if(live===false){clearTimeout(rtcTimeout);video.dataset.rtcStage='Live';}
    lastArrival=lastPresented;if(!firstArrival)firstArrival=lastPresented;rtcPending.push({rtp:meta.rtpTimestamp>>>0,shownAt:lastPresented,mediaTime:meta.mediaTime});rtcPending=rtcPending.slice(-64);matchRtcFrames();
  }else{
    lastFrame=timeline.findLast(f=>f.time<=meta.mediaTime+.002)||null;
    if(lastFrame&&clockReady){shownAges.push(lastPresented+clockOffset-lastFrame.captureAt);shownAges=shownAges.slice(-90);}
  }
  video.dataset.presentedTime=String(meta.mediaTime);video.dataset.timelineTime=String(timeline.at(-1)?.time||0);
  if(lastArrival&&lastPresented-lastArrival<1500){
    overlay('');if(performance.now()>=noticeUntil)status(playerMode==='rtc'?'LIVE · WEBRTC H.264':video.dataset.playbackFallback?'LIVE · COMPATIBLE · WEBRTC FROZE':'LIVE · H.264 HARDWARE');live=true;
  }
  updateStats();
}
function armFrames(gen,replace=false){
  if(!video.requestVideoFrameCallback||gen!==generation)return;
  if(frameCallbackId&&frameCallbackGeneration===gen&&!replace)return;
  if(frameCallbackId&&video.cancelVideoFrameCallback)video.cancelVideoFrameCallback(frameCallbackId);
  const next=(_,meta)=>{
    if(gen!==generation)return;frameCallbackId=0;
    try{presented(meta);}catch(e){video.dataset.presentationError=String(e?.message||e);video.dataset.presentationErrors=String(++presentationErrors);}
    finally{if(gen===generation){frameCallbackGeneration=gen;frameCallbackId=video.requestVideoFrameCallback(next);}}
  };
  frameCallbackGeneration=gen;frameCallbackId=video.requestVideoFrameCallback(next);
}
if(!video.requestVideoFrameCallback)video.addEventListener('timeupdate',()=>{if(video.currentTime>0)presented({mediaTime:video.currentTime});});
for(const event of ['loadeddata','playing'])video.addEventListener(event,()=>{if(!failed)armFrames(generation,true);});
video.addEventListener('waiting',()=>{if(!firstShown||failed||document.hidden||stallAt)return;++stalls;stallAt=lastUnderflow=performance.now();jitterTarget=Math.min(.35,jitterTarget+.04);updateStats();});
for(const event of ['pause','play','seeking'])video.addEventListener(event,()=>autoPlayback?.reset());

async function rtcFetch(path,body,gen){
  const controller=new AbortController();fetches.add(controller);const timer=setTimeout(()=>controller.abort(),3500);
  try{const options={cache:'no-store',signal:controller.signal};if(body){options.method='POST';options.headers={'Content-Type':'application/json','X-RF-Token':state.token};options.body=JSON.stringify(body);}
    const r=await fetch(path,options),result=await r.json();if(gen!==generation)throw Error('Old session');if(result.localTakeover||r.status===423){holdLocalControl(result.message);throw Error(result.message||'Local control is active.');}if(!r.ok){const error=Error(result.message||'WebRTC signaling unavailable');error.status=r.status;throw error;}return result;
  }finally{clearTimeout(timer);fetches.delete(controller);}
}
function stopRtc(){
  autoPlayback=null;
  clearInterval(rtcStatsTimer);rtcStatsTimer=0;
  if((rtcSession||rtcOfferId)&&state?.token){
    const stopping=fetch('/api/rtc',{method:'POST',headers:{'Content-Type':'application/json','X-RF-Token':state.token},body:JSON.stringify({type:'stop',session:rtcSession,offerId:rtcOfferId}),keepalive:true,signal:AbortSignal.timeout(1800)}).catch(()=>{});
    rtcStopPromise=stopping;stopping.then(()=>{if(rtcStopPromise===stopping)rtcStopPromise=null;});
  }
  if(rtc){rtc.ontrack=rtc.onicecandidate=rtc.onconnectionstatechange=rtc.oniceconnectionstatechange=null;rtc.close();rtc=null;}
  rtcSession=rtcOfferId=rtcCandidateId=0;rtcCandidates=[];rtcFrames.clear();rtcPending=[];rtcPosting=false;
  return rtcStopPromise;
}
function matchRtcFrames(){
  for(const pending of rtcPending){if(pending.matched)continue;const f=rtcFrames.get(pending.rtp);if(!f)continue;pending.matched=true;
    if(clockReady){shownAges.push(pending.shownAt+clockOffset-f.captureAt);shownAges=shownAges.slice(-90);}
    if(!lastFrame||pending.shownAt>=lastFrame.arrival)lastFrame={sequence:f.sequence,captureAt:f.captureAt,arrival:pending.shownAt,time:pending.mediaTime};
  }
}
function h264FragmentedPayloads(sdp){
  const video=sdp.split(/(?=^m=)/m).find(section=>section.startsWith('m=video '))||'';
  const h264=new Set([...video.matchAll(/^a=rtpmap:(\d+) H264\/90000\s*$/gmi)].map(match=>match[1]));
  return [...video.matchAll(/^a=fmtp:(\d+)[ \t]+([^\r\n]+)/gmi)].filter(([,pt,parameters])=>
    h264.has(pt)&&/(?:^|;)\s*packetization-mode=1(?:;|$)/i.test(parameters)).length;
}
function usableLocalIce(candidate){
  const fields=candidate.split(/\s+/);return fields[1]==='1'&&fields[2]?.toLowerCase()==='udp';
}
async function gatherLocalIce(pc){
  if(!pc.iceGatheringState||pc.iceGatheringState==='complete')return;
  await new Promise(resolve=>{
    const done=()=>{clearTimeout(timer);pc.removeEventListener('icegatheringstatechange',changed);resolve();};
    const changed=()=>{if(pc.iceGatheringState==='complete')done();};
    const timer=setTimeout(done,180);pc.addEventListener('icegatheringstatechange',changed);changed();
  });
}
async function flushRtcCandidates(gen,pc){
  if(rtcPosting||!rtcSession)return;rtcPosting=true;
  try{
    while(gen===generation&&rtc===pc&&rtcCandidates.length){
      const id=rtcCandidateId+1;
      await rtcFetch('/api/rtc',{type:'candidate',session:rtcSession,candidate:rtcCandidates[0],id},gen);
      if(gen!==generation||rtc!==pc)return;
      rtcCandidateId=id;rtcCandidates.shift();
    }
  }
  catch(e){if(gen===generation)video.dataset.signalingError=e.message;}
  finally{if(rtc===pc)rtcPosting=false;}
}
// Record distinct interruptions between actual paints. A continuously frozen
// picture is one interval even if the timer observes it many times.
function watchAutoPlayback(onRepeatedFreeze){
  let lastPaint=null,gaps=[];
  const reset=()=>{lastPaint=null;gaps=[];};
  function observe(now,paint){
    if(document.hidden||video.paused||video.seeking||!firstShown||now-firstShown<3000){reset();return false;}
    const start=lastPaint;if(paint)lastPaint=now;
    if(start===null||now-start<1500)return false;
    const cutoff=now-20000;
    gaps=gaps.filter(gap=>gap.end-Math.max(gap.start,cutoff)>=1500);
    const blackout=gaps.reduce((ms,gap)=>ms+gap.end-Math.max(gap.start,cutoff),now-Math.max(start,cutoff));
    const count=gaps.length+1;
    if(paint)gaps.push({start,end:now});
    if(count<2||blackout<4000)return false;
    onRepeatedFreeze(count,blackout);return true;
  }
  return {observe,reset};
}
async function startRtc(gen,automatic){
  playerMode='rtc';video.dataset.transport='rtc';rtcFrames.clear();rtcPending=[];rtcStatsAt=0;rtcSentBase=null;
  let fallingBack=false,phase=0;
  const startupLimit=performance.now()+25000;
  const fallback=async (message,unsupported=false)=>{
    if(gen!==generation||playerMode!=='rtc'||fallingBack)return;fallingBack=true;clearTimeout(rtcTimer);clearTimeout(rtcTimeout);await stopRtc();if(gen!==generation)return;
    if(unsupported&&!automatic){failed=true;video.dataset.lastError=message;status('WEBRTC VIDEO UNAVAILABLE');overlay(message+'. Select Compatible to watch hardware H.264.');return;}
    try{const health=await videoHealth(gen);if(gen!==generation||localBlocked||!health)return;}catch{if(gen===generation)fail(message);return;}
    if(automatic){
      autoFailed=true;video.dataset.rtcFallback=message;$('status').title=message;
      notice(video.dataset.playbackFallback?'WEBRTC FROZE · STARTING COMPATIBLE':'WEBRTC UNAVAILABLE · STARTING COMPATIBLE');
      firstArrival=firstShown=lastArrival=lastPresented=0;frames=presentations=received=0;
      live=false;lastFrame=null;shownAges=[];receiveAges=[];started=performance.now();startMse(gen);
    }
    else fail(message);
  };
  if(!window.RTCPeerConnection){fallback('This browser does not support WebRTC',true);return;}
  const stage=(number,label,timeout)=>{
    if(number<=phase||firstShown||fallingBack)return;phase=number;video.dataset.rtcStage=label;overlay(label+'…');clearTimeout(rtcTimeout);
    rtcTimeout=setTimeout(()=>{if(!firstShown)fallback(label+' timed out');},Math.max(1,Math.min(timeout,startupLimit-performance.now())));
  };
  stage(1,'Preparing WebRTC offer',12000);
  try{
    const pc=rtc=new RTCPeerConnection({iceServers:[],bundlePolicy:'max-bundle'}),pendingRemote=[],localSeen=new Set();
    if(automatic)autoPlayback=watchAutoPlayback((count,ms)=>{
      video.dataset.playbackFallback='true';
      fallback('WebRTC playback froze '+count+' times for '+(ms/1000).toFixed(1)+' seconds in the last 20 seconds');
    });
    const transceiver=pc.addTransceiver('video',{direction:'recvonly'});
    try{transceiver.receiver.playoutDelayHint=0;transceiver.receiver.jitterBufferTarget=0;}catch{}
    if(window.RTCRtpReceiver?.getCapabilities&&transceiver.setCodecPreferences){
      const codecs=RTCRtpReceiver.getCapabilities('video')?.codecs||[];
      const h264=codecs.filter(c=>/^video\/h264$/i.test(c.mimeType)&&/(?:^|;)\s*packetization-mode=1(?:;|$)/i.test(c.sdpFmtpLine||''));
      if(!h264.length){fallback('Browser H.264 packetization mode 1 unavailable',true);return;}
      h264.sort((a,b)=>Number(/profile-level-id=42/i.test(b.sdpFmtpLine))-Number(/profile-level-id=42/i.test(a.sdpFmtpLine)));
      transceiver.setCodecPreferences([...h264,...codecs.filter(c=>/^video\/rtx$/i.test(c.mimeType))]);
    }
    pc.ontrack=e=>{if(gen!==generation||rtc!==pc)return;video.srcObject=e.streams[0]||new MediaStream([e.track]);armFrames(gen,true);$('surface').classList.toggle('portrait',true);video.play().catch(()=>status('TAP DISPLAY TO START VIDEO'));};
    pc.onicecandidate=e=>{const candidate=e.candidate?.candidate;if(gen!==generation||rtc!==pc||!candidate||!usableLocalIce(candidate)||localSeen.has(candidate)||localSeen.size>=32)return;localSeen.add(candidate);video.dataset.localCandidates=String(localSeen.size);rtcCandidates.push(candidate);flushRtcCandidates(gen,pc);};
    pc.onconnectionstatechange=()=>{if(gen!==generation||rtc!==pc)return;video.dataset.rtcState=pc.connectionState;if(pc.connectionState==='failed')fallback('WebRTC connection failed');if(pc.connectionState==='connected')stage(4,'Waiting for the first H.264 picture',10000);};
    pc.oniceconnectionstatechange=()=>{if(gen===generation&&rtc===pc)video.dataset.iceState=pc.iceConnectionState;};
    const offer=await pc.createOffer();await pc.setLocalDescription(offer);await Promise.all([controlPromise,rtcStopPromise,videoHealthPromise,gatherLocalIce(pc)]);
    if(gen!==generation||rtc!==pc)return;if(!state?.token)await loadControls(gen);
    if(gen!==generation||rtc!==pc)return;if(!state?.token)throw Error('Device authorization unavailable');
    const sdp=pc.localDescription.sdp.split(/\r?\n/).filter(line=>!line.startsWith('a=candidate:')||usableLocalIce(line.slice(2))).join('\r\n');
    const eligible=h264FragmentedPayloads(sdp);video.dataset.offerH264=String(eligible);
    if(!eligible){fallback('No H.264 WebRTC decoder is available in this browser',true);return;}
    const inOffer=new Set(sdp.split(/\r?\n/).filter(line=>line.startsWith('a=candidate:')).map(line=>line.slice(2)));
    for(const candidate of inOffer)localSeen.add(candidate);
    video.dataset.localCandidates=String(localSeen.size);
    rtcCandidates=rtcCandidates.filter(candidate=>!inOffer.has(candidate));
    rtcOfferId=crypto.getRandomValues(new Uint32Array(1))[0]||1;
    const request={type:'offer',offerId:rtcOfferId,sdp};
    let initialMessages;
    for(let attempt=0;attempt<2;attempt++){
      try{const reply=await rtcFetch('/api/rtc',request,gen);if(gen!==generation||rtc!==pc)return;rtcSession=reply.session;initialMessages=reply.messages;break;}
      catch(error){
        if(gen!==generation||rtc!==pc)return;if(attempt||(error.status<500&&error.status!==409))throw error;
        // A mode switch may reach the HTTP handler before its old socket's close.
        if(error.status===409){await new Promise(resolve=>setTimeout(resolve,450));if(gen!==generation||rtc!==pc)return;}
      }
    }
    stage(2,'Waiting for the P4 SDP answer',8500);flushRtcCandidates(gen,pc);
    let failures=0,messageCursor=0,frameCursor=null,lastDecoded=-1,lastPackets=-1,lastBytes=-1,lastDecodeAt=performance.now(),lastInputAt=lastDecodeAt,lastPaintRecovery=0;
    let firstRtpAt=null,lastRepair=-Infinity,sampling=false;
    // RTP may keep arriving while missing references prevent every frame from
    // decoding. Decoder progress protects compositor pauses; packet progress
    // alone cannot establish a healthy picture.
    const decoderStale=()=>performance.now()-lastDecodeAt>=6000;
    const sampleStats=async()=>{
      const at=performance.now();if(autoPlayback?.observe(at,false))return;
      if(sampling||at-rtcStatsAt<(firstShown?950:450))return;rtcStatsAt=at;sampling=true;
      try{const stats=await pc.getStats();if(gen!==generation||rtc!==pc)return;
        video.dataset.iceState=pc.iceConnectionState||'';video.dataset.iceGathering=pc.iceGatheringState||'';
        video.dataset.dtlsState=transceiver.receiver.transport?.state||'';
        let candidatePair;
        for(const stat of stats.values()){
          if(stat.type==='transport'&&stat.selectedCandidatePairId){candidatePair=stats.get(stat.selectedCandidatePairId);if(candidatePair)break;}
          if(stat.type==='candidate-pair'&&(stat.nominated||!candidatePair))candidatePair=stat;
        }
        if(candidatePair)video.dataset.candidatePair=[candidatePair.state,stats.get(candidatePair.localCandidateId)?.protocol,stats.get(candidatePair.localCandidateId)?.candidateType,stats.get(candidatePair.remoteCandidateId)?.candidateType].filter(Boolean).join('/');
        for(const stat of stats.values())if(stat.type==='inbound-rtp'&&(stat.kind==='video'||stat.mediaType==='video')){
        const decoded=stat.framesDecoded||0,packets=stat.packetsReceived||0,bytes=stat.bytesReceived||0;
        if(packets>0&&firstRtpAt===null)firstRtpAt=at;
        if(!decoded&&!firstShown&&pc.connectionState==='connected'&&firstRtpAt!==null&&at-firstRtpAt>=1200&&at-lastRepair>=1600){
          lastRepair=at;rtcFetch('/api/rtc',{type:'firstPicture',session:rtcSession},gen).catch(()=>{});
        }
        if(decoded>lastDecoded){lastDecoded=decoded;lastDecodeAt=at;}if(packets>lastPackets||bytes>lastBytes){lastPackets=packets;lastBytes=bytes;lastInputAt=at;}
        received=bytes;
        for(const field of ['packetsReceived','packetsLost','framesReceived','framesDecoded','keyFramesDecoded','framesDropped','pliCount','nackCount'])video.dataset[field]=String(stat[field]??0);
        video.dataset.jitterMs=String(Math.round((stat.jitter||0)*1000));
        video.dataset.jitterBufferMs=String(stat.jitterBufferEmittedCount?Math.round(stat.jitterBufferDelay/stat.jitterBufferEmittedCount*1000):0);
        video.dataset.decodeMs=String(stat.framesDecoded?Math.round((stat.totalDecodeTime||0)/stat.framesDecoded*1000):0);
        const negotiated=stats.get(stat.codecId);video.dataset.codecMime=negotiated?.mimeType||'';video.dataset.payloadType=String(negotiated?.payloadType??'');video.dataset.codecFmtp=negotiated?.sdpFmtpLine||'';
      }video.dataset.decodedAgeMs=String(Math.round(at-lastDecodeAt));video.dataset.inboundAgeMs=String(Math.round(at-lastInputAt));}
      catch(e){if(gen===generation)video.dataset.statsError=String(e?.message||e);}
      finally{sampling=false;}
    };
    const processSignals=async messages=>{
      const addRemote=async candidate=>{try{await pc.addIceCandidate(candidate);}catch(error){if(gen===generation&&rtc===pc)video.dataset.candidateError=error.message;}};
      for(const message of messages||[]){
        if(message.id&&message.id<=messageCursor)continue;
        if(message.type==='answer'){
          try{await pc.setRemoteDescription({type:'answer',sdp:message.sdp});}catch(error){fallback('Browser rejected the P4 SDP answer: '+error.message);return;}
          if(gen!==generation||rtc!==pc)return;stage(3,'Connecting WebRTC on the LAN',10000);
          while(pendingRemote.length)await addRemote(pendingRemote.shift());
        }else if(message.type==='candidate'){
          const candidate={candidate:message.candidate,sdpMLineIndex:0};if(pc.remoteDescription)await addRemote(candidate);else pendingRemote.push(candidate);
        }
        if(gen!==generation||rtc!==pc)return;messageCursor=Math.max(messageCursor,message.id||0);
      }
    };
    await processSignals(initialMessages);if(gen!==generation||rtc!==pc)return;
    // Browser statistics are local. A delayed metadata HTTP response must not
    // delay the receiver's first-picture repair or freeze detection counters.
    sampleStats();rtcStatsTimer=setInterval(sampleStats,500);
    const poll=async()=>{
      if(gen!==generation||rtc!==pc)return;
      flushRtcCandidates(gen,pc);
      try{const sent=performance.now(),data=await rtcFetch('/api/rtc?session='+rtcSession+'&after='+messageCursor+'&compact=1'+(frameCursor===null?'':'&frameAfter='+frameCursor),null,gen),arrived=performance.now();if(gen!==generation||rtc!==pc)return;calibrate(data.now,sent,arrived);
        if(data.active===false){fallback('P4 WebRTC session ended'+(data.error?' ('+data.error+')':''));return;}
        await processSignals(data.messages);if(gen!==generation||rtc!==pc)return;
        for(const f of data.frames||[]){rtcFrames.set(f.rtpTimestamp>>>0,f);frameCursor=f.sequence;}
        if(rtcFrames.size>96)for(const key of [...rtcFrames.keys()].slice(0,rtcFrames.size-64))rtcFrames.delete(key);matchRtcFrames();
        if(rtcSentBase===null)rtcSentBase=data.sentFrames||0;frames=Math.max(frames,data.sessionSentFrames??Math.max(0,(data.sentFrames||0)-rtcSentBase));
        if(firstShown&&arrived-lastPresented>2000&&!document.hidden&&!video.paused&&!video.seeking){
          video.dataset.paintPauseMs=String(Math.round(arrived-lastPresented));
          if(arrived-lastPaintRecovery>1000){lastPaintRecovery=arrived;armFrames(gen,true);video.play().catch(()=>{});}
          if(decoderStale()){fallback('WebRTC decoder stalled');return;}
        }updateStats();failures=0;
      }catch(e){if(gen!==generation||rtc!==pc)return;video.dataset.signalingError=e.message;if(e.status===409||(++failures>=4&&decoderStale()&&!document.hidden)){fallback('WebRTC signaling lost: '+e.message);return;}}
      if(gen===generation&&rtc===pc)rtcTimer=setTimeout(poll,firstShown?450:180);
    };poll();
  }catch(e){fallback(e.message);}
}
function point(e){const r=video.getBoundingClientRect(),scale=Math.min(r.width/1280,r.height/720),w=1280*scale,h=720*scale,left=r.left+(r.width-w)/2,top=r.top+(r.height-h)/2;const x=Math.floor((e.clientX-left)/scale),y=Math.floor((e.clientY-top)/scale);return {x,y,valid:x>=0&&x<1280&&y>=0&&y<720,left,top,scale};}
screen.addEventListener('pointermove',e=>{const p=point(e),r=$('surface').getBoundingClientRect();$('pointer').textContent=p.valid?`LCD ${p.x}, ${p.y}`:'Outside display';$('cursor').hidden=!p.valid;if(p.valid){$('cursor').style.left=(p.left-r.left+p.x*p.scale)+'px';$('cursor').style.top=(p.top-r.top+p.y*p.scale)+'px';}});
screen.addEventListener('pointerleave',()=>{$('cursor').hidden=true;});
video.addEventListener('click',async e=>{
  const p=point(e);if(!p.valid||clickBusy)return;
  if(video.paused){video.play().catch(()=>{});return;}
  if(playerMode==='mse')lastFrame=timeline.findLast(f=>f.time<=video.currentTime+.002)||null;
  if(!live||!lastFrame||performance.now()-lastFrame.arrival>1500){notice('WAIT FOR LIVE VIDEO BEFORE CLICKING');return;}
  if(!state?.token){notice('CONTROLS CONNECTING');return;}clickBusy=true;
  try{const r=await fetch('/api/tap',{method:'POST',headers:{'Content-Type':'application/json','X-RF-Token':state.token},body:JSON.stringify({x:p.x,y:p.y,sequence:lastFrame.sequence}),signal:AbortSignal.timeout(2000)});const b=await r.json();if(!r.ok)throw Error(b.message);notice(`TAP ${p.x}, ${p.y}`);}catch(e){notice(e.message);}finally{clickBusy=false;}
});
$('quality').onchange=async()=>{if(!state?.token){notice('CONTROLS CONNECTING');return;}try{const r=await fetch('/api/video',{method:'POST',headers:{'Content-Type':'application/json','X-RF-Token':state.token},body:JSON.stringify({bitrate:Number($('quality').value)}),signal:AbortSignal.timeout(2000)});if(!r.ok)throw Error('Video quality could not be applied');sync();notice('VIDEO QUALITY APPLIED');}catch(e){status(e.message);}};
$('transport')?.addEventListener('change',()=>{autoFailed=false;connect();});
$('lcdMode')?.addEventListener('change',setLcdMode);
$('reconnect').onclick=manualReconnect;
$('fullscreen').onclick=()=>{if(document.fullscreenElement)document.exitFullscreen();else screen.requestFullscreen().catch(e=>status(e.message));};
video.addEventListener('error',()=>{if(video.error)fail(`Browser playback error ${video.error.code}.`);});
document.addEventListener('visibilitychange',()=>{if(document.hidden)cleanup();else connect();});
window.addEventListener('pagehide',cleanup);
connect();

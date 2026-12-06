// Small PCM meter: no analyser, audio graph, FFT, canvas, or receiver work.
(function(){
  'use strict';
  const floor=-60,finite=Number.isFinite,clamp=(n,a,b)=>Math.min(b,Math.max(a,n));
  function measure(samples){
    if(!(samples instanceof Float32Array)||!samples.length)return null;
    let sum=0,peak=0;
    for(let i=0;i<samples.length;i++){const x=samples[i];if(!finite(x))return null;sum+=x*x;const amplitude=x<0?-x:x;if(amplitude>peak)peak=amplitude;}
    return {rmsDb:10*Math.log10(Math.max(sum/samples.length,1e-12)),peakDb:20*Math.log10(Math.max(peak,1e-6))};
  }
  class View{
    constructor(read,visible){this.read=read;this.visible=visible;this.$=id=>document.getElementById(id);this.level=floor;this.peak=floor;this.peakAt=0;this.at=0;this.updates=0;this.cache={};this.timer=setInterval(()=>this.tick(),100);}
    text(el,value){if(el.textContent!==value)el.textContent=value;}
    tick(){
      if(document.hidden||!this.visible())return;
      const sample=this.read(),now=performance.now(),state=sample?.state||'off';
      if(this.at&&now-this.at<100&&state===this.cache.state)return;
      const elapsed=this.at?Math.min(.5,Math.max(0,(now-this.at)/1000)):0;this.at=now;
      const valid=sample&&['live','muted','squelched'].includes(sample.state)&&Number.isFinite(sample.rmsDb)&&Number.isFinite(sample.peakDb);
      if(valid){this.level=Math.max(clamp(sample.rmsDb,floor,0),this.level-24*elapsed);const p=clamp(sample.peakDb,floor,0);if(p>=this.peak){this.peak=p;this.peakAt=now;}else if(now-this.peakAt>500)this.peak=Math.max(p,this.peak-24*elapsed);}
      else{this.level=this.peak=floor;this.peakAt=now;}
      const meter=this.$('listenAudioMeter'),fill=this.$('listenAudioFill'),peak=this.$('listenAudioPeak');
      const width=valid?((this.level-floor)/-floor*100).toFixed(1)+'%':'0%',left=valid?((this.peak-floor)/-floor*100).toFixed(1)+'%':'0%';
      if(this.cache.width!==width){fill.style.width=width;this.cache.width=width;}if(this.cache.left!==left){peak.style.left=left;this.cache.left=left;}
      if(this.cache.state!==state){meter.dataset.state=state;this.cache.state=state;}if(this.cache.valid!==valid){peak.hidden=!valid;this.cache.valid=valid;}
      const clipping=valid&&sample.peakDb>=0;if(this.cache.clipping!==clipping){meter.dataset.clipping=String(clipping);this.cache.clipping=clipping;}
      const value=valid?(this.level<=floor?'≤−60':this.level.toFixed(0).replace('-','−'))+' dBFS':'— dBFS';
      this.text(this.$('listenAudioValue'),value);this.text(this.$('listenAudioStatus'),sample?.label||'Audio off.');
      const aria=valid?Math.round(this.level):floor,description=(sample?.label||'Audio off.')+(valid?' '+value:'');
      if(this.cache.aria!==aria){meter.setAttribute('aria-valuenow',String(aria));this.cache.aria=aria;}if(this.cache.description!==description){meter.setAttribute('aria-valuetext',description);this.cache.description=description;}
      ++this.updates;
    }
  }
  window.RfAudioMeter={measure,View};
})();

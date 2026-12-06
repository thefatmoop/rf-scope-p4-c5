/* LoRa explicit-header PHY decoder, adapted from Alex Beal's lora_decode.py:
 * https://github.com/beala/lr2021-re/tree/0e71835dbc08315523dc209915beeb303d717194
 * Bit-level algorithm: Gray demapping, diagonal deinterleave, Hamming,
 * header checksum, whitening and payload CRC. Acquisition/resampling and the
 * bounded streaming worker are a JavaScript implementation for this project.
 * No MeshCore/application parsing or decryption is performed.
 *
 * MIT License
 * Copyright (c) 2026 Alex Beal
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
(function(root,factory){
  'use strict';const api=factory();if(typeof module==='object'&&module.exports)module.exports=api;
  if(typeof WorkerGlobalScope!=='undefined'&&root instanceof WorkerGlobalScope){
    const engine=new api.Engine({result:value=>root.postMessage(value),status:value=>root.postMessage(value)});
    root.onmessage=event=>{const m=event.data||{};try{if(m.type==='configure')engine.configure(m);else if(m.type==='iq')engine.processRFI1(m.buffer,m.receivedAt);else if(m.type==='reset')engine.reset(m.reason||'reset');else if(m.type==='stop')engine.stop();}catch(error){root.postMessage({type:'error',generation:engine.generation,configId:engine.configId,message:String(error.message||error).slice(0,160)});}finally{if(m.type==='iq')root.postMessage({type:'processed',generation:m.generation??engine.generation,configId:m.configId??engine.configId,sequence:m.buffer instanceof ArrayBuffer&&m.buffer.byteLength>=16?new DataView(m.buffer).getUint32(12,true):null});}};
  }
})(typeof globalThis!=='undefined'?globalThis:this,function(){
  'use strict';
  const MAX_SECONDS=4,MAX_RATE=32000,MAX_SAMPLES=MAX_SECONDS*MAX_RATE,TAU=2*Math.PI;
  const mod=(v,n)=>(v%n+n)%n,newer=(n,p)=>p===null||((n-p)>>>0)>0&&((n-p)>>>0)<0x80000000;
  const bits=(v,n)=>Array.from({length:n},(_,i)=>(v>>>(n-1-i))&1);
  const integer=b=>b.reduce((a,v)=>(a<<1)|v,0);
  function deinterleave(block,sf,cwLength){const output=Array.from({length:sf},()=>Array(cwLength).fill(0));for(let i=0;i<cwLength;i++){const row=bits(block[i],sf);for(let j=0;j<sf;j++)output[mod(i-j-1,sf)][i]=row[j];}return output.map(integer);}
  function hamming(word,cr){const c=bits(word,cr+4),d=[c[3],c[2],c[1],c[0]];if(cr>=3&&!(cr===4&&c.reduce((a,v)=>a+v,0)%2===0)){const s0=c[0]^c[1]^c[2]^c[4],s1=c[1]^c[2]^c[3]^c[5],s2=c[0]^c[1]^c[3]^c[6],flip={5:3,7:2,3:1,6:0}[s0+(s1<<1)+(s2<<2)];if(flip!==undefined)d[flip]^=1;}return integer(d);}
  function headerChecksum(h){const b=(n,k)=>h[n]>>k&1,c4=b(0,3)^b(0,2)^b(0,1)^b(0,0),c3=b(0,3)^b(1,3)^b(1,2)^b(1,1)^b(2,0),c2=b(0,2)^b(1,3)^b(1,0)^b(2,3)^b(2,1),c1=b(0,1)^b(1,2)^b(1,0)^b(2,2)^b(2,1)^b(2,0),c0=b(0,0)^b(1,1)^b(2,3)^b(2,2)^b(2,1)^b(2,0);return(c4<<4)|(c3<<3)|(c2<<2)|(c1<<1)|c0;}
  function headerOK(h){return h.length>=5&&headerChecksum(h)===((h[3]&1)<<4)+h[4];}
  function crc16(data){let crc=0;for(let byte of data)for(let i=0;i<8;i++){crc=((crc<<1)^(((crc&0x8000)>>8)^(byte&0x80)?0x1021:0))&65535;byte=(byte<<1)&255;}return crc;}
  function whitening(count){const out=new Uint8Array(count);let s=255;for(let i=0;i<count;i++){out[i]=s;s=((s<<1)&255)|(((s>>7)^(s>>5)^(s>>4)^(s>>3))&1);}return out;}
  function decodeSymbols(raw,sf){
    if(![7,8,9].includes(sf))throw Error('LoRa SF7–9 only.');
    const N=1<<sf;if(raw.length<8)return{error:'truncated before header'};
    const gray=v=>v^(v>>>1),headerSymbols=raw.slice(0,8).map(v=>gray(Math.floor(mod(v-1,N)/4))),hn=deinterleave(headerSymbols,sf-2,8).map(c=>hamming(c,4));
    const length=(hn[0]<<4)+hn[1],hasCRC=!!(hn[2]&1),cr=hn[2]>>1,out={length,hasCRC,cr,headerOK:headerOK(hn)};
    if(!out.headerOK||cr<1||cr>4||length<2)return{...out,error:'bad header'};
    const need=2*length+(hasCRC?4:0),nibbles=hn.slice(5);let k=8;
    const expectedSymbols=8+Math.max(0,Math.ceil((need-nibbles.length)/sf))*(cr+4);out.expectedSymbols=expectedSymbols;
    while(nibbles.length<need&&k+cr+4<=raw.length){const block=raw.slice(k,k+cr+4).map(v=>gray(mod(v-1,N)));nibbles.push(...deinterleave(block,sf,cr+4).map(c=>hamming(c,cr)));k+=cr+4;}
    if(nibbles.length<need)return{...out,error:'truncated payload'};
    const ws=whitening(length),payload=new Uint8Array(length);for(let j=0;j<length;j++)payload[j]=((nibbles[2*j+1]^(ws[j]>>4))<<4)|(nibbles[2*j]^(ws[j]&15));
    out.payload=payload;out.usedSymbols=k;
    if(!hasCRC)return{...out,crcOK:false,error:'payload CRC required'};
    const rx0=(nibbles[2*length+1]<<4)|nibbles[2*length],rx1=(nibbles[2*length+3]<<4)|nibbles[2*length+2],calculated=crc16(payload.subarray(0,length-2))^payload[length-1]^(payload[length-2]<<8);
    out.crcOK=calculated===(rx0|(rx1<<8))||calculated===((rx0<<8)|rx1);if(!out.crcOK)out.error='payload CRC mismatch';return out;
  }
  // Radix-2 FFT; only N<=512 is allowed. Scratch is bounded by spreading factor.
  function fft(re,im){const N=re.length;for(let i=1,j=0;i<N;i++){let bit=N>>1;for(;j&bit;bit>>=1)j^=bit;j^=bit;if(i<j){let a=re[i];re[i]=re[j];re[j]=a;a=im[i];im[i]=im[j];im[j]=a;}}for(let length=2;length<=N;length<<=1){const angle=-TAU/length,wr=Math.cos(angle),wi=Math.sin(angle);for(let start=0;start<N;start+=length){let ar=1,ai=0;for(let j=0;j<length/2;j++){const a=start+j,b=a+length/2,tr=ar*re[b]-ai*im[b],ti=ar*im[b]+ai*re[b];re[b]=re[a]-tr;im[b]=im[a]-ti;re[a]+=tr;im[a]+=ti;const next=ar*wr-ai*wi;ai=ar*wi+ai*wr;ar=next;}}}}
  function chirp(N){const re=new Float64Array(N),im=new Float64Array(N);for(let n=0;n<N;n++){const a=Math.PI*(n*n/N-n);re[n]=Math.cos(a);im[n]=Math.sin(a);}return{re,im};}
  function spectrum(i,q,start,N,reference,conjugate=true,cfo=0){if(start<0||start+N>i.length)return null;const re=new Float64Array(N),im=new Float64Array(N);for(let n=0;n<N;n++){const a=i[start+n],b=q[start+n],c=reference.re[n],d=reference.im[n]*(conjugate?-1:1),x=a*c-b*d,y=a*d+b*c;if(cfo){const t=-TAU*(start+n)*cfo/N,co=Math.cos(t),si=Math.sin(t);re[n]=x*co-y*si;im[n]=x*si+y*co;}else{re[n]=x;im[n]=y;}}fft(re,im);let peak=0,power=0,total=0;for(let n=0;n<N;n++){const p=re[n]*re[n]+im[n]*im[n];total+=p;if(p>power){power=p;peak=n;}}return{peak,power,total};}
  // Retain quarter-chip phases before decimation, as in the reference. A
  // 16-tap windowed-sinc interpolator replaces scipy.resample_poly. LoRa's
  // occupied complex bandwidth stays inside the original 32 kS/s Nyquist band.
  function resample4(i,q,rate,bw){const count=Math.floor(i.length*4*bw/rate),outI=new Float64Array(count),outQ=new Float64Array(count);for(let n=0;n<count;n++){const position=n*rate/(4*bw),center=Math.floor(position);let a=0,b=0,weight=0;for(let k=center-7;k<=center+8;k++){if(k<0||k>=i.length)continue;const t=position-k,sinc=Math.abs(t)<1e-10?1:Math.sin(Math.PI*t)/(Math.PI*t),w=sinc*(.5+.5*Math.cos(Math.PI*t/8));a+=i[k]*w;b+=q[k]*w;weight+=w;}outI[n]=a/(weight||1);outQ[n]=b/(weight||1);}return{i:outI,q:outQ};}
  function decode(i,q,{sampleRate=32000,bandwidth=15625,sf=7}={}){
    if(![7,8,9].includes(sf)||![7812.5,15625].includes(bandwidth)||sampleRate!==32000||i.length!==q.length||i.length>MAX_SAMPLES)throw Error('LoRa supports SF7–9, BW7.8125/15.625 kHz, 32 kS/s and at most four seconds.');
    const N=1<<sf,reference=chirp(N),four=resample4(i,q,sampleRate,bandwidth),L=Math.floor(four.i.length/4),x=new Float64Array(L),y=new Float64Array(L);for(let k=0;k<L;k++){x[k]=four.i[k*4];y[k]=four.q[k*4];}if(L<20*N)return{error:'capture too short'};
    // Smoothed power envelope. Ignore a later packet once a candidate's first
    // energy rise is found; streaming detection supplies a short leading guard.
    const powers=new Float64Array(L);let sum=0,maximum=0;for(let k=0;k<L+N/2;k++){if(k<L)sum+=x[k]*x[k]+y[k]*y[k];if(k>=N)sum-=x[k-N]*x[k-N]+y[k-N]*y[k-N];const p=k-N/2;if(p>=0&&p<L){powers[p]=sum/N;maximum=Math.max(maximum,powers[p]);}}
    if(maximum<1e-10)return{error:'no signal'};const sorted=Array.from(powers).sort((a,b)=>a-b),noise=sorted[Math.floor(sorted.length*.05)],threshold=(noise+maximum)/2;let start=0;while(start<L&&powers[start]<=threshold)start++;if(start===L)return{error:'no packet'};
    const phaseI=[x],phaseQ=[y],phaseArrays=p=>{if(!phaseI[p]){const length=Math.ceil((four.i.length-p)/4);phaseI[p]=new Float64Array(length);phaseQ[p]=new Float64Array(length);for(let n=0;n<length;n++){phaseI[p][n]=four.i[p+4*n];phaseQ[p][n]=four.q[p+4*n];}}return[phaseI[p],phaseQ[p]];};
    const cache=new Map(),mag=(g,up=false)=>{const key=g*2+(up?1:0);if(!cache.has(key))cache.set(key,spectrum(x,y,g,N,reference,!up));return cache.get(key);};
    const walk=g=>{const symbols=[];for(let n=0;n<80;n++){const at=g+n*N,a=mag(at),b=mag(at,true);if(!a||!b||b.power>4*a.power)break;symbols.push(a.peak);}return symbols;};
    // Public/private sync words at the SF7..9 grids. A valid header and payload
    // CRC are still mandatory, so a plausible sync alone never becomes a frame.
    const syncs=[[8,16],[24,32],[16,32],[48,64],[32,64],[96,128]],gated=[];
    for(let g=Math.max(start-N,0);g<Math.min(start+N,L-8*N);g++){
      const samples=[];for(let n=2;n<6;n++){const a=mag(g+n*N);if(a)samples.push(a.peak);}if(samples.length<3)continue;const counts=new Map();for(const u of samples)counts.set(u,(counts.get(u)||0)+1);let u=samples[0];for(const b of samples)if(counts.get(b)>counts.get(u))u=b;if(counts.get(u)<3)continue;
      const raw=walk(g);if(raw.length<6||raw.length>78)continue;const tail=raw.slice(-2).map(v=>mod(v-u,N));if(syncs.some(s=>s[0]===tail[0]&&s[1]===tail[1]))gated.push({g,u,count:raw.length});
    }
    const representatives=[];let run=[];for(const c of gated){if(run.length&&c.g-run.at(-1).g>1){representatives.push(run[Math.floor(run.length/2)]);run=[];}run.push(c);}if(run.length)representatives.push(run[Math.floor(run.length/2)]);
    let best={error:'no valid sync-word alignment'};
    for(const c of representatives.slice(0,8)){
      let correction=c.u<N/2?c.u:c.u-N,accRe=0,accIm=0;
      for(let j=1;j<c.count-2;j++)for(let n=0;n<N;n++){const a=c.g+j*N+n,b=a+N;accRe+=x[a]*x[b]+y[a]*y[b];accIm+=x[a]*y[b]-y[a]*x[b];}
      correction+=Math.atan2(accIm,accRe)/TAU;
      for(const offset of [0,-1,1,-2,2,.25,.5,.75,-.25,-.5,-.75]){
        const phase=mod(Math.round(offset*4),4),[xi,xq]=phaseArrays(phase),dataStart=c.g+c.count*N+Math.floor(2.25*N)+Math.floor(offset),raw=[];
        for(let g=dataStart;g+N<=xi.length;g+=N)raw.push(spectrum(xi,xq,g,N,reference,true,correction).peak);
        const result=decodeSymbols(raw,sf);result.dataStartChips=dataStart+phase/4;result.expectedChips=dataStart+(result.expectedSymbols||8)*N;result.cfoHz=correction*bandwidth/N;result.preambleSymbols=c.count-2;result.sync=walk(c.g).slice(-2).map(v=>mod(v-c.u,N));result.packetEndSeconds=(dataStart+(result.usedSymbols||raw.length)*N)/bandwidth;result.snrDb=10*Math.log10(Math.max(maximum-noise,1e-12)/Math.max(noise,1e-12));
        if(result.headerOK&&result.crcOK)return result;if(result.headerOK&&(!best.headerOK||result.error==='truncated payload'))best=result;
      }
    }
    return best;
  }
  function parsePacket(buffer){if(!(buffer instanceof ArrayBuffer)||buffer.byteLength<40)throw Error('Invalid LoRa IQ packet');const v=new DataView(buffer),count=v.getUint32(20,true),rate=v.getUint32(16,true);if(v.getUint32(0,true)!==0x31494652||v.getUint16(4,true)!==1||v.getUint16(6,true)!==40||rate!==32000||count<1||count>1024||buffer.byteLength!==40+count*4)throw Error('LoRa requires 32 kS/s RFI1 IQ');const carrier=v.getUint32(32,true)+v.getUint32(36,true)*4294967296;if(!Number.isSafeInteger(carrier))throw Error('Invalid LoRa carrier');return{view:v,count,rate,generation:v.getUint32(8,true),sequence:v.getUint32(12,true),counter:v.getUint32(24,true),flags:v.getUint32(28,true),carrier};}
  class Engine{
    constructor({result=()=>{},status=()=>{},clock=()=>Date.now()}={}){this.result=result;this.onStatus=status;this.clock=clock;this.enabled=false;this.generation=0;this.configId=0;this.i=new Float32Array(MAX_SAMPLES);this.q=new Float32Array(MAX_SAMPLES);this.samples=0;this.gaps=0;this.rejected=0;this.decoded=0;this.sequence=null;this.expectedCounter=null;this.carrier=null;this.statusAt=-Infinity;}
    configure({generation=0,configId=0,bandwidth=15625,sf=7}={}){if(!Number.isInteger(generation)||generation<0||generation>0xffffffff||!Number.isInteger(configId)||configId<0||configId>0xffffffff||![7812.5,15625].includes(Number(bandwidth))||![7,8,9].includes(Number(sf)))throw Error('LoRa: choose BW7.8125/15.625 kHz and SF7–9.');this.generation=generation>>>0;this.configId=configId>>>0;this.bandwidth=Number(bandwidth);this.sf=Number(sf);this.N=1<<this.sf;this.reference=chirp(this.N);this.symbolSamples=this.N*MAX_RATE/this.bandwidth;this.enabled=true;this.sequence=null;this.expectedCounter=null;this.carrier=null;this.mismatchGeneration=null;this.reset('configure');}
    reset(reason='IQ gap'){this.total=0;this.nextScan=Math.ceil(this.symbolSamples||1);this.streak=0;this.streakStart=0;this.lastBin=null;this.candidate=null;this.status(reason,true);}
    stop(){this.enabled=false;this.reset('stopped');}
    sample(position){const a=Math.floor(position),t=position-a,b=a+1;if(a<Math.max(0,this.total-MAX_SAMPLES)||b>=this.total)return[0,0];return[this.i[a%MAX_SAMPLES]*(1-t)+this.i[b%MAX_SAMPLES]*t,this.q[a%MAX_SAMPLES]*(1-t)+this.q[b%MAX_SAMPLES]*t];}
    scan(){const start=this.total-this.symbolSamples-2,xi=new Float64Array(this.N),xq=new Float64Array(this.N);for(let n=0;n<this.N;n++){const a=this.sample(start+n*MAX_RATE/this.bandwidth);xi[n]=a[0];xq[n]=a[1];}const a=spectrum(xi,xq,0,this.N,this.reference),b=spectrum(xi,xq,0,this.N,this.reference,false),bin=mod(a.peak-start*this.bandwidth/MAX_RATE,this.N),distance=this.lastBin===null?0:Math.abs(mod(bin-this.lastBin+this.N/2,this.N)-this.N/2);
      if(a.total>1e-7&&a.power/a.total>.25&&a.power>4*b.power&&distance<3){if(!this.streak)this.streakStart=Math.max(0,Math.floor(start-this.symbolSamples));this.streak++;this.lastBin=bin;if(this.streak>=5&&!this.candidate)this.candidate={at:this.streakStart,next:this.streakStart+Math.ceil(20.5*this.symbolSamples),attempts:0,syncSeen:false};}else{if(this.candidate&&!this.candidate.syncSeen&&b.total>1e-7&&b.power/b.total>.25&&b.power>4*a.power){this.candidate.syncSeen=true;this.candidate.next=Math.max(this.candidate.next,this.total+Math.ceil(10.5*this.symbolSamples));}this.streak=0;this.lastBin=null;}}
    attempt(){const c=this.candidate;if(!c)return;const count=this.total-c.at;if(count>MAX_SAMPLES||c.at<Math.max(0,this.total-MAX_SAMPLES)){this.candidate=null;this.streak=0;this.lastBin=null;this.status('Packet exceeds four-second capture bound.',true);return;}if(!c.syncSeen||this.total<c.next)return;const a=new Float32Array(count),b=new Float32Array(count);for(let n=0;n<count;n++){a[n]=this.i[(c.at+n)%MAX_SAMPLES];b[n]=this.q[(c.at+n)%MAX_SAMPLES];}const value=decode(a,b,{bandwidth:this.bandwidth,sf:this.sf});c.attempts++;
      if(value.headerOK&&value.crcOK){const payload=value.payload,hex=Array.from(payload,v=>v.toString(16).padStart(2,'0').toUpperCase()).join(' ');let text='';try{text=new TextDecoder('utf-8').decode(payload);}catch(error){}this.decoded++;this.result({type:'decode',protocol:'LoRa',generation:this.generation,configId:this.configId,frequencyHz:this.carrier,bandwidth:this.bandwidth,sf:this.sf,cr:value.cr,crc:'CRC OK',text,hex,at:this.clock(),payloadLength:payload.length,cfoHz:value.cfoHz,snrDb:value.snrDb});this.candidate=null;this.streak=0;this.lastBin=null;this.status('CRC-verified frame',true);}
      else if(value.headerOK&&value.error==='truncated payload'){c.next=Math.max(this.total+Math.ceil(this.symbolSamples),c.at+Math.ceil(value.expectedChips*MAX_RATE/this.bandwidth+this.symbolSamples));this.status('Receiving frame',true);}
      else if(c.attempts<2){c.next=this.total+Math.ceil(4*this.symbolSamples);}
      else{this.candidate=null;this.streak=0;this.lastBin=null;this.status('Candidate rejected',true);}}
    status(reason,force=false){const now=this.clock();if(!force&&now-this.statusAt<250)return;this.statusAt=now;this.onStatus({type:'status',generation:this.generation,configId:this.configId,state:!this.enabled?'stopped':this.candidate?'receiving':'searching',reason,samples:this.samples,gaps:this.gaps,rejected:this.rejected,decoded:this.decoded,bufferedSamples:Math.min(this.total||0,MAX_SAMPLES),maxBufferedSamples:MAX_SAMPLES,bandwidth:this.bandwidth,sf:this.sf});}
    processRFI1(buffer,receivedAt){if(!this.enabled)return false;const p=parsePacket(buffer);if(p.generation!==this.generation){this.rejected++;if(newer(p.generation,this.generation)&&this.mismatchGeneration===null){this.mismatchGeneration=p.generation;this.reset('new generation; partial frame discarded');}return false;}if(this.mismatchGeneration!==null||this.sequence!==null&&!newer(p.sequence,this.sequence)){this.rejected++;return false;}if(Number.isFinite(receivedAt)&&this.clock()-receivedAt>250){this.rejected++;this.gaps++;this.reset('late-packet');return false;}if(p.flags&3||this.sequence!==null&&((p.sequence-this.sequence)>>>0)!==1||this.expectedCounter!==null&&p.counter!==this.expectedCounter||this.carrier!==null&&p.carrier!==this.carrier){this.gaps++;this.reset('IQ gap; partial frame discarded');}this.sequence=p.sequence;this.expectedCounter=(p.counter+p.count)>>>0;this.carrier=p.carrier;
      for(let n=0;n<p.count;n++){this.i[this.total%MAX_SAMPLES]=p.view.getInt16(40+n*4,true)/32768;this.q[this.total%MAX_SAMPLES]=p.view.getInt16(42+n*4,true)/32768;this.total++;if(this.total>=this.nextScan){this.scan();this.nextScan=this.total+Math.ceil(this.symbolSamples/2);}}this.samples+=p.count;this.attempt();this.status('receiving IQ');return true;}
    process(buffer,receivedAt){return this.processRFI1(buffer,receivedAt);}
  }
  return{Engine,decode,decodeSymbols,deinterleave,hamming,headerChecksum,headerOK,crc16,whitening,fft,resample4,parsePacket,MAX_SECONDS,MAX_SAMPLES};
});

// SPDX-License-Identifier: GPL-3.0-or-later
// Small, local Annex-B AVC -> fragmented MP4 muxer. One access unit per fragment.
// No transcoding, smoothing, remote dependencies, or queued video history.
'use strict';
globalThis.AvcMux=(()=>{
  const bytes=(...a)=>new Uint8Array(a),str=s=>Uint8Array.from(s,c=>c.charCodeAt(0));
  const join=(...a)=>{let b=new Uint8Array(a.reduce((n,v)=>n+v.length,0)),p=0;for(const v of a){b.set(v,p);p+=v.length;}return b;};
  const u32=n=>bytes(n>>>24,n>>>16,n>>>8,n),u16=n=>bytes(n>>>8,n),zeros=n=>new Uint8Array(n);
  const box=(type,...data)=>{let d=join(...data);return join(u32(d.length+8),str(type),d);};
  const full=(type,version,flags,...d)=>box(type,bytes(version,flags>>>16,flags>>>8,flags),...d);
  const matrix=join(u32(0x10000),zeros(12),u32(0x10000),zeros(12),u32(0x40000000));
  function nals(b){const starts=[];for(let i=0;i+3<b.length;){if(b[i]===0&&b[i+1]===0&&b[i+2]===1){starts.push([i,i+3]);i+=3;}else if(b[i]===0&&b[i+1]===0&&b[i+2]===0&&b[i+3]===1){starts.push([i,i+4]);i+=4;}else i++;}return starts.map((s,i)=>b.slice(s[1],i+1<starts.length?starts[i+1][0]:b.length)).filter(n=>n.length);}
  function init(sps,pps,width,height){
    const avcc=box('avcC',bytes(1,sps[1],sps[2],sps[3],255,225),u16(sps.length),sps,bytes(1),u16(pps.length),pps);
    const avc1=box('avc1',zeros(6),u16(1),zeros(16),u16(width),u16(height),u32(0x480000),u32(0x480000),zeros(4),u16(1),zeros(32),u16(24),u16(0xffff),avcc);
    const stbl=box('stbl',full('stsd',0,0,u32(1),avc1),full('stts',0,0,u32(0)),full('stsc',0,0,u32(0)),full('stsz',0,0,u32(0),u32(0)),full('stco',0,0,u32(0)));
    const dinf=box('dinf',full('dref',0,0,u32(1),full('url ',0,1)));
    const minf=box('minf',full('vmhd',0,1,zeros(8)),dinf,stbl);
    const mdia=box('mdia',full('mdhd',0,0,zeros(8),u32(90000),u32(0),u16(0x55c4),u16(0)),full('hdlr',0,0,u32(0),str('vide'),zeros(12),str('P4 UI\0')),minf);
    const trak=box('trak',full('tkhd',0,7,zeros(8),u32(1),u32(0),u32(0),zeros(8),zeros(8),matrix,u32(width*65536),u32(height*65536)),mdia);
    const mvhd=full('mvhd',0,0,zeros(8),u32(90000),u32(0),u32(65536),u16(256),zeros(10),matrix,zeros(24),u32(2));
    const mvex=box('mvex',full('trex',0,0,u32(1),u32(1),u32(3000),u32(0),u32(0)));
    return join(box('ftyp',str('isom'),u32(512),str('isomiso6avc1mp41')),box('moov',mvhd,trak,mvex));
  }
  function fragment(list,sequence,time,key,duration=3000){
    const payload=join(...list.filter(n=>[1,5,6].includes(n[0]&31)).map(n=>join(u32(n.length),n)));
    const make=offset=>box('moof',full('mfhd',0,0,u32(sequence)),box('traf',full('tfhd',0,0x020000,u32(1)),full('tfdt',1,0,u32(Math.floor(time/4294967296)),u32(time>>>0)),full('trun',0,0x000701,u32(1),u32(offset),u32(duration),u32(payload.length),u32(key?0x02000000:0x01010000))));
    const moof=make(0);return join(make(moof.length+8),box('mdat',payload));
  }
  return {nals,init,fragment};
})();

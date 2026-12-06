"""Validate shipped FIR profiles and the signed, RF-reversed digital mixer."""
from pathlib import Path
import re
import numpy as np
from scipy.signal import remez,freqz
header=(Path(__file__).parents[1]/"upstream/main/common/c5_narrow_filter.h").read_text()
for name,fs,span,d,n in [("c5_narrow_taps",20,1,10,48),("c5_taps_5mhz",80,5,10,64),("c5_taps_10mhz",80,10,5,32),("c5_taps_20mhz",80,20,3,32)]:
 raw=re.search(name+r"\[.*?\] = \{(.*?)\}",header,re.S)[1]
 taps=np.array([int(v) for v in raw.replace("\n","").split(",")])
 assert len(taps)==n and np.array_equal(taps,taps[::-1])
 h=remez(n,[0,span/2,fs/d-span/2,fs/2],[1,0],weight=[1,10],fs=fs)
 assert np.array_equal(taps,np.rint(h/h.sum()*32768).astype(int))
 f,H=freqz(taps/32768,worN=65536,fs=fs);db=20*np.log10(np.maximum(abs(H),1e-20))
 p=db[f<=span/2];stop=db[f>=fs/d-span/2].max()
 assert p.max()-p.min()<.34 and stop< -53
 assert 512*sum(abs(taps))<2**31
 for fft in [256,512,1024,2048]:
  need=(fft-1)*d+n;assert need*4<0x18000
  iq=np.random.default_rng(fft).integers(-512,512,(need,2));out=iq.copy()
  expected=np.stack([np.convolve(iq[:,c],taps,"valid")[::d] for c in (0,1)],axis=-1)
  for j in range(fft):out[j]=sum((out[j*d+k]+out[j*d+n-1-k])*taps[k] for k in range(n//2))
  assert np.array_equal(out[:fft],expected)
 print(f"PASS {span} MHz: {fs/d:g} MS/s, {fs/d*1e6/2048:.3f} Hz/bin, ripple {p.max()-p.min():.3f} dB, rejection {-stop:.2f} dB")
# Every fractional step, both raw rates: positive complex mixing compensates
# C5 LO-minus-RF orientation. Include raw DC and quantized LUT/packed IQ.
for fs in [4e6,8e6,10e6,20e6,40e6,80e6]:
 for offset in range(-500000,500000,100000):
  if not offset:continue
  t=np.arange(20000)/fs;x=np.rint(100*np.cos(-2*np.pi*offset*t))+25+1j*(np.rint(100*np.sin(-2*np.pi*offset*t))-15)
  sine=np.rint(32767*np.sin(2*np.pi*np.arange(800)/800)).astype(int)
  x=x-(round(x.real.mean())+1j*round(x.imag.mean()))
  phase=(np.arange(len(x))*(offset//100000)*int(80e6/fs))%800
  mixed=x*(sine[(phase+200)%800]+1j*sine[phase])/32768
  assert abs(mixed.mean()-100)<.25  # IQ10 rounding: <0.25% amplitude error
  assert np.argmax(abs(np.fft.fft(mixed)))==0
print("PASS: signed 100 kHz mixer steps, all native input rates, raw LO DC subtraction")

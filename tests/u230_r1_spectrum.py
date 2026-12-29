"""Render a two-sided spectrum from a timed U230 UHD SC16 capture."""
import argparse
from pathlib import Path

import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import numpy as np
from matplotlib.ticker import MultipleLocator

parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('iq', type=Path)
parser.add_argument('--center',type=float,required=True,help='actual RX frequency, Hz')
parser.add_argument('--gain',type=float,required=True,help='RX gain in dB')
parser.add_argument('--bandwidth',type=float,default=56e6)
parser.add_argument('--diagnostic',action='store_true',help='show damaged payloads, with a warning')
parser.add_argument('--rate',type=int,default=122880000,help='applied UHD sample rate, Hz')
args=parser.parse_args()
raw=np.fromfile(args.iq,dtype='<i2')
rate=args.rate
if not 61440000 <= rate <= 122880000 or rate%1000:
    parser.error('expected R1 rate in 1000 Hz steps')
fc=args.center/1e6
nfft=32768
if raw.size!=2*(1<<23):
    raise SystemExit('Expected the first 8388608 SC16 samples, aligned at payload 0')
packets=raw[:raw.size//2040*2040].reshape(-1,255,8)
toggle=np.bitwise_or.reduce(packets,axis=0)^np.bitwise_and.reduce(packets,axis=0)
bad=np.count_nonzero(np.any(toggle!=-1,axis=1))
if bad and not args.diagnostic:
    raise SystemExit(f'{bad}/255 suspect payload positions: use --diagnostic to inspect')
x=(raw[::2].astype(np.float32)+1j*raw[1::2])/2048
w=np.hanning(nfft)
pxx=abs(np.fft.fft(x.reshape(-1,nfft)*w,axis=1))**2/(rate*(w@w))
pxx=np.fft.fftshift(pxx,axes=1)
f=fc+np.fft.fftshift(np.fft.fftfreq(nfft,1/rate))/1e6
db=10*np.log10(np.maximum(pxx.mean(axis=0),1e-24))
np.savetxt(args.iq.with_suffix('.csv'),np.c_[f,db],delimiter=',',header='MHz,dBFS_per_Hz',comments='',fmt=['%.8f','%.3f'])
print(f'{len(x)} samples; {bad}/255 suspect beats; I/Q std: {raw[::2].std():.2f}/{raw[1::2].std():.2f}; peak: {f[db.argmax()]:.5f} MHz {db.max():.1f} dBFS/Hz')
plt.rcParams.update({'font.family':'DejaVu Sans','font.size':11,'axes.spines.top':False,'axes.spines.right':False,'axes.edgecolor':'#bac9d2','xtick.color':'#435466','ytick.color':'#435466','axes.unicode_minus':False,'path.simplify':False})
fig=plt.figure(figsize=(13,8),facecolor='#f3f7fa')
fig.text(.077,.934,f'U230   /   {rate/1e6:g} MS/s',weight='bold',size=23,color='#142d47')
fig.text(.925,.94,'IQTAXI   +   UHD      /      RX1    •    SC16',ha='right',size=12,color='#326279')
fig.text(.077,.885,f'Center   {fc:.6f} MHz      |      RX bandwidth   {args.bandwidth/1e6:g} MHz      |      Gain   {args.gain:g} dB      |      Capture   {1e3*len(x)/rate:.2f} ms',color='#435466',size=12)
lo,hi=(fc-rate/2e6,fc+rate/2e6)
if bad: fig.text(.53,.845,f'DIAGNOSTIC ONLY    /    Stuck bits at {bad} of 255 payload positions',color='#b4422a',weight='bold')
ax=fig.add_axes([.08,.485,.845,.31])
ax.set_facecolor('#fff')
ax.axvspan(fc-args.bandwidth/2e6,fc+args.bandwidth/2e6,color='#d7edee',alpha=.65,label='Configured analog bandwidth')
ax.grid(color='#dbe4ea',lw=.65)
ax.plot(f,db,lw=.65,color='#006684')
ax.set_xlim(lo,hi)
ax.set_ylim(5*np.floor((np.percentile(db,.1)-5)/5),5*np.ceil((db.max()+2)/5))
ax.set_ylabel('PSD  (dBFS/Hz)')
ax.xaxis.set_major_locator(MultipleLocator(10))
ax.set_title(f'Full span    /    {rate/1e6:g} MHz',loc='left',size=13,weight='bold',color='#162e46',pad=10)
ax.legend(loc='upper right',frameon=False,fontsize=10)
ax2=fig.add_axes([.08,.129,.845,.235])
ax2.set_facecolor('#fff')
ax2.grid(color='#dbe4ea',lw=.65)
ax2.plot(f,db,lw=.85,color='#007961')
l,h=(87.5,108) if 90<=fc<=107 else (fc-12,fc+12)
sub=db[(f>l)&(f<h)]
ax2.set_xlim(l,h)
ax2.set_ylim(5*np.floor((np.percentile(sub,.1)-3)/5),5*np.ceil((sub.max()+2)/5))
ax2.set_ylabel('PSD  (dBFS/Hz)')
ax2.set_xlabel('Frequency  (MHz)')
ax2.xaxis.set_major_locator(MultipleLocator(2))
ax2.set_title(f'Detail    /    {l:g} – {h:g} MHz',loc='left',size=13,weight='bold',color='#162e46',pad=10)
fig.text(.08,.027,f'Two-sided PSD    /    32,768-point Hann    /    {rate/nfft/1000:g} kHz bins    /    256 power averages    /    ADC full scale = 2048    /    No DC removal',size=10,color='#50677a')
fig.savefig(args.iq.with_suffix('.png'),dpi=165)

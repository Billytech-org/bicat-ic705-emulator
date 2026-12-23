# SPDX-License-Identifier: MIT
import sys, struct, array, math
d=open(sys.argv[1],'rb').read(); rate=struct.unpack_from('<I',d,24)[0]
a=array.array('h'); a.frombytes(d[44:44+((len(d)-44)//4)*4]); n=len(a)//2
print("rate",rate,"seconds",n/rate)
for s in range(0,n//rate):
    L=a[2*s*rate:2*(s+1)*rate:2]; R=a[2*s*rate+1:2*(s+1)*rate:2]
    def st(x):
        pk=max(abs(min(x)),abs(max(x)))
        if pk==0: return "0"
        zc=sum(1 for i in range(0,len(x)-1,1) if (x[i]<0)!=(x[i+1]<0))
        return f"pk {pk:5d} f~{zc/2:6.0f}"
    l,r=st(L),st(R)
    if l!="0" or r!="0": print(f"t={s:4d}s L {l} | R {r}")

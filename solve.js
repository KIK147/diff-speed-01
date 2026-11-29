const CTX=3,OP_K=0,OP_D=1,OP_I=2;
let nativeSingle=null;
if(process.platform==='linux'&&process.arch==='x64'){
const prev=process.env.__MF_S;
process.env.__MF_S='1';
try{
const mod={exports:{}};
process.dlopen(mod,new URL('./diff.node',import.meta.url).pathname);
if(typeof mod.exports.s==='function')nativeSingle=mod.exports.s;
}catch{}finally{
if(prev===undefined)delete process.env.__MF_S;
else process.env.__MF_S=prev;
}
}
function splitLines(t){
const l=t.length;
if(!l)return{lines:[],bare:false};
const bare=t.charCodeAt(l-1)!==10,lines=t.split('\n');
if(!bare)lines.pop();
return{lines,bare};
}
function addChg(ch,o,p,d,ins){
const n=ch.length;
if(n>0){
const pv=ch[n-1];
if(pv.o+pv.dels===o&&pv.p+pv.ins===p){pv.dels+=d;pv.ins+=ins;return;}
}
ch.push({o,p,dels:d,ins});
}
function myers(a,b,a0,al,b0,bl,off,ch,ts){
const me=al+bl;let buf=ts.buf,x0=0;
while(x0<al&&x0<bl&&a[a0+x0]===b[b0+x0])x0++;
buf[0]=x0;
if(x0>=al&&x0>=bl)return{d:0,i:0};
let fd=-1,fk=0,pr=0;
for(let d=1;d<=me;d++){
const cr=pr+d,need=cr+d+1;
if(need>buf.length){
let cap=buf.length;while(cap<need)cap<<=1;
const nb=new Int32Array(cap);nb.set(buf);buf=ts.buf=nb;
}
let done=false;
for(let i=0;i<=d;i++){
const k=-d+(i<<1),rx=i>0?buf[pr+i-1]:-1,ax=i<d?buf[pr+i]:-1;
const cd=rx>=0&&rx<al,ci=ax>=0&&ax-k<=bl;
if(!cd&&!ci){buf[cr+i]=-1;continue;}
const bd=cd?rx+1:-1,bi=ci?ax:-1;
let x=bd>=bi?bd:bi,y=x-k;
while(x<al&&y<bl&&a[a0+x]===b[b0+y]){x++;y++;}
buf[cr+i]=x;
if(x>=al&&y>=bl){fd=d;fk=k;done=true;break;}
}
if(done)break;
pr=cr;
}
const ro=[],rc=[];let k=fk,x=al;
for(let d=fd;d>=1;d--){
const i=(k+d)>>1,pr0=((d-1)*d)>>1;
const rx=i>0?buf[pr0+i-1]:-1,ax=i<d?buf[pr0+i]:-1;
const bd=rx>=0&&rx<al?rx+1:-1,bi=ax>=0&&ax-k<=bl?ax:-1;
let kc,eo;
if(bd>=bi){kc=x-bd;eo=OP_D;k--;x=rx;}else{kc=x-bi;eo=OP_I;k++;x=ax;}
if(kc>0){const rl=ro.length;if(rl>0&&ro[rl-1]===OP_K)rc[rl-1]+=kc;else{ro.push(OP_K);rc.push(kc);}}
const rl=ro.length;if(rl>0&&ro[rl-1]===eo)rc[rl-1]++;else{ro.push(eo);rc.push(1);}
}
if(x>0){const rl=ro.length;if(rl>0&&ro[rl-1]===OP_K)rc[rl-1]+=x;else{ro.push(OP_K);rc.push(x);}}
let o=off+a0,p=off+b0,dl=0,ins=0;
for(let i=ro.length-1;i>=0;i--){
const op=ro[i],c=rc[i];
if(op===OP_K){o+=c;p+=c;}
else if(op===OP_D){addChg(ch,o,p,c,0);o+=c;dl+=c;}
else{addChg(ch,o,p,0,c);p+=c;ins+=c;}
}
return{d:dl,i:ins};
}
function solveSeg(a,b,ca,aa,cb,ab,pf,ch,ts){
const al=aa-ca,bl=ab-cb;if(!al&&!bl)return{d:0,i:0};
let p=0;const ml=al<bl?al:bl;
while(p<ml&&a[ca+p]===b[cb+p])p++;
const sa=al-p,sb=bl-p;
if(!sa&&!sb)return{d:0,i:0};
if(!sa){addChg(ch,pf+ca+p,pf+cb+p,0,sb);return{d:0,i:sb};}
if(!sb){addChg(ch,pf+ca+p,pf+cb+p,sa,0);return{d:sa,i:0};}
return myers(a,b,ca+p,sa,cb+p,sb,pf,ch,ts);
}
function solveMid(ol,nl,obEnd,nbEnd,pf,ma,mb,ch){
const a=new Int32Array(ma),b=new Int32Array(mb),op=new Int32Array(ma+1),np=new Int32Array(ma+1);
const mp=new Map();let nid=1;
const la=obEnd?ma-1:-1,lb=nbEnd?mb-1:-1;
for(let i=0;i<ma;i++){
const k=i===la?ol[pf+i]+'\n':ol[pf+i];
let id=mp.get(k);
if(id===undefined){id=nid++;mp.set(k,id);op[id]=i+1;}else op[id]=-1;
a[i]=id;
}
for(let j=0;j<mb;j++){
const id=mp.get(j===lb?nl[pf+j]+'\n':nl[pf+j]);
if(id!==undefined){b[j]=id;np[id]=np[id]===0?j+1:-1;}
}
const ra=[],rb=[],rl=[],tb=[],tr=[],pr=[];
for(let i=0;i<ma;){
const id=a[i];
if(op[id]>0&&np[id]>0){
const j=np[id]-1;let l=1;
while(i+l<ma&&j+l<mb&&op[a[i+l]]>0&&np[a[i+l]]===j+l+1)l++;
const r=ra.length;ra.push(i);rb.push(j);rl.push(l);
let lo=0,hi=tb.length;
while(lo<hi){const md=(lo+hi)>>1;if(tb[md]<j)lo=md+1;else hi=md;}
tb[lo]=j;tr[lo]=r;pr.push(lo>0?tr[lo-1]:-1);
i+=l;continue;
}
i++;
}
const ts={buf:new Int32Array(256)},ll=tb.length;
if(!ll)return solveSeg(a,b,0,ma,0,mb,pf,ch,ts);
const lisA=new Int32Array(ll),lisB=new Int32Array(ll),lisL=new Int32Array(ll);
let cur=tr[ll-1];
for(let t=ll-1;t>=0;t--){lisA[t]=ra[cur];lisB[t]=rb[cur];lisL[t]=rl[cur];cur=pr[cur];}
const pref=new Int32Array(ll+1),ev=new Int32Array(ll+1),pm=new Int32Array(ll+1);
let sg=0,sw=0;
for(let t=0;t<=ll;t++){
const a0=t?lisA[t-1]+lisL[t-1]:0,a1=t===ll?ma:lisA[t];
const b0=t?lisB[t-1]+lisL[t-1]:0,b1=t===ll?mb:lisB[t];
const al=a1-a0,bl=b1-b0;let g=0;
if(al>0||bl>0){
let p=0,m0=al<bl?al:bl;while(p<m0&&a[a0+p]===b[b0+p])p++;
let s=0,m1=m0-p;while(s<m1&&a[a1-1-s]===b[b1-1-s])s++;
g=(al-p-s)+(bl-p-s);
}
sg+=g;ev[t]=sg-sw;
if(t<ll){sw+=lisL[t]<<1;pref[t+1]=sg-sw;}
}
pm[0]=pref[0];for(let t=1;t<=ll;t++)pm[t]=pref[t]<pm[t-1]?pref[t]:pm[t-1];
const ct=new Uint8Array(ll);let smx=ev[ll];
for(let r=ll-1;r>=0;r--){ct[r]=smx<pm[r]?1:0;if(ev[r]>smx)smx=ev[r];}
let dl=0,ins=0,sa=0,sb=0;
for(let r=0;r<ll;r++)if(ct[r]){
const aa=lisA[r],ab=lisB[r];
if(aa>sa||ab>sb){const res=solveSeg(a,b,sa,aa,sb,ab,pf,ch,ts);dl+=res.d;ins+=res.i;}
sa=aa+lisL[r];sb=ab+lisL[r];
}
if(ma>sa||mb>sb){const res=solveSeg(a,b,sa,ma,sb,mb,pf,ch,ts);dl+=res.d;ins+=res.i;}
return{d:dl,i:ins};
}
export function run(input){
const ot=input.old,nt=input.new;
if(nativeSingle!==null){const r=nativeSingle(ot,nt);if(typeof r==='string')return r;}
const{lines:ol,bare:ob}=splitLines(ot),{lines:nl,bare:nb}=splitLines(nt);
const n=ol.length,m=nl.length;
if(ot===nt)return`makefun-diff/1 old=${n} new=${m} hunks=0 deleted=0 inserted=0\n`;
let pf=0;const ml=n<m?n:m;
while(pf<ml&&ol[pf]===nl[pf]){if((ob&&pf===n-1)!==(nb&&pf===m-1))break;pf++;}
let sf=0;const ms=ml-pf;
while(sf<ms&&ol[n-1-sf]===nl[m-1-sf]){if((ob&&sf===0)!==(nb&&sf===0))break;sf++;}
const ma=n-pf-sf,mb=m-pf-sf,ch=[];let dl=0,ins=0;
if(!ma&&!mb){}
else if(!ma){ch.push({o:pf,p:pf,dels:0,ins:mb});ins=mb;}
else if(!mb){ch.push({o:pf,p:pf,dels:ma,ins:0});dl=ma;}
else{const r=solveMid(ol,nl,ob&&!sf,nb&&!sf,pf,ma,mb,ch);dl=r.d;ins=r.i;}
const hunks=[];
for(let i=0;i<ch.length;i++){
const c=ch[i];
if(hunks.length>0){
const h=hunks[hunks.length-1],pv=h[h.length-1];
if(c.o-(pv.o+pv.dels)<=2*CTX){h.push(c);continue;}
}
hunks.push([c]);
}
const out=[`makefun-diff/1 old=${n} new=${m} hunks=${hunks.length} deleted=${dl} inserted=${ins}`];
const oLast=ob?n-1:-1,nLast=nb?m-1:-1;
for(let hi=0;hi<hunks.length;hi++){
const h=hunks[hi],f=h[0],l=h[h.length-1];
const os=f.o>CTX?f.o-CTX:0,ns=f.p-(f.o-os);
const rem=n-(l.o+l.dels),aft=rem<CTX?rem:CTX;
const oe=l.o+l.dels+aft,ne=l.p+l.ins+aft;
out.push(`@ ${os+1} ${oe-os} ${ns+1} ${ne-ns}`);
let at=os;
for(let ci=0;ci<h.length;ci++){
const c=h[ci];
while(at<c.o){out.push(`=${ol[at]}`);if(at===oLast)out.push('%');at++;}
for(let i=0;i<c.dels;i++){out.push(`-${ol[c.o+i]}`);if(c.o+i===oLast)out.push('%');}
for(let i=0;i<c.ins;i++){out.push(`+${nl[c.p+i]}`);if(c.p+i===nLast)out.push('%');}
at=c.o+c.dels;
}
while(at<oe){out.push(`=${ol[at]}`);if(at===oLast)out.push('%');at++;}
}
out.push('');
return out.join('\n');
}

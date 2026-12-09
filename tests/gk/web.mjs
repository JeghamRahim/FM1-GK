// Groove Keystone host test (tests/gk/run.sh): the GK web app (groove-keystone.html) run in Node with the browser
// stubbed out. It checks the app's SysEx (the standard kit's 8 lanes) and its kit builder, and writes for the C tests:
//   OUT/web_sysex.h  the messages the app sends (the settings, a pattern) and what they hold
//   OUT/web.gkk      a kit made by the kit builder's code, and OUT/web.gkk.txt its sounds' decode hashes
//   node tests/gk/web.mjs path/to/groove-keystone.html OUT
import fs from 'fs'; import vm from 'vm';
const [,, htmlPath, out] = process.argv;
const html = fs.readFileSync(htmlPath, 'utf8');
const scripts = [...html.matchAll(/<script(?![^>]*\bsrc=)[^>]*>([\s\S]*?)<\/script>/g)].map(m => m[1]);
// anything the page touches in the DOM: an object that accepts every call and property
const any = () => { const f = function () {}; return new Proxy(f, { get: (t, k) => k === Symbol.toPrimitive ? () => '' : k === 'length' ? 0 : k in t ? t[k] : (t[k] = any()),
  set: (t, k, v) => (t[k] = v, true), apply: () => any(), construct: () => any() }) };
const g = { console, Math, JSON, Date, Promise, Map, Set, Array, Object, String, Number, Error, RegExp, Symbol, Proxy, atob, btoa, TextEncoder, TextDecoder, structuredClone,
  Uint8Array, Int16Array, Int32Array, Uint32Array, Float32Array, Float64Array, ArrayBuffer, DataView,
  setTimeout: () => 0, clearTimeout: () => 0, setInterval: () => 0, requestAnimationFrame: () => 0, performance: { now: () => 0 },
  devicePixelRatio: 1, innerWidth: 1200, innerHeight: 900, getComputedStyle: () => any(), addEventListener() {}, matchMedia: () => any(),
  document: any(), navigator: any(), localStorage: { getItem: () => null, setItem() {}, removeItem() {} }, location: { search: '', hash: '' } };
g.window = g; g.globalThis = g; vm.createContext(g);
for (const s of scripts) vm.runInContext(s, g, { filename: 'groove-keystone.html' });
const run = code => vm.runInContext(code, g);
let fails = 0;
const T = (ok, what) => { if (!ok) { console.log('FAIL web: ' + what); fails++; } };

// ---- SysEx: the settings and a pattern on lanes 1, 5, 7 and 8, from a new song with lanes 5-8 changed
const sx = run(`(()=>{
  for(let l=4;l<8;l++){const L=S.drums.lanes[l];L.level=+(0.3+0.05*l).toFixed(2);L.pan=(l%2?-1:1)*0.25}
  const p=fitPat(emptyPat());p.drums[0][0]=1;p.drums[4][0]=3;p.drums[6][2]=1;p.drums[7][15]=1;p.bass[4]={n:36,a:0,s:0,l:1,v:100};
  const vals=b=>{const n=b[3]<<7|b[4],v=[];for(let i=0;i<n;i++){const u=b[5+i*3]<<14|b[6+i*3]<<7|b[7+i*3];v.push(u&0x100000?u-0x200000:u)}return v};
  return {f8:gkFields(8).length,lanesNow:LANES,m8:sxFullMessages(8).map(m=>[...m]),v8:vals(sxFullBody(8)),pm:sxMessages(0,'v1',p).map(m=>[...m]),slot:SLOTS.indexOf('v1'),
    hits:[[0,0],[4,0],[6,2],[7,15]],lanes:S.drums.lanes.slice(4).map(L=>[L.snd,L.level,L.pan])}})()`);
T(sx.lanesNow === 8 && sx.f8 === 266, `field count ${sx.f8} (266, as the firmware's)`);
T(sx.m8.length === 1 && sx.m8[0][5] === 11 && sx.m8[0].length <= 1024, 'settings: one 0B message');
const C = (name, rows) => `static const uint8_t ${name}[][1100] = {${rows.map(m => '{' + m.join(',') + '}').join(',\n')}};\nstatic const unsigned ${name}_n[] = {${rows.map(m => m.length).join(',')}};\n`;
fs.writeFileSync(out + '/web_sysex.h', '/* made by tests/gk/web.mjs from groove-keystone.html */\n' + C('m8', sx.m8) + C('pm', sx.pm) +
  `static const int32_t v8[] = {${sx.v8.join(',')}};\n` +
  `enum { PSLOT = ${sx.slot}, N8 = ${sx.v8.length} };\nstatic const unsigned hits[][2] = {${sx.hits.map(h => '{' + h + '}').join(',')}};\n` +
  `static const float lanes5[][3] = {${sx.lanes.map(l => '{' + l.map(x => (Number.isInteger(x) ? x + '.0' : x) + 'f').join(',') + '}').join(',')}};\n`);

// ---- old songs: a 16-lane song (POP) converted by role; hits on dropped roles gone
const old = run(`(()=>{const s=JSON.parse(JSON.stringify(defaultSong()));delete s.std;s.drums.kit='pop';
  s.drums.lanes=Array.from({length:16},(_,i)=>Object.assign(newLane('pop',0),{snd:i,level:+(0.1+i*0.05).toFixed(2)}));
  const p=s.scenes[0].patterns.v1;p.drums=Array.from({length:16},(_,i)=>{const r=Array(pLen(p)).fill(0);r[i]=1;return r});
  const m=migrate(s),q=m.scenes[0].patterns.v1;return {n:m.drums.lanes.length,lv:m.drums.lanes.map(L=>L.level),hits:q.drums.map(r=>r.findIndex(v=>v)),std:m.std}})()`);
// old sampled kits' sounds: kick kick2 snare snare2 rim clap chh phh ohh ltom mtom htom crash ride shaker cowbell
T(old.n === 8 && JSON.stringify(old.hits) === JSON.stringify([0, 2, 6, 8, 9, 11, 12, 13]) && old.lv[7] === 0.75 && old.std === 1, 'old song by role: ' + JSON.stringify(old));

// ---- kit builder
const kb = run(`(()=>{const r={};
  // file names to pads
  const names=['Kick_01.wav','OH 2.aif','HiHat Closed.wav','floor tom.wav','tom hi.wav','snr_2.wav','Ride Bell.wav','crash.wav','BD soft.wav','vox.wav'];
  const taken=new Set();r.lanes=names.map(n=>{const l=kbGuessLane(n,taken);if(l>=0)taken.add(l);return l});
  // an AIFF (16-bit big-endian stereo, 44.1 kHz), an AIFC sowt (little-endian, mono, 22.05 kHz)
  const aiff=(rate80,ch,fr,le,comp)=>{const db=fr*ch*2,cl=comp?24:18,buf=new ArrayBuffer(12+8+cl+16+db),v=new DataView(buf),w=(o,s)=>[...s].forEach((c,i)=>v.setUint8(o+i,c.charCodeAt(0)));
    w(0,'FORM');v.setUint32(4,buf.byteLength-8);w(8,comp?'AIFC':'AIFF');w(12,'COMM');v.setUint32(16,cl);v.setUint16(20,ch);v.setUint32(22,fr);v.setUint16(26,16);
    v.setUint16(28,rate80[0]);v.setUint32(30,rate80[1]);v.setUint32(34,0);if(comp)w(38,comp);const s=12+8+cl;w(s,'SSND');v.setUint32(s+4,8+db);
    for(let i=0;i<fr*ch;i++)v.setInt16(s+16+i*2,Math.round(Math.sin(Math.floor(i/ch)*0.05)*16000),le);return buf};
  const a=aiffRead(aiff([0x400E,0xAC440000],2,4410,false,'')),b=aiffRead(aiff([0x400D,0xAC440000],1,2205,true,'sowt'));
  r.aiff=[a&&a.rate,a&&a.x.length,a&&+a.x[100].toFixed(4),b&&b.rate,b&&b.x.length,b&&+b.x[100].toFixed(4),+(Math.sin(100*0.05)*16000/32768).toFixed(4),aiffRead(new ArrayBuffer(64))];
  // SEA: coded and decoded, close to the sound
  const pcm=new Int16Array(32000);for(let i=0;i<pcm.length;i++)pcm[i]=Math.round(Math.sin(i*2*Math.PI*220/32000)*12000*Math.exp(-i/12000));
  const d=seaDecode(seaEncode(pcm),pcm.length);let e=0,s=0;for(let i=0;i<pcm.length;i++){e+=(pcm[i]-d[i])**2;s+=pcm[i]**2}r.snr=10*Math.log10(s/e);
  // 8 pads: tones and noise, too long together, so the longest are cut to one length
  let seed=1;const rnd=()=>((seed=Math.imul(seed,1103515245)+12345)>>>0)/4294967296*2-1;
  for(let i=0;i<8;i++){const n=Math.round(32000*(0.5+i*0.4)),x=new Float32Array(n+400);for(let k=0;k<n;k++)x[400+k]=(i%2?rnd():Math.sin(k*2*Math.PI*(60+i*40)/32000))*Math.exp(-k/(n/3))*.9;
    kbSetPad(i,x,'pad_'+(i+1)+'.wav','test');KB.pads[i].tune=i%5-2;KB.pads[i].gain=(i%3)*2-2}
  KB.pads[5]=null; // an empty pad
  const fit=kbFit();r.fit=[fit.cap,fit.size,fit.cut];r.trim=[KB.pads[0].start,KB.pads[0].end];
  r.lens=KB.pads.map(p=>p?Math.min(kbLen(p),fit.cap):0);
  const entries=[],hashes=[];
  for(let i=0;i<32;i++){const p=KB.pads[i];if(!p){entries.push({name:'',frames:0,data:new Uint8Array(0)});continue}
    const q=kbI16(kbPcm(p,fit.cap)),data=seaEncode(q);entries.push({name:p.name,frames:q.length,data});
    const dd=seaDecode(data,q.length);let h=0;for(const v of dd)h=(Math.imul(h,31)+v)|0;hashes.push('pad '+i+' '+(h>>>0))}
  r.bank=[...gkxBank(entries,2,'WEB TEST KIT')];r.hashes=hashes;return r})()`);
T(JSON.stringify(kb.lanes) === JSON.stringify([0, 3, 2, 4, 5, 1, 7, 6, -1, -1]), 'pads from file names: ' + kb.lanes);
T(kb.aiff[0] === 44100 && kb.aiff[1] === 4410 && kb.aiff[3] === 22050 && kb.aiff[4] === 2205 && Math.abs(kb.aiff[2] - kb.aiff[6]) < 1e-3 && Math.abs(kb.aiff[5] - kb.aiff[6]) < 1e-3 && kb.aiff[7] === null, 'AIFF/AIFC read: ' + kb.aiff);
T(kb.snr > 20, 'SEA round trip ' + kb.snr.toFixed(1) + ' dB');
T(kb.fit[2] && kb.fit[1] <= 212992 && kb.fit[1] > 212992 - 8 * 228 - 1, 'kit fitted: ' + kb.fit);
T(kb.trim[0] === 393, 'auto trim: the silence before a sound cut (' + kb.trim + ')');
T(kb.lens.every(n => n <= kb.fit[0]) && kb.lens[0] < kb.fit[0] && kb.lens[7] === kb.fit[0], 'short sounds kept whole, the longest cut to one length');
T(kb.bank.length === kb.fit[1], 'bank size as fitted');
fs.writeFileSync(out + '/web.gkk', Uint8Array.from(kb.bank));
fs.writeFileSync(out + '/web.gkk.txt', kb.hashes.join('\n') + '\n');
console.log(fails ? `web: ${fails} FAILED` : `web app: 8 lanes in one message, old songs by role, kit builder fitted ${(kb.fit[1] / 1024).toFixed(0)} KB (SEA ${kb.snr.toFixed(1)} dB): ok`);
process.exit(fails ? 1 : 0);

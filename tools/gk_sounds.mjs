// SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
// Groove Keystone: turn the web app's bass presets and drum kits into FM1
// engine settings. Reads ../../groove-keystone.html, writes app/gk_sounds.inc.
//   node tools/gk_sounds.mjs
// The FM1 has no Moog-style synth and the sampler only plays drum pads, so:
//   acid -> 303 (same model)          fm  -> DX7 2-operator patch
//   moog -> 303 (sine/triangle -> DX7) gtr -> PLUCK
//   kits -> 808 engine, tuned from each kit's synth-drum settings.
import {readFileSync, writeFileSync} from 'node:fs';
import {dirname, join} from 'node:path';
import {fileURLToPath} from 'node:url';

const root = dirname(dirname(fileURLToPath(import.meta.url)));
const html = readFileSync(join(root, '../../groove-keystone.html'), 'utf8');
const grab = (start, end) => {
  const i = html.indexOf(start); if (i < 0) throw new Error('missing ' + start);
  const j = html.indexOf(end, i) + end.indexOf(']'); return html.slice(i + start.length - 1, j + 1);
};
const S16 = () => [], SAMPLED = [], E808 = [], E909 = [];
const KITS = eval(grab('const KITS=[', '];\nconst KIT='));
const BASS = eval(grab('const BASS_PRESETS=[', '\n];'));
const FX = eval(grab('const FX_PRESETS=[', '];const FXS'));

const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, Math.round(v)));
const k127 = v => clamp(v * 127, 0, 127);
const logMap = (v, lo, hi) => clamp(127 * Math.log(Math.max(v, lo) / lo) / Math.log(hi / lo), 0, 127);
const SOURCE = {dx7: 0, b303: 1, pluck: 4};

// 303 parameters: Cutoff Reso EnvMod Decay Accent Wave Tune Volume Drive DrvTyp Slide AccDec
function b303(p, acid) {
  const cut = p.cut ?? 500, drive = p.drive ?? 0;
  const env = acid ? p.envmod : p.env, dec = acid ? p.decay : p.fdec;
  const wave = (acid ? p.wave : p.w1) === 'sawtooth' ? 0 : 1;
  return [logMap(cut, 80, 5000), k127(p.res ?? 0), clamp(127 * Math.min(1, (env ?? 0) / 4000), 0, 127),
    logMap(dec ?? .3, .03, 2), acid ? k127(p.accent ?? .6) : 40, wave, 64, 100,
    k127(drive), drive > .6 ? 2 : drive > .05 ? 1 : 0, acid ? 21 : clamp((p.glide ?? 0) * 1270, 0, 127), 7];
}
// PLUCK parameters: DECAY BRIGHT TUNE RELEASE
function pluck(p, env) {
  const bright = 40 + 80 * Math.log2((p.tone ?? 6000) / 3000) / 2;
  const decay = env.d >= 1 ? 96 : clamp(30 + env.d * 60, 0, 127);
  return [decay, clamp(bright, 0, 127), 24, clamp(env.r * 500, 0, 127)];
}
// DX7 voice, 156 bytes (VCED order, op6 first; byte 155 = operators on).
const rate = t => clamp(45 - 30.8 * Math.log10(Math.max(t, .001)), 0, 99);
const level = a => a <= .001 ? 0 : clamp(99 + 20 * Math.log10(Math.min(a, 1)) / .75, 0, 99);
function dx7(name, p, env) {
  const v = new Array(156).fill(0);
  const op = (n, f) => { const o = (6 - n) * 21; Object.entries(f).forEach(([k, x]) => v[o + +k] = x); };
  // fields: 0-3 R1-R4, 4-7 L1-L4, 8 BP, 9 LD, 10 RD, 11 LC, 12 RC, 13 RS, 14 AMS, 15 KVS, 16 OL, 17 MODE, 18 FC, 19 FF, 20 DET
  for (let n = 1; n <= 6; ++n) op(n, {0: 99, 1: 99, 2: 99, 3: 99, 4: 99, 5: 99, 6: 99, 7: 0, 8: 39, 16: 0, 18: 1, 20: 7});
  const sus = level(env.s), det = clamp(7 + (p.det ?? 0) / 2.5, 0, 14);
  op(1, {0: rate(env.a), 1: rate(env.d), 2: rate(env.d), 3: rate(env.r), 4: 99, 5: sus, 6: sus, 7: 0, 15: 2, 16: 99, 18: 1, 20: det});
  const ratio = p.ratio ?? 1, msus = level(p.msus ?? 0);
  const ol = clamp(99 + 8 * Math.log2(Math.max(p.index ?? 1, .05) / 13), 0, 99);
  op(2, {0: 99, 1: rate(p.mdec ?? .3), 2: 99, 3: rate(env.r), 4: 99, 5: msus, 6: msus, 7: 0, 15: 3, 16: ol,
         18: ratio < 1 ? 0 : clamp(ratio, 1, 31), 19: 0, 20: 7});
  for (let i = 126; i < 130; ++i) v[i] = 99;           // pitch EG rates
  for (let i = 130; i < 134; ++i) v[i] = 50;           // pitch EG levels (centre)
  v[134] = 0; v[135] = (p.ratio ?? 1) >= 7 ? 3 : 0;    // algorithm 1, feedback
  v[136] = 1; v[137] = 35; v[141] = 1; v[143] = 3; v[144] = 24; v[155] = 63;
  const label = name.replace(/[^A-Z0-9 ]/g, '').slice(0, 10).padEnd(10, ' ');
  for (let i = 0; i < 10; ++i) v[145 + i] = label.charCodeAt(i);
  return v;
}

const bass = [], patches = [];
for (const b of BASS) {
  let src, tone = [], fm = 255;
  if (b.type === 'acid') { src = 'b303'; tone = b303(b.p, true); }
  else if (b.type === 'gtr') { src = 'pluck'; tone = pluck(b.p, b.env); }
  else if (b.type === 'fm' || ['triangle', 'sine'].includes(b.p.w1)) {
    src = 'dx7'; fm = patches.length;
    const p = b.type === 'fm' ? b.p : {ratio: b.p.o2oct ? 2 : 1, index: .8 + (b.p.drive ?? 0) * 2, mdec: .4, msus: .3, det: b.p.det};
    patches.push(dx7(b.name, p, b.env));
  } else { src = 'b303'; tone = b303(b.p, false); }
  bass.push({name: b.name, src, tone, fm});
}

// 808 parts: 0 BD 1 SD 2 LT 3 MT 4 HT 5 RS 6 CP 7 CB 8 CY 9 OH 10 CH 11 KIT.
// Values per part in the engine's parameter order; 255 keeps the default.
const DEF = [[64, 42, 87, 64, 24, 0, 0, 64], [64, 64, 89, 64, 108, 0, 0, 0, 0, 64], [64, 64, 68, 0, 0, 0, 0, 0, 64],
  [64, 64, 56, 0, 0, 0, 0, 0, 64], [64, 64, 53, 0, 0, 0, 0, 0, 64], [64, 64, 40, 0, 0, 0, 0, 0, 64],
  [64, 64, 64, 32, 0, 0, 0, 0, 0, 64], [64, 64, 62, 0, 0, 0, 0, 64], [64, 70, 64, 0, 0, 0, 0, 64],
  [64, 74, 64, 0, 0, 0, 0, 64], [64, 64, 47, 0, 0, 0, 0, 64], [100, 127, 1]];
function kit808(k) {
  const p = DEF.map(a => a.slice());
  if (k.id === '909') {
    p[0][1] = 70; p[0][4] = 70; p[0][2] = 70; p[1][1] = 90; p[1][2] = 110; p[10][1] = 80; p[9][2] = 80; p[8][2] = 80;
  } else if (k.c && k.c.kf) {
    const c = k.c, crush = c.crush ? 1 : 0;
    p[0][3] = clamp(64 + (c.kf - 52) * 2.5, 0, 127); p[0][2] = clamp(87 * c.kd / .13, 20, 127);
    p[0][4] = clamp(10 + c.kc * 60, 0, 127); p[0][5] = clamp(c.kdrv * 70 + crush * 20, 0, 127);
    p[0][1] = clamp(30 + c.br * 30, 0, 127);
    p[1][3] = clamp(64 + (c.sf - 200) * .6, 0, 127); p[1][4] = clamp(108 * c.sd / .07, 30, 127);
    p[1][2] = k127(c.sn); p[1][1] = clamp(30 + (c.sc - 4000) / 8000 * 80, 0, 127); p[1][5] = crush * 30;
    p[1][7] = clamp(c.room * 120, 0, 127);
    for (const t of [2, 3, 4]) { p[t][1] = clamp(64 + (c.tf - 1) * 80, 0, 127); p[t][2] = clamp(DEF[t][2] * c.td / .14, 10, 127); }
    p[10][2] = clamp(47 * c.hd / .018, 10, 127); p[10][1] = clamp(64 + (c.br - .65) * 40, 0, 127);
    p[9][1] = clamp(74 * c.od / .15, 10, 127); p[9][2] = clamp(64 + (c.br - .65) * 40, 0, 127);
    p[8][1] = clamp(70 * c.cd / .55, 10, 127);
  }
  return p;
}
const allKits = KITS.map(k => ({name: k.name, sampled: k.engine ? 0 : 1, parts: kit808(k)}));
// The FM-1 keeps four sampled kits (its sample bank holds one at a time) and
// the two engine kits. SysEx and saved songs use the web app's kit numbers:
// gk_kit_web[] maps FM-1 -> web, gk_kit_from_web[] maps web -> FM-1, and a kit
// the FM-1 dropped plays as the closest kept one.
const KEEP = ['POP', 'EDM', 'FUNK', 'LO-FI', '808 ENGINE', '909 ENGINE'];
const NEAREST = {ROCK: 'POP', DISCO: 'FUNK', 'USER KIT': 'POP', TECHNO: 'EDM'};
const kits = allKits.filter(k => KEEP.includes(k.name));
if (kits.length !== KEEP.length) throw new Error('a kept kit is missing from the web app');
const kitWeb = kits.map(k => allKits.indexOf(k));
const kitFromWeb = allKits.map(k => {
  const n = kits.findIndex(x => x.name === (KEEP.includes(k.name) ? k.name : NEAREST[k.name]));
  if (n < 0) throw new Error('no FM-1 kit for ' + k.name);
  return n;
});

const cstr = s => '"' + s.replace(/"/g, '') + '"';
let out = `/* Generated by tools/gk_sounds.mjs from groove-keystone.html. Do not edit. */\n`;
out += `enum { GK_BASS_PRESETS = ${bass.length}, GK_KITS = ${kits.length}, GK_FM_PATCHES = ${patches.length} };\n`;
out += `static const struct gk_bass_preset gk_bass_presets[GK_BASS_PRESETS] = {\n`;
for (const b of bass) out += `    {${cstr(b.name)}, ${SOURCE[b.src]}, ${b.fm}, {${(b.tone.length ? b.tone : [0]).join(', ')}}},\n`;
out += `};\nstatic const uint8_t gk_fm_patches[GK_FM_PATCHES][156] = {\n`;
for (const v of patches) out += `    {${v.join(',')}},\n`;
out += `};\nstatic const struct gk_kit gk_kits[GK_KITS] = {\n`;
for (const k of kits) out += `    {${cstr(k.name)}, ${k.sampled}, {${k.parts.map(a => '{' + a.join(',') + '}').join(', ')}}},\n`;
out += `};\nenum { GK_WEB_KITS = ${allKits.length} };\n`;
out += `static const uint8_t gk_kit_web[GK_KITS] = {${kitWeb.join(', ')}};\n`;
out += `static const uint8_t gk_kit_from_web[GK_WEB_KITS] = {${kitFromWeb.join(', ')}};\n`;
// FX: the FM1 has one reverb and one delay (shared return level) and drive
// inside the 303 and 808 engines. The web app's chorus has no FM1 equivalent.
// Web delay divisions -> FM1 synced delay values (128..136, longest 1/4).
const SYNC = [129, 131, 133, 132, 134, 135, 136, 136, 136];
out += `enum { GK_REVERBS = ${FX[0].length}, GK_DELAYS = ${FX[1].length}, GK_DRIVES = ${FX[3].length}, GK_CHORUSES = ${FX[2].length + 1} };\n`;
out += `static const struct gk_fx_preset gk_reverbs[GK_REVERBS] = {\n`;
for (const r of FX[0]) out += `    {${cstr(r.n)}, {${clamp(15 + r.p[0] * 112, 0, 127)}, ${k127(r.p[2])}, 0}},\n`;
out += `};\nstatic const struct gk_fx_preset gk_delays[GK_DELAYS] = {\n`;
for (const d of FX[1]) out += `    {${cstr(d.n)}, {${SYNC[d.p[0]]}, ${k127(d.p[1])}, 0}},\n`;
// Chorus [rate Hz, depth, return] -> GK master chorus {rate 0.05 Hz, depth %, mix %}; 0 = OFF.
out += `};\nstatic const struct gk_fx_preset gk_choruses[GK_CHORUSES] = {\n    {"OFF", {12, 45, 0}},\n`;
for (const c of FX[2]) out += `    {${cstr(c.n)}, {${clamp(c.p[0] * 20, 1, 100)}, ${clamp(c.p[1] * 100, 0, 100)}, ${clamp(c.p[2] * 100, 0, 100)}}},\n`;
out += `};\nstatic const struct gk_fx_preset gk_drives[GK_DRIVES] = {\n`;
for (const d of FX[3]) out += `    {${cstr(d.n)}, {${k127(d.p[0])}, ${d.p[0] > .8 ? 2 : 1}, ${clamp(d.p[0] * 90, 0, 127)}}},\n`;
out += `};\n`;
writeFileSync(join(root, 'app/gk_sounds.inc'), out);
console.log(`${bass.length} bass presets (${patches.length} DX7), ${kits.length} kits`);
for (const b of bass) console.log(b.src.padEnd(6), b.name);

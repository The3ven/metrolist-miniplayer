/**
 * @file    WebPortal.h
 * @brief   The single-page web portal served by the ESP, stored in flash.
 *
 * Design point: the ESP serves only this static page + a WebSocket of track
 * metadata. The album-art <img> points at the thumbnail URL, so the *browser*
 * fetches the image straight from the internet CDN — the ESP never handles
 * image bytes (it has neither the RAM nor the need).
 *
 * The page opens a WebSocket to /ui, renders the now-playing snapshot, advances
 * the progress bar locally between snapshots, and sends transport commands back.
 */
#ifndef WEB_PORTAL_H
#define WEB_PORTAL_H

#include <Arduino.h>

/// Portal HTML/CSS/JS as one self-contained document (served from PROGMEM).
const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Metrolist Mini-Player</title>
<style>
  :root { color-scheme: dark; }
  * { box-sizing: border-box; }
  body { margin:0; font-family: system-ui, sans-serif; background:#0d0f14; color:#e8eaed;
         display:flex; min-height:100vh; align-items:center; justify-content:center; }
  .card { position:relative; width:min(92vw,420px); background:#161a22; border-radius:20px;
          padding:22px; box-shadow:0 20px 60px rgba(0,0,0,.5); }
  .art { width:100%; aspect-ratio:1; border-radius:14px; object-fit:cover; background:#222a36;
         display:block; }
  .ti { font-size:1.35rem; font-weight:700; margin:16px 0 2px; line-height:1.2;
        overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
  .ar { color:#9aa3b2; margin:0 0 2px; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
  .al { color:#5f6877; font-size:.85rem; margin:0; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
  .bar { height:8px; background:#2a3140; border-radius:4px; margin:16px 0 6px; overflow:hidden;
         cursor:pointer; touch-action:none; }
  .fill { height:100%; width:0; background:#1db954; transition:width .25s linear; }
  .times { display:flex; justify-content:space-between; font-size:.75rem; color:#9aa3b2; }
  .ctrls { display:flex; justify-content:center; gap:18px; margin-top:18px; }
  button { border:0; background:#222a36; color:#e8eaed; width:60px; height:60px; border-radius:50%;
           font-size:1.4rem; cursor:pointer; transition:background .15s, transform .05s; }
  button:hover { background:#2c3543; }
  button:active { transform:scale(.93); }
  .play { background:#1db954; color:#06210f; }
  .dot { font-size:.72rem; color:#5f6877; text-align:center; margin-top:14px; }
  .dot.ok::before { content:"\25CF "; color:#1db954; }
  .dot.no::before { content:"\25CF "; color:#e05260; }
  .vol { display:flex; align-items:center; gap:10px; margin-top:16px; }
  .vbtn { width:42px; height:42px; font-size:1rem; flex:0 0 auto; }
  .vbar { flex:1; height:6px; background:#2a3140; border-radius:3px; overflow:hidden; }
  .vfill { height:100%; width:100%; background:#1db954; transition:width .15s linear; }
  .vpct { font-size:.75rem; color:#9aa3b2; min-width:36px; text-align:right; }
  .vbtn.on { background:#1db954; color:#06210f; }
  .xtra { display:flex; align-items:center; gap:10px; margin-top:12px; }
  .slsel { flex:1; min-width:0; padding:9px 10px; border-radius:10px; border:1px solid #2a3140;
           background:#0f131a; color:#e8eaed; font-size:.85rem; }
  .nx { color:#7e8796; font-size:.82rem; margin:6px 0 0; overflow:hidden; text-overflow:ellipsis;
        white-space:nowrap; min-height:1.1em; }
  .gear { position:absolute; top:14px; right:14px; width:38px; height:38px; font-size:1.05rem;
          background:#222a36; line-height:1; }
  /* --- Settings sheet --- */
  .modal { position:fixed; inset:0; background:rgba(0,0,0,.6); display:flex; align-items:center;
           justify-content:center; padding:16px; z-index:10; }
  .modal.hidden { display:none; }
  .sheet { width:min(94vw,420px); max-height:90vh; overflow:auto; background:#161a22;
           border-radius:18px; padding:20px; box-shadow:0 20px 60px rgba(0,0,0,.6); }
  .sheet-h { display:flex; justify-content:space-between; align-items:center; margin-bottom:6px; }
  .sheet-h span { font-size:1.15rem; font-weight:700; }
  .x { width:34px; height:34px; font-size:1.2rem; background:transparent; }
  .stat { font-size:.82rem; color:#9aa3b2; background:#0f131a; border-radius:10px;
          padding:10px 12px; line-height:1.55; margin-top:8px; }
  .stat b { color:#e8eaed; }
  .field { margin-top:12px; }
  .field > label { display:block; font-size:.78rem; color:#9aa3b2; margin-bottom:5px; }
  .field input, .field select { width:100%; padding:11px 12px; border-radius:10px;
          border:1px solid #2a3140; background:#0f131a; color:#e8eaed; font-size:.95rem; }
  .row { display:flex; gap:8px; align-items:stretch; }
  .row select { flex:1; min-width:0; }
  .btn { width:100%; height:auto; border-radius:10px; padding:12px; font-size:.95rem;
         font-weight:600; }
  .btn.primary { background:#1db954; color:#06210f; }
  .btn.ghost { background:#222a36; }
  .btn.danger { background:#3a2025; color:#e9909a; }
  .btn.sm { width:auto; padding:0 16px; }
  .note { font-size:.8rem; margin-top:10px; min-height:1.1em; }
  .note.ok { color:#1db954; }
  .note.err { color:#e05260; }
  .heart { position:absolute; top:14px; left:14px; width:38px; height:38px; font-size:1.1rem;
           background:#222a36; line-height:1; color:#9aa3b2; }
  .heart.on { color:#ff5a73; }
  .hr { border:0; border-top:1px solid #2a3140; margin:18px 0 2px; }
  .sec { font-size:1rem; font-weight:700; margin-top:8px; }
  .field input[type=range] { padding:0; border:0; background:transparent; }
</style>
</head>
<body>
  <div class="card">
    <button class="gear" title="Settings" onclick="openSettings()">&#9881;</button>
    <button class="heart" id="fav" title="Favorite" onclick="toggleFav()">&#10084;</button>
    <img id="art" class="art" alt="album art">
    <div id="ti" class="ti">--</div>
    <div id="ar" class="ar"></div>
    <div id="al" class="al"></div>
    <div id="nx" class="nx"></div>
    <div id="bar" class="bar" title="Click or drag to seek"><div id="fill" class="fill"></div></div>
    <div class="times"><span id="cur">0:00</span><span id="dur">0:00</span></div>
    <div class="ctrls">
      <button title="Previous" onclick="cmd('prev')">&#9198;</button>
      <button id="pp" class="play" title="Play/Pause" onclick="cmd('playpause')">&#9208;</button>
      <button title="Next" onclick="cmd('next')">&#9197;</button>
    </div>
    <div class="vol">
      <button class="vbtn" title="Volume down" onclick="cmd('voldn')">&#128264;</button>
      <div class="vbar"><div id="vfill" class="vfill"></div></div>
      <button class="vbtn" title="Volume up" onclick="cmd('volup')">&#128266;</button>
      <span id="vpct" class="vpct">--</span>
    </div>
    <div class="xtra">
      <button class="vbtn" id="shBtn" title="Shuffle" onclick="cmd('shuffle')">&#128256;</button>
      <button class="vbtn" id="rpBtn" title="Repeat" onclick="cmd('repeat')">&#128257;</button>
      <select id="slSel" class="slsel" title="Sleep timer" onchange="setSleep(this.value)">
        <option value="0">No sleep timer</option>
        <option value="15">Sleep in 15 min</option>
        <option value="30">Sleep in 30 min</option>
        <option value="45">Sleep in 45 min</option>
        <option value="60">Sleep in 60 min</option>
        <option value="90">Sleep in 90 min</option>
      </select>
      <span id="slLeft" class="vpct"></span>
    </div>
    <div id="dot" class="dot no">connecting...</div>
  </div>

  <div id="settings" class="modal hidden">
    <div class="sheet">
      <div class="sheet-h"><span>Settings</span>
        <button class="x" title="Close" onclick="closeSettings()">&times;</button></div>
      <div id="wstat" class="stat">Loading status&hellip;</div>
      <div class="field">
        <label>Available networks</label>
        <div class="row">
          <select id="ssidSel" onchange="pickSsid()"><option value="">Scanning&hellip;</option></select>
          <button class="btn ghost sm" id="scanBtn" onclick="scan()">Rescan</button>
        </div>
      </div>
      <div class="field">
        <label>Network name (SSID)</label>
        <input id="ssidIn" placeholder="Pick above or type a hidden SSID" autocomplete="off">
      </div>
      <div class="field">
        <label>Password</label>
        <input id="passIn" type="password" placeholder="Leave blank for an open network" autocomplete="off">
      </div>
      <div id="wmsg" class="note"></div>
      <div class="field"><button class="btn primary" onclick="saveWifi()">Save &amp; reconnect</button></div>
      <div class="field"><button class="btn danger" onclick="forgetWifi()">Forget Wi-Fi &amp; open setup AP</button></div>

      <hr class="hr">
      <div class="sec">Display</div>
      <div class="field">
        <label>Backlight</label>
        <button class="btn ghost" id="blBtn" onclick="toggleBacklight()">&mdash;</button>
      </div>
      <div class="field">
        <label>Brightness <span id="brVal"></span></label>
        <input type="range" id="brRange" min="10" max="100" step="10"
               oninput="document.getElementById('brVal').textContent=this.value+'%'"
               onchange="setBright(this.value)">
      </div>
      <div class="field">
        <label>Screen mode</label>
        <select id="modeSel" onchange="setMode(this.value)">
          <option value="dancing">Dancing bars</option>
          <option value="nowplay">Now playing</option>
        </select>
      </div>

      <hr class="hr">
      <div class="sec">Firmware</div>
      <div class="field">
        <label>Update from .bin <span id="fwCur"></span></label>
        <input type="file" id="fwFile" accept=".bin">
      </div>
      <div class="field"><button class="btn ghost" id="fwBtn" onclick="updateFw()">Upload &amp; flash</button></div>
      <div id="fwMsg" class="note"></div>
    </div>
  </div>
<script>
// --- Live state, interpolated locally so the bar ticks between pushes ---
let st = { du:0, po:0, pl:false, at:0 };
let dragging = false, dragMs = 0;   // true while scrubbing the progress bar

function fmt(ms){ ms=Math.max(0,ms|0); let s=(ms/1000)|0; return ((s/60)|0)+':'+('0'+(s%60)).slice(-2); }

function apply(m){
  if (dragging) return;   // don't let a snapshot fight an in-progress scrub
  document.getElementById('ti').textContent = m.ti || '(no title)';
  document.getElementById('ar').textContent = m.ar || '';
  document.getElementById('al').textContent = m.al || '';
  const art = document.getElementById('art');
  if (m.th) { art.src = m.th; } else { art.removeAttribute('src'); }     // browser fetches from the net
  document.getElementById('pp').innerHTML = m.pl ? '&#9208;' : '&#9205;';
  if (m.fa !== undefined) document.getElementById('fav').classList.toggle('on', !!m.fa);
  if (m.vo !== undefined && m.vo !== null) {
    const vo = Math.max(0, Math.min(100, +m.vo||0));   // app volume, kept in sync
    document.getElementById('vfill').style.width = vo + '%';
    document.getElementById('vpct').textContent = vo + '%';
  }
  if (m.sh !== undefined) document.getElementById('shBtn').classList.toggle('on', !!m.sh);
  if (m.rp !== undefined) {                              // 0 off, 1 one, 2 all
    const rp = +m.rp||0, b = document.getElementById('rpBtn');
    b.classList.toggle('on', rp !== 0);
    b.innerHTML = rp === 1 ? '&#128258;' : '&#128257;';  // 🔂 repeat-one vs 🔁 repeat
  }
  if (m.nx !== undefined) document.getElementById('nx').textContent = m.nx ? ('Next: ' + m.nx) : '';
  st = { du:+m.du||0, po:+m.po||0, pl:!!m.pl, at:performance.now(),
         sl:+m.sl||0, slAt:performance.now() };             // sleep secs left + baseline
  render();
}

function render(){
  let pos = st.po + (st.pl ? (performance.now()-st.at) : 0);
  if (st.du>0 && pos>st.du) pos = st.du;
  document.getElementById('fill').style.width = (st.du>0 ? (100*pos/st.du) : 0)+'%';
  document.getElementById('cur').textContent = fmt(pos);
  document.getElementById('dur').textContent = st.du>0 ? fmt(st.du) : '--:--';
  // Sleep-timer countdown, ticked locally between snapshots.
  const sl = st.sl ? Math.max(0, st.sl - ((performance.now()-st.slAt)/1000|0)) : 0;
  document.getElementById('slLeft').textContent = sl>0 ? fmt(sl*1000) : '';
}
setInterval(render, 250);   // advance the bar without any network traffic

// --- WebSocket to the ESP (auto-reconnect) ---
let ws;
function connect(){
  ws = new WebSocket('ws://' + location.host + '/ui');
  const dot = document.getElementById('dot');
  ws.onopen    = () => { dot.className='dot ok'; dot.textContent='connected'; };
  ws.onclose   = () => { dot.className='dot no'; dot.textContent='reconnecting...'; setTimeout(connect,1500); };
  ws.onmessage = (e) => { try { apply(JSON.parse(e.data)); } catch(_){} };
}
function cmd(a){ if (ws && ws.readyState===1) ws.send(JSON.stringify({a:a})); }
function toggleFav(){ document.getElementById('fav').classList.toggle('on'); cmd('fav'); }  // app echoes the truth back
function setSleep(m){ if (ws && ws.readyState===1) ws.send(JSON.stringify({a:'sleep', m:+m})); }  // 0 = cancel
connect();

// --- Scrub the progress bar to seek (sends {a:'seek',po:ms} to the app) ---
const bar = document.getElementById('bar');
function seekFrac(e){ const r=bar.getBoundingClientRect(); return Math.max(0,Math.min(1,(e.clientX-r.left)/r.width)); }
function seekPreview(e){ if(!(st.du>0))return; dragMs=Math.round(seekFrac(e)*st.du); st.po=dragMs; st.at=performance.now(); render(); }
function seekCommit(){ if(st.du>0 && ws && ws.readyState===1) ws.send(JSON.stringify({a:'seek', po:dragMs})); }
bar.addEventListener('pointerdown',  e=>{ if(!(st.du>0))return; dragging=true; bar.setPointerCapture(e.pointerId); seekPreview(e); });
bar.addEventListener('pointermove',  e=>{ if(dragging) seekPreview(e); });
bar.addEventListener('pointerup',    e=>{ if(dragging){ seekPreview(e); dragging=false; seekCommit(); } });
bar.addEventListener('pointercancel',()=>{ dragging=false; });

// --- Settings sheet: Wi-Fi status, scan and credential changes ---
const $ = id => document.getElementById(id);
function esc(s){ return (s==null?'':String(s)).replace(/[&<>"]/g,
  c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c])); }
function note(m, ok){ const n=$('wmsg'); n.textContent=m; n.className='note '+(ok?'ok':'err'); }

function openSettings(){ $('settings').classList.remove('hidden'); note('',true); loadStatus(); loadDisplay(); scan(); }
function closeSettings(){ $('settings').classList.add('hidden'); }
function pickSsid(){ const v=$('ssidSel').value; if(v){ $('ssidIn').value=v; $('passIn').focus(); } }

function loadStatus(){
  fetch('/api/wifi/status').then(r=>r.json()).then(s=>{
    $('wstat').innerHTML = (s.connected
        ? 'Connected to <b>'+esc(s.ssid)+'</b><br>IP <b>'+esc(s.ip)+'</b> &middot; '+(s.rssi|0)+' dBm'
        : '<b>Not connected</b>')
      + '<br>Reach me at <b>'+esc(s.host)+'.local</b>';
    if (s.fw) $('fwCur').textContent = '(current v'+esc(s.fw)+')';
  }).catch(()=>{ $('wstat').textContent='Status unavailable.'; });
}

let scanTimer=null;
function scan(){
  clearTimeout(scanTimer);
  const btn=$('scanBtn'); btn.disabled=true; btn.textContent='…';
  const poll=()=>fetch('/api/wifi/scan').then(r=>r.json()).then(d=>{
    if(d.status==='done'){
      const sel=$('ssidSel'), nets=d.nets||[];
      sel.innerHTML='<option value="">'+(nets.length?'Choose a network…':'No networks found')+'</option>';
      nets.forEach(n=>{
        const o=document.createElement('option');
        o.value=n.ssid;
        o.textContent=(n.lock?'🔒 ':'  ')+n.ssid+'  ('+(n.rssi|0)+' dBm)';
        sel.appendChild(o);
      });
      btn.disabled=false; btn.textContent='Rescan';
    } else { scanTimer=setTimeout(poll, 1200); }   // still scanning -> poll again
  }).catch(()=>{ btn.disabled=false; btn.textContent='Rescan'; });
  poll();
}

function saveWifi(){
  const ssid=$('ssidIn').value.trim();
  if(!ssid){ note('Enter or pick a network name first.', false); return; }
  const body=new URLSearchParams({ssid:ssid, pass:$('passIn').value});
  note('Saving…', true);
  fetch('/api/wifi/save',{method:'POST',
        headers:{'Content-Type':'application/x-www-form-urlencoded'}, body})
    .then(r=>r.json()).then(d=>{
      if(d.ok) note('Saved. Rebooting — reconnect to "'+esc(ssid)+'" and reopen this page.', true);
      else note(d.err||'Save failed.', false);
    }).catch(()=>note('Device is rebooting to apply the new network…', true));
}

function forgetWifi(){
  if(!confirm('Forget Wi-Fi and reboot into the "Metrolist-Display" setup AP?')) return;
  note('Rebooting into setup AP "Metrolist-Display"…', true);
  fetch('/api/wifi/forget',{method:'POST'}).catch(()=>{});
}

// --- Display section: backlight / brightness / screen mode (applied on the LCD) ---
function applyDisplay(d){
  if(!d) return;
  if('backlight' in d){
    const on=!!d.backlight, b=$('blBtn');
    b.textContent = on?'On':'Off';
    b.classList.toggle('primary', on);
    b.classList.toggle('ghost', !on);
  }
  if('bright' in d){ $('brRange').value=d.bright; $('brVal').textContent=d.bright+'%'; }
  if('dancing' in d){ $('modeSel').value = d.dancing?'dancing':'nowplay'; }
}
function loadDisplay(){ fetch('/api/display/status').then(r=>r.json()).then(applyDisplay).catch(()=>{}); }
function sendDisplay(key, val){
  const body=new URLSearchParams({key:key, val:val});
  fetch('/api/display',{method:'POST',
        headers:{'Content-Type':'application/x-www-form-urlencoded'}, body})
    .then(r=>r.json()).then(applyDisplay).catch(()=>{});
}
function toggleBacklight(){ sendDisplay('backlight', $('blBtn').textContent==='Off'?'1':'0'); }
function setBright(v){ sendDisplay('bright', v); }
function setMode(v){ sendDisplay('mode', v); }

// --- Firmware OTA: upload a .bin, flash it, reboot into the new image ---
function fwNote(m, ok){ const n=$('fwMsg'); n.textContent=m; n.className='note '+(ok?'ok':'err'); }
function updateFw(){
  const f = $('fwFile').files[0];
  if(!f){ fwNote('Choose a firmware .bin file first.', false); return; }
  const fd = new FormData(); fd.append('firmware', f, f.name);
  const xhr = new XMLHttpRequest();
  xhr.open('POST', '/api/update');
  $('fwBtn').disabled = true;
  xhr.upload.onprogress = e => { if(e.lengthComputable) fwNote('Uploading '+Math.round(100*e.loaded/e.total)+'%…', true); };
  xhr.onload = () => {
    let ok=false; try { ok = JSON.parse(xhr.responseText).ok; } catch(_){}
    if(ok){ fwNote('Flashed — rebooting into the new firmware. Reopen this page in ~15 s.', true); }
    else  { fwNote('Update failed (bad image?). Device unchanged.', false); $('fwBtn').disabled=false; }
  };
  xhr.onerror = () => { fwNote('Upload error / connection lost.', false); $('fwBtn').disabled=false; };
  xhr.send(fd);
}
</script>
</body>
</html>)HTML";

#endif  // WEB_PORTAL_H

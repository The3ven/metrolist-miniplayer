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
  .card { width:min(92vw,420px); background:#161a22; border-radius:20px; padding:22px;
          box-shadow:0 20px 60px rgba(0,0,0,.5); }
  .art { width:100%; aspect-ratio:1; border-radius:14px; object-fit:cover; background:#222a36;
         display:block; }
  .ti { font-size:1.35rem; font-weight:700; margin:16px 0 2px; line-height:1.2;
        overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
  .ar { color:#9aa3b2; margin:0 0 2px; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
  .al { color:#5f6877; font-size:.85rem; margin:0; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
  .bar { height:6px; background:#2a3140; border-radius:3px; margin:16px 0 6px; overflow:hidden; }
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
</style>
</head>
<body>
  <div class="card">
    <img id="art" class="art" alt="album art">
    <div id="ti" class="ti">--</div>
    <div id="ar" class="ar"></div>
    <div id="al" class="al"></div>
    <div class="bar"><div id="fill" class="fill"></div></div>
    <div class="times"><span id="cur">0:00</span><span id="dur">0:00</span></div>
    <div class="ctrls">
      <button title="Previous" onclick="cmd('prev')">&#9198;</button>
      <button id="pp" class="play" title="Play/Pause" onclick="cmd('playpause')">&#9208;</button>
      <button title="Next" onclick="cmd('next')">&#9197;</button>
    </div>
    <div id="dot" class="dot no">connecting...</div>
  </div>
<script>
// --- Live state, interpolated locally so the bar ticks between pushes ---
let st = { du:0, po:0, pl:false, at:0 };

function fmt(ms){ ms=Math.max(0,ms|0); let s=(ms/1000)|0; return ((s/60)|0)+':'+('0'+(s%60)).slice(-2); }

function apply(m){
  document.getElementById('ti').textContent = m.ti || '(no title)';
  document.getElementById('ar').textContent = m.ar || '';
  document.getElementById('al').textContent = m.al || '';
  const art = document.getElementById('art');
  if (m.th) { art.src = m.th; } else { art.removeAttribute('src'); }     // browser fetches from the net
  document.getElementById('pp').innerHTML = m.pl ? '&#9208;' : '&#9205;';
  st = { du:+m.du||0, po:+m.po||0, pl:!!m.pl, at:performance.now() };
  render();
}

function render(){
  let pos = st.po + (st.pl ? (performance.now()-st.at) : 0);
  if (st.du>0 && pos>st.du) pos = st.du;
  document.getElementById('fill').style.width = (st.du>0 ? (100*pos/st.du) : 0)+'%';
  document.getElementById('cur').textContent = fmt(pos);
  document.getElementById('dur').textContent = st.du>0 ? fmt(st.du) : '--:--';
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
connect();
</script>
</body>
</html>
)HTML";

#endif  // WEB_PORTAL_H

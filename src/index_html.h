#pragma once
static const char INDEX_HTML[] = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SteadyCam</title>
<style>
:root{--bg:#111;--fg:#ddd;--mut:#888;--acc:#4ea1ff;--card:#1c1c1c;--bad:#ff6b6b;--ok:#5fd38d}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);font:14px system-ui,sans-serif}
main{display:flex;flex-wrap:wrap;gap:16px;padding:16px}
#view{flex:1 1 640px;min-width:0}canvas{width:100%;background:#000;display:block;image-rendering:auto}
aside{flex:0 1 340px;display:flex;flex-direction:column;gap:12px}
.card{background:var(--card);border-radius:8px;padding:12px}
h1{font-size:16px;margin:0 0 8px}h2{font-size:13px;margin:0 0 8px;color:var(--mut);text-transform:uppercase;letter-spacing:.05em}
table{width:100%;border-collapse:collapse}td{padding:2px 0}td:last-child{text-align:right;font-variant-numeric:tabular-nums}
label{display:flex;justify-content:space-between;align-items:center;gap:8px;margin:4px 0}
input,select,button{background:#2a2a2a;color:var(--fg);border:1px solid #333;border-radius:4px;padding:4px 6px;font:inherit}
input[type=number]{width:90px}button{cursor:pointer}button.p{background:var(--acc);border-color:var(--acc);color:#000}
.sl{width:100%;margin:0 0 6px;padding:0;accent-color:var(--acc)}
.chips button{margin:2px;padding:2px 6px}.mut{color:var(--mut);font-size:12px}.ok{color:var(--ok)}.bad{color:var(--bad)}
</style></head><body><main>
<div id="view"><canvas id="c" width="480" height="320"></canvas>
<p class="mut">Played back by capture timestamp through a buffer, so Wi-Fi jitter is smoothed out.
Raw stream: <a id="raw" style="color:var(--acc)">:81/stream</a> · <a href="/capture" style="color:var(--acc)">Snapshot</a></p></div>
<aside>
<div class="card"><h1>SteadyCam</h1><table>
<tr><td>Frame rate (target / actual)</td><td id="s_fps">–</td></tr>
<tr><td>Sensor rate</td><td id="s_sensor">–</td></tr>
<tr><td>Capture interval Ø ± σ</td><td id="s_cap">–</td></tr>
<tr><td>Display interval Ø ± σ</td><td id="s_disp">–</td></tr>
<tr><td>Network jitter σ</td><td id="s_net">–</td></tr>
<tr><td>Buffer</td><td id="s_buf">–</td></tr>
<tr><td>Lost / late frames</td><td id="s_drop">–</td></tr>
<tr><td>Frame size</td><td id="s_size">–</td></tr>
<tr><td>Exposure (actual)</td><td id="s_exp">–</td></tr>
<tr><td>ISO (actual)</td><td id="s_iso">–</td></tr>
<tr><td>Temperature</td><td id="s_temp">–</td></tr>
</table></div>
<div class="card"><h2>Timing</h2>
<label>Target fps <span><input id="fps" type="number" step="0.1" min="0.5" max="240"> <button onclick="setv('fps',fps.value)">Set</button></span></label>
<div class="mut">Exactly steady are integer divisors of the sensor rate:</div><div class="chips" id="chips"></div>
<div class="mut">XCLK 24 MHz → sensor 30 fps (HVGA). Values marked ⚠ disrupted Wi-Fi badly in testing; above 24 MHz the sensor is overclocked beyond its spec.</div>
<label>XCLK selection <select id="xclk_auto" onchange="setv('xclk_auto',this.value)"><option value="0">manual</option><option value="1">automatic</option><option value="2">automatic incl. overclocking</option></select></label>
<div class="mut">Automatic: picks a clock that was Wi-Fi-clean in testing and divides exactly into the target fps (otherwise 24 MHz).</div>
<label>High-speed (sensor clock ×2) <input id="hs" type="checkbox" onchange="setv('hs',+this.checked)"></label>
<div class="mut" id="hs_hint">Doubles the sensor rate (QVGA/CIF up to 84 fps at 16.8 MHz). XCLK is capped at 17.6 MHz, above that the image gets striped. Above ~60 fps use JPEG quality 25–30, otherwise Wi-Fi cannot keep up.</div>
<label>Fast pixel clock <input id="pclkfast" type="checkbox" onchange="setv('pclkfast',+this.checked)"></label>
<div class="mut" id="pclk_now">Sends each JPEG over the camera cable in a shorter burst, which disturbs Wi-Fi less: SVGA q4 reaches 29 instead of 23 fps.</div>
<label>Sensor clock XCLK (MHz) <select id="xclk" onchange="setv('xclk',this.value)"></select></label>
<div class="mut" id="xclk_now"></div>
<label>Buffer (ms) <span><input id="delay" type="number" min="20" max="2000" step="10"> <input id="auto" type="checkbox" checked title="automatic">auto</span></label>
</div>
<div class="card"><h2>Image</h2>
<label>Resolution <select id="framesize" onchange="setv('framesize',this.value)"></select></label>
<label>JPEG quality (4–63) <input id="quality" type="number" min="4" max="63" onchange="setv('quality',this.value)"></label>
<label>Effect <select id="effect" onchange="setv('effect',this.value)"><option value="0">none</option><option value="2">grayscale</option></select></label>
<label>Night mode (lowers fps!) <input id="aec2" type="checkbox" onchange="setv('aec2',+this.checked)"></label>
<label>Exposure time <b id="exp_lbl">–</b></label>
<input id="exp_sl" class="sl" type="range" min="0" max="1" step="1" value="0" oninput="expShow()" onchange="expSet()">
<label>… exact (µs, 0 = auto) <input id="exp_us" type="number" min="0" max="1000000" step="1" onchange="setv('exp_us',this.value)"></label>
<div class="mut" id="exp_hint"></div>
<label>ISO <b id="iso_lbl">–</b></label>
<input id="iso_sl" class="sl" type="range" min="0" max="16" step="1" value="0" oninput="isoShow()" onchange="setv('iso',ISO[this.value])">
<div class="mut">ISO is derived from the sensor gain: ISO 100 = gain 1×, ISO 3200 = 32× (OV2640 maximum). Far left = auto.</div>
<label>V-Flip <input id="vflip" type="checkbox" onchange="setv('vflip',+this.checked)"></label>
<label>H-mirror <input id="hmirror" type="checkbox" onchange="setv('hmirror',+this.checked)"></label>
<label>LED (%) <input id="lamp" type="number" min="0" max="100" onchange="setv('lamp',this.value)"></label>
<p><button class="p" onclick="fetch('/save').then(()=>flash('saved'))">Save settings</button> <span id="msg" class="mut"></span></p>
</div>
<div class="card"><h2>Wi-Fi</h2>
<label>Network name <input id="ap_ssid" maxlength="32" style="width:160px"></label>
<label>Password <input id="ap_pass" type="password" maxlength="63" placeholder="unchanged" style="width:160px"></label>
<label>Channel <select id="ap_ch"><option value="0">automatic</option></select></label>
<p><button onclick="saveWifi()">Save and restart</button> <span id="wmsg" class="mut"></span></p>
<div class="mut">Then connect to the new network. Rescue: power the camera on 3 times in a row, switching it off again within 10 s each time, to restore the factory name and password.</div>
</div></aside></main>
<script>
const $=id=>document.getElementById(id);
const STREAM=`http://${location.hostname}:81/stream`;$('raw').href=STREAM;
const XBAD=[10,16,20];for(let m=6;m<=32;m++)$('xclk').add(new Option(m+(XBAD.includes(m)?' ⚠ disrupts Wi-Fi':'')+(m>24?' (overclocked)':''),m));
const cv=$('c'),ctx=cv.getContext('2d');
let delay=150;$('delay').value=delay;$('delay').onchange=e=>{delay=+e.target.value;$('auto').checked=false};
function flash(t){$('msg').textContent=t;setTimeout(()=>$('msg').textContent='',2000)}
async function setv(k,v){const r=await fetch(`/control?var=${k}&val=${v}`);flash(r.ok?'ok':'error');setTimeout(poll,300)}

// ---------- statistics helpers ----------
const ring=(n)=>({a:[],n,push(v){this.a.push(v);if(this.a.length>this.n)this.a.shift()},
  ms(){const a=this.a;if(a.length<2)return null;const m=a.reduce((s,x)=>s+x,0)/a.length;
  return [m,Math.sqrt(a.reduce((s,x)=>s+(x-m)**2,0)/a.length)]}});
const capInt=ring(120),dispInt=ring(120),netOff=ring(120);
let offs=[],queue=[],lastSeq=0,lastTs=0,lost=0,late=0,lateRecent=0,lastLateT=0,lastDisp=0,bytes=0;

// ---------- receive: parse multipart stream ----------
const enc=new TextEncoder(),SEP=enc.encode('\r\n\r\n');
function find(buf,len,pat,from){outer:for(let i=from;i<=len-pat.length;i++){for(let j=0;j<pat.length;j++)if(buf[i+j]!==pat[j])continue outer;return i}return -1}
async function receive(){
  for(;;){
    try{
      const r=await fetch(STREAM,{cache:'no-store'});if(!r.ok)throw 0;
      const rd=r.body.getReader();let buf=new Uint8Array(1<<19),len=0,need=-1,hdr=null;
      for(;;){
        const {value,done}=await rd.read();if(done)break;
        if(len+value.length>buf.length){const nb=new Uint8Array(Math.max(buf.length*2,len+value.length));nb.set(buf.subarray(0,len));buf=nb}
        buf.set(value,len);len+=value.length;
        let pos=0;
        for(;;){
          if(need<0){const e=find(buf,len,SEP,pos);if(e<0)break;
            const t=new TextDecoder().decode(buf.subarray(pos,e));
            hdr={len:+(t.match(/Content-Length: (\d+)/i)||[])[1],seq:+(t.match(/X-Seq: (\d+)/i)||[])[1],ts:+(t.match(/X-Timestamp: (\d+)/i)||[])[1]/1000};
            pos=e+4;need=hdr.len;}
          if(len-pos<need)break;
          onFrame(hdr,buf.slice(pos,pos+need));pos+=need;need=-1;
        }
        buf.copyWithin(0,pos,len);len-=pos;
      }
    }catch(e){}
    await new Promise(r=>setTimeout(r,500));
  }
}
function onFrame(h,jpg){
  const now=performance.now();bytes=jpg.length;
  if(lastSeq&&h.seq>lastSeq+1)lost+=h.seq-lastSeq-1;
  if(lastTs)capInt.push(h.ts-lastTs);
  lastSeq=h.seq;lastTs=h.ts;
  const off=now-h.ts;netOff.push(off);
  offs.push([now,off]);while(offs.length&&now-offs[0][0]>5000)offs.shift();
  const base=Math.min(...offs.map(o=>o[1]));   // least-delayed frame = clock offset
  const playAt=h.ts+base+delay;
  createImageBitmap(new Blob([jpg],{type:'image/jpeg'})).then(bmp=>{
    if(performance.now()>playAt+5){late++;lateRecent++;lastLateT=performance.now()}
    queue.push({playAt,bmp,seq:h.seq});
  }).catch(()=>{});
}

// ---------- playout: show the newest frame whose time has come ----------
function render(){
  const now=performance.now();let show=null;
  while(queue.length&&queue[0].playAt<=now){if(show)show.bmp.close();show=queue.shift()}
  if(show){
    if(cv.width!==show.bmp.width||cv.height!==show.bmp.height){cv.width=show.bmp.width;cv.height=show.bmp.height}
    ctx.drawImage(show.bmp,0,0);show.bmp.close();
    if(lastDisp)dispInt.push(now-lastDisp);lastDisp=now;
  }
  requestAnimationFrame(render);
}
// adaptive buffer: grow on late frames, shrink slowly when calm
setInterval(()=>{if(!$('auto').checked)return;
  if(lateRecent>0){delay=Math.min(1000,delay+20);lateRecent=0}
  else if(performance.now()-lastLateT>10000)delay=Math.max(40,delay-5);
  $('delay').value=delay},1000);

const f=(x,d=1)=>x==null?'–':x.toFixed(d);
// photographic exposure stops (seconds) and 1/3-stop ISO series; index 0 of the sliders = auto
const EXP=[1,1/2,1/4,1/8,1/15,1/20,1/25,1/30,1/40,1/50,1/60,1/80,1/100,1/125,1/160,1/200,1/250,1/320,1/400,1/500,
  1/640,1/800,1/1000,1/1250,1/1600,1/2000,1/2500,1/3200,1/4000,1/5000,1/6400,1/8000,1/10000,1/12800,1/16000,1/20000];
const ISO=[0,100,125,160,200,250,320,400,500,640,800,1000,1250,1600,2000,2500,3200];
let expAvail=[];
const expTxt=t=>t>=0.3?`${+t.toFixed(1)} s`:`1/${Math.round(1/t)} s`;
function expShow(cur){const i=+$('exp_sl').value,t=i?expAvail[i-1]:0;
  $('exp_lbl').textContent=cur&&(!t||Math.abs(t*1e6/cur-1)>0.03)?`${cur} µs`:(i?expTxt(t):'auto')}
function expSet(){const i=+$('exp_sl').value;setv('exp_us',i?Math.round(expAvail[i-1]*1e6):0)}
function isoShow(){const i=+$('iso_sl').value;$('iso_lbl').textContent=i?'ISO '+ISO[i]:'auto'}
setInterval(()=>{
  const c=capInt.ms(),d=dispInt.ms(),n=netOff.ms();
  $('s_cap').textContent=c?`${f(c[0])} ± ${f(c[1],2)} ms`:'–';
  $('s_disp').textContent=d?`${f(d[0])} ± ${f(d[1],2)} ms`:'–';
  $('s_net').textContent=n?`${f(n[1])} ms`:'–';
  $('s_buf').textContent=`${delay} ms (${queue.length} frames)`;
  $('s_drop').innerHTML=`<span class="${lost?'bad':'ok'}">${lost}</span> / <span class="${late?'bad':'ok'}">${late}</span>`;
  $('s_size').textContent=`${(bytes/1024).toFixed(1)} kB`;
},500);

// ---------- device status ----------
async function poll(){
  try{const s=await (await fetch('/status')).json();
    $('s_fps').textContent=`${f(s.fps,2)} / ${f(s.actual_fps,2)}`;
    $('s_sensor').textContent=`${f(s.sensor_fps,2)} fps`;
    $('s_temp').textContent=`${f(s.temp)} °C`;
    for(const k of ['fps','quality','exp_us','lamp'])if(document.activeElement!==$(k))$(k).value=k=='fps'?+s.fps.toFixed(3):s[k];
    const fsel=$('framesize');if(s.framesizes&&fsel.options.length!==s.framesizes.length){fsel.innerHTML='';for(const [v,n] of s.framesizes)fsel.add(new Option(n,v))}
    for(const k of ['framesize','effect','xclk','xclk_auto'])if(document.activeElement!==$(k))$(k).value=s[k];
    for(const k of ['aec2','vflip','hmirror','hs','pclkfast'])$(k).checked=!!s[k];
    $('hs_hint').className=s.hs&&s.actual_fps*s.frame_bytes>420000?'bad':'mut';
    $('xclk').disabled=s.xclk_auto>0;
    $('xclk_now').textContent=`Actual: ${(s.xclk_hz/1e6).toFixed(3)} MHz`;
    // exposure slider: photographic stops that fit between one sensor line and one frame
    expAvail=EXP.filter(t=>t*1e6<=s.exp_max_us*1.02&&t*1e6>=s.line_us*0.9);
    const es=$('exp_sl');es.max=expAvail.length;
    if(document.activeElement!==es){let i=0;
      if(s.exp_us){let best=1e9;expAvail.forEach((t,j)=>{const d=Math.abs(Math.log(t*1e6/s.exp_us));if(d<best){best=d;i=j+1}})}
      es.value=i;expShow(s.exp_us)}
    const isl=$('iso_sl');if(document.activeElement!==isl){let i=0;
      if(s.iso){let best=1e9;ISO.forEach((v,j)=>{if(!j)return;const d=Math.abs(Math.log(v/s.iso));if(d<best){best=d;i=j}})}
      isl.value=i;isoShow()}
    $('exp_hint').textContent=`possible: ${expTxt(s.line_us/1e6)} (1 line) to ${expTxt(s.exp_max_us/1e6)} (1 sensor frame at ${f(s.sensor_fps,1)} fps). Longer needs a lower sensor rate (smaller XCLK).`;
    $('s_exp').textContent=`${s.exp_live_us>=1000?(s.exp_live_us/1000).toFixed(2)+' ms':Math.round(s.exp_live_us)+' µs'} ≈ 1/${Math.round(1e6/Math.max(1,s.exp_live_us))} s${s.exp_us?'':' (auto)'}`;
    $('s_iso').textContent=`${s.iso_live}${s.iso?'':' (auto)'}`;
    if(document.activeElement!==$('ap_ssid')&&!$('ap_ssid').dataset.edit)$('ap_ssid').value=s.ap_ssid;
    if($('ap_ch').options.length<2)for(let c=1;c<=13;c++)$('ap_ch').add(new Option(c,c));
    const ch=$('chips');ch.innerHTML='';
    if(s.sensor_fps>0)for(let k=1;k<=10;k++){const v=s.sensor_fps/k;if(v<1)break;
      const b=document.createElement('button');b.textContent=v.toFixed(2);b.onclick=()=>setv('fps',v.toFixed(4));ch.appendChild(b)}
  }catch(e){}
}
$('ap_ssid').oninput=()=>$('ap_ssid').dataset.edit=1;
async function saveWifi(){
  const p=new URLSearchParams({ssid:$('ap_ssid').value,channel:$('ap_ch').value});
  if($('ap_pass').value)p.set('pass',$('ap_pass').value);
  const r=await fetch('/wifi?'+p);const t=await r.text();
  if(!r.ok){$('wmsg').textContent=t;return}
  $('wmsg').textContent=`Restarting … then connect to "${$('ap_ssid').value}"`;fetch('/reboot').catch(()=>{});
}
poll();setInterval(poll,2000);receive();requestAnimationFrame(render);
</script></body></html>)HTML";

#pragma once

// Embedded so the error page works without a network or an asset directory.
inline constexpr char OFFLINE_GAME[] = R"GAME(
<style>
body { background:#f3f6fc; color:#17243c; font:15px system-ui,sans-serif; }
.box { width:min(820px,94vw); max-width:none; padding:24px 0; }
h1 { font-size:clamp(20px,4vw,27px); margin:0; }
p { margin:6px 0; }
.url { padding:0; background:none; color:inherit; font-size:13px;
       overflow:hidden; white-space:nowrap; text-overflow:ellipsis; }
.box > p:has(a) { margin:18px 0 28px; }
a { display:inline-block; padding:9px 18px; background:#295ed8; color:white;
    text-decoration:none; border-radius:10px; font-weight:600; }
a:hover { background:#184bbd; }
.game { border:1px solid #d6e0ef; border-radius:18px; background:white;
        box-shadow:0 6px 24px #17243c0d; overflow:hidden; }
.game header,.controls { display:flex; flex-wrap:wrap; gap:12px; align-items:center;
                        padding:13px 18px; font:600 13px monospace; }
.game strong { margin-right:auto; font-size:16px; }
.game span { font-variant-numeric:tabular-nums; }
#field { display:block; width:100%; image-rendering:pixelated; cursor:pointer; touch-action:manipulation; }
#field:focus-visible { outline:3px solid #295ed8; outline-offset:-3px; }
.controls { font:14px system-ui,sans-serif; justify-content:space-between; }
button { border:0; background:#e9f0ff; color:#1e50ad; font:600 14px system-ui,sans-serif;
         cursor:pointer; padding:8px 14px; border-radius:9px; }
button:hover { background:#d3e2ff; }
body.dark { background:#111827; color:#e6efff; }
.dark p { color:#b6c6df; }
.dark .game { background:#1b2537; border-color:#34425b; }
</style>
<section class="game" aria-label="Kite Drift">
<header><strong>Kite Drift</strong><span id="score">Score 00</span><span id="best">Best 00</span></header>
<canvas id="field" width="400" height="180" tabindex="0" role="button"
 aria-label="Fly the kite through the gaps" aria-describedby="hint"></canvas>
<div class="controls"><div id="hint" role="status">Space, ↑ or tap to lift the kite through the gaps.</div>
<button id="play">Play</button></div>
</section>
<script>
(() => {
  const canvas = document.getElementById('field');
  const ctx = canvas.getContext('2d');
  const button = document.getElementById('play');
  const hint = document.getElementById('hint');
  const scoreText = document.getElementById('score');
  const bestText = document.getElementById('best');
  const night = document.body.classList.contains('dark');
  const sky = ctx.createLinearGradient(0,0,0,180);
  sky.addColorStop(0, night ? '#222959' : '#8cd7f7');
  sky.addColorStop(.8, night ? '#ad789b' : '#fff1cb');
  const x = 82;
  let y, speed, distance, gates, score, lastTime, animation;
  let best = 0;
  let state = 'ready';

  function reset() {
    y = 88;
    speed = distance = score = 0;
    gates = [{left:247, center:85, gap:78}, {left:386, center:110, gap:78}];
    scoreText.textContent = 'Score 00';
  }

  function rect(color, left, top, width, height) {
    ctx.fillStyle = color;
    ctx.fillRect(Math.round(left), Math.round(top), width, height);
  }

  function landscape() {
    ctx.fillStyle = sky;
    ctx.fillRect(0,0,400,180);
    for (let i=-16; i<=16; i++) {
      const w = Math.round(Math.sqrt(256-i*i));
      rect(night ? '#fff1db' : '#ffebad', 318-w, 44+i, 2*w, 1);
    }
    for (let i=0; i<6; i++) {
      const left = (i*89-distance*.13%534+534)%534-58;
      const top = 21+(i*37)%77;
      const cloud = night ? '#8276aa' : '#fffaf0';
      rect(cloud,left,top,46,3);
      rect(cloud,left+6,top-4,31,5);
      rect(cloud,left+12,top-8,15,5);
    }
    for (let layer=0; layer<3; layer++) {
      const color = (night ? ['#685b91','#444976','#293756'] : ['#a7c7d7','#72a8bd','#427e91'])[layer];
      for (let i=0; i<400; i+=2) {
        const t = i+distance*(.08+layer*.12);
        const ridge = 126+layer*18+13*Math.sin(t*.046+layer)+6*Math.sin(t*.11);
        rect(color,i,ridge,2,60);
      }
    }
  }

  function cliff(left, edge, direction) {
    const top = direction === 1 ? edge : edge-180;
    rect('#213855',left,top,26,180);
    rect('#436182',left+2,top,18,180);
    rect('#5c82a0',left+2,top,5,180);
    for (let i=10; i<180; i+=18) {
      rect('#324e70',left+9,edge+direction*i,12,3);
      rect('#324e70',left+2,edge+direction*(i+7),6,2);
    }
    const cap = direction === 1 ? edge : edge-7;
    rect('#213855',left-2,cap,30,7);
    rect('#37aa91',left,cap+1,26,5);
    rect('#91e4ae',left,cap+1,24,2);
  }

  function draw() {
    landscape();
    for (const gate of gates) {
      cliff(gate.left, gate.center-gate.gap/2, -1);
      cliff(gate.left, gate.center+gate.gap/2, 1);
    }
    ctx.save();
    ctx.translate(x,Math.round(y));
    ctx.rotate(Math.max(-.35,Math.min(.45,speed/360)));
    for (let i=0; i<32; i++) {
      const drop = 9+Math.sin(i*.22-distance*.09)*i*.16;
      rect('#704052',-i,drop,2,1);
      if (i%10===7) rect('#e85245',-i-1,drop-1,4,3);
    }
    for (let i=-9; i<=10; i++) {
      const w = Math.round(i<0 ? 8*(1+i/9) : 8*(1-i/10));
      rect('#632c45',-w-1,i,2*w+3,1);
      rect(i<0 ? '#ff684d' : '#d72f47',-w,i,w,1);
      rect(i<0 ? '#fff9db' : '#ffb444',0,i,w,1);
    }
    ctx.restore();
  }

  function finish() {
    state = 'over';
    hint.textContent = 'Flight over · ' + score + (score===1 ? ' gap cleared' : ' gaps cleared');
    button.textContent = 'Play again';
  }

  function frame(now) {
    const dt = Math.max(0,Math.min((now-lastTime)/1000,.033));
    lastTime = now;
    speed += 355*dt;
    y += speed*dt;
    const step = (82+Math.min(score*2,48))*dt;
    distance += step;
    if (y<9 || y>170) finish();
    for (const gate of gates) {
      gate.left -= step;
      if (gate.left < x+10 && gate.left+28 > x-8 &&
          Math.abs(y-gate.center)+9 > gate.gap/2) finish();
      if (state==='flying' && !gate.passed && gate.left+28 < x-8) {
        gate.passed = true;
        best = Math.max(best,++score);
        scoreText.textContent = 'Score '+String(score).padStart(2,'0');
        bestText.textContent = 'Best '+String(best).padStart(2,'0');
      }
    }
    if (gates[0].left < -30) {
      gates.shift();
      const previous = gates[gates.length-1];
      const center = Math.max(50,Math.min(130,previous.center+Math.round(Math.random()*90-45)));
      gates.push({left:previous.left+139, center, gap:78-2*Math.min(score,12)});
    }
    draw();
    if (state==='flying') animation = requestAnimationFrame(frame);
  }

  function lift() {
    if (state==='over') reset();
    if (state!=='flying') {
      state = 'flying';
      button.textContent = 'Pause';
      hint.textContent = 'Space, ↑ or tap to lift · P to pause';
      lastTime = performance.now();
      animation = requestAnimationFrame(frame);
    }
    speed = -117;
  }

  function pause() {
    if (state!=='flying') return;
    cancelAnimationFrame(animation);
    state = 'paused';
    hint.textContent = 'Paused · Tap or press Space to fly';
    button.textContent = 'Resume';
  }

  canvas.onclick = () => { canvas.focus(); lift(); };
  button.onclick = () => {
    canvas.focus();
    if (state==='flying') pause();
    else lift();
  };
  document.addEventListener('keydown', event => {
    if (event.ctrlKey || event.altKey || event.metaKey || event.target.closest('a,button')) return;
    if (event.code==='Space' || event.key==='ArrowUp' || (event.key==='Enter' && event.target===canvas)) {
      event.preventDefault();
      if (!event.repeat) lift();
    } else if (event.code==='KeyP' && !event.repeat) {
      if (state==='paused') lift();
      else pause();
    }
  });
  document.addEventListener('visibilitychange', () => { if (document.hidden) pause(); });
  window.addEventListener('blur', pause);
  reset();
  draw();
})();
</script>
)GAME";

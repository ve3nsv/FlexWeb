// Escape / Space / right-click / slow uplink on the real pages with the WebSocket faked (tests/test_ptt_keys.py).
const { chromium } = require('playwright'); const fs=require('fs'),path=require('path');
const ROOT=path.join(__dirname,'..','resources')+path.sep;
const which=process.argv[2]; const dirs = which==='web'?['web','web-shared','web-standalone']:['web-standalone','web-shared'];
const types={'.html':'text/html','.js':'text/javascript','.mjs':'text/javascript','.css':'text/css','.json':'application/json','.wasm':'application/wasm'};
let bad=0; const ok=(n,c,x)=>{ if(!c) bad++; console.log((c?'ok   ':'FAIL ')+n+(x!==undefined?'  '+JSON.stringify(x):'')); };
(async()=>{
 const b=await chromium.launch(); const p=await b.newPage({viewport:{width:1300,height:900}});
 p.on('pageerror',e=>console.log('pageerror',e.message.slice(0,150)));
 await p.addInitScript(()=>{ const W=window.WebSocket; window.WebSocket=class{constructor(){this.readyState=0;}send(){}close(){}addEventListener(){}}; });
 await p.route('http://t/**',r=>{ let u=new URL(r.request().url()).pathname; if(u==='/')u='/index.html'; for(const d of dirs){const f=path.join(ROOT,d,u.replace(/^\/web\//,'/')); if(fs.existsSync(f)&&fs.statSync(f).isFile())return r.fulfill({status:200,body:fs.readFileSync(f),contentType:types[path.extname(f)]||'application/octet-stream'});} r.fulfill({status:404,body:''}); });
 await p.goto('http://t/',{waitUntil:'load'}).catch(()=>{}); await p.waitForTimeout(1500);
 await p.evaluate(()=>{ window.__sent=[]; send=function(o){ if(o.cmd!=='hb')__sent.push(o); }; handlePTTPress=function(){return true;}; if(typeof guestView!=='undefined')guestView=false;
   document.querySelectorAll('.start-overlay,#startOverlay').forEach(e=>e.remove());
   const t=document.createElement('div'); t.id='tb'; t.style.cssText='position:fixed;left:0;top:0;z-index:999999;background:#222;padding:8px'; t.innerHTML='<input type=range id=sl><button id=bt>B</button><input id=tx>'; document.body.appendChild(t); });
 const ptt=async()=>{const s=await p.evaluate(()=>{const r=__sent.filter(o=>o.cmd==='setPTT').map(o=>o.value); __sent=[]; return r;}); return s;};
 const tx=v=>p.evaluate(v=>updateTxStatus(v),v);
 await p.focus('#sl'); await tx(true); await ptt(); await p.keyboard.press('Escape'); ok('Escape on a slider unkeys',JSON.stringify(await ptt())==='[false]');
 await p.focus('#tx'); await tx(true); await p.keyboard.press('Escape'); ok('Escape in a text box unkeys',JSON.stringify(await ptt())==='[false]');
 await tx(false); await p.keyboard.press('Escape'); ok('Escape in receive keys nothing',(await ptt()).length===0);
 await p.evaluate(()=>document.activeElement.blur());
 await p.keyboard.down('Space'); ok('Space keys',JSON.stringify(await ptt())==='[true]');
 await p.evaluate(()=>window.dispatchEvent(new Event('blur'))); await p.waitForTimeout(700); ok('window loses focus: unkeys',JSON.stringify(await ptt())==='[false]'); await p.keyboard.up('Space'); await p.waitForTimeout(500); await ptt();
 await p.focus('#sl'); await p.keyboard.press('Tab'); await p.keyboard.down('Space'); await p.keyboard.up('Space'); await p.waitForTimeout(500); ok('Space on a button reached with Tab does not key',(await ptt()).length===0, await p.evaluate(()=>document.activeElement.id));
 await p.click('#bt'); await p.keyboard.down('Space'); ok('Space after a mouse click on a button still keys',JSON.stringify(await ptt())==='[true]'); await p.keyboard.up('Space'); await p.waitForTimeout(500); await ptt();
 await p.evaluate(()=>{ const k=document.createElement('button'); k.className='ptt-btn'; k.id='kk'; k.textContent='MOX'; const bar=document.getElementById('bottomBar'); bar.appendChild(k); });
 const fire=(btn)=>p.evaluate(btn=>{ document.getElementById('kk').dispatchEvent(new PointerEvent('pointerdown',{bubbles:true,button:btn,pointerId:1})); document.dispatchEvent(new PointerEvent('pointerup',{bubbles:true,button:btn,pointerId:1})); },btn);
 await fire(2); await p.waitForTimeout(500); ok('right click on MOX does not key',(await ptt()).length===0);
 await fire(0); await p.waitForTimeout(500); ok('left click on MOX keys and unkeys',JSON.stringify(await ptt())==='[true,false]');
 if(which==='web'){
  await p.evaluate(()=>{ flexDsp={tune:1}; renderApplets=renderBottomBar=function(){}; }); await tx(true); await p.keyboard.press('Escape'); const all=await p.evaluate(()=>{const r=__sent;__sent=[];return r;}); ok('Escape ends TUNE',all.some(o=>o.cmd==='flexDsp'&&o.key==='tune'&&o.value===0)&&all.some(o=>o.cmd==='setPTT'&&!o.value));
  await tx(true); await p.evaluate(()=>{setTxOther('AMY');}); await p.keyboard.press('Escape'); ok("Escape leaves another operator's over alone",(await ptt()).length===0); await p.evaluate(()=>{setTxOther(null);}); await tx(false);
  const r=await p.evaluate(()=>{ ws={readyState:1,bufferedAmount:60000,send(){}}; const f=(a,b)=>{const u=new Uint8Array(200);u[0]=a;u[1]=b;return u.buffer;}; const x=[txUplinkOk(f(3,0)),txUplinkOk(f(3,1)),txUplinkOk(f(9,0))]; ws.bufferedAmount=0; x.push(txUplinkOk(f(3,0))); return x;}); ok('late voice dropped, modem audio kept',JSON.stringify(r)==='[false,true,false,true]',r);
  await p.evaluate(()=>{pttLatched=true; handleMessage({type:'txCut',reason:'limit',limit:600}); }); ok('time limit message drops the latch',!(await p.evaluate(()=>pttLatched)), await p.evaluate(()=>document.getElementById('guestNotice').textContent));
 }
 await b.close(); console.log(bad?bad+' FAILED':'all ok'); process.exit(bad?1:0);
})();

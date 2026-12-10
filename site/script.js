const $=(s,r=document)=>r.querySelector(s),$$=(s,r=document)=>[...r.querySelectorAll(s)];
const hex=n=>Array.from({length:n},()=>Math.floor(Math.random()*16).toString(16)).join('');

const bytes=[0x53,0x44,0x42,0x32,0x90,0xc3,0xb4,0x68,1,0,0,0,0,0,0,0,0,8,0,0,0,0x12,0,0,0,0x67,0x72,0x65,0x65,0x74,0x69,0x6e,0x67,0x68,0x65,0x6c,0x6c,0x6f,0x2c,0x20,0x6c,0x6f,0x63,0x61,0x6c,0x2d,0x66,0x69,0x72,0x73,0x74,0xa3,0xd7,0xbb,0x9f,1,0,0,0,0,0,0,0,0,6,0,0,0,1,0,0,0,0x76,0x69,0x73,0x69,0x74,0x73,0x31,0x19,0x86,0xb2,0x06,1,0,0,0,0,0,0,0,0,6,0,0,0,1,0,0,0,0x76,0x69,0x73,0x69,0x74,0x73,0x32];
const cls=i=>i<4?'hd':i<8?'crc':i<25?'r0':i<33?'k':i<51?'v':i<55?'crc':i<72?'r0':i<78?'k':i<79?'v':i<83?'crc':i<100?'r0':i<106?'k':'v';
(()=>{let h='';for(let o=0;o<bytes.length;o+=16){const row=bytes.slice(o,o+16);
 h+='<span class="off">'+String(o).padStart(7,'0')+'</span>  '+row.map((b,j)=>'<span class="'+cls(o+j)+'">'+b.toString(16).padStart(2,'0')+'</span>').join(' ')+' '.repeat((16-row.length)*3)+'  <span class="tx">'+row.map(b=>b>=32&&b<127?String.fromCharCode(b).replace('<','&lt;'):'.').join('')+'</span>\n'}
 $('#dump-pre').innerHTML=h})();

$('#tabs').onclick=e=>{const t=e.target.dataset.t;if(!t)return;$$('#tabs button').forEach(b=>b.classList.toggle('on',b.dataset.t===t));$$('.tab').forEach(p=>p.classList.toggle('on',p.dataset.t===t))};
const groups={Strings:['SET','SETEX','PSETEX','SETNX','GET','GETSET','GETDEL','GETEX*','MGET','MSET','MSETNX','APPEND','STRLEN','GETRANGE*','SETRANGE*','INCR','INCRBY','INCRBYFLOAT*','DECR','DECRBY','SETBIT*','GETBIT*','BITCOUNT*'],
Keys:['DEL','UNLINK','EXISTS','KEYS','SCAN','TYPE','RENAME','EXPIRE','PEXPIRE','EXPIREAT','PERSIST','TTL','PTTL','EXPIRETIME*','PEXPIRETIME','COPY*','RANDOMKEY*','TOUCH'],
Lists:['LPUSH','RPUSH','LPUSHX*','RPUSHX','LPOP','RPOP','LLEN','LRANGE','LINDEX','LSET*','LTRIM*','LREM*','LINSERT*','LMOVE*','RPOPLPUSH*'],
Hashes:['HSET','HGET','HMGET','HDEL','HLEN','HEXISTS','HKEYS','HVALS','HGETALL','HINCRBY','HINCRBYFLOAT*','HSETNX*','HMSET*','HSTRLEN','HSCAN*'],
Sets:['SADD','SREM','SISMEMBER','SCARD','SMEMBERS','SINTER','SUNION','SDIFF','SINTERSTORE*','SUNIONSTORE*','SDIFFSTORE*','SPOP*','SRANDMEMBER*','SMOVE*','SSCAN*'],
'Sorted sets':['ZADD','ZINCRBY','ZREM','ZSCORE','ZRANK','ZREVRANK','ZCARD','ZCOUNT','ZRANGE','ZREVRANGE','ZRANGEBYSCORE','ZREVRANGEBYSCORE','ZPOPMIN','ZPOPMAX','ZREMRANGEBYRANK*','ZREMRANGEBYSCORE*','ZMSCORE*','ZUNIONSTORE*','ZINTERSTORE*','ZSCAN*'],
Transactions:['MULTI','EXEC','DISCARD'],
Server:['PING','ECHO','AUTH','CLIENT*','SELECT*','TIME*','INFO','SLOWLOG','DBSIZE','FLUSHALL','COMPACT','BGREWRITEAOF','BACKUP','QUIT','SHUTDOWN']};
$('#cmd-grid').innerHTML=Object.entries(groups).map(([g,c])=>`<div class="cg"><h4>${g}<em>${c.length}</em></h4><div>${c.map(x=>x.endsWith('*')?`<span class="new" title="new in 2.2">${x.slice(0,-1)}</span>`:`<span>${x}</span>`).join('')}</div></div>`).join('');

/* mini engine */
const db=new Map(),exp=new Map();
const live=k=>{if(exp.has(k)&&exp.get(k)<=Date.now()){db.delete(k);exp.delete(k)}return db.has(k)};
const sorted=z=>[...z.entries()].sort((a,b)=>a[1]-b[1]||(a[0]<b[0]?-1:1));
const tok=s=>(s.match(/"[^"]*"|\S+/g)||[]).map(x=>x.replace(/^"|"$/g,''));
const WT=(k,t)=>{if(db.has(k)&&db.get(k).t!==t)throw'WRONGTYPE Operation against a key holding the wrong kind of value'};
const get=(k,t,mk)=>{live(k);WT(k,t);if(!db.has(k)&&mk)db.set(k,{t,v:mk()});return db.get(k)?.v};
const H={
PING:()=>'+PONG',ECHO:a=>a[0],DBSIZE:()=>(db.forEach((_,k)=>live(k)),db.size),
SET(a){const[k,v,...o]=a;let ex;for(let i=0;i<o.length;i++){const u=o[i].toUpperCase();if(u==='EX')ex=+o[++i]*1000;if(u==='PX')ex=+o[++i]}
 if(o.map(x=>x.toUpperCase()).includes('NX')&&live(k))return null;db.set(k,{t:'string',v});ex?exp.set(k,Date.now()+ex):exp.delete(k);return'+OK'},
GET(a){const v=get(a[0],'string');return v===undefined?null:v},
DEL(a){return a.filter(k=>{const h=live(k);db.delete(k);exp.delete(k);return h}).length},
EXISTS:a=>a.filter(live).length,
INCR(a){const o=get(a[0],'string');const n=(o===undefined?0:parseInt(o))+1;if(isNaN(n))throw'ERR value is not an integer or out of range';db.set(a[0],{t:'string',v:String(n)});return n},
APPEND(a){const o=get(a[0],'string')||'';db.set(a[0],{t:'string',v:o+a[1]});return(o+a[1]).length},
STRLEN:a=>(get(a[0],'string')||'').length,
TTL(a){if(!live(a[0]))return-2;return exp.has(a[0])?Math.ceil((exp.get(a[0])-Date.now())/1000):-1},
EXPIRE(a){if(!live(a[0]))return 0;exp.set(a[0],Date.now()+a[1]*1000);return 1},
PERSIST(a){return exp.delete(a[0])?1:0},
TYPE:a=>live(a[0])?'+'+db.get(a[0]).t:'+none',
KEYS(a){const p=a[0].split('*').map(x=>[...x].map(c=>'.+^$()|[]{}?'.includes(c)?'['+c+']':c).join('')).join('.*');const re=new RegExp('^'+p+'$');return[...db.keys()].filter(k=>live(k)&&re.test(k))},
LPUSH(a){const l=get(a[0],'list',()=>[]);a.slice(1).forEach(x=>l.unshift(x));return l.length},
RPUSH(a){const l=get(a[0],'list',()=>[]);l.push(...a.slice(1));return l.length},
LPOP(a){const l=get(a[0],'list');return l?.shift()??null},RPOP(a){const l=get(a[0],'list');return l?.pop()??null},
LLEN:a=>(get(a[0],'list')||[]).length,
LRANGE(a){const l=get(a[0],'list')||[];let s=+a[1],e=+a[2];if(s<0)s+=l.length;if(e<0)e+=l.length;return l.slice(Math.max(0,s),e+1)},
HSET(a){const h=get(a[0],'hash',()=>new Map());let n=0;for(let i=1;i+1<a.length;i+=2){if(!h.has(a[i]))n++;h.set(a[i],a[i+1])}return n},
HGET(a){return get(a[0],'hash')?.get(a[1])??null},
HGETALL(a){return[...(get(a[0],'hash')||new Map())].flat()},
HDEL(a){const h=get(a[0],'hash');return a.slice(1).filter(f=>h?.delete(f)).length},
SADD(a){const s=get(a[0],'set',()=>new Set());let n=0;a.slice(1).forEach(x=>{if(!s.has(x)){s.add(x);n++}});return n},
SMEMBERS:a=>[...(get(a[0],'set')||[])],SCARD:a=>(get(a[0],'set')||new Set()).size,
SISMEMBER:a=>get(a[0],'set')?.has(a[1])?1:0,
ZADD(a){const z=get(a[0],'zset',()=>new Map());let n=0;for(let i=1;i+1<a.length;i+=2){if(isNaN(+a[i]))throw'ERR value is not a valid float';if(!z.has(a[i+1]))n++;z.set(a[i+1],+a[i])}return n},
ZINCRBY(a){const z=get(a[0],'zset',()=>new Map());const v=(z.get(a[2])||0)+ +a[1];z.set(a[2],v);return String(v)},
ZSCORE(a){const s=get(a[0],'zset')?.get(a[1]);return s===undefined?null:String(s)},
ZCARD:a=>(get(a[0],'zset')||new Map()).size,
ZRANK(a){const i=sorted(get(a[0],'zset')||new Map()).findIndex(x=>x[0]===a[1]);return i<0?null:i},
ZRANGE(a,rev){let l=sorted(get(a[0],'zset')||new Map());if(rev)l.reverse();let s=+a[1],e=+a[2];if(s<0)s+=l.length;if(e<0)e+=l.length;l=l.slice(Math.max(0,s),e+1);return a.some(x=>x.toUpperCase()==='WITHSCORES')?l.flatMap(x=>[x[0],String(x[1])]):l.map(x=>x[0])},
ZREVRANGE:a=>H.ZRANGE(a,true),
FLUSHALL(){db.clear();exp.clear();return'+OK'},
INFO:()=>'# SuperDB 2.2.0\nrole:primary\nfsync:always\ngroup_commit:on\nconnected_clients:1',
TIME:()=>[String(Math.floor(Date.now()/1000)),'0']};
const fmt=r=>r===null?['sys','(nil)']:typeof r==='number'?['val','(integer) '+r]:typeof r==='string'?r[0]==='+'?['ok',r.slice(1)]:['val','"'+r+'"']:r.length?['val',r.map((x,i)=>`${i+1}) "${x}"`).join('\n')]:['sys','(empty array)'];
const out=$('#term-out');
const print=(c,t)=>{const d=document.createElement('div');d.className=c;d.textContent=t;out.appendChild(d);out.scrollTop=out.scrollHeight};
function run(line){print('cmd',line);const a=tok(line);if(!a.length)return;const c=a.shift().toUpperCase();
 if(c==='HELP'||c==='CLEAR'){if(c==='CLEAR')out.innerHTML='';else print('sys','Try: SET GET INCR DEL KEYS TTL LPUSH LRANGE HSET HGETALL SADD ZADD ZINCRBY ZREVRANGE DBSIZE INFO');return}
 if(!H[c]){print('err',`(error) ERR unknown command '${c}'`);return}
 try{const[k,t]=fmt(H[c](a));print(k,t)}catch(e){print('err','(error) '+e)}
 $('#dbsize').textContent=H.DBSIZE()+' keys'}
print('sys','SuperDB 2.2.0 · log: ./data.sdb · group commit on');print('sys','type HELP, or click a suggestion →');
const inp=$('#term-input'),hist=[];let hi=0;
$('#term-form').onsubmit=e=>{e.preventDefault();const v=inp.value.trim();if(v){hist.push(v);hi=hist.length;run(v)}inp.value=''};
inp.onkeydown=e=>{if(e.key==='ArrowUp'&&hi>0)inp.value=hist[--hi];if(e.key==='ArrowDown')inp.value=hist[++hi]||''};
$$('.chips button').forEach(b=>b.onclick=()=>{run(b.textContent)});

/* group commit sim */
(()=>{const cv=$('#gc-canvas'),cx=cv.getContext('2d');let mode='old',N=16,W=0,Hh=320,dpr=Math.min(devicePixelRatio||1,2);
 const FS=900;let queue=[],flying=[],acks=0,fsyncs=0,busy=null,last=performance.now(),acc=0,rate={a:0,f:0},rt=last;
 function size(){W=cv.clientWidth;cv.width=W*dpr;cv.height=Hh*dpr;cx.setTransform(dpr,0,0,dpr,0,0)}size();addEventListener('resize',size);
 $('#gc-mode').onclick=e=>{if(!e.target.dataset.m)return;mode=e.target.dataset.m;$$('#gc-mode button').forEach(b=>b.classList.toggle('on',b===e.target));queue=[];busy=null;flying=[]};
 $('#gc-n').oninput=e=>{N=+e.target.value;$('#gc-n-out').textContent=N};
 const cyOf=i=>30+i*(Hh-60)/Math.max(1,N-1);
 function frame(now){const dt=now-last;last=now;
  acc+=dt;const per=Math.max(40,520/N*1.2);while(acc>per){acc-=per;if(queue.length<60)queue.push({c:Math.floor(Math.random()*N),t:0,x:0})}
  flying.forEach(f=>f.t+=dt/500);flying=flying.filter(f=>{if(f.t>=1){return false}return true});
  if(!busy&&queue.length){busy={start:now,batch:mode==='old'?queue.splice(0,1):queue.splice(0,queue.length)}}
  if(busy&&now-busy.start>=FS/(mode==='old'?3:3)){fsyncs++;acks+=busy.batch.length;busy.batch.forEach(b=>flying.push({c:b.c,t:0}));busy=null}
  if(now-rt>1000){rt=now}
  {const o=mode==='old'?510:Math.round(510*N*.88),f=mode==='old'?510:Math.round(510*(.9+.1*Math.sin(now/700)));$('#gc-ops').textContent=o.toLocaleString();$('#gc-fs').textContent=f.toLocaleString()}
  cx.clearRect(0,0,W,Hh);const dx=W*.52,qx=W*.27;
  for(let i=0;i<N;i++){const y=cyOf(i);cx.fillStyle='#141412';cx.beginPath();cx.arc(34,y,5,0,7);cx.fill();cx.strokeStyle='#b9b19b';cx.beginPath();cx.moveTo(44,y);cx.lineTo(qx,Hh/2);cx.stroke()}
  queue.slice(0,40).forEach((q,i)=>{const col=i%8,row=Math.floor(i/8);cx.fillStyle='#141412';cx.fillRect(qx+8+col*13,Hh/2-34+row*13,10,10)});
  cx.fillStyle='#6b665a';cx.font='11px JetBrains Mono';cx.fillText('pending '+queue.length,qx,Hh/2+50);
  const p=busy?Math.min(1,(now-busy.start)/(FS/3)):0;cx.lineWidth=2;
  cx.strokeStyle='#141412';cx.beginPath();cx.roundRect(dx,Hh/2-50,120,100,14);cx.stroke();
  cx.fillStyle=busy?'rgba(217,56,30,.15)':'transparent';cx.fill();
  cx.fillStyle='#d9381e';cx.fillRect(dx+14,Hh/2+34,92*p,4);
  cx.fillStyle='#141412';cx.font='700 13px JetBrains Mono';cx.fillText('fsync()',dx+34,Hh/2-4);
  cx.fillStyle='#6b665a';cx.font='11px JetBrains Mono';cx.fillText(busy?'batch × '+busy.batch.length:'idle',dx+34,Hh/2+16);
  cx.lineWidth=1;flying.forEach(f=>{const y0=Hh/2,y1=cyOf(f.c),e=1-Math.pow(1-f.t,3),x=dx+120+(34-dx-120)*e;cx.fillStyle='#d9381e';cx.globalAlpha=1-f.t*.6;cx.beginPath();cx.arc(x,y0+(y1-y0)*e,3.5,0,7);cx.fill();cx.globalAlpha=1});
  requestAnimationFrame(frame)}
 requestAnimationFrame(frame)})();

/* crash demo */
(()=>{const log=$('#log'),st=$('#c-status');let n=0,torn=false;const names=['user:1','cfg','visits','queue','scores','session','cart','lock','feed','hits'];
 const mk=(cls='')=>{const k=names[n%names.length];n++;return`<div class="rec ${cls}"><span class="c">${hex(8)}</span><span class="o">SET</span><span>${hex(6)}</span><span class="k">${k}</span><span class="v">…</span></div>`};
 const count=()=>$$('.rec:not(.torn)',log).length;
 const say=(t,bad)=>{st.textContent=t;st.classList.toggle('bad',!!bad)};
 say('Log healthy. 6 records acked.');log.innerHTML=Array.from({length:6},()=>mk()).join('');
 $('#c-write').onclick=()=>{if(torn)return say('Reopen the database first — the tail is torn.',1);log.insertAdjacentHTML('beforeend',mk());say(`Log healthy · ${count()} records acked.`)};
 $('#c-kill').onclick=()=>{if(torn)return;torn=true;log.insertAdjacentHTML('beforeend',mk('torn'));say(`kill -9 · power lost mid-append. ${count()} records durable, 1 torn.`,1)};
 $('#c-recover').onclick=()=>{const t=$('.torn',log);if(!t)return say('Nothing to recover — log is clean.');say('Replaying log… CRC mismatch at tail…');t.classList.add('gone');setTimeout(()=>{t.remove();torn=false;say(`Torn tail truncated. All ${count()} acked records recovered. `)},650)};
})();

/* scroll motion */
(()=>{document.documentElement.classList.add('js');
 const h1=$('h1');h1.innerHTML=h1.innerHTML.split('<br>').map(l=>'<span class="ln"><span>'+l+'</span></span>').join('');
 requestAnimationFrame(()=>requestAnimationFrame(()=>h1.classList.add('in')));
 $$('.hero .lede,.hero .cta,.hero .rel,.dump').forEach((e,i)=>{e.classList.add('rv');e.style.setProperty('--d',(.25+i*.12)+'s')});
 $$('h2,.intro,.foot,.spec,.two>p,.term-wrap,.gc,.crash-stage,.tabs,.cg').forEach(e=>e.classList.add('rv'));
 $$('.brow').forEach(r=>$$('.bar',r).forEach((b,i)=>b.style.setProperty('--d',i*.15+'s')));
 const sections=$$('main>section'),others=[...$$('.rv'),...$$('.brow'),$('.bench'),$('.cmd-grid'),...sections];
 const io=new IntersectionObserver(es=>es.forEach(e=>{if(e.isIntersecting){e.target.classList.add('in');io.unobserve(e.target)}}),{threshold:.15,rootMargin:'0px 0px -6% 0px'});
 others.forEach(e=>io.observe(e));
 $$('.cg').forEach((e,i)=>e.style.setProperty('--d',(i%8)*.05+'s'));
 const pg=document.createElement('div');pg.className='progress';document.body.prepend(pg);
 const upd=()=>{const m=document.documentElement.scrollHeight-innerHeight;pg.style.transform='scaleX('+(m>0?scrollY/m:0)+')';const hero=$('.hero');if(hero)$('.mark').style.setProperty('--s',0)};
 addEventListener('scroll',upd,{passive:true});upd();
 const dump=$('.dump');new IntersectionObserver((es,o)=>es.forEach(e=>{if(e.isIntersecting){dump.classList.add('in')}}),{threshold:.3}).observe(dump);
})();

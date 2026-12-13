/**
 * web_files_page.h — /files/ 的单页界面（编译进 flash 的 .rodata，不占 RAM）。
 *
 * 为什么不放 SPIFFS/文件：收藏夹、密钥管理器、网页手柄都是"字符串编译进固件"，
 * 这样没有额外分区、没有挂载失败分支，TF 卡没插时页面照样能打开（只是列表报未挂载）。
 *
 * 接口约定（见 web_files.c）：
 *   GET  api/list?p=<dir>                      → {ok,mounted,p,total,free,more,e:[{n,d,s}]}
 *   POST api/upload?p=<dir>[&o=1]              → body=文件字节, 头 X-Name=<urlencode(文件名)>
 *   GET  api/download?p=<full path>            → 文件字节（chunked）
 *   POST api/mkdir?p=<dir>&n=<name>
 *   POST api/del?p=<path>
 *   POST api/rename?p=<path>&n=<new name>
 *   POST login                                 → 无需 body/PIN, {ok,t}（★ 2026-11-08 已去掉 PIN 门禁）
 *
 * 所有 api 接口都要 `Authorization: Bearer <token>`（web_core 统一校验，token 不放 URL）。
 *
 * ★ 2026-11-29 新增两件事（前端完成，服务端接口不变）：
 *   ① **文件夹上传**：`<input webkitdirectory>` 选整目录 + 拖拽目录树（webkitGetAsEntry
 *      递归）。按文件的相对路径逐级 `api/mkdir`（已存在返回 409 exists，忽略），再上传到
 *      各自父目录。目录层级/空目录都保留；同名文件在文件夹上传时直接覆盖（只提示一次），
 *      避免逐个确认弹到崩。
 *   ② **多选 + 批量删除**：每行一个复选框 + 全选 + "删除选中(N)"；逐个串行调 `api/del`
 *      （服务端本来就是递归删目录），失败计数后统一报告。
 */
#ifndef WEB_FILES_PAGE_H
#define WEB_FILES_PAGE_H

static const char *wf_page_html(void)
{
    return
    "<!doctype html><html lang=zh><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1,viewport-fit=cover'>"
    "<title>LinTOS 文件</title><style>"
    ":root{color-scheme:dark}"
    "body{margin:0;font:15px/1.55 -apple-system,system-ui,'PingFang SC','Microsoft YaHei',sans-serif;"
    "background:#0f1115;color:#e8e8e8}"
    ".wrap{max-width:880px;margin:0 auto;padding:12px 12px 48px}"
    "h1{font-size:17px;margin:2px 0 10px;font-weight:600}"
    ".card{background:#171b22;border:1px solid #232a35;border-radius:10px;padding:10px;margin-bottom:10px}"
    ".row{display:flex;gap:8px;align-items:center;flex-wrap:wrap}"
    "button{background:#2f6fdf;color:#fff;border:0;border-radius:8px;padding:8px 12px;font-size:14px;cursor:pointer}"
    "button.g{background:#39414f}button.r{background:#c0392b}button:disabled{opacity:.45;cursor:default}"
    "input{background:#22262e;color:#eee;border:1px solid #333b47;border-radius:8px;"
    "padding:9px;font-size:15px;flex:1;min-width:0}"
    ".path{font-family:ui-monospace,monospace;font-size:13px;color:#9fd0ff;word-break:break-all;flex:1;min-width:160px}"
    ".mut{color:#9aa4b2;font-size:13px}"
    "#drop{border:2px dashed #3a4453;border-radius:10px;padding:16px;text-align:center;"
    "color:#9aa4b2;margin-bottom:10px}"
    "#drop.on{border-color:#2f6fdf;color:#cfe2ff;background:#16202f}"
    "#drop .b{display:flex;gap:8px;justify-content:center;flex-wrap:wrap;margin-top:10px}"
    "table{width:100%;border-collapse:collapse}"
    "td{padding:8px 6px;border-bottom:1px solid #222833;vertical-align:middle}"
    "td.k{width:30px;padding-right:0}"
    "td.k input{width:18px;height:18px;flex:none;padding:0;margin:0}"
    "td.n{word-break:break-all}td.s{white-space:nowrap;color:#9aa4b2;font-size:13px;text-align:right}"
    "td.a{white-space:nowrap;text-align:right}"
    "td.a button{padding:5px 9px;font-size:13px;margin-left:4px}"
    ".dirc{color:#ffd479;cursor:pointer}"
    ".bar{height:6px;background:#222833;border-radius:3px;overflow:hidden;margin-top:6px}"
    ".bar>i{display:block;height:100%;width:0;background:#2f6fdf;transition:width .15s}"
    "#msg{color:#ffb4a2;font-size:13px;min-height:18px;margin-top:6px;word-break:break-all}"
    "</style></head><body><div class=wrap>"
    "<div id=msg class=mut></div>"
    "<div id=app style='display:none'>"
    "<h1>LinTOS 文件管理</h1>"
    "<div class=card><div class=row><button class=g onclick=goUp()>&#8593; 上级</button>"
    "<span id=path class=path>/sdcard</span>"
    "<button class=g onclick=load()>刷新</button>"
    "<button class=g onclick=newDir()>新建文件夹</button></div>"
    "<div class=mut id=stat style='margin-top:6px'></div></div>"
    "<div id=drop>把文件<b>或整个文件夹</b>拖到这里"
    "<div class=b><button class=g onclick=$('pick').click()>选择文件</button>"
    "<button class=g onclick=$('pickd').click()>选择文件夹</button></div>"
    "<input id=pick type=file multiple style='display:none'>"
    "<input id=pickd type=file multiple webkitdirectory directory style='display:none'>"
    "</div>"
    "<div class=card id=prog style='display:none'><div class=mut id=pname></div>"
    "<div class=bar><i id=pbar></i></div></div>"
    "<div class=card><div class=row style='margin-bottom:8px'>"
    "<label class=mut style='display:flex;align-items:center;gap:6px'>"
    "<input type=checkbox id=ckall style='width:18px;height:18px;flex:none;padding:0;margin:0'>全选</label>"
    "<button class=r id=delbtn disabled onclick=delSel()>删除选中</button>"
    "<span class=mut id=selinfo>未选中</span></div>"
    "<table><tbody id=list></tbody></table></div>"
    "<div id=msg2 class=mut>提示：上传中请不要拔卡；同名文件会先询问是否覆盖（上传文件夹时按覆盖处理）。</div>"
    "</div></div>"
    "<script>"
    "const $=id=>document.getElementById(id),E=encodeURIComponent;"
    "let TOK=sessionStorage.getItem('wftok')||'',CUR='/sdcard',NAMES=new Set();"
    /* ★ 2026-11-24: 每个请求都带上 X-Path 头。
     *   原因: query 串受 CONFIG_HTTPD_MAX_URI_LEN(512) 限制, 深目录/长中文名
     *   (UTF-8 汉字编码后 9 字节/字 会被截断); 服务端 wf_arg() 在 query 解析失败时
     *   会退回读这个头, 于是长路径也能正常列目录/下载。 */
    "function hdr(){const h=TOK?{'Authorization':'Bearer '+TOK}:{};h['X-Path']=E(CUR);return h}"
    "function fmt(n){n=+n||0;if(n<=0)return '0 B';const u=['B','KB','MB','GB','TB'];let i=0,v=n;"
    "while(v>=1024&&i<u.length-1){v/=1024;i++}return (i===0?v.toFixed(0):v.toFixed(v>=100?0:1))+' '+u[i]}"
    "function esc(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;')"
    ".replace(/>/g,'&gt;').replace(/\"/g,'&quot;')}"
    "const ERR={nomount:'TF 卡未挂载',path:'路径不合法',name:'文件名不合法',nodir:'目录不存在',"
    "notfound:'文件不存在',exists:'同名文件已存在（需确认覆盖）',isdir:'这是一个目录',"
    "space:'TF 卡空间不足',len:'长度不合法',busy:'设备忙，请稍后重试',io:'读写失败',"
    "auth:'请先登录',mem:'设备内存不足',toobig:'路径过长',plain:'只支持普通文件'};"
    "function et(c){return ERR[c]||c||'操作失败'}"
    "function needLogin(t){TOK='';sessionStorage.removeItem('wftok');if(t)$('msg').textContent=t;autoLogin()}"
    "async function api(u,opt){opt=opt||{};opt.headers=Object.assign({},opt.headers||{},hdr());"
    "const r=await fetch(u,opt);"
    "if(r.status===401){needLogin('连接已过期，正在重新连接…');throw new Error('请稍后重试')}"
    "let j=null;try{j=await r.json()}catch(e){}"
    "if(!j)throw new Error('HTTP '+r.status);if(!j.ok)throw new Error(et(j.err));return j}"
    /* ★ 2026-11-08: 去掉 PIN 输入 —— 页面加载即自动换取 token（30 分钟有效） */
    "async function autoLogin(){try{const r=await fetch('login',{method:'POST'});"
    "let j=null;try{j=await r.json()}catch(e){}"
    "if(r.ok&&j&&j.ok){TOK=j.t;sessionStorage.setItem('wftok',TOK);$('msg').textContent='';"
    "$('app').style.display='';load()}"
    "else $('msg').textContent='无法连接掌机，请确认共享已开启且在同一个 WiFi'}"
    "catch(e){$('msg').textContent='无法连接掌机，请确认共享已开启且在同一个 WiFi'}}"
    "function join(p,n){return (p==='/sdcard'?p:p)+'/'+n}"
    "function goUp(){if(CUR==='/sdcard'){load();return}const i=CUR.lastIndexOf('/');"
    "load(i<=7?'/sdcard':CUR.slice(0,i))}"
    "async function load(p){const prev=CUR;if(typeof p==='string')CUR=p;$('msg2').textContent='';"
    "try{const j=await api('api/list?p='+E(CUR));if(j.p)CUR=j.p;$('path').textContent=CUR;"
    "if(!j.mounted){$('stat').textContent='TF 卡未挂载';"
    "$('list').innerHTML='<tr><td class=mut>TF 卡未挂载：请在掌机「存储」里重新挂载后再刷新。</td></tr>';return}"
    "const e=j.e||[];$('stat').textContent='共 '+e.length+' 项 · 剩余 '+fmt(j.free)+' / 共 '+fmt(j.total)"
    "+(j.more?' · 条目过多只显示了一部分，请进子目录管理':'');"
    "NAMES=new Set(e.map(x=>x.n));render(e)}catch(e){CUR=prev;$('msg2').textContent=e.message}}"
    /* ★ 2026-11-24: data-n 的值必须用引号包起来。
     *   encodeURIComponent 不转义单引号('), 文件名里有 ' 时无引号属性会被截断,
     *   dataset.n 只剩前半截 ⇒ 点"删除/改名/下载"会作用到**另一个文件**上。
     *   k 里不可能出现双引号(会被编码成 %22), 所以用双引号是安全的。 */
    "function render(e){selClear();"
    "if(!e.length){$('list').innerHTML='<tr><td class=mut>（空目录）</td></tr>';return}"
    "let h='';for(const x of e){const k=E(x.n);"
    "const ck='<td class=k><input type=checkbox class=ck data-n=\"'+k+'\"></td>';"
    "if(x.d){h+='<tr>'+ck+'<td class=n><span class=dirc data-act=enter data-n=\"'+k+'\">[目录] '+esc(x.n)+'</span></td>"
    "<td class=s>—</td><td class=a><button class=g data-act=rn data-n=\"'+k+'\">改名</button>"
    "<button class=r data-act=del data-n=\"'+k+'\">删除</button></td></tr>'}"
    "else{h+='<tr>'+ck+'<td class=n>'+esc(x.n)+'</td><td class=s>'+fmt(x.s)+'</td><td class=a>"
    "<button class=g data-act=dl data-n=\"'+k+'\">下载</button>"
    "<button class=g data-act=rn data-n=\"'+k+'\">重命名</button>"
    "<button class=r data-act=del data-n=\"'+k+'\">删除</button></td></tr>'}}"
    "$('list').innerHTML=h}"
    "async function enter(n){load(join(CUR,n))}"
    /* ---- 多选 ---- */
    "function selClear(){$('ckall').checked=false;$('selinfo').textContent='未选中';"
    "$('delbtn').disabled=true;$('delbtn').textContent='删除选中'}"
    "function selSync(){const cks=[...document.querySelectorAll('#list .ck')];"
    "const n=cks.filter(c=>c.checked).length;"
    "$('ckall').checked=(cks.length>0&&n===cks.length);"
    "$('selinfo').textContent=n? ('已选中 '+n+' 项') : '未选中';"
    "$('delbtn').disabled=(n===0);$('delbtn').textContent='删除选中'+(n?'('+n+')':'')}"
    /* ★ 2026-11-29: 批量删除 —— 逐个串行调同一个 api/del(服务端本来就递归删目录),
     *   失败计数后统一报告。不给服务端加"批量"接口: 路径列表走 query/body 都要新增
     *   解析与长度校验, 而串行对 TF 卡反而更稳(不会一次压满 VFS 锁与栈)。 */
    "async function delSel(){const arr=[...document.querySelectorAll('#list .ck:checked')]"
    ".map(c=>decodeURIComponent(c.dataset.n));if(!arr.length)return;"
    "if(!confirm('删除选中的 '+arr.length+' 项？目录会连同里面的内容一起删除，且不可恢复'))return;"
    "$('delbtn').disabled=true;let fail=0,fe='';"
    "for(let i=0;i<arr.length;i++){$('selinfo').textContent='正在删除 '+(i+1)+'/'+arr.length+' …';"
    "try{await api('api/del?p='+E(join(CUR,arr[i])),{method:'POST'})}"
    "catch(e){fail++;if(!fe)fe=e.message}}"
    "$('msg2').textContent=fail? ('删除完成，其中 '+fail+' 项失败：'+fe) : ('已删除 '+arr.length+' 项');"
    "load()}"
    "async function newDir(){const n=prompt('新建文件夹名称');if(!n)return;"
    "try{await api('api/mkdir?p='+E(CUR)+'&n='+E(n),{method:'POST'});load()}"
    "catch(e){$('msg2').textContent=e.message}}"
    "async function del(n){if(!confirm('删除 '+n+' ? 目录会被整目录删除，且不可恢复'))return;"
    "try{await api('api/del?p='+E(join(CUR,n)),{method:'POST'});load()}"
    "catch(e){$('msg2').textContent=e.message}}"
    "async function rn(n){const to=prompt('新名称',n);if(!to||to===n)return;"
    "if(to.indexOf('/')>=0){$('msg2').textContent='新名称不能包含斜杠';return}"
    "try{await api('api/rename?p='+E(join(CUR,n))+'&n='+E(to),{method:'POST'});load()}"
    "catch(e){$('msg2').textContent=e.message}}"
    "async function dl(n){const url='api/download?p='+E(join(CUR,n));"
    "$('msg2').textContent='正在下载 '+n+' …';"
    "try{const r=await fetch(url,{headers:hdr()});"
    "if(!r.ok){throw new Error(r.status===401?'登录已过期':et('notfound'))}"
    "const b=await r.blob(),a=document.createElement('a');"
    "a.href=URL.createObjectURL(b);a.download=n;document.body.appendChild(a);a.click();"
    "$('msg2').textContent='已下载 '+n;"
    "setTimeout(()=>{URL.revokeObjectURL(a.href);a.remove()},3000)}"
    "catch(e){$('msg2').textContent='下载失败：'+e.message}}"
    "function setProg(n,f){$('prog').style.display='';$('pname').textContent=n+'  '+Math.round(f*100)+'%';"
    "$('pbar').style.width=(f*100)+'%'}"
    /* ---- 上传 (dir=目标目录; force=同名直接覆盖, 文件夹上传时用) ---- */
    "function upOne(f,dir,force){return new Promise((res,rej)=>{const x=new XMLHttpRequest();"
    "const ex=(force||NAMES.has(f.name))?'&o=1':'';"
    "x.open('POST','api/upload?p='+E(dir)+ex);x.setRequestHeader('X-Name',E(f.name));"
    "if(TOK)x.setRequestHeader('Authorization','Bearer '+TOK);"
    "x.upload.onprogress=e=>{if(e.lengthComputable)setProg(f.name,e.loaded/e.total)};"
    "x.onload=()=>{let j=null;try{j=JSON.parse(x.responseText)}catch(e){}"
    "if(x.status===200&&j&&j.ok)res(j);else rej(new Error(x.status===401?'登录已过期':et(j&&j.err)))};"
    "x.onerror=()=>rej(new Error('网络中断'));x.send(f)})}"
    /* ★ 2026-11-29: 目录树递归。webkitGetAsEntry() 必须在 drop 的**同步阶段**取到,
     *   事件返回后 DataTransferItem 就失效了 —— 所以先同步收集 entry, 再异步遍历。
     *   readEntries() 每次最多返回 100 项, 必须循环读到空数组为止(常见写法漏这一步
     *   会让大目录只传前 100 个文件)。 */
    "async function walkEntry(en,pre,out){"
    "if(en.isFile){const f=await new Promise((r,j)=>en.file(r,j));"
    "out.push({f:f,rel:pre?pre+'/'+en.name:en.name});return}"
    "if(en.isDirectory){const rd=en.createReader();"
    "for(;;){const b=await new Promise((r,j)=>rd.readEntries(r,j));if(!b.length)break;"
    "const sub=pre?pre+'/'+en.name:en.name;"
    "for(const e of b)await walkEntry(e,sub,out)}}}"
    /* 按相对路径的父目录逐级建目录: 浅的在前(父必须先于子), 已存在(409)直接忽略 */
    "async function mkdirs(list){const dirs=new Set();"
    "for(const it of list){const seg=it.rel.split('/');seg.pop();let acc='';"
    "for(const s of seg){if(!s)continue;acc=acc?acc+'/'+s:s;dirs.add(acc)}}"
    "const ord=[...dirs].sort((a,b)=>a.split('/').length-b.split('/').length);"
    "for(const d of ord){const i=d.lastIndexOf('/');"
    "const par=(i<0)?CUR:join(CUR,d.slice(0,i));const nm=(i<0)?d:d.slice(i+1);"
    "try{await api('api/mkdir?p='+E(par)+'&n='+E(nm),{method:'POST'})}catch(e){}}}"
    "async function upSet(list,tag){if(!list.length)return;"
    /* 有任何一个带相对子目录(rel 里出现 '/')才需要先建目录 */
    "let needDir=false;for(const it of list){if(it.rel.indexOf('/')>=0){needDir=true;break}}"
    "if(needDir){$('msg2').textContent='正在建立目录结构 …';await mkdirs(list)}"
    "let fail=0,fe='';const n=list.length;"
    "for(let i=0;i<n;i++){const it=list[i],i2=it.rel.lastIndexOf('/');"
    "const dir=(i2<0)?CUR:join(CUR,it.rel.slice(0,i2));"
    "setProg(it.rel,0);"
    "try{await upOne(it.f,dir,tag==='dir')}catch(e){fail++;if(!fe)fe=e.message;"
    "$('msg2').textContent='上传失败 '+it.rel+'：'+e.message}"
    "setProg((i+1)+'/'+n+'  '+it.rel,1)}"
    "$('prog').style.display='none';"
    "$('msg2').textContent=(fail? ('完成，'+fail+' 项失败：'+fe) : ('上传完成，共 '+n+' 个文件'))"
    ";load()}"
    /* 普通多选文件: rel 只放文件名 ⇒ 父目录为空 ⇒ 全部落在当前目录 */
    "async function pickFiles(fl){const list=[];"
    "for(const f of fl){if(NAMES.has(f.name)&&!confirm('同名文件已存在，覆盖 '+f.name+' ?'))continue;"
    "list.push({f:f,rel:f.name})}"
    "if(!list.length)return;await upSet(list,'file')}"
    /* 文件夹选择: webkitRelativePath 天然带顶层目录名, 直接当相对路径用 */
    "async function pickDir(fl){const list=[...fl].map(f=>({f:f,rel:f.webkitRelativePath||f.name}));"
    "if(!list.length)return;"
    "if(!confirm('上传 '+list.length+' 个文件？同名文件将被覆盖'))return;await upSet(list,'dir')}"
    "$('pick').addEventListener('change',e=>{pickFiles(e.target.files);e.target.value=''});"
    "$('pickd').addEventListener('change',e=>{pickDir(e.target.files);e.target.value=''});"
    "const dz=$('drop');"
    "dz.addEventListener('dragover',e=>{e.preventDefault();dz.classList.add('on')});"
    "dz.addEventListener('dragleave',()=>dz.classList.remove('on'));"
    "dz.addEventListener('drop',async e=>{e.preventDefault();dz.classList.remove('on');"
    "const items=e.dataTransfer.items,ents=[];"
    "if(items&&items.length){for(const it of items){if(it.kind!=='file')continue;"
    "const en=it.webkitGetAsEntry&&it.webkitGetAsEntry();if(en)ents.push(en)}}"
    "if(!ents.length){pickFiles(e.dataTransfer.files);return}"
    "$('msg2').textContent='正在读取文件夹 …';"
    "const out=[];try{for(const en of ents)await walkEntry(en,'',out)}catch(err){"
    "$('msg2').textContent='读取拖入内容失败：'+err.message;return}"
    "if(!out.length){$('msg2').textContent='拖入的内容里没有文件';return}"
    "if(!confirm('上传 '+out.length+' 个文件？同名文件将被覆盖'))return;await upSet(out,'dir')});"
    "$('list').addEventListener('click',e=>{const b=e.target.closest('[data-act]');if(!b)return;"
    "const a=b.dataset.act,n=decodeURIComponent(b.dataset.n||'');"
    "if(a==='enter')enter(n);else if(a==='dl')dl(n);else if(a==='rn')rn(n);else if(a==='del')del(n)});"
    "$('list').addEventListener('change',e=>{if(e.target.classList.contains('ck'))selSync()});"
    "$('ckall').addEventListener('change',e=>{const on=e.target.checked;"
    "document.querySelectorAll('#list .ck').forEach(c=>{c.checked=on});selSync()});"
    "autoLogin()"
    "</script></body></html>";
}

#endif /* WEB_FILES_PAGE_H */

const fs=require('node:fs'), path=require('node:path'), {execFileSync}=require('node:child_process');
const root=path.dirname(__dirname), ledger='REQUIREMENTS.md';
const read=f=>fs.readFileSync(path.join(root,f),'utf8').replace(/\r\n/g,'\n');
const git=(...args)=>execFileSync('git',args,{cwd:root,encoding:'utf8',stdio:['ignore','pipe','pipe']}).trim();
function sections(text){
  const out=new Map();
  for(const part of text.replace(/\r/g,'').split(/^## /m).slice(1)){
    const m=part.match(/^([A-Z][A-Z0-9]*-\d+)\s+[·—-]?\s*([^\n]*)/);
    if(!m) continue;
    const [,id,title]=m;
    if(out.has(id)) throw Error('重复编号 '+id);
    const body=part.slice(part.indexOf('\n')).trim();
    out.set(id,{id,title,body,status:body.match(/^- 状态：(.+)$/m)?.[1].trim()||'未标注'});
  }
  return out;
}
const tasks=sections(read(ledger)), handoff=sections(read('HANDOFF.md'));
const docs={};
for(const dir of ['modules','issues','verification','decisions']){
  if(!fs.existsSync(path.join(root,dir)))continue;
  for(const f of fs.readdirSync(path.join(root,dir),{withFileTypes:true}))
    if(f.isFile()&&f.name.endsWith('.md'))docs[dir+'/'+f.name]=read(dir+'/'+f.name);
}
let branch='',head='',history=[],warning='';
try{
  const prefix=git('rev-parse','--show-prefix');
  branch=git('branch','--show-current');head=git('rev-parse','--short','HEAD');
  const commits=git('log','--first-parent','-201','--format=%H %cI','--',ledger).split('\n').filter(Boolean);
  if(commits.length>200||git('rev-parse','--is-shallow-repository')==='true') warning='历史不完整，按可见记录展示';
  history=commits.slice(0,200).reverse().map(line=>{
    const [hash,date]=line.split(' ');
    return {hash:hash.slice(0,7),date:date.slice(0,16).replace('T',' '),rows:sections(git('show',hash+':'+prefix+ledger))};
  });
}catch{warning='无法读取 Git 历史，仅展示台账日期';history=[];}
const events=[];
const names={IMU:'惯性导航',DOC:'项目管理',WEB:'可视化工具'};
for(const task of tasks.values()){
  const {id,body}=task;
  task.module=body.match(/^- 模块：(.+)$/m)?.[1].trim()||names[id.split('-')[0]]||id.split('-')[0];
  task.handoff=handoff.get(id)?.body||'';
  task.links=Object.keys(docs).filter(f=>body.includes('('+f+')')||task.handoff.includes('('+f+')')||new RegExp('\\b'+id+'\\b').test(docs[f]));
  let last;
  function add(row,hash,date){
    if(!row)return;
    if(last?.body===row.body&&last.title===row.title)return;
    const action=!last?'首次记录':last.status!==row.status?'状态更新':'内容更新';
    events.push({id,hash,date,action,status:row.status});last=row;
  }
  for(const h of history)add(h.rows.get(id),h.hash,h.date);
  add(task,history.length?'工作区':'文档日期',history.length?'未提交':body.match(/\d{4}-\d\d-\d\d/)?.[0]||'日期未知');
}
const order=['工作区',...history.map(h=>h.hash).reverse()];
events.sort((a,b)=>history.length?order.indexOf(a.hash)-order.indexOf(b.hash):b.date.localeCompare(a.date));
const project=read('PROJECT.md').split('\n')[0].replace(/^#\s*(项目卡｜)?/,'');
const data={project,branch,head,warning,events,docs,tasks:[...tasks.values()],generated:new Date().toLocaleString('zh-CN',{hour12:false})};
const html=read('dashboard/view.html').replace('/*DATA*/',()=>JSON.stringify(data).replace(/</g,'\\u003c'));
fs.writeFileSync(path.join(__dirname,'progress.html'),html);
console.log(project,head,tasks.size,'tasks',events.length,'events',Object.keys(docs).length,'references',warning);

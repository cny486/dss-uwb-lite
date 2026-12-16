// Read-only memory consistency check. Run with Node.js 18+.
const fs = require('node:fs');
const path = require('node:path');
const {execFileSync} = require('node:child_process');
const root = __dirname;
const read = name => fs.readFileSync(path.join(root,name),'utf8').replace(/\r\n/g,'\n');
const errors = [];
const states = new Set('待确认 已确认 开发中 部分完成 待验证 已完成 已验收 已取消'.split(' '));
function sections(file) {
  const items = new Map();
  for (const part of read(file).split(/^## /m).slice(1)) {
    const id = part.match(/^([A-Z][A-Z0-9]*-\d+)\s/)?.[1];
    if (!id || items.has(id)) errors.push(`${file}: 无效或重复编号 ${part.split('\n')[0]}`);
    else items.set(id,part);
  }
  return items;
}
const tasks = sections('REQUIREMENTS.md'), handoff = sections('HANDOFF.md');
for (const [id,body] of tasks) {
  const values = [...body.matchAll(/^- 状态：([^\n]*)$/gm)];
  const state = values[0]?.[1].trim();
  if (values.length!==1 || !states.has(state)) errors.push(`${id}: 状态缺失、重复或无效`);
  if (['已完成','已验收'].includes(state) && /^- \[ \]/m.test(body)) errors.push(`${id}: 仍有未勾选项`);
  if (['开发中','部分完成'].includes(state) && !handoff.has(id)) errors.push(`${id}: 缺少交接`);
}
for (const id of handoff.keys()) if (!tasks.has(id)) errors.push(`${id}: 交接无台账`);
let count=0;
function scan(dir='') {
  for (const f of fs.readdirSync(path.join(root,dir),{withFileTypes:true})) {
    const name = path.join(dir,f.name);
    if (f.isDirectory() && name!=='history') scan(name);
    if (!f.isFile() || !name.endsWith('.md')) continue;
    count++;
    const text = read(name).replace(/^```[^\n]*\n[\s\S]*?^```/gm,'');
    for (const [,dest] of text.matchAll(/\]\(([^)\n]+)\)/g)) {
      if (/^(?:[a-z]+:|#)/i.test(dest)) continue;
      if (!fs.existsSync(path.resolve(root,dir,dest.split('#')[0]))) errors.push(`${name}: 缺少 ${dest}`);
    }
  }
}
scan();
console.log(execFileSync('git',['--no-optional-locks','status','-sbuall'],{cwd:root,encoding:'utf8'}));
console.log(`${count} 份当前文档，${tasks.size} 项需求，${handoff.size} 项交接，${errors.length} 项结构错误`);
if (errors.length) { console.error(errors.join('\n')); process.exitCode=1; }

'use strict';
const fs = require('fs');
const mode = process.argv[2];
const input = process.argv[3];
const text = input ? fs.readFileSync(input, 'utf8') : '';
const begin = process.hrtime.bigint();
let checksum=0;
if(mode==='json') {
  for(let i=0;i<250;i++) {
    const tasks=JSON.parse(text);
    const messages=tasks.map(t=>({role:'user',content:t.instance_id+'\n'+t.problem_statement}));
    checksum=(checksum+JSON.stringify(messages).length)>>>0;
  }
} else if(mode==='compute') {
  for(let i=0;i<250000;i++)checksum+=i%97;
} else if(mode==='files') {
  for(let i=0;i<100;i++)checksum=(checksum+fs.readFileSync(input,'utf8').length)>>>0;
} else if(mode==='features') {
  const crypto=require('crypto');
  console.log(JSON.stringify({mode,version:process.version,arch:process.arch,platform:process.platform,sha256:crypto.createHash('sha256').update(text).digest('hex'),tasks:JSON.parse(text).length}));
  process.exit(0);
} else throw Error('unknown workload');
console.log(JSON.stringify({mode,checksum,internal_ms:Number(process.hrtime.bigint()-begin)/1e6}));

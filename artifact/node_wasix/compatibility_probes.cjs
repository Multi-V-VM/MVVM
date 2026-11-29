'use strict';
// Reproduce failures excluded from the timing suite. Exit code alone is not an oracle.
let checksum=0;
if(process.argv[2]==='imul') {
 for(let i=0;i<250000;i++)checksum=(Math.imul(checksum^i,1664525)+1013904223)>>>0;
} else if(process.argv[2]==='overflow') {
 for(let i=0;i<250000;i++)checksum=((checksum<<5)-checksum+i)>>>0;
} else throw Error('expected imul or overflow');
console.log(JSON.stringify({probe:process.argv[2],checksum}));

// CPU reference for test/hetgpu/life.cu: the board hash every host must
// reproduce. Integer-only, so it is exact on any GPU.
export function lifeReference(w, h, generations, seed) {
  w >>>= 0;
  h >>>= 0;
  seed >>>= 0;
  let a = new Uint32Array(w * h);
  let b = new Uint32Array(w * h);
  for (let i = 0; i < w * h; i++) {
    let v = (Math.imul(i, 0x9e3779b1) ^ seed) >>> 0;
    v = (v ^ (v >>> 16)) >>> 0;
    v = Math.imul(v, 0x85ebca6b) >>> 0;
    v = (v ^ (v >>> 13)) >>> 0;
    v = Math.imul(v, 0xc2b2ae35) >>> 0;
    v = (v ^ (v >>> 16)) >>> 0;
    a[i] = (v & 255) < 80 ? 1 : 0;
  }
  for (let g = 0; g < generations; g++) {
    for (let y = 0; y < h; y++) {
      const ym = (y === 0 ? h - 1 : y - 1) * w;
      const yc = y * w;
      const yp = (y === h - 1 ? 0 : y + 1) * w;
      for (let x = 0; x < w; x++) {
        const xm = x === 0 ? w - 1 : x - 1;
        const xp = x === w - 1 ? 0 : x + 1;
        const n = (a[ym + xm] !== 0) + (a[ym + x] !== 0) + (a[ym + xp] !== 0) + (a[yc + xm] !== 0) +
          (a[yc + xp] !== 0) + (a[yp + xm] !== 0) + (a[yp + x] !== 0) + (a[yp + xp] !== 0);
        const age = a[yc + x];
        let next = 0;
        if (n === 3 && age === 0) next = 1;
        else if ((n === 2 || n === 3) && age !== 0) next = age < 255 ? age + 1 : 255;
        b[yc + x] = next;
      }
    }
    [a, b] = [b, a];
  }
  let hash = 2166136261;
  for (const byte of new Uint8Array(a.buffer)) hash = Math.imul(hash ^ byte, 16777619) >>> 0;
  let population = 0;
  for (const v of a) population += v !== 0;
  return { population, hash, hex: `0x${hash.toString(16).padStart(8, '0')}` };
}

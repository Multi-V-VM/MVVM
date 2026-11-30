// node test/hetgpu/life_ref.mjs W H GENERATIONS SEED
// prints the population and FNV-1a board hash the Life guest must report.
import { lifeReference } from '../../web/life-ref.js';

const [w, h, gens, seed] = process.argv.slice(2).map(Number);
const r = lifeReference(w, h, gens, seed);
console.log(`population=${r.population} fnv1a=0x${r.hash.toString(16)}`);

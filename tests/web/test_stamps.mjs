// Tests docs/stamps.js, the web flasher's stamp search, against
// tests/vectors/stamp_vectors.json (made with stock Reticulum 1.6.2).
// Run: node tests/web/test_stamps.mjs

import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import {
  sha256, worth, Search, WORTH_25, targetFromHex, fromHex, toHex, concat, STAMP_SIZE,
} from '../../docs/stamps.js';

const here = fileURLToPath(new URL('.', import.meta.url));
const vectors = JSON.parse(readFileSync(here + '../vectors/stamp_vectors.json', 'utf8'));

let failures = 0;
function check(ok, what) {
  if (!ok) { console.error('FAIL: ' + what); failures++; }
}

// FIPS 180-4 examples, and messages across the block boundaries.
check(toHex(sha256(new Uint8Array(0))) === 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855', 'SHA-256 of nothing');
check(toHex(sha256(new TextEncoder().encode('abc'))) === 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad', 'SHA-256 of abc');
check(toHex(sha256(new TextEncoder().encode('abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq'))) === '248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1', 'SHA-256 of the two-block example');

// Targets.
const targets = Object.fromEntries(vectors.stamp_targets.examples.map((e) => [e.cost, targetFromHex(e.target)]));
check(targets[25].every((w, i) => w === WORTH_25[i]), 'the target for 25 is the vectors\'');
const WORTH_15_8 = targets[15.8];

// Products and worth.
const pr = vectors.path_request_stamp;
const prMaterial = fromHex(pr.material);
check(toHex(sha256(concat(prMaterial, fromHex(pr.stamp)))) === pr.product, 'path request product is SHA-256(material || stamp)');
check(worth(prMaterial, fromHex(pr.stamp), WORTH_15_8), 'the path request stamp is worth 15.8');
check(toHex(sha256(concat(prMaterial, fromHex(pr.weak_stamp)))) === pr.weak_product, 'weak product');
check(!worth(prMaterial, fromHex(pr.weak_stamp), WORTH_15_8), 'the weak stamp is not worth 15.8');

for (const d of vectors.announce_stamp.destinations) {
  const material = fromHex(d.material);
  const stamp = fromHex(d.stamp);
  check(material.length === 90, d.destination + ': material is 90 bytes');
  check(toHex(sha256(concat(material, stamp))) === d.product, d.destination + ': product is SHA-256(material || stamp)');
  check(worth(material, stamp, WORTH_25), d.destination + ': stamp is worth 25');
  const changed = stamp.slice();
  changed[STAMP_SIZE - 1] ^= 1;
  check(!worth(material, changed, WORTH_25), d.destination + ': a changed stamp is not worth 25');
}

// The stamp counted back by n, as Search counts it up.
function stampBefore(stamp, n) {
  const out = stamp.slice();
  while (n-- > 0) {
    for (let i = out.length - 1; i >= 0; i--) {
      out[i] = (out[i] - 1) & 0xff;
      if (out[i] !== 0xff) break;
    }
  }
  return out;
}

// Counting up to a known stamp from 1000 before it crosses a carry in the
// last byte at least three times.
function searchFinds(material, known, target, what) {
  const search = new Search(material, stampBefore(known, 1000), target);
  check(search.run(2000), what + ': search counting up to a known stamp finds one');
  check(worth(material, search.found, target), what + ': what it finds is worth the target');
  check(search.tries <= 1001, what + ': found by the known stamp at the latest');
  if (toHex(search.found) === toHex(known)) check(search.tries === 1001, what + ': the known stamp is the 1001st try');
}
searchFinds(prMaterial, fromHex(pr.stamp), WORTH_15_8, 'path request');
for (const d of vectors.announce_stamp.destinations) {
  searchFinds(fromHex(d.material), fromHex(d.stamp), WORTH_25, d.destination);
}

// A whole search for 15.8 from stamp zero, against hashing each candidate
// in one piece, through carries into every byte that changes.
{
  const search = new Search(prMaterial, new Uint8Array(STAMP_SIZE), WORTH_15_8);
  let found = false;
  for (let i = 0; i < 64 && !found; i++) found = search.run(65536);
  check(found, 'a search for 15.8 from zero finds a stamp');
  let expected = null;
  let tries = 0;
  const candidate = new Uint8Array(STAMP_SIZE);
  while (expected === null && tries < 64 * 65536) {
    tries++;
    if (worth(prMaterial, candidate, WORTH_15_8)) expected = candidate.slice();
    for (let i = STAMP_SIZE - 1; i >= 0; i--) { candidate[i] = (candidate[i] + 1) & 0xff; if (candidate[i] !== 0) break; }
  }
  check(expected !== null && toHex(search.found) === toHex(expected) && search.tries === tries,
        'the search finds the first stamp worth 15.8, at the same try as hashing each in one piece');
  const first = search.found;
  found = false;
  for (let i = 0; i < 64 && !found; i++) found = search.run(65536);
  check(found && toHex(search.found) !== toHex(first) && worth(prMaterial, search.found, WORTH_15_8), 'a second run finds the next stamp');
}

// Carry across every stamp byte: from ff..ff the next stamp is 00..00.
{
  const material = fromHex(vectors.announce_stamp.destinations[0].material);
  const start = new Uint8Array(STAMP_SIZE).fill(0xff);
  const allOnes = Uint32Array.of(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff);
  const search = new Search(material, start, allOnes);
  search.run(1);
  check(toHex(search.found) === 'ff'.repeat(STAMP_SIZE), 'the first try is the start');
  search.run(1);
  check(toHex(search.found) === '00'.repeat(STAMP_SIZE), 'ff..ff counts up to 00..00');
  check(toHex(sha256(concat(material, search.found))) === toHex(sha256(concat(material, new Uint8Array(STAMP_SIZE)))), 'and is hashed as 00..00');
}

let threw = false;
try { new Search(new Uint8Array(42), new Uint8Array(STAMP_SIZE), WORTH_25); } catch { threw = true; }
check(threw, 'material whose rest does not fit in one last block is refused');

if (failures) { console.error(`test_stamps.mjs: ${failures} failures`); process.exit(1); }
console.log('test_stamps.mjs: ok');

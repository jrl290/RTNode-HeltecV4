// Tests docs/stamp-exchange.js: the frames, picking answers out of log text,
// and the whole exchange against a stand-in board that answers as
// lib/microReticulum/src/StampExchange.h describes, with the announce
// materials from tests/vectors/stamp_vectors.json.
// Run: node tests/web/test_stamp_exchange.mjs

import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { Search, WORTH_25, fromHex, toHex, concat, worth } from '../../docs/stamps.js';
import {
  frame, FrameReader, FrameLink, runExchange, ASK, GIVE, READY, STARTING, ACCEPTED, NOT_WORTH, NOT_WAITING,
} from '../../docs/stamp-exchange.js';

const here = fileURLToPath(new URL('.', import.meta.url));
const vectors = JSON.parse(readFileSync(here + '../vectors/stamp_vectors.json', 'utf8'));
const destinations = vectors.announce_stamp.destinations.map((d) => ({
  name: d.destination, material: fromHex(d.material), stamp: fromHex(d.stamp),
}));

let failures = 0;
function check(ok, what) {
  if (!ok) { console.error('FAIL: ' + what); failures++; }
}
const same = (a, b) => toHex(a) === toHex(b);

// ── Frames ──────────────────────────────────────────────────────────────────
check(same(frame(ASK, Uint8Array.of(1, 0xc0, 2, 0xdb, 3, 0xdc, 0xdd)),
  Uint8Array.of(0xc0, 0xa0, 1, 0xdb, 0xdc, 2, 0xdb, 0xdd, 3, 0xdc, 0xdd, 0xc0)),
  'C0 and DB inside a frame go as DB DC and DB DD, as the board writes them');
check(same(frame(ASK, Uint8Array.of(1)), Uint8Array.of(0xc0, 0xa0, 0x01, 0xc0)), 'the ask is C0 A0 01 C0');

// ── Reading answers among log lines ─────────────────────────────────────────
{
  const hash = destinations[0].material.slice(0, 16);
  hash[3] = 0xc0; hash[4] = 0xdb;   // bytes that need escaping
  const giveAnswer = concat(Uint8Array.of(ACCEPTED), hash);
  const askAnswer = concat(Uint8Array.of(READY), destinations[0].material, destinations[1].material);
  const log = (text) => new TextEncoder().encode(text);
  const stream = concat(
    log('[NOT] boot 0x1f\r\n'), frame(GIVE, giveAnswer),
    log('[NOT] [STAMP] announce stamp ... given over USB serial; announcing again\r\nünïcödé\r\n'),
    frame(ASK, askAnswer), log('more log'),
    frame(0x55, Uint8Array.of(1, 2)),                         // a command the page doesn't use
    frame(GIVE, Uint8Array.of(1, 2, 3)),                       // wrong length
    Uint8Array.of(0xc0, 0xa1, 0xdb, 0x00, 0xc0),               // a bad escape
    frame(ASK, Uint8Array.of(READY, 1, 2, 3)),                 // not a whole material
  );
  for (const chunkSize of [1, 7, stream.length]) {
    const reader = new FrameReader();
    const frames = [];
    for (let at = 0; at < stream.length; at += chunkSize) frames.push(...reader.push(stream.subarray(at, at + chunkSize)));
    check(frames.length === 2, `chunks of ${chunkSize}: two answers found among the log text (${frames.length})`);
    check(frames[0]?.command === GIVE && same(frames[0].payload, giveAnswer), `chunks of ${chunkSize}: the give answer, unescaped`);
    check(frames[1]?.command === ASK && same(frames[1].payload, askAnswer), `chunks of ${chunkSize}: the ask answer with both materials`);
  }
  const reader = new FrameReader();
  check(reader.push(concat(log('x'.repeat(5000)), Uint8Array.of(0xc0), log('y'.repeat(5000)))).length === 0, 'long log text yields nothing');
}

// ── The exchange against a stand-in board ───────────────────────────────────
// It keeps the materials that still need a stamp and answers as the
// firmware does: starting for the first `startingAsks` asks, then ready.
class Board {
  constructor(needed, { startingAsks = 0, silent = false } = {}) {
    this.needed = needed.map((d) => d.material);
    this.saved = [];
    this.startingAsks = startingAsks;
    this.silent = silent;
  }
  receive(bytes) {
    // FrameReader takes only the board's answers, so the page's frames are
    // read by hand here.
    for (const f of this.frames(bytes)) {
      if (this.silent) continue;
      if (f.command === ASK) {
        let payload;
        if (this.startingAsks > 0) { this.startingAsks--; payload = Uint8Array.of(STARTING); }
        else payload = concat(Uint8Array.of(READY), ...this.needed);
        this.answer(frame(ASK, payload));
      } else if (f.command === GIVE) {
        const hash = f.payload.slice(0, 16), stamp = f.payload.slice(16);
        const i = this.needed.findIndex((m) => same(m.slice(0, 16), hash));
        let answer = NOT_WAITING;
        if (i >= 0) answer = worth(this.needed[i], stamp, WORTH_25) ? ACCEPTED : NOT_WORTH;
        if (answer === ACCEPTED) { this.saved.push(toHex(hash)); this.needed.splice(i, 1); }
        this.answer(frame(GIVE, concat(Uint8Array.of(answer), hash)));
      }
    }
  }
  frames(bytes) {
    const out = [];
    let command = null, payload = [], escape = false;
    for (const b of bytes) {
      if (b === 0xc0) { if (command !== null) out.push({ command, payload: Uint8Array.from(payload) }); command = null; payload = []; continue; }
      if (command === null) { command = b; continue; }
      if (escape) { payload.push(b === 0xdc ? 0xc0 : 0xdb); escape = false; } else if (b === 0xdb) escape = true; else payload.push(b);
    }
    return out;
  }
  answer(bytes) {
    // Log text before and after, and the answer split in two reads.
    const text = new TextEncoder().encode('[NOT] log line\r\n');
    const all = concat(text, bytes, text);
    const half = all.length >> 1;
    setTimeout(() => { this.page.feed(all.subarray(0, half)); this.page.feed(all.subarray(half)); }, 5);
  }
}

function connect(board) {
  const page = new FrameLink(async (bytes) => board.receive(bytes));
  board.page = page;
  return page;
}

// One thread, from 300000 stamps before the vector's, so the test takes
// well under a second.
async function search(material, onTries) {
  const d = destinations.find((x) => same(x.material, material));
  const start = d.stamp.slice();
  for (let n = 0; n < 300000; n++) {
    for (let i = start.length - 1; i >= 0; i--) { start[i] = (start[i] - 1) & 0xff; if (start[i] !== 0xff) break; }
  }
  const s = new Search(material, start, WORTH_25);
  while (!s.run(100000)) { onTries(s.tries); await new Promise((r) => setTimeout(r, 0)); }
  return { stamp: s.found, tries: s.tries };
}

// Stands in for a search: the vector's stamp at once.
async function known(material) {
  const d = destinations.find((x) => same(x.material, material));
  return { stamp: d.stamp, tries: 1 };
}

{
  const board = new Board(destinations);
  const steps = [];
  const result = await runExchange(connect(board), { search: known, status: (e) => steps.push(e.step) });
  check(result.outcome === 'given', 'both stamps given: ' + result.outcome);
  check(result.results?.length === 2 && result.results.every((r) => r.answer === ACCEPTED), 'the board accepted both');
  check(board.saved.length === 2 && board.needed.length === 0, 'the board saved both');
  check(Array.isArray(result.left) && result.left.length === 0, 'asked again, the board lists nothing');
  check(steps[0] === 'asking' && steps.includes('searching') && steps.includes('giving') && steps.includes('given'), 'status steps: ' + [...new Set(steps)].join(' '));
}
{
  const board = new Board([destinations[1]], { startingAsks: 2 });
  const steps = [];
  const result = await runExchange(connect(board), { search: known, status: (e) => steps.push(e.step) });
  check(result.outcome === 'given' && result.results.length === 1 && result.results[0].answer === ACCEPTED, 'a board still starting is asked again until ready');
  check(steps.filter((x) => x === 'setup').length === 1, 'the page is told once that the board waits for setup');
}
{
  const board = new Board([]);
  const result = await runExchange(connect(board), { search: known });
  check(result.outcome === 'nothing', 'a board whose announces have stamps needs nothing: ' + result.outcome);
}
{
  const board = new Board(destinations, { silent: true });
  const t = Date.now();
  const result = await runExchange(connect(board), { search: known, answerWithinMs: 2500 });
  check(result.outcome === 'silent' && Date.now() - t < 5000, 'firmware without the exchange: silent, within the time given');
}
{
  const board = new Board(destinations, { startingAsks: 1000 });
  const result = await runExchange(connect(board), { search: known, answerWithinMs: 1500, readyWithinMs: 2500 });
  check(result.outcome === 'starting', 'a board that never gets ready: starting');
}
{
  // A search, one thread, for one material.
  const board = new Board([destinations[0]]);
  const result = await runExchange(connect(board), { search });
  check(result.outcome === 'given' && result.results[0].answer === ACCEPTED, 'a searched stamp is accepted');
  check(result.results[0].tries <= 300001, 'found by the vector\'s stamp at the latest');
}
{
  // The board refuses a stamp that isn't worth 25, and one for a hash it
  // doesn't list; the page's link reports what it said.
  const board = new Board([destinations[0]]);
  const page = connect(board);
  const hash = destinations[0].material.slice(0, 16);
  const bad = destinations[0].stamp.slice(); bad[0] ^= 1;
  let a = await page.request(GIVE, concat(hash, bad), 1000);
  check(a?.[0] === NOT_WORTH && board.needed.length === 1, 'a stamp not worth 25 is refused and nothing changes');
  a = await page.request(GIVE, concat(destinations[1].material.slice(0, 16), destinations[1].stamp), 1000);
  check(a?.[0] === NOT_WAITING, 'a stamp for an announce the board does not list is refused');
}

if (failures) { console.error(`test_stamp_exchange.mjs: ${failures} failures`); process.exit(1); }
console.log('test_stamp_exchange.mjs: ok');

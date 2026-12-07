// Runs the web flasher's exchange code (docs/stamp-exchange.js: FrameLink,
// FrameReader, runExchange) against a real board, through a command that
// passes bytes between its stdin/stdout and the board's serial port. For the
// bench, where the board hangs off another computer:
//
//   node tests/web/exchange_bridge.mjs ssh james@host \
//     python3 stamp_exchange.py --mac 14:C1:9F:CE:1B:E8 --bridge
//
// The page opens the port with Web Serial and searches in Web Workers; here
// the command stands in for the port, and node worker threads search with
// the same Search (docs/stamps.js). Exits 0 when the board took every stamp
// and lists none afterwards, or needed none.

import { spawn } from 'node:child_process';
import { availableParallelism } from 'node:os';
import { Worker, isMainThread, parentPort, workerData } from 'node:worker_threads';
import { Search, WORTH_25, STAMP_SIZE } from '../../docs/stamps.js';
import { FrameLink, runExchange, ACCEPTED } from '../../docs/stamp-exchange.js';
import { webcrypto } from 'node:crypto';

if (!isMainThread) {
  const { material, start } = workerData;
  const search = new Search(material, start, WORTH_25);
  let reported = 0;
  for (;;) {
    const found = search.run(250000);
    parentPort.postMessage({ tries: search.tries - reported, stamp: found ? search.found : null });
    reported = search.tries;
    if (found) break;
  }
} else {
  const command = process.argv.slice(2);
  if (command.length === 0) {
    console.error('usage: node tests/web/exchange_bridge.mjs <command that bridges the board\'s serial port>');
    process.exit(2);
  }

  function search(material, onTries) {
    const cores = availableParallelism();
    return new Promise((resolve) => {
      const workers = [];
      let total = 0;
      for (let i = 0; i < cores; i++) {
        const start = webcrypto.getRandomValues(new Uint8Array(STAMP_SIZE));
        const worker = new Worker(new URL(import.meta.url), { workerData: { material, start } });
        worker.on('message', (m) => {
          total += m.tries;
          if (m.stamp) {
            for (const w of workers) w.terminate();
            resolve({ stamp: m.stamp, tries: total });
          } else {
            onTries(total);
          }
        });
        workers.push(worker);
      }
    });
  }

  const child = spawn(command[0], command.slice(1), { stdio: ['pipe', 'pipe', 'inherit'] });
  const link = new FrameLink((bytes) => new Promise((resolve) => child.stdin.write(bytes, resolve)));
  let text = '';
  child.stdout.on('data', (chunk) => {
    link.feed(chunk);
    text += chunk.toString('latin1');
    let i;
    while ((i = text.indexOf('\n')) >= 0) {
      const line = text.slice(0, i).replace(/\r$/, '');
      text = text.slice(i + 1);
      const at = line.indexOf('[STAMP]');
      if (at >= 0) console.log('  board: ' + line.slice(Math.max(0, line.lastIndexOf('[', at - 2))));
    }
  });

  let lastShown = 0;
  const result = await runExchange(link, {
    search,
    status(e) {
      if (e.step === 'searching') {
        if (Date.now() - lastShown < 1000) return;
        lastShown = Date.now();
      }
      const { step, ...rest } = e;
      console.log(step, JSON.stringify(rest));
    },
  });
  console.log('result', JSON.stringify(result));
  child.stdin.end();
  child.kill();
  const ok = result.outcome === 'nothing'
    || (result.outcome === 'given' && result.results.every((r) => r.answer === ACCEPTED) && result.left?.length === 0);
  process.exit(ok ? 0 : 1);
}

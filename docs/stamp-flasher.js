// The flasher pages' last step: once the board restarts with its new
// firmware, give it the stamps for its own announces (stamp-exchange.js).
// The board would otherwise find them itself, which takes it far longer
// (RETICULUM_BEHAVIOUR.md §10.5).

import { FrameLink, runExchange, searchWithWorkers, ACCEPTED, NOT_WORTH, NOT_WAITING } from './stamp-exchange.js';

// The firmware's serial speed (Config.h serial_baudrate).
const BAUD = 115200;

const pause = (ms) => new Promise((r) => setTimeout(r, ms));

// Keeps the board's port open, finding it again by its USB IDs each time
// the board restarts (after flashing, and after its setup), and feeds what
// it reads to link.
class BoardPort {
  constructor(info) {
    this.info = info;
    this.port = null;
    this.reader = null;
    this.stopped = false;
    this.link = new FrameLink((bytes) => this.write(bytes));
    this.done = this.run();
  }

  async find() {
    const ports = await navigator.serial.getPorts();
    const want = this.info;
    return ports.find((p) => {
      const i = p.getInfo();
      return want && i.usbVendorId === want.usbVendorId && i.usbProductId === want.usbProductId;
    }) || (ports.length === 1 ? ports[0] : null);
  }

  async run() {
    while (!this.stopped) {
      const port = await this.find();
      if (!port) { await pause(500); continue; }
      try {
        await port.open({ baudRate: BAUD });
      } catch (_) {
        await pause(500);   // not back yet
        continue;
      }
      // Leave the reset lines alone, so opening the port doesn't restart
      // the board or put it in its bootloader.
      try { await port.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch (_) {}
      this.port = port;
      try {
        this.reader = port.readable.getReader();
        for (;;) {
          const { value, done } = await this.reader.read();
          if (done) break;
          this.link.feed(value);
        }
      } catch (_) { /* the board restarted or was unplugged */ }
      try { this.reader.releaseLock(); } catch (_) {}
      try { await port.close(); } catch (_) {}
      this.reader = null;
      this.port = null;
      if (!this.stopped) await pause(500);
    }
  }

  // While the board is away the frame is dropped: an ask is sent again
  // after a second without an answer.
  async write(bytes) {
    if (!this.port || !this.port.writable) return;
    const writer = this.port.writable.getWriter();
    try { await writer.write(bytes); } finally { writer.releaseLock(); }
  }

  async stop() {
    this.stopped = true;
    if (this.reader) { try { await this.reader.cancel(); } catch (_) {} }
    await this.done;
  }
}

const millions = (n) => (n / 1e6).toFixed(1) + ' million';

// Starts the exchange with the board whose port had USB IDs info.
//   show(kind, html): the page's status line ('info', 'ok' or 'err').
//   log(text): the page's console.
//   setup: what to tell the user if the board waits to be set up.
//   waiting: what to tell the user until the board first answers.
//   answerWithinMs: how long that may take before the page decides the
//     firmware has no stamp exchange.
// Returns { stop }, which ends it and frees the port (before Detect
// opens it again).
export function giveStamps(info, { show, log, setup, waiting = 'asking the board which of its announces need one&hellip;', answerWithinMs = 30000 }) {
  const board = new BoardPort(info);
  const abort = new AbortController();
  const cores = Math.max(1, navigator.hardwareConcurrency || 4);
  const closing = 'If you close this page, the board finds its stamps itself; that takes it much longer.';

  function status(e) {
    const which = e.count > 1 ? ` ${e.index + 1} of ${e.count}` : '';
    if (e.step === 'asking') {
      show('info', `Stamps: ${waiting}`);
    } else if (e.step === 'setup') {
      log('Stamps: the board waits to be set up.');
      show('info', `Stamps: ${setup} ${closing}`);
    } else if (e.step === 'searching') {
      const so_far = e.tries > 0
        ? `: ${millions(e.tries)} tries in ${(e.ms / 1000).toFixed(1)} s, ${millions(e.tries / (e.ms / 1000))} a second`
        : '';
      show('info', `Stamps: finding stamp${which} on ${cores} cores${so_far}. ` +
        `A stamp takes about 34 million tries on average. ${closing}`);
    } else if (e.step === 'giving') {
      log(`Stamps: found stamp${which} for ${e.hash} in ${(e.ms / 1000).toFixed(1)} s, ${e.tries.toLocaleString()} tries; giving it to the board.`);
    } else if (e.step === 'given') {
      const said = { [ACCEPTED]: 'accepted it', [NOT_WORTH]: 'refused it as not worth 25', [NOT_WAITING]: 'refused it: it no longer waits for that stamp' };
      log(`Stamps: the board ${e.answer === null ? 'did not answer' : said[e.answer] || 'answered ' + e.answer} (${e.hash}).`);
    }
  }

  async function exchange() {
    try {
      const result = await runExchange(board.link, { search: searchWithWorkers, status, signal: abort.signal, answerWithinMs });
      if (result.outcome === 'silent') {
        log('Stamps: no answer from the board.');
        show('info', 'Stamps: this firmware doesn\'t take stamps from the page. The board finds them itself.');
      } else if (result.outcome === 'starting') {
        show('info', 'Stamps: the board wasn\'t set up while this page waited. It finds its stamps itself once it is.');
      } else if (result.outcome === 'nothing') {
        log('Stamps: the board needs none.');
        show('ok', '&#10003; Stamps: the board\'s announces already have them.');
      } else {
        const accepted = result.results.filter((r) => r.answer === ACCEPTED).length;
        const left = result.left === null ? null : result.left.length;
        if (accepted === result.results.length && left === 0) {
          const what = accepted === 1 ? 'its stamp' : accepted === 2 ? 'both stamps' : `all ${accepted} stamps`;
          show('ok', `&#10003; Stamps: the board took ${what} and announces with ${accepted === 1 ? 'it' : 'them'} now.`);
        } else {
          show('err', `Stamps: the board took ${accepted} of ${result.results.length}` +
            (left ? ` and still needs ${left}` : '') + '. It finds the rest itself.');
        }
      }
    } catch (err) {
      if (!abort.signal.aborted) {
        log('Stamps: ' + (err instanceof Error ? err.message : String(err)));
        show('err', 'Stamps: stopped. The board finds them itself.');
      }
    } finally {
      await board.stop();
    }
  }

  const running = exchange();
  return {
    async stop() {
      abort.abort();
      await board.stop();
      await running;
    },
  };
}

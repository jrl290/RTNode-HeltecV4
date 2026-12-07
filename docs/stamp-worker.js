// One core's share of a stamp search (stamps.js). The page starts one of
// these per core, each counting up from its own random stamp, and stops
// them all once one finds a stamp.
import { Search } from './stamps.js';

// Under a tenth of a second on one core of an M1 (3.2 million tries a
// second in node).
const BATCH = 250000;

self.onmessage = (event) => {
  const { material, start, target } = event.data;
  const search = new Search(material, start, target);
  let reported = 0;
  for (;;) {
    const found = search.run(BATCH);
    self.postMessage({ tries: search.tries - reported, stamp: found ? search.found : null });
    reported = search.tries;
    if (found) return;
  }
};

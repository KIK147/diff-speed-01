const FORMAT_HEADER = 'makefun-diff/1';
const CONTEXT_LINES = 3;

const OP_KEEP = 0;
const OP_DELETE = 1;
const OP_INSERT = 2;

/**
 * Split text into lines delimited strictly after '\n'.
 * A trailing segment without '\n' is retained as its own line; empty text has 0 lines.
 */
function splitLines(text) {
  const len = text.length;
  if (len === 0) return [];
  const lines = [];
  let pos = 0;
  while (pos < len) {
    const nl = text.indexOf('\n', pos);
    if (nl === -1) {
      lines.push(text.slice(pos));
      break;
    }
    lines.push(text.slice(pos, nl + 1));
    pos = nl + 1;
  }
  return lines;
}

/**
 * Run Myers's greedy search with makefun-diff's exact boundary and tie-break rules:
 * - Never step past oldLen or newLen.
 * - Never prune edge diagonals.
 * - On equal x reach, prefer deletion (k - 1) over insertion (k + 1).
 * Returns flat op/count pairs in forward order as [op0, count0, op1, count1, ...].
 */
function myersMiddle(oldLines, newLines, prefix, oldLen, newLen) {
  // Intern old middle lines to 1-based integer IDs; unseen new lines get 0.
  const lineToId = new Map();
  const aIds = new Int32Array(oldLen);
  let nextId = 1;
  for (let i = 0; i < oldLen; i++) {
    const line = oldLines[prefix + i];
    let id = lineToId.get(line);
    if (id === undefined) {
      id = nextId++;
      lineToId.set(line, id);
    }
    aIds[i] = id;
  }
  const bIds = new Int32Array(newLen);
  for (let i = 0; i < newLen; i++) {
    const id = lineToId.get(newLines[prefix + i]);
    bIds[i] = id === undefined ? 0 : id;
  }

  const maxEdit = oldLen + newLen;
  const trace = [];

  // d = 0, diagonal k = 0
  let x0 = 0;
  while (x0 < oldLen && x0 < newLen && aIds[x0] === bIds[x0]) x0++;
  trace.push(Int32Array.of(x0));
  if (x0 >= oldLen && x0 >= newLen) {
    return x0 > 0 ? [OP_KEEP, x0] : [];
  }

  let finalD = -1;
  let finalK = 0;

  for (let d = 1; d <= maxEdit; d++) {
    const prev = trace[d - 1];
    const curr = new Int32Array(d + 1);
    let done = false;

    for (let idx = 0; idx <= d; idx++) {
      const k = -d + (idx << 1);
      const rx = idx > 0 ? prev[idx - 1] : -1;
      const ax = idx < d ? prev[idx] : -1;

      const canDel = rx >= 0 && rx < oldLen;
      const canIns = ax >= 0 && ax - k <= newLen;

      if (!canDel && !canIns) {
        curr[idx] = -1;
        continue;
      }

      const byDel = canDel ? rx + 1 : -1;
      const byIns = canIns ? ax : -1;
      let x = byDel >= byIns ? byDel : byIns;
      let y = x - k;

      while (x < oldLen && y < newLen && aIds[x] === bIds[y]) {
        x++;
        y++;
      }

      curr[idx] = x;
      if (x >= oldLen && y >= newLen) {
        finalD = d;
        finalK = k;
        done = true;
        break;
      }
    }

    trace.push(curr);
    if (done) break;
  }

  if (finalD === -1) {
    throw new Error('Myers search failed to reach both ends');
  }

  // Backtrack from (finalD, finalK) to d = 0, recording ops in reverse order.
  const revOps = [];
  const revCounts = [];
  let k = finalK;
  let x = oldLen;

  const pushRev = (op, count) => {
    if (count <= 0) return;
    const last = revOps.length - 1;
    if (last >= 0 && revOps[last] === op) {
      revCounts[last] += count;
    } else {
      revOps.push(op);
      revCounts.push(count);
    }
  };

  for (let d = finalD; d >= 1; d--) {
    const idx = (k + d) >> 1;
    const prev = trace[d - 1];
    const rx = idx > 0 ? prev[idx - 1] : -1;
    const ax = idx < d ? prev[idx] : -1;

    const canDel = rx >= 0 && rx < oldLen;
    const canIns = ax >= 0 && ax - k <= newLen;
    const byDel = canDel ? rx + 1 : -1;
    const byIns = canIns ? ax : -1;

    if (byDel >= byIns) {
      pushRev(OP_KEEP, x - byDel);
      pushRev(OP_DELETE, 1);
      k -= 1;
      x = rx;
    } else {
      pushRev(OP_KEEP, x - byIns);
      pushRev(OP_INSERT, 1);
      k += 1;
      x = ax;
    }
  }

  if (x > 0) {
    pushRev(OP_KEEP, x);
  }

  const flat = new Array(revOps.length * 2);
  for (let i = revOps.length - 1, j = 0; i >= 0; i--, j += 2) {
    flat[j] = revOps[i];
    flat[j + 1] = revCounts[i];
  }
  return flat;
}

function formatLine(prefixChar, line) {
  return line.charCodeAt(line.length - 1) === 10
    ? `${prefixChar}${line}`
    : `${prefixChar}${line}\n%\n`;
}

/**
 * Compute makefun-diff/1 patch for { old, new }.
 */
export function run(input) {
  if (input === null || typeof input !== 'object' || typeof input.old !== 'string' || typeof input.new !== 'string') {
    throw new TypeError('Input must be { old: string, new: string }');
  }

  const oldLines = splitLines(input.old);
  const newLines = splitLines(input.new);
  const n = oldLines.length;
  const m = newLines.length;

  let prefix = 0;
  const minLen = n < m ? n : m;
  while (prefix < minLen && oldLines[prefix] === newLines[prefix]) {
    prefix++;
  }

  let suffix = 0;
  const maxSuffix = minLen - prefix;
  while (suffix < maxSuffix && oldLines[n - 1 - suffix] === newLines[m - 1 - suffix]) {
    suffix++;
  }

  const midOldLen = n - prefix - suffix;
  const midNewLen = m - prefix - suffix;

  if (midOldLen === 0 && midNewLen === 0) {
    return `${FORMAT_HEADER} old=${n} new=${m} hunks=0 deleted=0 inserted=0\n`;
  }

  const changes = [];
  let deleted = 0;
  let inserted = 0;

  if (midOldLen === 0) {
    changes.push({ o: prefix, p: prefix, dels: 0, ins: midNewLen });
    inserted = midNewLen;
  } else if (midNewLen === 0) {
    changes.push({ o: prefix, p: prefix, dels: midOldLen, ins: 0 });
    deleted = midOldLen;
  } else {
    const midRuns = myersMiddle(oldLines, newLines, prefix, midOldLen, midNewLen);
    let o = prefix;
    let p = prefix;
    for (let i = 0; i < midRuns.length; i += 2) {
      const op = midRuns[i];
      const count = midRuns[i + 1];
      if (op === OP_KEEP) {
        o += count;
        p += count;
        continue;
      }
      let cur = changes.length > 0 ? changes[changes.length - 1] : undefined;
      if (cur === undefined || cur.o + cur.dels !== o || cur.p + cur.ins !== p) {
        cur = { o, p, dels: 0, ins: 0 };
        changes.push(cur);
      }
      if (op === OP_DELETE) {
        cur.dels += count;
        o += count;
        deleted += count;
      } else {
        cur.ins += count;
        p += count;
        inserted += count;
      }
    }
  }

  // Group change runs separated by at most 2 * CONTEXT_LINES kept lines into hunks.
  const hunks = [];
  for (let i = 0; i < changes.length; i++) {
    const c = changes[i];
    if (hunks.length > 0) {
      const h = hunks[hunks.length - 1];
      const prev = h[h.length - 1];
      if (c.o - (prev.o + prev.dels) <= 2 * CONTEXT_LINES) {
        h.push(c);
        continue;
      }
    }
    hunks.push([c]);
  }

  const out = [
    `${FORMAT_HEADER} old=${n} new=${m} hunks=${hunks.length} deleted=${deleted} inserted=${inserted}\n`,
  ];

  for (let hi = 0; hi < hunks.length; hi++) {
    const h = hunks[hi];
    const first = h[0];
    const last = h[h.length - 1];
    const oldStart = first.o > CONTEXT_LINES ? first.o - CONTEXT_LINES : 0;
    const newStart = first.p - (first.o - oldStart);
    const remAfter = n - (last.o + last.dels);
    const after = remAfter < CONTEXT_LINES ? remAfter : CONTEXT_LINES;
    const oldEnd = last.o + last.dels + after;
    const newEnd = last.p + last.ins + after;

    out.push(`@ ${oldStart + 1} ${oldEnd - oldStart} ${newStart + 1} ${newEnd - newStart}\n`);

    let at = oldStart;
    for (let ci = 0; ci < h.length; ci++) {
      const c = h[ci];
      while (at < c.o) {
        out.push(formatLine('=', oldLines[at++]));
      }
      for (let i = 0; i < c.dels; i++) {
        out.push(formatLine('-', oldLines[c.o + i]));
      }
      for (let i = 0; i < c.ins; i++) {
        out.push(formatLine('+', newLines[c.p + i]));
      }
      at = c.o + c.dels;
    }
    while (at < oldEnd) {
      out.push(formatLine('=', oldLines[at++]));
    }
  }

  return out.join('');
}

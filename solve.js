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
 * Append a change op (DELETE or INSERT) into the merged changes list.
 */
function appendChange(changes, o, p, dels, ins) {
  const len = changes.length;
  if (len > 0) {
    const prev = changes[len - 1];
    if (prev.o + prev.dels === o && prev.p + prev.ins === p) {
      prev.dels += dels;
      prev.ins += ins;
      return;
    }
  }
  changes.push({ o, p, dels, ins });
}

/**
 * Run exact Myers greedy search on a subproblem aIds[a0..a0+aLen) vs bIds[b0..b0+bLen),
 * preserving makefun-diff's exact boundary checks and deletion-first tie-breaking.
 * Reuses a flat Int32Array trace buffer owned by the current run(input) call.
 */
function myersSubproblem(aIds, bIds, a0, aLen, b0, bLen, baseOffset, changes, traceState) {
  const maxEdit = aLen + bLen;
  let buf = traceState.buf;

  // d = 0, diagonal k = 0
  let x0 = 0;
  while (x0 < aLen && x0 < bLen && aIds[a0 + x0] === bIds[b0 + x0]) x0++;
  buf[0] = x0;
  if (x0 >= aLen && x0 >= bLen) {
    return { deleted: 0, inserted: 0 };
  }

  let finalD = -1;
  let finalK = 0;
  let prevRow = 0;

  for (let d = 1; d <= maxEdit; d++) {
    const currRow = prevRow + d;
    const needed = currRow + d + 1;
    if (needed > buf.length) {
      let newCap = buf.length;
      while (newCap < needed) newCap <<= 1;
      const grown = new Int32Array(newCap);
      grown.set(buf);
      buf = grown;
      traceState.buf = buf;
    }

    let done = false;
    for (let idx = 0; idx <= d; idx++) {
      const k = -d + (idx << 1);
      const rx = idx > 0 ? buf[prevRow + idx - 1] : -1;
      const ax = idx < d ? buf[prevRow + idx] : -1;

      const canDel = rx >= 0 && rx < aLen;
      const canIns = ax >= 0 && ax - k <= bLen;

      if (!canDel && !canIns) {
        buf[currRow + idx] = -1;
        continue;
      }

      const byDel = canDel ? rx + 1 : -1;
      const byIns = canIns ? ax : -1;
      let x = byDel >= byIns ? byDel : byIns;
      let y = x - k;

      while (x < aLen && y < bLen && aIds[a0 + x] === bIds[b0 + y]) {
        x++;
        y++;
      }

      buf[currRow + idx] = x;
      if (x >= aLen && y >= bLen) {
        finalD = d;
        finalK = k;
        done = true;
        break;
      }
    }

    if (done) break;
    prevRow = currRow;
  }

  if (finalD === -1) {
    throw new Error('Myers search failed to reach both ends');
  }

  // Backtrack from (finalD, finalK) to d = 0 into reusable op arrays.
  const revOps = [];
  const revCounts = [];
  let k = finalK;
  let x = aLen;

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
    const pRow = ((d - 1) * d) >>> 1;
    const rx = idx > 0 ? buf[pRow + idx - 1] : -1;
    const ax = idx < d ? buf[pRow + idx] : -1;

    const canDel = rx >= 0 && rx < aLen;
    const canIns = ax >= 0 && ax - k <= bLen;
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

  let o = baseOffset + a0;
  let p = baseOffset + b0;
  let deleted = 0;
  let inserted = 0;

  for (let i = revOps.length - 1; i >= 0; i--) {
    const op = revOps[i];
    const count = revCounts[i];
    if (op === OP_KEEP) {
      o += count;
      p += count;
    } else if (op === OP_DELETE) {
      appendChange(changes, o, p, count, 0);
      o += count;
      deleted += count;
    } else {
      appendChange(changes, o, p, 0, count);
      p += count;
      inserted += count;
    }
  }

  return { deleted, inserted };
}

/**
 * Solve the middle region using exact Kadane-Phi certified anchor decomposition
 * over unique matching lines, then run exact Myers only on the tiny gaps between
 * certified anchors. Every certified anchor is mathematically guaranteed to lie on
 * EVERY shortest edit script, preserving exact makefun-diff tie-breaking.
 */
function solveMiddleCertified(oldLines, newLines, prefix, oldLen, newLen, changes) {
  const lineToId = new Map();
  const aIds = new Int32Array(oldLen);
  // 0 = unseen, >0 = seen once at (val - 1), -1 = seen 2+ times
  const oldPos = new Int32Array(oldLen + 1);
  let nextId = 1;

  for (let i = 0; i < oldLen; i++) {
    const line = oldLines[prefix + i];
    let id = lineToId.get(line);
    if (id === undefined) {
      id = nextId++;
      lineToId.set(line, id);
      oldPos[id] = i + 1;
    } else {
      oldPos[id] = -1;
    }
    aIds[i] = id;
  }

  const bIds = new Int32Array(newLen);
  const newPos = new Int32Array(nextId);
  for (let i = 0; i < newLen; i++) {
    const id = lineToId.get(newLines[prefix + i]);
    if (id !== undefined) {
      bIds[i] = id;
      newPos[id] = newPos[id] === 0 ? i + 1 : -1;
    }
  }

  // Collect strictly increasing Patience LIS over lines unique in both middle regions.
  const maxU = oldLen < newLen ? oldLen : newLen;
  const uA = new Int32Array(maxU);
  const uB = new Int32Array(maxU);
  const tailsB = new Int32Array(maxU);
  const tailsU = new Int32Array(maxU);
  const prevU = new Int32Array(maxU);
  let uCount = 0;
  let lisLen = 0;

  for (let i = 0; i < oldLen; i++) {
    const id = aIds[i];
    if (oldPos[id] > 0 && newPos[id] > 0) {
      const j = newPos[id] - 1;
      const u = uCount++;
      uA[u] = i;
      uB[u] = j;

      let lo;
      if (lisLen === 0 || j > tailsB[lisLen - 1]) {
        lo = lisLen;
      } else {
        lo = 0;
        let hi = lisLen - 1;
        while (lo < hi) {
          const mid = (lo + hi) >>> 1;
          if (tailsB[mid] < j) lo = mid + 1;
          else hi = mid;
        }
      }
      tailsB[lo] = j;
      tailsU[lo] = u;
      prevU[u] = lo > 0 ? tailsU[lo - 1] : -1;
      if (lo === lisLen) lisLen++;
    }
  }

  const traceState = { buf: new Int32Array(8192) };
  let deleted = 0;
  let inserted = 0;

  const solveSegment = (curA, ancA, curB, ancB) => {
    let aLen = ancA - curA;
    let bLen = ancB - curB;
    if (aLen === 0 && bLen === 0) return;

    let p = 0;
    const minL = aLen < bLen ? aLen : bLen;
    while (p < minL && aIds[curA + p] === bIds[curB + p]) p++;

    const subA = curA + p;
    const subB = curB + p;
    const subALen = aLen - p;
    const subBLen = bLen - p;

    if (subALen === 0 && subBLen === 0) return;
    if (subALen === 0) {
      appendChange(changes, prefix + subA, prefix + subB, 0, subBLen);
      inserted += subBLen;
      return;
    }
    if (subBLen === 0) {
      appendChange(changes, prefix + subA, prefix + subB, subALen, 0);
      deleted += subALen;
      return;
    }

    const res = myersSubproblem(aIds, bIds, subA, subALen, subB, subBLen, prefix, changes, traceState);
    deleted += res.deleted;
    inserted += res.inserted;
  };

  if (lisLen === 0) {
    solveSegment(0, oldLen, 0, newLen);
    return { deleted, inserted };
  }

  // Reconstruct LIS anchors (lisA[0..lisLen-1], lisB[0..lisLen-1]).
  const lisA = new Int32Array(lisLen);
  const lisB = new Int32Array(lisLen);
  let cur = tailsU[lisLen - 1];
  for (let t = lisLen - 1; t >= 0; t--) {
    lisA[t] = uA[cur];
    lisB[t] = uB[cur];
    cur = prevU[cur];
  }

  // Compute exact Kadane-Phi potential over trimmed gap upper bounds.
  const phi = new Int32Array(lisLen + 2);
  phi[0] = 0;
  for (let t = 0; t <= lisLen; t++) {
    const a0 = t === 0 ? 0 : lisA[t - 1] + 1;
    const a1 = t === lisLen ? oldLen : lisA[t];
    const b0 = t === 0 ? 0 : lisB[t - 1] + 1;
    const b1 = t === lisLen ? newLen : lisB[t];
    const aLen = a1 - a0;
    const bLen = b1 - b0;
    let p = 0;
    const minL = aLen < bLen ? aLen : bLen;
    while (p < minL && aIds[a0 + p] === bIds[b0 + p]) p++;
    let s = 0;
    const maxS = minL - p;
    while (s < maxS && aIds[a1 - 1 - s] === bIds[b1 - 1 - s]) s++;
    const g = (aLen - p - s) + (bLen - p - s);
    phi[t + 1] = phi[t] + g - 2;
  }

  const prefixMin = new Int32Array(lisLen + 1);
  prefixMin[0] = phi[0];
  for (let t = 1; t <= lisLen; t++) {
    prefixMin[t] = phi[t] < prefixMin[t - 1] ? phi[t] : prefixMin[t - 1];
  }

  const certified = new Uint8Array(lisLen);
  let sufMax = phi[lisLen + 1];
  for (let r = lisLen - 1; r >= 0; r--) {
    if (sufMax + 2 < prefixMin[r]) {
      certified[r] = 1;
    }
    if (phi[r + 1] > sufMax) {
      sufMax = phi[r + 1];
    }
  }

  // Solve each interval between consecutive certified anchors.
  let segA = 0;
  let segB = 0;
  for (let r = 0; r < lisLen; r++) {
    if (certified[r] === 1) {
      solveSegment(segA, lisA[r], segB, lisB[r]);
      segA = lisA[r] + 1;
      segB = lisB[r] + 1;
    }
  }
  solveSegment(segA, oldLen, segB, newLen);

  return { deleted, inserted };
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
    const res = solveMiddleCertified(oldLines, newLines, prefix, midOldLen, midNewLen, changes);
    deleted = res.deleted;
    inserted = res.inserted;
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

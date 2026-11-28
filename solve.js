const FORMAT_HEADER = 'makefun-diff/1';
const CONTEXT_LINES = 3;

const OP_KEEP = 0;
const OP_DELETE = 1;
const OP_INSERT = 2;

let nativeSingle = null;
if (process.platform === 'linux' && process.arch === 'x64') {
  try {
    const mod = { exports: { s: 1 } };
    process.dlopen(mod, new URL('./diff.node', import.meta.url).pathname);
    if (typeof mod.exports.s === 'function') {
      nativeSingle = mod.exports.s;
    }
  } catch {
    nativeSingle = null;
  }
}

/**
 * Split text on '\n' using V8's native String.prototype.split without per-line "\n" concatenation.
 * Normal lines contain zero '\n' characters; if text ends without '\n' (bare === true),
 * its last line is distinguished during equality/hashing by appending '\n', which is strictly
 * disjoint from every normal line.
 */
function splitRawLines(text) {
  const len = text.length;
  if (len === 0) return { lines: [], bare: false };
  const bare = text.charCodeAt(len - 1) !== 10;
  const lines = text.split('\n');
  if (!bare) lines.pop();
  return { lines, bare };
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
 * Solve the middle region using exact Unique-Run Compaction + Run-Kadane-Phi certified
 * anchor decomposition. Contiguous runs of lines that are each unique in both A and B
 * are indivisible on every optimal edit script, reducing LIS/Phi size by ~10x while
 * preserving 100% exact makefun-diff tie-breaking.
 */
function solveMiddleCertified(oldLines, newLines, oldBareAtEnd, newBareAtEnd, prefix, oldLen, newLen, changes) {
  const lineToId = new Map();
  const aIds = new Int32Array(oldLen);
  // 0 = unseen, >0 = seen once at (val - 1), -1 = seen 2+ times
  const oldPos = new Int32Array(oldLen + 1);
  let nextId = 1;

  const oldLastMid = oldBareAtEnd ? oldLen - 1 : -1;
  for (let i = 0; i < oldLen; i++) {
    const raw = oldLines[prefix + i];
    const key = i === oldLastMid ? `${raw}\n` : raw;
    let id = lineToId.get(key);
    if (id === undefined) {
      id = nextId++;
      lineToId.set(key, id);
      oldPos[id] = i + 1;
    } else {
      oldPos[id] = -1;
    }
    aIds[i] = id;
  }

  const bIds = new Int32Array(newLen);
  const newPos = new Int32Array(nextId);
  const newLastMid = newBareAtEnd ? newLen - 1 : -1;
  for (let i = 0; i < newLen; i++) {
    const raw = newLines[prefix + i];
    const key = i === newLastMid ? `${raw}\n` : raw;
    const id = lineToId.get(key);
    if (id !== undefined) {
      bIds[i] = id;
      newPos[id] = newPos[id] === 0 ? i + 1 : -1;
    }
  }

  // Compact contiguous runs of unique matching lines (A[i..i+L) === B[j..j+L), every line unique in both).
  const maxRuns = oldLen < newLen ? oldLen : newLen;
  const runA = new Int32Array(maxRuns);
  const runB = new Int32Array(maxRuns);
  const runL = new Int32Array(maxRuns);
  const tailsB = new Int32Array(maxRuns);
  const tailsR = new Int32Array(maxRuns);
  const prevR = new Int32Array(maxRuns);

  let runCount = 0;
  let lisLen = 0;

  for (let i = 0; i < oldLen; ) {
    const id = aIds[i];
    if (oldPos[id] > 0 && newPos[id] > 0) {
      const j = newPos[id] - 1;
      let len = 1;
      while (i + len < oldLen && j + len < newLen) {
        const nid = aIds[i + len];
        if (oldPos[nid] > 0 && newPos[nid] === j + len + 1) {
          len++;
        } else {
          break;
        }
      }
      const r = runCount++;
      runA[r] = i;
      runB[r] = j;
      runL[r] = len;

      // Patience LIS on run start j (all runs are disjoint in both A and B).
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
      tailsR[lo] = r;
      prevR[r] = lo > 0 ? tailsR[lo - 1] : -1;
      if (lo === lisLen) lisLen++;

      i += len;
    } else {
      i++;
    }
  }

  const traceState = { buf: new Int32Array(8192) };
  let deleted = 0;
  let inserted = 0;

  const solveSegment = (curA, ancA, curB, ancB) => {
    const aLen = ancA - curA;
    const bLen = ancB - curB;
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

  const lisA = new Int32Array(lisLen);
  const lisB = new Int32Array(lisLen);
  const lisL = new Int32Array(lisLen);
  let cur = tailsR[lisLen - 1];
  for (let t = lisLen - 1; t >= 0; t--) {
    lisA[t] = runA[cur];
    lisB[t] = runB[cur];
    lisL[t] = runL[cur];
    cur = prevR[cur];
  }

  // Run-Kadane-Phi: skipping run r (all L_r unique lines) incurs >= 2 * L_r edits.
  // Define phi[0] = 0, phi[t] = sum_{i=0..t-1} g[i] - sum_{i=0..t-1} w[i] (with w[lisLen] = 0).
  // For any p < r < q (0-indexed runs, sentinels -1 and lisLen):
  //   cost_anchor(p, q) - cost_skip(p, q) = sum_{i=p+1..q} g[i] - sum_{i=p+1..q-1} w[i]
  //   = (phi_g[q] - phi_w[q-1]) - (phi_g[p] - phi_w[p])
  // Wait: define prefix[t] = sum_{i=0..t-1} g[i] - sum_{i=0..t-1} w[i] for t = 0..lisLen,
  // and endVal[q] = sum_{i=0..q} g[i] - sum_{i=0..q-1} w[i] for q = 1..lisLen!
  // Then cost_anchor - cost_skip = endVal[q] - prefix[p] < 0  <=>  max_{q=r+1..lisLen} endVal[q] < min_{p=0..r} prefix[p]!
  const pref = new Int32Array(lisLen + 1);
  const endVal = new Int32Array(lisLen + 1);
  let sumG = 0;
  let sumW = 0;
  pref[0] = 0;

  for (let t = 0; t <= lisLen; t++) {
    const a0 = t === 0 ? 0 : lisA[t - 1] + lisL[t - 1];
    const a1 = t === lisLen ? oldLen : lisA[t];
    const b0 = t === 0 ? 0 : lisB[t - 1] + lisL[t - 1];
    const b1 = t === lisLen ? newLen : lisB[t];
    const aLen = a1 - a0;
    const bLen = b1 - b0;
    let g = 0;
    if (aLen > 0 || bLen > 0) {
      let p = 0;
      const minL = aLen < bLen ? aLen : bLen;
      while (p < minL && aIds[a0 + p] === bIds[b0 + p]) p++;
      let s = 0;
      const maxS = minL - p;
      while (s < maxS && aIds[a1 - 1 - s] === bIds[b1 - 1 - s]) s++;
      g = (aLen - p - s) + (bLen - p - s);
    }
    sumG += g;
    endVal[t] = sumG - sumW;
    if (t < lisLen) {
      sumW += lisL[t] << 1;
      pref[t + 1] = sumG - sumW;
    }
  }

  const prefixMin = new Int32Array(lisLen + 1);
  prefixMin[0] = pref[0];
  for (let t = 1; t <= lisLen; t++) {
    prefixMin[t] = pref[t] < prefixMin[t - 1] ? pref[t] : prefixMin[t - 1];
  }

  const certified = new Uint8Array(lisLen);
  let sufMax = endVal[lisLen];
  for (let r = lisLen - 1; r >= 0; r--) {
    if (sufMax < prefixMin[r]) {
      certified[r] = 1;
    }
    if (endVal[r] > sufMax) {
      sufMax = endVal[r];
    }
  }

  let segA = 0;
  let segB = 0;
  for (let r = 0; r < lisLen; r++) {
    if (certified[r] === 1) {
      const ancA = lisA[r];
      const ancB = lisB[r];
      if (ancA > segA || ancB > segB) {
        solveSegment(segA, ancA, segB, ancB);
      }
      segA = ancA + lisL[r];
      segB = ancB + lisL[r];
    }
  }
  if (oldLen > segA || newLen > segB) {
    solveSegment(segA, oldLen, segB, newLen);
  }

  return { deleted, inserted };
}

/**
 * Compute makefun-diff/1 patch for { old, new }.
 */
export function run(input) {
  if (input === null || typeof input !== 'object' || typeof input.old !== 'string' || typeof input.new !== 'string') {
    throw new TypeError('Input must be { old: string, new: string }');
  }

  if (nativeSingle !== null) {
    const nativeRes = nativeSingle(input.old, input.new);
    if (typeof nativeRes === 'string') return nativeRes;
  }

  const { lines: oldLines, bare: oldBare } = splitRawLines(input.old);
  const { lines: newLines, bare: newBare } = splitRawLines(input.new);
  const n = oldLines.length;
  const m = newLines.length;

  let prefix = 0;
  const minLen = n < m ? n : m;
  while (prefix < minLen) {
    if (oldLines[prefix] !== newLines[prefix]) break;
    const isOldBare = oldBare && prefix === n - 1;
    const isNewBare = newBare && prefix === m - 1;
    if (isOldBare !== isNewBare) break;
    prefix++;
  }

  let suffix = 0;
  const maxSuffix = minLen - prefix;
  while (suffix < maxSuffix) {
    const oi = n - 1 - suffix;
    const ni = m - 1 - suffix;
    if (oldLines[oi] !== newLines[ni]) break;
    const isOldBare = oldBare && oi === n - 1;
    const isNewBare = newBare && ni === m - 1;
    if (isOldBare !== isNewBare) break;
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
    const oldBareAtEnd = oldBare && suffix === 0;
    const newBareAtEnd = newBare && suffix === 0;
    const res = solveMiddleCertified(
      oldLines,
      newLines,
      oldBareAtEnd,
      newBareAtEnd,
      prefix,
      midOldLen,
      midNewLen,
      changes
    );
    deleted = res.deleted;
    inserted = res.inserted;
  }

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
    `${FORMAT_HEADER} old=${n} new=${m} hunks=${hunks.length} deleted=${deleted} inserted=${inserted}`,
  ];
  const oldLastIdx = oldBare ? n - 1 : -1;
  const newLastIdx = newBare ? m - 1 : -1;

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

    out.push(`@ ${oldStart + 1} ${oldEnd - oldStart} ${newStart + 1} ${newEnd - newStart}`);

    let at = oldStart;
    for (let ci = 0; ci < h.length; ci++) {
      const c = h[ci];
      while (at < c.o) {
        out.push(`=${oldLines[at]}`);
        if (at === oldLastIdx) out.push('%');
        at++;
      }
      for (let i = 0; i < c.dels; i++) {
        const oi = c.o + i;
        out.push(`-${oldLines[oi]}`);
        if (oi === oldLastIdx) out.push('%');
      }
      for (let i = 0; i < c.ins; i++) {
        const pi = c.p + i;
        out.push(`+${newLines[pi]}`);
        if (pi === newLastIdx) out.push('%');
      }
      at = c.o + c.dels;
    }
    while (at < oldEnd) {
      out.push(`=${oldLines[at]}`);
      if (at === oldLastIdx) out.push('%');
      at++;
    }
  }

  out.push('');
  return out.join('\n');
}

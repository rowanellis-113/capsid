#!/usr/bin/env node

import fs from 'node:fs';
import path from 'node:path';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';

const [wptRoot, outputPath, check] = process.argv.slice(2);
if (!wptRoot || !outputPath || (check !== undefined && check !== '--check')) {
  throw new TypeError('usage: generate-multibyte-indexes.mjs <wpt-root> <output> [--check]');
}

const manifest = JSON.parse(
  fs.readFileSync(new URL('../tests/wpt/manifest.json', import.meta.url)),
);
assert.equal(
  execFileSync('git', ['-C', wptRoot, 'rev-parse', 'HEAD'], { encoding: 'utf8' }).trim(),
  manifest.commit,
);

const sources = {
  big5: 'encoding/legacy-mb-tchinese/big5/big5_index.js',
  jis0208: 'encoding/legacy-mb-japanese/euc-jp/jis0208_index.js',
  jis0212: 'encoding/legacy-mb-japanese/euc-jp/jis0212_index.js',
  euckr: 'encoding/legacy-mb-korean/euc-kr/euckr_index.js',
};

const parseIndex = (relativePath) => {
  const raw = fs.readFileSync(path.join(wptRoot, relativePath));
  assert.deepEqual(
    raw,
    execFileSync('git', ['-C', wptRoot, 'show', `${manifest.commit}:${relativePath}`], {
      maxBuffer: 16 * 1024 * 1024,
    }),
  );
  const source = raw.toString('utf8');
  const match = source.match(/var\s+\w+\s*=\s*(\[[\s\S]*\]);?\s*$/);
  if (!match) {
    throw new TypeError(`cannot parse WPT index: ${relativePath}`);
  }
  return JSON.parse(match[1]);
};

const formatArray = (values, padHex) => {
  const rows = [];
  for (let i = 0; i < values.length; i += 12) {
    const slice = values
      .slice(i, i + 12)
      .map((v) => `0x${v.toString(16).toUpperCase().padStart(padHex, '0')}U`);
    rows.push(`    ${slice.join(', ')},`);
  }
  return rows;
};

const gbLock = JSON.parse(
  fs.readFileSync(new URL('./encoding-data/gb18030.lock.json', import.meta.url)),
);
const gbBytes = fs.readFileSync(new URL('./encoding-data/gb18030.u16le', import.meta.url));
assert.equal(gbLock.pointer_count, 23940);
assert.equal(gbBytes.length, gbLock.pointer_count * 2);
assert.equal(
  createHash('sha256').update(gbBytes).digest('hex'),
  gbLock.packed_sha256,
  'GB18030 source index differs from its reviewed lock',
);
const gbIndex = Array.from({ length: gbLock.pointer_count }, (_, i) => gbBytes.readUInt16LE(i * 2));
for (const cp of gbIndex) {
  assert.ok(cp > 0 && (cp < 0xd800 || cp > 0xdfff), 'invalid GB18030 BMP code point');
}

const parsed = {
  gb18030: gbIndex,
  big5: parseIndex(sources.big5),
  jis0208: parseIndex(sources.jis0208),
  jis0212: parseIndex(sources.jis0212),
  euckr: parseIndex(sources.euckr),
};

const big5Astral = [];
const encodedTables = {};

for (const [name, index] of Object.entries(parsed)) {
  const u16 = new Array(index.length);
  for (let i = 0; i < index.length; ++i) {
    const cp = index[i];
    if (cp === null) {
      u16[i] = 0;
    } else if (cp > 0xffff) {
      assert.equal(name, 'big5', `unexpected astral code point in ${name}`);
      assert.ok(big5Astral.length < 0x800, 'Big5 astral table exceeds surrogate sentinel range');
      u16[i] = 0xd800 + big5Astral.length;
      big5Astral.push(cp);
    } else {
      assert.ok(cp > 0 && (cp < 0xd800 || cp > 0xdfff), `reserved sentinel code point in ${name}`);
      u16[i] = cp;
    }
  }
  encodedTables[name] = u16;
}

const lines = [
  '// Generated from the locked WHATWG Encoding indexes in WPT and tools/encoding-data.',
  '// Regenerate with tools/generate-multibyte-indexes.mjs.',
  `// WPT: ${manifest.commit}`,
  '// Encoding: 0 = unmapped; 0xD800..0xDFFF = index into kMultibyteBig5Astral.',
  '',
  `static const std::uint32_t kMultibyteBig5Astral[${big5Astral.length}] = {`,
  ...formatArray(big5Astral, 5),
  '};',
  '',
];

const tableSymbols = [
  ['gb18030', 'kMultibyteIndexGb18030'],
  ['big5', 'kMultibyteIndexBig5'],
  ['jis0208', 'kMultibyteIndexJis0208'],
  ['jis0212', 'kMultibyteIndexJis0212'],
  ['euckr', 'kMultibyteIndexEuckr'],
];

for (const [name, symbol] of tableSymbols) {
  const u16 = encodedTables[name];
  lines.push(`static const std::uint16_t ${symbol}[${u16.length}] = {`);
  lines.push(...formatArray(u16, 4));
  lines.push('};', '');
}

const outputText = lines.join('\n');
if (check) {
  assert.equal(fs.readFileSync(outputPath, 'utf8'), outputText, 'stale multibyte indexes');
} else {
  fs.mkdirSync(path.dirname(outputPath), { recursive: true });
  fs.writeFileSync(outputPath, outputText);
}
console.log(
  `${check ? 'Verified' : 'Generated'} ${tableSymbols.length} locked multibyte indexes (${big5Astral.length} Big5 astral)`,
);

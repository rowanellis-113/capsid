#!/usr/bin/env node

import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';

const [wptRoot, outputPath, check] = process.argv.slice(2);
if (!wptRoot || !outputPath || (check !== undefined && check !== '--check')) {
  throw new TypeError('usage: generate-single-byte-indexes.mjs <wpt-root> <output> [--check]');
}

const manifest = JSON.parse(
  fs.readFileSync(new URL('../tests/wpt/manifest.json', import.meta.url)),
);
const relative = 'encoding/resources/single-byte-decoder.js';
const raw = fs.readFileSync(path.join(wptRoot, relative));
assert.equal(
  execFileSync('git', ['-C', wptRoot, 'rev-parse', 'HEAD'], { encoding: 'utf8' }).trim(),
  manifest.commit,
);
assert.deepEqual(
  raw,
  execFileSync('git', ['-C', wptRoot, 'show', `${manifest.commit}:${relative}`]),
);

const source = raw.toString('utf8');
const match = source.match(/singleByteIndexes\s*=\s*(\{[\s\S]*?\n\})/);
if (!match) {
  throw new TypeError(`cannot parse singleByteIndexes from WPT: ${relative}`);
}
const indexes = JSON.parse(match[1]);
const entries = Object.entries(indexes);
assert.equal(entries.length, 27, 'expected 27 WHATWG legacy single-byte indexes');

const lines = [
  '// Generated from the Encoding Standard single-byte indexes in manifest-pinned WPT.',
  '// Regenerate with tools/generate-single-byte-indexes.mjs.',
  `// WPT: ${manifest.commit}; ${relative} (BSD-3-Clause)`,
  '// Encoding: 0 = unmapped (null).',
  '',
  'struct SingleByteIndexTable {',
  '    const char* name;',
  '    std::uint16_t code_points[128];',
  '};',
  '',
  `static const SingleByteIndexTable kSingleByteIndexes[${entries.length}] = {`,
];

for (const [name, table] of entries) {
  assert.equal(table.length, 128, `single-byte index ${name} must have 128 entries`);
  lines.push('    {');
  lines.push(`        "${name}",`);
  lines.push('        {');
  for (let i = 0; i < 128; i += 8) {
    const chunk = table.slice(i, i + 8).map((cp) => {
      if (cp === null) {
        return '0x0000U';
      }
      assert.ok(
        Number.isInteger(cp) && cp > 0 && cp <= 0xffff && (cp < 0xd800 || cp > 0xdfff),
        `invalid single-byte code point in ${name}: ${cp}`,
      );
      return `0x${cp.toString(16).toUpperCase().padStart(4, '0')}U`;
    });
    lines.push(`            ${chunk.join(', ')},`);
  }
  lines.push('        },');
  lines.push('    },');
}
lines.push('};', '');

const outputText = lines.join('\n');
if (check) {
  assert.equal(fs.readFileSync(outputPath, 'utf8'), outputText, 'stale single-byte indexes');
} else {
  fs.mkdirSync(path.dirname(outputPath), { recursive: true });
  fs.writeFileSync(outputPath, outputText);
}
console.log(
  `${check ? 'Verified' : 'Generated'} ${entries.length} locked single-byte indexes: ${path.resolve(outputPath)}`,
);

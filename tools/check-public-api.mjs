import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { isDeepStrictEqual as equal, parseArgs } from 'node:util';
import { observationSource, pathsFor, rules } from './public-api-contracts.mjs';
import { startWorkerlet, stopWorkerlet, withCleanup } from '../tests/helpers/ws_host_backend.mjs';

const { values, positionals } = parseArgs({
  allowPositionals: true,
  options: {
    output: { type: 'string' },
    release: { type: 'string' },
    'capture-baseline': { type: 'string' },
  },
});
assert.equal(
  positionals.length,
  1,
  'Usage: node tools/check-public-api.mjs BUILD [--output FILE] [--release vX.Y.Z | --capture-baseline vX.Y.Z]',
);
const capture = values['capture-baseline'];
const release =
  values.release ??
  (process.env.GITHUB_REF_TYPE === 'tag' ? process.env.GITHUB_REF_NAME : undefined);
assert(!(capture && release), 'Capture the baseline separately from release qualification');
const version = (tag) => {
  const match = /^v(\d+)\.(\d+)\.(\d+)(?:-[0-9A-Za-z.-]+)?$/.exec(tag);
  assert(match, `Invalid release tag: ${tag}`);
  return match.slice(1).map(Number);
};
function due(target, tag) {
  const a = version(target),
    b = version(tag);
  return (a[0] - b[0] || a[1] - b[1] || a[2] - b[2]) <= 0;
}
if (release) version(release);
if (capture) version(capture);
const fixture = fileURLToPath(new URL('./public-api-contracts.mjs', import.meta.url));
const digest = (input) => createHash('sha256').update(input).digest('hex');
const selected = rules.filter((rule) => !capture || rule.repair?.baseline === capture);
assert(selected.length, 'Empty rule inventory');
assert.equal(new Set(rules.map((rule) => rule.id)).size, rules.length, 'Duplicate contract ID');
const methods = ['GET', 'POST'];
const key = (id, method, entry) => [id, method, entry].join('/');
const historical = new Map();
if (!capture) {
  const directory = new URL('./public-api-baselines/', import.meta.url);
  for (const file of fs.readdirSync(directory).filter((name) => name.endsWith('.json'))) {
    const proof = JSON.parse(fs.readFileSync(new URL(file, directory), 'utf8'));
    version(proof.baseline);
    assert.equal(file, proof.baseline + '.json');
    assert.equal(proof.schema, 1);
    assert(
      /^[a-f0-9]{64}$/.test(proof.hostSHA256) && /^[a-f0-9]{64}$/.test(proof.workerSHA256),
      'Missing baseline binary digests',
    );
    const ids = rules
      .filter((rule) => rule.repair?.baseline === proof.baseline)
      .map((rule) => rule.id);
    assert.deepEqual(
      Object.keys(proof.probes).sort(),
      ids.sort(),
      `Repair inventory changed for ${proof.baseline}`,
    );
    historical.set(proof.baseline, proof);
  }
}
for (const rule of selected) {
  assert(
    rule.id &&
      rule.name &&
      rule.family &&
      (rule.standard || rule.design) &&
      Object.hasOwn(rule, 'expected'),
    'Incomplete contract',
  );
  if (Object.hasOwn(rule, 'standardExpected'))
    assert(
      rule.standard && rule.design && rule.impact,
      'A deliberate deviation needs the standard, design and application impact',
    );
  if (!rule.repair) continue;
  const r = rule.repair;
  version(r.baseline);
  version(r.due);
  assert(
    due(r.baseline, r.due) &&
      typeof r.open === 'boolean' &&
      Object.hasOwn(r, 'observed') &&
      !equal(r.observed, rule.expected),
    `Invalid repair: ${rule.id}`,
  );
  if (!capture) assert(historical.has(r.baseline), `Missing baseline receipt for ${rule.id}`);
}

const build = path.resolve(positionals[0]);
const ext = process.platform === 'win32' ? '.exe' : '';
const host = path.join(build, 'workerlet' + ext),
  worker = path.join(build, 'workerlet-core' + ext);
const report = {
  schema: 1,
  platform: process.platform,
  arch: process.arch,
  hostSHA256: digest(fs.readFileSync(host)),
  workerSHA256: digest(fs.readFileSync(worker)),
  suiteSHA256: digest(fs.readFileSync(fixture)),
};
const directory = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-public-api-'));
const observed = new Map();
try {
  const server = await startWorkerlet(host, worker, fixture, directory);
  await withCleanup(
    async () => {
      for (const method of methods) {
        const endpoint = new URL(`http://127.0.0.1:${server.port}/@workerlet/orders/`);
        if (capture) endpoint.searchParams.set('baseline', capture);
        const reply = await fetch(endpoint, {
          method,
          body: method === 'POST' ? 'probe' : undefined,
          signal: AbortSignal.timeout(10000),
        });
        assert.equal(reply.status, 200, `${method}: ${reply.status}`);
        const batch = await reply.json();
        assert.equal(batch.method, method);
        for (const row of batch.rows) {
          const k = key(row.id, method, row.path);
          assert(
            !observed.has(k) && Object.hasOwn(row, 'actual'),
            `Duplicate or missing observation: ${k}`,
          );
          observed.set(k, row.actual);
        }
      }
    },
    async () => {
      const exit = await stopWorkerlet(server.child);
      assert(exit.code === 0 && !exit.forced, 'Host did not exit cleanly');
    },
  );
} finally {
  fs.rmSync(directory, { recursive: true, force: true });
}

const results = [];
for (const rule of selected) {
  const observations = {};
  if (rule.repair && !capture) {
    const proof = historical.get(rule.repair.baseline);
    assert.equal(
      proof.probes[rule.id],
      digest(observationSource(rule)),
      `Recheck the baseline with the current probe: ${rule.id}`,
    );
  }
  let designMatches = true,
    standardMatches = true,
    allowed = true;
  for (const method of methods) {
    for (const entry of pathsFor(rule)) {
      const k = key(rule.id, method, entry);
      assert(observed.has(k), `Missing observation: ${k}`);
      const actual = observed.get(k);
      observations[k] = actual;
      observed.delete(k);
      const matches = equal(actual, rule.expected);
      designMatches &&= matches;
      standardMatches &&= equal(
        actual,
        Object.hasOwn(rule, 'standardExpected') ? rule.standardExpected : rule.expected,
      );
      if (rule.repair) {
        if (capture)
          assert(equal(actual, rule.repair.observed), `Historical failure changed: ${k}`);
        else
          assert(
            equal(historical.get(rule.repair.baseline).observations[k], rule.repair.observed),
            `Missing or different baseline witness: ${k}`,
          );
      }
      allowed &&= matches || Boolean(rule.repair?.open && equal(actual, rule.repair.observed));
    }
  }
  let status = designMatches ? 'verified' : 'regression';
  if (!designMatches && allowed)
    status = release && due(rule.repair.due, release) ? 'overdue' : 'known-gap';
  if (designMatches && rule.repair?.open) status = 'close-repair';
  results.push({
    id: rule.id,
    family: rule.family,
    name: rule.name,
    standard: rule.standard ?? null,
    design: rule.design ?? rule.standard,
    ...(Object.hasOwn(rule, 'standardExpected')
      ? { standardExpected: rule.standardExpected, impact: rule.impact }
      : {}),
    ...(rule.repair ? { repair: rule.repair } : {}),
    expected: rule.expected,
    designMatches,
    standardMatches: rule.standard ? standardMatches : null,
    status,
    observations,
  });
}
assert.equal(observed.size, 0, 'Unexpected observations outside the inventory');
if (capture) {
  Object.assign(report, {
    baseline: capture,
    probes: Object.fromEntries(selected.map((rule) => [rule.id, digest(observationSource(rule))])),
    observations: Object.assign({}, ...results.map((r) => r.observations)),
  });
} else {
  const planned = selected.filter(
    (rule) => rule.repair && (!release || due(rule.repair.due, release)),
  );
  const protectedIds = new Set(
    results.filter((row) => row.status === 'verified').map((row) => row.id),
  );
  function counts(rows) {
    const applicable = rows.filter((r) => r.standardMatches !== null);
    const repairs = planned.filter((rule) => rows.some((row) => row.id === rule.id));
    return {
      standards: {
        matched: applicable.filter((r) => r.standardMatches).length,
        approvedDeviations: applicable.filter((r) => !r.standardMatches && r.designMatches).length,
        total: applicable.length,
      },
      design: { matched: rows.filter((r) => r.designMatches).length, total: rows.length },
      repairs: {
        protected: repairs.filter((r) => protectedIds.has(r.id)).length,
        total: repairs.length,
      },
    };
  }
  Object.assign(report, {
    release: release ?? null,
    scope: 'User Runtime, local Host, GET and POST',
    results,
    ...counts(results),
    byFamily: Object.fromEntries(
      [...new Set(results.map((row) => row.family))].map((family) => [
        family,
        counts(results.filter((row) => row.family === family)),
      ]),
    ),
  });
}
const encoded = JSON.stringify(report, null, 2) + '\n';
if (values.output) fs.writeFileSync(values.output, encoded);
if (capture) {
  console.log(values.output ? `Verified baseline ${capture}, ${results.length} rules` : encoded);
} else {
  for (const row of results) console.log(`${row.id} ${row.status}: ${row.name}`);
  console.log(
    JSON.stringify({ standards: report.standards, design: report.design, repairs: report.repairs }),
  );
  if (results.some((row) => !['verified', 'known-gap'].includes(row.status))) process.exitCode = 1;
}

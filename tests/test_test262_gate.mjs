#!/usr/bin/env node
// Permanent unit and real-worker negative-control suite for v0.6.0 Stage W5:
// 1. Fail-closed SHA-256 verification across LICENSE, harness/*.js, test/**/*.js,
//    and unlisted directory files.
// 2. Test262 YAML frontmatter parsing, strict/non-strict mode expansion, and
//    unsupported-flag rejection.
// 3. Real workerlet + workerlet-core negative controls verifying parse-vs-runtime
//    SyntaxError distinction, negative type mismatch detection, async $DONE error
//    propagation, duplicate $DONE rejection, and missing-$DONE timeout rejection.
// 4. Differential ledger and WORKERLET-D0xx deviation-enforcement controls against
//    docs/data/test262-differential-v060.json and docs/reference/web-conformance.md.

import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { parseArgs } from 'node:util';
import {
  DEFAULT_SUITE_DIR,
  REPO_ROOT,
  buildDifferentialLedger,
  evaluateworkerletObservations,
  executeOnworkerlet,
  expandExecutionModes,
  loadAndVerifySuite,
  loadKnownConformanceDeviationIds,
  parseTest262Frontmatter,
  sha256Hex,
  verifyDifferentialLedger,
} from '../tools/run-test262-gate.mjs';

const { values } = parseArgs({
  options: {
    host: { type: 'string' },
    worker: { type: 'string' },
  },
});
assert.ok(values.host && values.worker, '--host and --worker are required');
const hostBin = path.resolve(values.host);
const workerBin = path.resolve(values.worker);

function testFrontmatterAndModeExpansion() {
  const meta = parseTest262Frontmatter(`/*---
description: sample
flags: [onlyStrict, async]
includes: [compareArray.js, asyncHelpers.js]
features:
  - Promise.try
  - explicit-resource-management
negative:
  phase: runtime
  type: TypeError
---*/
Promise.try(() => 1);
`);
  assert.deepEqual(meta.flags, ['onlyStrict', 'async']);
  assert.deepEqual(meta.includes, ['compareArray.js', 'asyncHelpers.js']);
  assert.deepEqual(meta.features, ['Promise.try', 'explicit-resource-management']);
  assert.deepEqual(meta.negative, { phase: 'runtime', type: 'TypeError' });
  assert.deepEqual(expandExecutionModes(meta.flags), ['strict']);
  assert.deepEqual(expandExecutionModes(['noStrict']), ['non-strict']);
  assert.deepEqual(expandExecutionModes(['raw']), ['non-strict']);
  assert.deepEqual(expandExecutionModes([]), ['non-strict', 'strict']);

  assert.throws(
    () => parseTest262Frontmatter('const noHeader = 1;'),
    /missing Test262.*frontmatter/i,
  );
  assert.throws(
    () => parseTest262Frontmatter('/*---\nflags: [module]\n---*/\nexport {};'),
    /unsupported Test262 flag "module"/,
  );
  assert.throws(
    () => parseTest262Frontmatter('/*---\nflags: [onlyStrict, noStrict]\n---*/\n1;'),
    /conflicting strictness flags/,
  );
}

function makeMiniSuite(tmpRoot) {
  const dir = fs.mkdtempSync(path.join(tmpRoot, 'mini-suite-'));
  fs.mkdirSync(path.join(dir, 'harness'), { recursive: true });
  fs.mkdirSync(path.join(dir, 'test', 'sample'), { recursive: true });

  const lic = Buffer.from('BSD-3-Clause sample\n', 'utf8');
  const assertJs = Buffer.from(
    '/*---\ndescription: assert\n---*/\nfunction assert(v, m) { if (!v) throw new Test262Error(m || "fail"); }\n',
    'utf8',
  );
  const staJs = Buffer.from(
    '/*---\ndescription: sta\n---*/\nfunction Test262Error(m) { this.name = "Test262Error"; this.message = m || ""; }\n',
    'utf8',
  );
  const doneJs = fs.readFileSync(path.join(DEFAULT_SUITE_DIR, 'harness', 'doneprintHandle.js'));
  const sampleJs = Buffer.from(
    '/*---\ndescription: ok\nflags: [onlyStrict]\nfeatures: [Object.hasOwn]\n---*/\nassert(Object.hasOwn({ a: 1 }, "a"));\n',
    'utf8',
  );

  fs.writeFileSync(path.join(dir, 'LICENSE'), lic);
  fs.writeFileSync(path.join(dir, 'harness', 'assert.js'), assertJs);
  fs.writeFileSync(path.join(dir, 'harness', 'sta.js'), staJs);
  fs.writeFileSync(path.join(dir, 'harness', 'doneprintHandle.js'), doneJs);
  fs.writeFileSync(path.join(dir, 'test', 'sample', 'ok.js'), sampleJs);

  const manifest = {
    schema: 'workerlet-test262-manifest-v1',
    profile: 'WORKERLET-MIN-2025-subset-v1',
    repository: 'https://github.com/tc39/test262.git',
    commit: '5ef1e5723be95296f36afb0386676fed0205869c',
    license: { path: 'LICENSE', sha256: sha256Hex(lic) },
    harness: [
      { name: 'assert.js', sha256: sha256Hex(assertJs) },
      { name: 'doneprintHandle.js', sha256: sha256Hex(doneJs) },
      { name: 'sta.js', sha256: sha256Hex(staJs) },
    ],
    families: [{ id: 'sample-family', edition: 'ES2022', summary: 'sample' }],
    tests: [
      {
        path: 'sample/ok.js',
        family: 'sample-family',
        sha256: sha256Hex(sampleJs),
        flags: ['onlyStrict'],
        includes: [],
        features: ['Object.hasOwn'],
        negative: null,
      },
    ],
    expectedDeviations: [],
  };
  fs.writeFileSync(path.join(dir, 'manifest.json'), JSON.stringify(manifest, null, 2) + '\n');
  return dir;
}

function testSuiteIntegrityControls(tmpRoot) {
  const cleanDir = makeMiniSuite(tmpRoot);
  const loaded = loadAndVerifySuite(cleanDir);
  assert.equal(loaded.preparedCases.length, 1);

  // 1. Tamper test file bytes -> fail closed.
  const tamperedTestDir = makeMiniSuite(tmpRoot);
  fs.appendFileSync(path.join(tamperedTestDir, 'test', 'sample', 'ok.js'), '\n// tampered\n');
  assert.throws(() => loadAndVerifySuite(tamperedTestDir), /SHA-256 mismatch/);

  // 2. Tamper harness file bytes -> fail closed.
  const tamperedHarnessDir = makeMiniSuite(tmpRoot);
  fs.appendFileSync(path.join(tamperedHarnessDir, 'harness', 'assert.js'), '\n// tampered\n');
  assert.throws(() => loadAndVerifySuite(tamperedHarnessDir), /SHA-256 mismatch/);

  // 3. Unlisted extra test file in directory -> fail closed.
  const unlistedDir = makeMiniSuite(tmpRoot);
  fs.writeFileSync(path.join(unlistedDir, 'test', 'sample', 'rogue.js'), '1;\n');
  assert.throws(() => loadAndVerifySuite(unlistedDir), /no unlisted files/);
}

async function testRealWorkerNegativeControls() {
  const assertCode = fs.readFileSync(path.join(DEFAULT_SUITE_DIR, 'harness', 'assert.js'), 'utf8');
  const staCode = fs.readFileSync(path.join(DEFAULT_SUITE_DIR, 'harness', 'sta.js'), 'utf8');
  const doneCode = fs.readFileSync(
    path.join(DEFAULT_SUITE_DIR, 'harness', 'doneprintHandle.js'),
    'utf8',
  );
  const baseHarness = `${assertCode}\n${staCode}`;
  const asyncHarness = `${baseHarness}\n${doneCode}`;

  const syntheticCases = [
    // Control 1: Expected parse SyntaxError, but script throws SyntaxError AT RUNTIME -> MUST FAIL!
    {
      path: 'control/fake-parse-syntax-error.js',
      family: 'control',
      mode: 'strict',
      strict: true,
      isAsync: false,
      negative: { phase: 'parse', type: 'SyntaxError' },
      harnessCode: baseHarness,
      testSource: 'throw new SyntaxError("runtime syntax error pretending to be parse");',
    },
    // Control 2: Expected runtime SyntaxError, but script fails AT PARSE PHASE -> MUST FAIL!
    {
      path: 'control/parse-error-claiming-runtime.js',
      family: 'control',
      mode: 'strict',
      strict: true,
      isAsync: false,
      negative: { phase: 'runtime', type: 'SyntaxError' },
      harnessCode: baseHarness,
      testSource: 'const broken = ;',
    },
    // Control 3: Genuine runtime SyntaxError (JSON.parse) with negative.phase=runtime -> MUST PASS!
    {
      path: 'control/genuine-runtime-syntax-error.js',
      family: 'control',
      mode: 'strict',
      strict: true,
      isAsync: false,
      negative: { phase: 'runtime', type: 'SyntaxError' },
      harnessCode: baseHarness,
      testSource: 'JSON.parse("{malformed");',
    },
    // Control 4: Genuine parse SyntaxError (await using at Script top level) -> MUST PASS!
    {
      path: 'control/genuine-parse-syntax-error.js',
      family: 'control',
      mode: 'strict',
      strict: true,
      isAsync: false,
      negative: { phase: 'parse', type: 'SyntaxError' },
      harnessCode: baseHarness,
      testSource: 'await using x = null;',
    },
    // Control 5: Async $DONE(error) -> MUST FAIL!
    {
      path: 'control/async-done-error.js',
      family: 'control',
      mode: 'strict',
      strict: true,
      isAsync: true,
      negative: null,
      harnessCode: asyncHarness,
      testSource: 'Promise.resolve().then(() => $DONE(new TypeError("boom-async")));',
    },
    // Control 6: Duplicate $DONE() -> MUST FAIL!
    {
      path: 'control/async-duplicate-done.js',
      family: 'control',
      mode: 'strict',
      strict: true,
      isAsync: true,
      negative: null,
      harnessCode: asyncHarness,
      testSource: '$DONE(); $DONE();',
    },
    // Control 7: Missing $DONE() -> MUST TIMEOUT FAIL!
    {
      path: 'control/async-missing-done.js',
      family: 'control',
      mode: 'strict',
      strict: true,
      isAsync: true,
      negative: null,
      harnessCode: asyncHarness,
      testSource: 'void Promise.resolve(1);',
    },
  ];

  const outcomes = await executeOnworkerlet(hostBin, workerBin, syntheticCases, {
    concurrency: 4,
    asyncTimeoutMs: 200,
  });
  const byPath = new Map(outcomes.map((o) => [o.path, o]));

  assert.equal(byPath.get('control/fake-parse-syntax-error.js').status, 'FAIL');
  assert.equal(
    byPath.get('control/fake-parse-syntax-error.js').errorName,
    'UnexpectedParseSuccess',
  );

  assert.equal(byPath.get('control/parse-error-claiming-runtime.js').status, 'FAIL');
  assert.match(
    byPath.get('control/parse-error-claiming-runtime.js').message,
    /failed during parse phase/,
  );

  assert.equal(byPath.get('control/genuine-runtime-syntax-error.js').status, 'PASS');
  assert.equal(byPath.get('control/genuine-parse-syntax-error.js').status, 'PASS');

  assert.equal(byPath.get('control/async-done-error.js').status, 'FAIL');
  assert.equal(byPath.get('control/async-done-error.js').errorName, 'TypeError');
  assert.match(byPath.get('control/async-done-error.js').message, /boom-async/);

  assert.equal(byPath.get('control/async-duplicate-done.js').status, 'FAIL');
  assert.match(
    byPath.get('control/async-duplicate-done.js').message,
    /Multiple \$DONE invocations/,
  );

  assert.equal(byPath.get('control/async-missing-done.js').status, 'FAIL');
  assert.equal(byPath.get('control/async-missing-done.js').phase, 'timeout');
  assert.equal(byPath.get('control/async-missing-done.js').errorName, 'TimeoutError');
}

function testDifferentialLedgerAndDeviationControls() {
  const { manifest, manifestSHA256, preparedCases, deviationMap } = loadAndVerifySuite();
  const knownDeviationIds = loadKnownConformanceDeviationIds();
  assert.ok(
    knownDeviationIds.has('WORKERLET-D009'),
    'WORKERLET-D009 must be present in web-conformance.md',
  );

  const ledgerPath = path.join(REPO_ROOT, 'docs', 'data', 'test262-differential-v060.json');
  const ledger = JSON.parse(fs.readFileSync(ledgerPath, 'utf8'));
  const linuxLock = JSON.parse(
    fs.readFileSync(
      path.join(REPO_ROOT, 'tests', 'fixtures', 'workerd-ws', 'reference-lock.json'),
      'utf8',
    ),
  );

  const syntheticPassObs = preparedCases.map((c) => ({
    path: c.path,
    family: c.family,
    mode: c.mode,
    status: 'PASS',
    phase: 'runtime',
    errorName: null,
    message: null,
  }));

  // Committed ledger verifies cleanly against manifest + reference-lock.json.
  verifyDifferentialLedger({
    ledger,
    manifest,
    manifestSHA256,
    linuxReferenceLock: linuxLock,
    workerletObservations: syntheticPassObs,
    deviationMap,
    knownDeviationIds,
  });

  // Unregistered workerlet vs workerd divergence MUST throw.
  const failingFirst = syntheticPassObs.map((row, idx) =>
    idx === 0
      ? { ...row, status: 'FAIL', errorName: 'TypeError', message: 'synthetic engine mismatch' }
      : row,
  );
  assert.throws(
    () =>
      buildDifferentialLedger({
        manifest,
        manifestSHA256,
        lock: linuxLock,
        workerletObservations: failingFirst,
        workerdObservations: syntheticPassObs,
        deviationMap: new Map(),
        knownDeviationIds,
      }),
    /Unregistered workerlet vs workerd divergence/,
  );

  // Deviation referencing unregistered WORKERLET-D099 MUST throw.
  const key0 = `${syntheticPassObs[0].path}#${syntheticPassObs[0].mode}`;
  const bogusDevMap = new Map([
    [
      key0,
      {
        path: syntheticPassObs[0].path,
        mode: syntheticPassObs[0].mode,
        deviation: 'WORKERLET-D099',
        workerlet: {
          status: 'FAIL',
          phase: 'runtime',
          errorName: 'TypeError',
          message: 'synthetic engine mismatch',
        },
      },
    ],
  ]);
  assert.throws(
    () =>
      buildDifferentialLedger({
        manifest,
        manifestSHA256,
        lock: linuxLock,
        workerletObservations: failingFirst,
        workerdObservations: syntheticPassObs,
        deviationMap: bogusDevMap,
        knownDeviationIds,
      }),
    /not registered in docs\/reference\/web-conformance\.md/,
  );

  // Registered WORKERLET-D009 deviation succeeds when diagnostic matches, and fails closed on unexpected PASS.
  const validDevMap = new Map([
    [
      key0,
      {
        path: syntheticPassObs[0].path,
        mode: syntheticPassObs[0].mode,
        deviation: 'WORKERLET-D009',
        workerlet: {
          status: 'FAIL',
          phase: 'runtime',
          errorName: 'TypeError',
          message: 'synthetic engine mismatch',
        },
      },
    ],
  ]);
  const evalOk = evaluateworkerletObservations(failingFirst, validDevMap);
  assert.equal(evalOk.ok, true);
  assert.equal(evalOk.expectedDeviationCount, 1);

  const unexpectedPass = evaluateworkerletObservations(syntheticPassObs, validDevMap);
  assert.equal(unexpectedPass.ok, false);
  assert.match(unexpectedPass.errors[0], /unexpected PASS for declared WORKERLET-D009/);
}

async function main() {
  const tmpRoot = fs.mkdtempSync(path.join(os.tmpdir(), 'workerlet-test262-controls-'));
  try {
    testFrontmatterAndModeExpansion();
    testSuiteIntegrityControls(tmpRoot);
    await testRealWorkerNegativeControls();
    testDifferentialLedgerAndDeviationControls();
    console.log('test_test262_gate controls: ALL PASSED');
  } finally {
    fs.rmSync(tmpRoot, { recursive: true, force: true });
  }
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});

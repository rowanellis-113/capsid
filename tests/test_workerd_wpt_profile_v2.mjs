import assert from 'node:assert/strict';
import fs from 'node:fs';
import { test } from 'node:test';
import {
  auditV2Metadata,
  auditV2Comparison,
  adaptCompleteWptProgram,
} from '../tools/workerd-wpt-profile-v2.mjs';
import {
  checkOrdinaryMatrix,
  checkCompleteCompatibility,
  ordinaryWorkerdFailures,
} from '../tools/workerd-wpt-acceptance.mjs';
import { assertReleaseAcceptance } from '../tools/replay-workerd-release-acceptance.mjs';
import { requiredTestsFor } from '../tools/run-workerd-ws-gate.mjs';

const read = (file) => JSON.parse(fs.readFileSync(new URL(file, import.meta.url), 'utf8'));
const originalProfile = read('./wpt/workerd-default-profile-v2.json'),
  originalManifest = read('./wpt/manifest.json');
const linuxLock = read('./fixtures/workerd-ws/reference-lock.json'),
  windowsLock = read('./fixtures/workerd-ws/reference-lock-windows.json');
const portObservation = read('./fixtures/message-port-order-reference.json').public;
const workerletPortObservation = {
  promiseOrder: ['promise/before', 'promise/after', 'port', 'port/promise'],
  nestedOrder: ['after/post', 'first', 'first/promise', 'second'],
  intrinsic: { error: null, trace: ['delivered'] },
  nestedRejection: {
    events: [
      { type: 'unhandledrejection', reasonIdentity: true },
      { type: 'rejectionhandled', reasonType: 'object' },
    ],
    trace: ['first', 'second', 'catch/same'],
  },
};
function eventsFor(mode) {
  const isRef = mode === 'reference';
  const queue = isRef
    ? {
        beforeStart: ['first', 'second'],
        immediatelyAfterStart: ['first', 'second'],
        received: ['first', 'second', 'third'],
      }
    : {
        beforeStart: [],
        immediatelyAfterStart: [],
        received: ['first', 'second', 'third'],
      };
  return {
    runtimeEvents: {
      handled: {
        type: 'rejectionhandled',
        trusted: true,
        phase: 2,
        target: true,
        currentTarget: true,
        tag: '[object PromiseRejectionEvent]',
        promiseIdentity: true,
        reasonIdentity: !isRef,
        reasonType: isRef ? 'undefined' : 'object',
      },
      unhandled: { identity: true },
    },
    listenerEvents: {
      'MessagePort/capture-add': isRef
        ? {
            ok: true,
            value: { errors: ['TypeError', 'TypeError'], calls: 0 },
          }
        : {
            ok: true,
            value: { errors: [null, null], calls: 2 },
          },
    },
    messagePortQueue: {
      explicit: queue,
      handler: structuredClone(queue),
      nullHandler: structuredClone(queue),
    },
  };
}
function fixture(windows = false) {
  const profile = structuredClone(originalProfile),
    manifest = structuredClone(originalManifest),
    lock = structuredClone(windows ? windowsLock : linuxLock);
  const modes = ['reference', 'single-worker', 'static-pool', ...(windows ? [] : ['managed'])];
  const cases = profile.conflicts.map((contract) => ({
    path: contract.path,
    roles: modes.map((mode) => ({
      mode,
      report:
        mode === 'reference'
          ? {
              profile: manifest.profile,
              source: 'web-platform-tests/wpt',
              commit: manifest.commit,
              passed: false,
              ranNothing: false,
              total: contract.total,
              expectedFailures: [],
              missingExpectedFailures: structuredClone(contract.missingExpectedFailures),
              failures: contract.failures.map(({ referenceMessage, ...failure }) => ({
                ...failure,
                message:
                  (referenceMessage ? referenceMessage : failure.message) +
                  '\n    at original-upstream:1',
              })),
            }
          : {
              profile: manifest.profile,
              source: 'web-platform-tests/wpt',
              commit: manifest.commit,
              passed: true,
              ranNothing: false,
              total: contract.total,
              expectedFailures: [],
              missingExpectedFailures: [],
              failures: [],
            },
    })),
  }));
  const witnesses = modes.map((mode) => ({
    mode,
    events: eventsFor(mode),
    messagePort: structuredClone(mode === 'reference' ? portObservation : workerletPortObservation),
  }));
  return { profile, manifest, lock, cases, witnesses };
}
const audit = (f) => auditV2Comparison(f.profile, f.manifest, f.lock, f.cases, f.witnesses);

for (const windows of [false, true])
  test(
    'complete ' +
      (windows ? 'Windows' : 'Linux') +
      ' profile comparison verifies standards pass on workerlet alongside pinned reference failures',
    () => {
      const f = fixture(windows),
        before = structuredClone(f),
        report = audit(f);
      assert.deepEqual(f, before, 'the compatibility audit cannot rewrite raw reports');
      assert.equal(report.complete, true);
      assert.equal(report.files, 5);
      assert.equal(report.totalSubtests, 79);
      assert.equal(report.standardConflictSubtests, 23);
      assert.equal(report.standardTimeouts, 4);
      assert.equal(report.standardsConformanceClaimed, true);
      assert.equal(report.standardCTestFilesPassed, true);
      assert.ok(
        report.conflicts[0].roles[0].report.failures[2].message.includes('original-upstream'),
      );
      assert.deepEqual(report.conflicts[0].roles[1].report.failures, []);
    },
  );

// Metadata and synthetic comparison controls do not qualify a real Darwin run.
// The archived native gate and complete common-context programs remain required.
for (const [architecture, expectedDigest] of [
  ['x64', '9be36f0b9e867ffe081415beebf075f8fd2d5c27bc0a9e239ded1375bd09f27f'],
  ['arm64', '2995714d79e9af6a0810eb7705a1f994b8ed977a266cb8976662027107761401'],
]) {
  const lock = read('./fixtures/workerd-ws/reference-lock-darwin-' + architecture + '.json');
  const key = 'darwin-' + architecture;
  test('Darwin ' + architecture + ' metadata binds the independently pinned executable', () => {
    const before = structuredClone(originalProfile);
    assert.equal(lock.binary_sha256, expectedDigest);
    assert.equal(auditV2Metadata(originalProfile, originalManifest, lock).files, 5);
    assert.deepEqual(originalProfile, before);
  });
  test(
    'Darwin ' +
      architecture +
      ' comparison requires both supported host modes and verifies standards pass',
    () => {
      const f = fixture(true);
      f.lock = structuredClone(lock);
      const result = audit(f);
      assert.deepEqual(result.witnessModes, ['reference', 'single-worker', 'static-pool']);
      assert.equal(result.standardConflictSubtests, 23);
      assert.equal(result.standardTimeouts, 4);
      assert.equal(result.standardsConformanceClaimed, true);
      assert.equal(result.standardCTestFilesPassed, true);
    },
  );
  for (const [name, change] of [
    [
      'wrong binary',
      (p) => {
        p.references[key].binary_sha256 = '0'.repeat(64);
      },
    ],
    [
      'different source',
      (p) => {
        p.references[key].source_commit = '0'.repeat(40);
      },
    ],
    [
      'different date',
      (p) => {
        p.references[key].compatibility_date = '2026-08-21';
      },
    ],
    [
      'different flags',
      (p) => {
        p.references[key].compatibility_flags.push('other_flag');
      },
    ],
    [
      'missing architecture',
      (p) => {
        delete p.references[key];
      },
    ],
    [
      'substituted architecture',
      (p) => {
        p.references[key] = structuredClone(
          p.references['darwin-' + (architecture === 'x64' ? 'arm64' : 'x64')],
        );
      },
    ],
    [
      'missing existing platform',
      (p) => {
        delete p.references.linux;
      },
    ],
    [
      'extra platform',
      (p) => {
        p.references.other = structuredClone(p.references[key]);
      },
    ],
  ])
    test('Darwin ' + architecture + ' metadata rejects ' + name, () => {
      const profile = structuredClone(originalProfile);
      change(profile);
      assert.throws(() => auditV2Metadata(profile, originalManifest, lock));
    });
}

const refFailures = (f) => f.cases[0].roles[0].report.failures;
for (const [name, mutate] of [
  [
    'old profile schema',
    (f) => {
      f.profile.schema = 'workerlet-workerd-wpt-profile-v1';
    },
  ],
  [
    'wrong reference digest',
    (f) => {
      f.profile.references.linux.binary_sha256 = '0'.repeat(64);
    },
  ],
  [
    'different compatibility flags',
    (f) => {
      f.lock.compatibility_flags.push('new_flags');
    },
  ],
  [
    'unknown profile file',
    (f) => {
      f.profile.conflicts[4].path = 'fetch/unknown.any.js';
    },
  ],
  [
    'extra declared failure',
    (f) => {
      f.profile.conflicts[3].failures.push(structuredClone(f.profile.conflicts[3].failures[0]));
    },
  ],
  [
    'unknown timeout name',
    (f) => {
      f.profile.conflicts[0].failures[2].name += ' unknown';
    },
  ],
  [
    'cleanup classified as scheduling timeout',
    (f) => {
      f.profile.conflicts[0].failures[2].phase = 'cleanup';
    },
  ],
  [
    'second engine diagnostic pair',
    (f) => {
      f.profile.conflicts[1].failures[0].referenceMessage = 'another message';
    },
  ],
  [
    'empty file checksum',
    (f) => {
      f.profile.conflicts[2].upstreamSHA256 = '';
    },
  ],
  [
    'unexpected missing historical expectation added',
    (f) => {
      f.profile.conflicts[2].missingExpectedFailures = [
        {
          name: 'Untitled test',
          deviation: 'WORKERLET-D010',
          errorName: 'AssertionError',
          message: 'reached unreachable code',
        },
      ];
    },
  ],
  [
    'missing complete file report',
    (f) => {
      f.cases.pop();
    },
  ],
  [
    'missing native backend',
    (f) => {
      f.cases[2].roles.pop();
    },
  ],
  [
    'reference silently omitted',
    (f) => {
      f.cases[1].roles.shift();
    },
  ],
  [
    'mode order changed',
    (f) => {
      f.cases[0].roles.reverse();
    },
  ],
  [
    'extra reference failure',
    (f) => {
      refFailures(f).push(structuredClone(refFailures(f)[0]));
    },
  ],
  [
    'missing reference failure',
    (f) => {
      refFailures(f).pop();
    },
  ],
  [
    'workerlet standard pass regressed to failure',
    (f) => {
      f.cases[0].roles[1].report.passed = false;
    },
  ],
  [
    'workerlet unexpected failure entry',
    (f) => {
      f.cases[0].roles[1].report.failures.push(structuredClone(refFailures(f)[0]));
    },
  ],
  [
    'reference raw standard failure relabeled passed',
    (f) => {
      f.cases[0].roles[0].report.passed = true;
    },
  ],
  [
    'empty execution',
    (f) => {
      f.cases[0].roles[1].report.ranNothing = true;
    },
  ],
  [
    'selected subset total',
    (f) => {
      f.cases[0].roles[1].report.total = 2;
    },
  ],
  [
    'wrong upstream revision',
    (f) => {
      f.cases[0].roles[1].report.commit = 'f'.repeat(40);
    },
  ],
  [
    'added standard waiver',
    (f) => {
      f.cases[0].roles[1].report.expectedFailures.push({ name: 'waived' });
    },
  ],
  [
    'wrong reference diagnostic',
    (f) => {
      refFailures(f)[1].message = 'unreviewed TypeError';
    },
  ],
  [
    'QuickJS diagnostic accepted as V8',
    (f) => {
      f.cases[0].roles[0].report.failures[1].message = f.profile.conflicts[0].failures[1].message;
    },
  ],
  [
    'unexpected reference timeout',
    (f) => {
      refFailures(f)[0].status = 'TIMEOUT';
      refFailures(f)[0].phase = 'timeout';
    },
  ],
  [
    'known reference timeout changed to assertion failure',
    (f) => {
      refFailures(f)[2].status = 'FAIL';
      refFailures(f)[2].phase = 'test';
    },
  ],
  [
    'known reference timeout error class changed',
    (f) => {
      refFailures(f)[2].errorName = 'Error';
    },
  ],
  [
    'known reference timeout cleanup failure',
    (f) => {
      refFailures(f)[2].phase = 'cleanup';
    },
  ],
  [
    'unknown report field',
    (f) => {
      f.cases[0].roles[1].report.filtered = true;
    },
  ],
  [
    'missing independent scheduling witness',
    (f) => {
      f.witnesses.pop();
    },
  ],
  [
    'microtask scheduling substituted for workerlet task scheduling',
    (f) => {
      f.witnesses[2].messagePort.promiseOrder = [
        'promise/before',
        'port',
        'promise/after',
        'port/promise',
      ];
    },
  ],
  [
    'task scheduling substituted for reference microtasks',
    (f) => {
      f.witnesses[0].messagePort.promiseOrder = [
        'promise/before',
        'promise/after',
        'port',
        'port/promise',
      ];
    },
  ],
  [
    'nested rejection events changed',
    (f) => {
      f.witnesses[1].messagePort.nestedRejection.events = [];
    },
  ],
  [
    'global Promise override affects delivery',
    (f) => {
      f.witnesses[0].messagePort.intrinsic.error = { name: 'Error', message: 'override' };
    },
  ],
  [
    'missing handled event',
    (f) => {
      f.witnesses[3].events.runtimeEvents.handled = null;
    },
  ],
  [
    'reference capture listener invoked',
    (f) => {
      f.witnesses[0].events.listenerEvents['MessagePort/capture-add'].value.calls = 1;
    },
  ],
  [
    'lost queue delivery',
    (f) => {
      f.witnesses[1].events.messagePortQueue.explicit.received.pop();
    },
  ],
])
  test('v2 comparison rejects ' + name, () => {
    const f = fixture();
    mutate(f);
    assert.throws(() => audit(f));
  });

test('only request scope and the generated export tail change in a complete WPT program', () => {
  const body =
    '// π\nconst exact = "all original assertions";\nthrow new Error(exact);\nconst application={fetch(){return 1;}};';
  const raw = Buffer.from(body + '\nexport { application as default };\n');
  const result = adaptCompleteWptProgram(raw);
  assert.equal(
    result.program.toString(),
    'export default { async fetch() {\n' + body + '\nreturn await application.fetch();\n}};\n',
  );
  assert.throws(() => adaptCompleteWptProgram(Buffer.from(body)));
  assert.throws(() => adaptCompleteWptProgram(Buffer.from([255, 254])));
  assert.equal(auditV2Metadata(originalProfile, originalManifest, windowsLock).files, 5);
});

// Synthetic release-envelope controls only. A successful fixture never counts
// as a real ordinary full suite, reference gate or hosted release execution.
function acceptanceFixture() {
  const registration = {
    tests: [...ordinaryWorkerdFailures, 'native-resource-check', 'sandbox-root-probe'].map(
      (name) => ({ name, properties: [] }),
    ),
  };
  const cases = registration.tests.map(({ name }) => ({
    name,
    status: 'passed',
  }));
  const ordinary = { exitText: '0\n', outcome: 'success', registration, cases };
  const raw = checkOrdinaryMatrix(ordinary);
  const report = {
    ...audit(fixture()),
    fullSuite: { selected: cases.length, ordinarySuitePassed: true, skipped: [] },
    gate: { run: 'synthetic-gate-not-executed', tests: requiredTestsFor(linuxLock) },
    inputSHA256: Object.fromEntries(
      Array.from({ length: 8 }, (_, i) => ['synthetic-input-' + i, 'a'.repeat(64)]),
    ),
  };
  return { ordinary, raw, report };
}

test('release fixture verifies zero ordinary CTest failures and standards pass', () => {
  const f = acceptanceFixture(),
    before = structuredClone(f);
  assert.equal(
    checkCompleteCompatibility(f.report, f.raw, f.ordinary.registration).compatibilityQualified,
    true,
  );
  assert.deepEqual(f, before, 'acceptance cannot rewrite raw cases or profile reports');
  assert.equal(f.raw.rawStepOutcome, 'success');
  assert.equal(f.raw.rawCTestExitCode, 0);
  assert.equal(f.raw.ordinarySuitePassed, true);
  assert.equal(f.report.standardsConformanceClaimed, true);
});

for (const [name, change] of [
  [
    'test failure exit',
    (f) => {
      f.ordinary.exitText = '8\n';
    },
  ],
  [
    'infrastructure exit',
    (f) => {
      f.ordinary.exitText = '1\n';
    },
  ],
  [
    'timeout exit',
    (f) => {
      f.ordinary.exitText = '124\n';
    },
  ],
  [
    'forged multiline exit',
    (f) => {
      f.ordinary.exitText = '0\n0\n';
    },
  ],
  [
    'failure step outcome',
    (f) => {
      f.ordinary.outcome = 'failure';
    },
  ],
  [
    'skipped raw step',
    (f) => {
      f.ordinary.outcome = 'skipped';
    },
  ],
  [
    'cancelled raw step',
    (f) => {
      f.ordinary.outcome = 'cancelled';
    },
  ],
  [
    'empty registration',
    (f) => {
      f.ordinary.registration.tests = [];
    },
  ],
  [
    'missing actual case',
    (f) => {
      f.ordinary.cases.pop();
    },
  ],
  [
    'duplicate actual case',
    (f) => {
      f.ordinary.cases.push(structuredClone(f.ordinary.cases[0]));
    },
  ],
  [
    'duplicate registration',
    (f) => {
      f.ordinary.registration.tests.push(structuredClone(f.ordinary.registration.tests[0]));
    },
  ],
  [
    'unknown actual case',
    (f) => {
      f.ordinary.cases[0].name = 'unexpected';
    },
  ],
  [
    'additional native failure',
    (f) => {
      f.ordinary.cases.find((r) => r.name === 'native-resource-check').status = 'failed';
    },
  ],
  [
    'standard WPT failure',
    (f) => {
      f.ordinary.cases[0].status = 'failed';
    },
  ],
  [
    'arbitrary native skip',
    (f) => {
      f.ordinary.cases.find((r) => r.name === 'native-resource-check').status = 'skipped';
    },
  ],
  [
    'sandbox label without declared prerequisite skip',
    (f) => {
      const t = f.ordinary.registration.tests.at(-1);
      t.properties = [{ name: 'LABELS', value: ['sandbox'] }];
      f.ordinary.cases.at(-1).status = 'skipped';
    },
  ],
  [
    'sandbox regex skip',
    (f) => {
      const t = f.ordinary.registration.tests.at(-1);
      t.properties = [
        { name: 'LABELS', value: ['sandbox'] },
        { name: 'SKIP_RETURN_CODE', value: 77 },
        { name: 'SKIP_REGULAR_EXPRESSION', value: 'anything' },
      ];
      f.ordinary.cases.at(-1).status = 'skipped';
    },
  ],
  [
    'disabled test',
    (f) => {
      f.ordinary.registration.tests[0].properties = [{ name: 'DISABLED', value: true }];
    },
  ],
  [
    'inverted failure',
    (f) => {
      f.ordinary.registration.tests[0].properties = [{ name: 'WILL_FAIL', value: true }];
    },
  ],
])
  test('release raw preflight rejects ' + name, () => {
    const f = acceptanceFixture();
    change(f);
    assert.throws(() => checkOrdinaryMatrix(f.ordinary));
  });

test('ordinary declared sandbox prerequisite skip still requires privileged coverage', () => {
  const f = acceptanceFixture();
  f.ordinary.registration.tests.at(-1).properties = [
    { name: 'LABELS', value: ['sandbox'] },
    { name: 'SKIP_RETURN_CODE', value: 77 },
  ];
  f.ordinary.cases.at(-1).status = 'skipped';
  const raw = checkOrdinaryMatrix(f.ordinary);
  assert.deepEqual(raw.skipped, ['sandbox-root-probe']);
  assert.equal(raw.requiresPrivilegedSandboxCoverage, true);
  f.report.fullSuite.skipped = raw.skipped;
  assert.equal(
    checkCompleteCompatibility(f.report, raw, f.ordinary.registration).compatibilityQualified,
    true,
  );
});

for (const [name, change] of [
  [
    'incomplete profile',
    (f) => {
      f.report.complete = false;
    },
  ],
  [
    'running profile',
    (f) => {
      f.report.status = 'running';
    },
  ],
  [
    'wrong versioned profile',
    (f) => {
      f.report.profile = 'older-profile';
    },
  ],
  [
    'standards conformance missing',
    (f) => {
      f.report.standardsConformanceClaimed = false;
    },
  ],
  [
    'ordinary files marked failed',
    (f) => {
      f.report.standardCTestFilesPassed = false;
    },
  ],
  [
    'missing standard timeout',
    (f) => {
      f.report.standardTimeouts = 3;
    },
  ],
  [
    'missing standard conflict',
    (f) => {
      f.report.standardConflictSubtests = 22;
    },
  ],
  [
    'missing backend witness',
    (f) => {
      f.report.witnessModes.pop();
    },
  ],
  [
    'partial full suite',
    (f) => {
      --f.report.fullSuite.selected;
    },
  ],
  [
    'raw suite marked failed',
    (f) => {
      f.report.fullSuite.ordinarySuitePassed = false;
    },
  ],
  [
    'hidden sandbox skip',
    (f) => {
      f.report.fullSuite.skipped = ['sandbox-root-probe'];
    },
  ],
  [
    'missing mandatory reference test',
    (f) => {
      f.report.gate.tests.pop();
    },
  ],
  [
    'replaced mandatory reference test',
    (f) => {
      f.report.gate.tests[0] = 'unrelated-reference-test';
    },
  ],
  [
    'missing input identities',
    (f) => {
      f.report.inputSHA256 = {};
    },
  ],
])
  test('release full-profile result rejects ' + name, () => {
    const f = acceptanceFixture();
    change(f);
    assert.throws(() => checkCompleteCompatibility(f.report, f.raw, f.ordinary.registration));
  });

function replayReceiptFixture() {
  const f = acceptanceFixture();
  return {
    ...f,
    record: {
      schema: 'workerlet-workerd-compatible-release-acceptance-v1',
      complete: true,
      status: 'standards-passed-and-profile-verified',
      compatibilityQualified: true,
      standardsConformanceClaimed: true,
      ordinarySuitePassed: true,
      rawCTestExitText: '0\n',
      rawStepOutcome: 'success',
      privilegedSandboxAndOtherHostedJobsStillMandatory: true,
      ordinary: structuredClone(f.raw),
      rawFullSuite: {
        selected: f.raw.selected,
        failed: [...f.raw.failed],
        skipped: [...f.raw.skipped],
      },
    },
  };
}
test('replay receipt verifies zero ordinary failures and deferred privileged coverage', () => {
  const f = replayReceiptFixture();
  assertReleaseAcceptance(f.record, f.raw, f.ordinary.registration, f.report);
  assert.deepEqual(f.record.rawFullSuite.failed, []);
});
for (const [name, change] of [
  [
    'wrong schema',
    (r) => {
      r.schema = 'other';
    },
  ],
  [
    'incomplete',
    (r) => {
      r.complete = false;
    },
  ],
  [
    'running',
    (r) => {
      r.status = 'running';
    },
  ],
  [
    'not qualified',
    (r) => {
      r.compatibilityQualified = false;
    },
  ],
  [
    'standards conformance missing',
    (r) => {
      r.standardsConformanceClaimed = false;
    },
  ],
  [
    'raw suite marked failed',
    (r) => {
      r.ordinarySuitePassed = false;
    },
  ],
  [
    'raw exit failure',
    (r) => {
      r.rawCTestExitText = '8\n';
    },
  ],
  [
    'raw outcome failure',
    (r) => {
      r.rawStepOutcome = 'failure';
    },
  ],
  [
    'missing privileged requirement',
    (r) => {
      r.privilegedSandboxAndOtherHostedJobsStillMandatory = false;
    },
  ],
  [
    'partial ordinary inventory',
    (r) => {
      --r.ordinary.selected;
    },
  ],
  [
    'invented ordinary failure',
    (r) => {
      r.ordinary.failed.push('worker_wpt_fake');
    },
  ],
  [
    'invented raw failure',
    (r) => {
      r.rawFullSuite.failed.push('worker_wpt_fake');
    },
  ],
  [
    'invented raw skip',
    (r) => {
      r.rawFullSuite.skipped.push('unexecuted-native');
    },
  ],
])
  test('replay receipt rejects ' + name, () => {
    const f = replayReceiptFixture();
    change(f.record);
    assert.throws(() =>
      assertReleaseAcceptance(f.record, f.raw, f.ordinary.registration, f.report),
    );
  });

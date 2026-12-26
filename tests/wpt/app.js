export default {
    async fetch() {
        const nativeSetTimeout = globalThis.setTimeout;
        const nativeSetInterval = globalThis.setInterval;
        const nativeClearTimeout = globalThis.clearTimeout;
        const nativeClearInterval = globalThis.clearInterval;
        const activeTimers = new Set();

        const trackedSetTimeout = Object.defineProperties(
            function setTimeout(callback, delay, ...args) {
                const id = nativeSetTimeout.call(this, callback, delay, ...args);
                activeTimers.add(id);
                return id;
            },
            Object.getOwnPropertyDescriptors(nativeSetTimeout),
        );
        const trackedSetInterval = Object.defineProperties(
            function setInterval(callback, delay, ...args) {
                const id = nativeSetInterval.call(this, callback, delay, ...args);
                activeTimers.add(id);
                return id;
            },
            Object.getOwnPropertyDescriptors(nativeSetInterval),
        );
        const trackedClearTimeout = Object.defineProperties(
            function clearTimeout(id) {
                activeTimers.delete(id);
                return nativeClearTimeout.call(this, id);
            },
            Object.getOwnPropertyDescriptors(nativeClearTimeout),
        );
        const trackedClearInterval = Object.defineProperties(
            function clearInterval(id) {
                activeTimers.delete(id);
                return nativeClearInterval.call(this, id);
            },
            Object.getOwnPropertyDescriptors(nativeClearInterval),
        );

        globalThis.setTimeout = trackedSetTimeout;
        globalThis.setInterval = trackedSetInterval;
        globalThis.clearTimeout = trackedClearTimeout;
        globalThis.clearInterval = trackedClearInterval;

        let tests;
        try {
            if (typeof globalThis.__wptStartRealm === 'function') {
                const startRealm = globalThis.__wptStartRealm;
                delete globalThis.__wptStartRealm;
                startRealm();
                globalThis.__wptSeal();
            }
            tests = await globalThis.__wptCompletion;
        } finally {
            for (const id of activeTimers) {
                nativeClearTimeout(id);
            }
            activeTimers.clear();
            globalThis.setTimeout = nativeSetTimeout;
            globalThis.setInterval = nativeSetInterval;
            globalThis.clearTimeout = nativeClearTimeout;
            globalThis.clearInterval = nativeClearInterval;
        }
        const expected = new Map(
            (globalThis.__wptExpectedFailures ?? []).map(item =>
                [ item.name, item ]),
        );
        const observedExpectedFailures = [];
        const failures = [];

        for (const test of tests) {
            if (test.status === 'PASS') {
                continue;
            }
            const contract = expected.get(test.name);
            if (contract &&
                test.status === 'FAIL' && test.phase === 'test' &&
                test.errorName === 'AssertionError' &&
                test.errorName === contract.errorName &&
                typeof contract.message === 'string' &&
                test.message?.split('\n')[0] === contract.message) {
                observedExpectedFailures.push({
                    ...test,
                    deviation: contract.deviation,
                });
                expected.delete(test.name);
            } else {
                failures.push(test);
            }
        }
        const missingExpectedFailures = Array.from(
            expected,
            ([ name, contract ]) => ({ name, ...contract }),
        );
        /*
         * A realm that ran zero subtests must never report success. The upstream
         * source goes through concatenation, inline-script extraction, resource
         * mapping and an `arguments` rename before it reaches this realm; any of
         * those producing an empty program, or the harness being sealed before a
         * single test() call, would otherwise yield `passed: true` with an empty
         * failure list and silently remove this file from the conformance run.
         */
        const ranNothing = tests.length === 0;

        return Response.json({
            profile: 'WORKERLET-MIN-2025-subset-v1',
            source: 'web-platform-tests/wpt',
            commit: '1985b47aa8972a970f005957f2bfa036da1787c6',
            passed:
                !ranNothing &&
                failures.length === 0 &&
                missingExpectedFailures.length === 0,
            ranNothing,
            total: tests.length,
            failures,
            expectedFailures: observedExpectedFailures,
            missingExpectedFailures,
        });
    },
};

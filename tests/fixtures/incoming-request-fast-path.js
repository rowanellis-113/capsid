const originalTest = RegExp.prototype.test;
const originalResponseParent = Object.getPrototypeOf(Response.prototype);
let retainedSettled = null;
let nonFnThenCount = 0;

RegExp.prototype.test = function(value) {
    if (this.source.includes('0-9A-Za-z-') && value === 'x-workerlet-probe') {
        throw new Error('incoming Request repeated JS header validation');
    }
    return Reflect.apply(originalTest, this, [ value ]);
};

class SubResponse extends Response {}
let subSpeciesReads = 0;
let subSpeciesShouldThrow = false;
class CountingPromise extends Promise {
    static get [Symbol.species]() {
        subSpeciesReads += 1;
        if (subSpeciesShouldThrow) {
            throw new TypeError('sub-species-boom');
        }
        return Promise;
    }
}
let ownCtorReads = 0;
let globalSpeciesReads = 0;
const originalPromiseSpeciesDesc = Object.getOwnPropertyDescriptor(Promise, Symbol.species);

export default {
    fetch(request) {
        // Restore before constructing the response: this probe is scoped to
        // bootstrap's inbound Request representation only.
        RegExp.prototype.test = originalTest;
        const path = new URL(request.url).pathname;
        if (path === '/promise-subclass-fulfilled') {
            subSpeciesReads = 0;
            subSpeciesShouldThrow = false;
            return CountingPromise.resolve(new Response('sub-fulfilled'));
        }
        if (path === '/promise-subclass-pending') {
            subSpeciesReads = 0;
            subSpeciesShouldThrow = false;
            return new CountingPromise((resolve) => {
                queueMicrotask(() => resolve(new Response('sub-pending')));
            });
        }
        if (path === '/promise-subclass-reads') {
            return new Response(String(subSpeciesReads));
        }
        if (path === '/promise-subclass-fulfilled-throws') {
            subSpeciesReads = 0;
            subSpeciesShouldThrow = true;
            return CountingPromise.resolve(new Response('should-not-send'));
        }
        if (path === '/promise-subclass-pending-throws') {
            subSpeciesReads = 0;
            subSpeciesShouldThrow = true;
            return new CountingPromise((resolve) => {
                queueMicrotask(() => resolve(new Response('should-not-send')));
            });
        }
        if (path === '/promise-own-ctor-fulfilled') {
            ownCtorReads = 0;
            const p = Promise.resolve(new Response('own-ctor-ok'));
            Object.defineProperty(p, 'constructor', {
                get() {
                    ownCtorReads += 1;
                    return Promise;
                },
            });
            return p;
        }
        if (path === '/promise-own-ctor-reads') {
            return new Response(String(ownCtorReads));
        }
        if (path === '/promise-own-ctor-throws') {
            const p = Promise.resolve(new Response('should-not-send'));
            Object.defineProperty(p, 'constructor', {
                get() {
                    throw new TypeError('own-ctor-boom');
                },
            });
            return p;
        }
        if (path === '/promise-global-species-fulfilled') {
            globalSpeciesReads = 0;
            Object.defineProperty(Promise, Symbol.species, {
                configurable: true,
                get() {
                    globalSpeciesReads += 1;
                    return Promise;
                },
            });
            return Promise.resolve(new Response('global-species-ok'));
        }
        if (path === '/promise-global-species-throws') {
            globalSpeciesReads = 0;
            Object.defineProperty(Promise, Symbol.species, {
                configurable: true,
                get() {
                    globalSpeciesReads += 1;
                    throw new TypeError('global-species-boom');
                },
            });
            return Promise.resolve(new Response('should-not-send'));
        }
        if (path === '/promise-global-species-restore') {
            Object.defineProperty(Promise, Symbol.species, originalPromiseSpeciesDesc);
            return new Response(String(globalSpeciesReads));
        }
        if (path === '/promise-detached-proto-fulfilled') {
            const p = Promise.resolve(new Response('inner'));
            Object.setPrototypeOf(p, {
                then(resolve) {
                    resolve(new Response('public'));
                },
            });
            return p;
        }
        if (path === '/promise-detached-proto-pending') {
            const p = new Promise((resolve) => {
                queueMicrotask(() => resolve(new Response('inner')));
            });
            Object.setPrototypeOf(p, {
                then(resolve) {
                    resolve(new Response('public'));
                },
            });
            return p;
        }
        if (path === '/promise-detached-proto-throws') {
            const p = Promise.resolve(new Response('inner'));
            Object.setPrototypeOf(p, {
                get then() {
                    throw new TypeError('detached-then-boom');
                },
            });
            return p;
        }
        if (path === '/promise-null-proto') {
            const p = Promise.resolve(new Response('inner'));
            Object.setPrototypeOf(p, null);
            return p;
        }
        if (path === '/response-promise-parent' || path === '/response-promise-instance') {
            const res = new Response('unexpected-body');
            Object.defineProperty(res, 'then', { value: undefined });
            if (path === '/response-promise-parent') {
                Object.setPrototypeOf(Response.prototype, Promise.prototype);
            } else {
                Object.defineProperty(Promise, Symbol.hasInstance, {
                    configurable: true,
                    value(value) {
                        return value === res || Reflect.apply(
                            Function.prototype[Symbol.hasInstance], Promise, [value]);
                    },
                });
            }
            return res;
        }
        if (path === '/restore-response-classification') {
            Object.setPrototypeOf(Response.prototype, originalResponseParent);
            delete Promise[Symbol.hasInstance];
            return new Response('restored');
        }
        if (path === '/promise-custom-has-instance') {
            globalSpeciesReads = 0;
            Object.defineProperty(Promise, Symbol.hasInstance, {
                configurable: true,
                value() {
                    globalSpeciesReads += 1;
                    return false;
                },
            });
            const p = Promise.resolve(new Response('inner'));
            Object.defineProperty(p, 'constructor', {
                configurable: true,
                value: Object,
            });
            Object.defineProperty(p, 'then', {
                configurable: true,
                value(resolve) {
                    resolve(new Response('custom-hasinstance'));
                },
            });
            return p;
        }
        if (path === '/promise-custom-has-instance-restore') {
            delete Promise[Symbol.hasInstance];
            return new Response(String(globalSpeciesReads));
        }
        if (path === '/retain') {
            retainedSettled = request;
            return new Response('retained');
        }
        if (path === '/check-settled-signal') {
            const sig = retainedSettled.signal;
            return new Response(JSON.stringify({
                isSignal: sig instanceof AbortSignal,
                aborted: sig.aborted,
                stable: retainedSettled.signal === sig,
            }), { headers: { 'content-type': 'application/json' } });
        }
        if (path === '/thenable-plain') {
            let reads = 0;
            return {
                get then() {
                    reads += 1;
                    return (resolve) => resolve(new Response(String(reads)));
                },
            };
        }
        if (path === '/thenable-fn') {
            let reads = 0;
            const fn = () => {};
            Object.defineProperty(fn, 'then', {
                get() {
                    reads += 1;
                    return (resolve) => resolve(new Response(String(reads)));
                },
            });
            return fn;
        }
        if (path === '/thenable-response') {
            let reads = 0;
            const res = new Response('orig');
            Object.defineProperty(res, 'then', {
                get() {
                    reads += 1;
                    return (resolve) => resolve(new Response(`resolved:${reads}`));
                },
            });
            return res;
        }
        if (path === '/thenable-subclass') {
            let reads = 0;
            const res = new SubResponse('orig');
            Object.defineProperty(res, 'then', {
                get() {
                    reads += 1;
                    return (resolve) => resolve(new Response(`subclass:${reads}`));
                },
            });
            return res;
        }
        if (path === '/then-throws-plain') {
            return {
                get then() {
                    throw new Error('plain-then-boom');
                },
            };
        }
        if (path === '/then-throws-response') {
            const res = new Response('orig');
            Object.defineProperty(res, 'then', {
                get() {
                    throw new Error('response-then-boom');
                },
            });
            return res;
        }
        if (path === '/then-throws-subclass') {
            const res = new SubResponse('orig');
            Object.defineProperty(res, 'then', {
                get() {
                    throw new Error('subclass-then-boom');
                },
            });
            return res;
        }
        if (path === '/nonfn-then-response') {
            const res = new Response('kept');
            Object.defineProperty(res, 'then', {
                get() {
                    nonFnThenCount += 1;
                    return 42;
                },
            });
            return res;
        }
        if (path === '/nonfn-then-count') {
            return new Response(String(nonFnThenCount));
        }
        if (path === '/health') {
            return new Response('healthy');
        }
        const clone = request.clone();
        return new Response(JSON.stringify({
            probe: request.headers.get('x-workerlet-probe'),
            duplicate: request.headers.get('x-duplicate'),
            cloneProbe: clone.headers.get('x-workerlet-probe'),
        }), { headers: { 'content-type': 'application/json' } });
    },
};

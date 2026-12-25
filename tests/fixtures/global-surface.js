import { profileGlobalNames, profileId } from '../../js/profile-manifest.js';

export default {
    fetch() {
        const actual = Object.getOwnPropertyNames(globalThis).sort();
        const expected = [ ...profileGlobalNames ];
        const expectedSet = new Set(expected);
        const actualSet = new Set(actual);
        const missing = expected.filter(name => !actualSet.has(name));
        const unexpected = actual.filter(name => !expectedSet.has(name));
        // The workerlet profile exposes ordinary data properties even on the
        // first lookup. Loading a related constructor must not undo deletion.
        if (!delete globalThis.ByteLengthQueuingStrategy) throw Error('delete failed');
        // The first lookup must use the realm operations available at bootstrap,
        // just as it did when Streams was installed eagerly.
        const { defineProperty, defineProperties, getOwnPropertyDescriptor } = Object;
        const originalProxy = Proxy;
        const originalPromise = Promise;
        function unexpectedUse() { throw Error('Streams used an application replacement'); }
        let first;
        try {
            Object.defineProperty = Object.defineProperties = Object.getOwnPropertyDescriptor = unexpectedUse;
            globalThis.Proxy = globalThis.Promise = unexpectedUse;
            first = globalThis.TransformStream;
        } finally {
            Object.defineProperty = defineProperty;
            Object.defineProperties = defineProperties;
            Object.getOwnPropertyDescriptor = getOwnPropertyDescriptor;
            globalThis.Proxy = originalProxy;
            globalThis.Promise = originalPromise;
        }
        if (first !== TransformStream) throw Error('stream constructor changed');
        for (const name of ['TransformStream', 'ReadableStream', 'ReadableStreamDefaultReader',
                            'WritableStream', 'EventSource', 'URLPattern', 'WebAssembly']) {
            const desc = Object.getOwnPropertyDescriptor(globalThis, name);
            const enumerable = name === 'URLPattern' || name === 'WebAssembly';
            if (!desc || !desc.writable || !desc.configurable || desc.enumerable !== enumerable ||
                !desc.value || desc.value !== globalThis[name] || 'get' in desc) {
                throw Error('invalid global descriptor for ' + name);
            }
        }
        if ('ByteLengthQueuingStrategy' in globalThis) throw Error('deleted global returned');
        const stream = new ReadableStream();
        const reader = stream.getReader();
        if (!(reader instanceof ReadableStreamDefaultReader)) throw Error('stream identity lost');
        reader.releaseLock();
        if (new TextDecoder('windows-1252').decode(new Uint8Array([128])) !== '\u20ac' ||
            new TextDecoder('shift_jis').decode(new Uint8Array([130, 160])) !== '\u3042') {
            throw Error('legacy decoder initialization failed');
        }
        return new Response(JSON.stringify({
            profile: profileId,
            matches: missing.length === 0 && unexpected.length === 0,
            missing,
            unexpected,
            userAgent: navigator.userAgent,
            required: {
                fetch: typeof fetch,
                Request: typeof Request,
                Response: typeof Response,
                ReadableStream: typeof ReadableStream,
                crypto: typeof crypto,
                Crypto: typeof Crypto,
                CryptoKey: typeof CryptoKey,
                SubtleCrypto: typeof SubtleCrypto,
                performance: typeof performance,
                Performance: typeof Performance,
                reportError: typeof reportError,
                WebAssembly: typeof WebAssembly,
            },
        }), {
            headers: { 'content-type': 'application/json' },
        });
    },
};

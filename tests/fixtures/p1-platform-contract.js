const failures = [];

async function testLazyEventSourceAndWasmIntrinsics() {
    const tamperedNames = [
        'TextEncoder',
        'TextDecoder',
        'EventTarget',
        'AbortController',
        'Response',
        'Headers',
    ];
    const saved = new Map(
        tamperedNames.map(name => [
            name,
            Object.getOwnPropertyDescriptor(globalThis, name),
        ]),
    );
    class HijackedResponse {}
    class HijackedHeaders {}
    let lazyEventSource = null;
    let lazyWebAssembly = null;
    try {
        delete globalThis.TextEncoder;
        delete globalThis.TextDecoder;
        delete globalThis.EventTarget;
        delete globalThis.AbortController;
        globalThis.Response = HijackedResponse;
        globalThis.Headers = HijackedHeaders;
        // First access to both lazy globals must succeed using startup-captured intrinsics.
        lazyEventSource = globalThis.EventSource;
        lazyWebAssembly = globalThis.WebAssembly;
    } catch (error) {
        check(false, `lazy EventSource/WebAssembly init failed under tampered globals: ${error}`);
    } finally {
        for (const [name, descriptor] of saved) {
            Object.defineProperty(globalThis, name, descriptor);
        }
    }
    check(typeof lazyEventSource === 'function', 'lazy EventSource initialized cleanly');
    check(typeof lazyWebAssembly?.compileStreaming === 'function',
        'lazy WebAssembly initialized cleanly');
    if (typeof lazyEventSource === 'function') {
        try {
            const payload = new TextEncoder().encode('data: hello-sse\n\n');
            const sseStream = new ReadableStream({
                start(controller) {
                    controller.enqueue(payload);
                    controller.close();
                },
            });
            const es = lazyEventSource.from(sseStream);
            const received = await new Promise((resolve, reject) => {
                es.addEventListener('message', event => {
                    es.close();
                    resolve(event.data);
                });
                es.addEventListener('error', () => {
                    es.close();
                    reject(new Error('unexpected EventSource error'));
                });
            });
            check(received === 'hello-sse', `EventSource.from delivered data: ${received}`);
        } catch (error) {
            check(false, `EventSource.from failed after tampered first init: ${error}`);
        }
    }
    if (typeof lazyWebAssembly?.compileStreaming === 'function') {
        try {
            // Minimal valid empty WebAssembly module: \0asm + version 1
            const emptyWasm = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00]);
            const realResponse = new Response(emptyWasm, {
                headers: { 'content-type': 'application/wasm' },
            });
            const mod = await lazyWebAssembly.compileStreaming(realResponse);
            check(mod instanceof lazyWebAssembly.Module,
                'WebAssembly.compileStreaming accepted genuine Response after tampered first init');
            // P3-1: Import-section UTF-8 name parsing must also use captured TextDecoder/Uint8Array
            // intrinsics even when globalThis.TextDecoder is deleted at compile time.
            const savedDecoder = Object.getOwnPropertyDescriptor(globalThis, 'TextDecoder');
            try {
                delete globalThis.TextDecoder;
                const importWasm = new Uint8Array([
                    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
                    0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
                    0x02, 0x0a, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x02, 0x66, 0x6e, 0x00, 0x00,
                ]);
                const importMod = new lazyWebAssembly.Module(importWasm);
                const imports = lazyWebAssembly.Module.imports(importMod);
                check(
                    imports.length === 1 &&
                        imports[0].module === 'env' &&
                        imports[0].name === 'fn' &&
                        imports[0].kind === 'function',
                    `WebAssembly.Module.imports decoded under deleted TextDecoder: ${JSON.stringify(imports)}`,
                );
            } finally {
                Object.defineProperty(globalThis, 'TextDecoder', savedDecoder);
            }
        } catch (error) {
            check(false, `WebAssembly.compileStreaming failed after tampered first init: ${error}`);
        }
    }
}

function testIntrinsicStreamConstructors() {
    const saved = new Map(
        ['ReadableStream', 'WritableStream', 'TransformStream'].map(name => [
            name,
            Object.getOwnPropertyDescriptor(globalThis, name),
        ]),
    );
    let hijackCalls = 0;
    class HijackedStream {
        constructor() {
            hijackCalls++;
            throw new Error('application stream constructor was used internally');
        }
    }
    try {
        globalThis.ReadableStream = HijackedStream;
        globalThis.WritableStream = HijackedStream;
        globalThis.TransformStream = HijackedStream;
        const lazyCases = [
            ['CompressionStream', () => new CompressionStream('gzip')],
            ['TextEncoderStream', () => new TextEncoderStream()],
            ['TextDecoderStream', () => new TextDecoderStream()],
            ['Blob.stream', () => new Blob(['workerlet']).stream()],
        ];
        for (const [name, construct] of lazyCases) {
            const callsBefore = hijackCalls;
            try {
                construct();
                check(hijackCalls === callsBefore, `${name} uses captured stream constructors`);
            } catch (error) {
                check(false, `${name} failed after global stream replacement: ${error}`);
            }
        }
        // Also exercise Request/Response stream recognition & cloning while
        // globalThis.ReadableStream remains hijacked (B4).
        const RealReadableStream = new Blob(['x']).stream().constructor;
        const streamCases = [
            ['Response(ReadableStream).clone', () => {
                const s = new RealReadableStream({
                    start(c) {
                        c.enqueue(new Uint8Array([1, 2, 3]));
                        c.close();
                    },
                });
                const r = new Response(s);
                return r.clone();
            }],
            ['Request(ReadableStream).clone', () => {
                const s = new RealReadableStream({
                    start(c) {
                        c.enqueue(new Uint8Array([4, 5, 6]));
                        c.close();
                    },
                });
                const req = new Request('https://example.com/upload', {
                    method: 'POST',
                    body: s,
                    duplex: 'half',
                });
                return req.clone();
            }],
        ];
        for (const [name, construct] of streamCases) {
            const callsBefore = hijackCalls;
            try {
                construct();
                check(hijackCalls === callsBefore, `${name} uses captured stream constructors`);
            } catch (error) {
                check(false, `${name} failed after global stream replacement: ${error}`);
            }
        }
    } finally {
        for (const [name, descriptor] of saved) {
            Object.defineProperty(globalThis, name, descriptor);
        }
    }
}

function check(condition, message) {
    if (!condition) {
        failures.push(message);
    }
}

async function testEventsAndReporting() {
    check('onerror' in globalThis, 'globalThis.onerror');
    check('onunhandledrejection' in globalThis,
        'globalThis.onunhandledrejection');
    check('onrejectionhandled' in globalThis,
        'globalThis.onrejectionhandled');

    const target = new EventTarget();
    const order = [];
    const objectListener = {
        handleEvent(event) {
            order.push(`object:${event.type}`);
        },
    };
    target.addEventListener('workerlet', () => order.push('first'), { once: true });
    target.addEventListener('workerlet', objectListener);
    const first = new CustomEvent('workerlet', {
        cancelable: true,
        detail: 42,
    });
    target.addEventListener('workerlet', event => event.preventDefault());
    check(target.dispatchEvent(first) === false, 'cancelable event result');
    target.dispatchEvent(new Event('workerlet'));
    check(
        order.join(',') === 'first,object:workerlet,object:workerlet',
        `event listener order: ${order.join(',')}`,
    );
    check(first.detail === 42, 'CustomEvent.detail');

    const constructorPromise = Promise.resolve();
    // HTML Standard PromiseRejectionEvent: public constructor requires `new` and
    // a dictionary with `promise`, while preserving optional `reason` and flags.
    const constructedRejection = new PromiseRejectionEvent('contract', {
        promise: constructorPromise,
        reason: 42,
        cancelable: true,
    });
    check(constructedRejection instanceof PromiseRejectionEvent,
        'PromiseRejectionEvent new constructs instance');
    check(constructedRejection.promise === constructorPromise,
        'PromiseRejectionEvent new preserves promise');
    check(constructedRejection.reason === 42,
        'PromiseRejectionEvent new preserves reason');
    check(constructedRejection.cancelable === true,
        'PromiseRejectionEvent new preserves cancelable');

    let callRejected = false;
    try {
        PromiseRejectionEvent('contract', { promise: constructorPromise, reason: 42 });
    } catch (error) {
        callRejected = error instanceof TypeError;
    }
    check(callRejected, 'PromiseRejectionEvent call without new rejects');
    let missingPromiseThrew = false;
    try {
        new PromiseRejectionEvent('contract', {});
    } catch (error) {
        missingPromiseThrew = error instanceof TypeError;
    }
    check(missingPromiseThrew, 'PromiseRejectionEvent rejects an empty dictionary');

    let reported;
    const onError = event => {
        reported = event;
        event.preventDefault();
    };
    addEventListener('error', onError, { once: true });
    const reportedError = new Error('reported-by-contract');
    reportError(reportedError);
    check(reported instanceof ErrorEvent, 'reportError ErrorEvent');
    check(reported?.message === 'Uncaught Error: reported-by-contract',
        'reportError message');
    check(reported?.filename === 'workerlet:app/main',
        'reportError source filename');
    check(reported?.lineno > 0 && reported?.colno > 0,
        'reportError source coordinates');
    check(reported?.error === reportedError, 'reportError error identity');
    let missingReportErrorArgumentThrew = false;
    try {
        reportError();
    } catch (error) {
        missingReportErrorArgumentThrew = error instanceof TypeError;
    }
    check(missingReportErrorArgumentThrew, 'reportError requires an argument');

    let getterInvoked = false;
    const opaqueError = {
        get name() {
            getterInvoked = true;
        },
        get message() {
            getterInvoked = true;
        },
        get fileName() {
            getterInvoked = true;
        },
        get lineNumber() {
            getterInvoked = true;
        },
    };
    addEventListener('error', event => event.preventDefault(), { once: true });
    reportError(opaqueError);
    check(!getterInvoked, 'reportError must not invoke error getters');

    const throwing = new EventTarget();
    const listenerError = new TypeError('listener-failure');
    const event = new Event('explode');
    let reportedListenerErr;
    let secondListenerRan = false;
    addEventListener('error', errEv => {
        reportedListenerErr = errEv.error;
        errEv.preventDefault();
    }, { once: true });
    throwing.addEventListener('explode', () => { throw listenerError; });
    throwing.addEventListener('explode', () => { secondListenerRan = true; });
    const dispatchOk = throwing.dispatchEvent(event);
    check(dispatchOk === true, 'dispatchEvent continues after listener exception');
    check(reportedListenerErr === listenerError, 'listener exception reported via error event');
    check(secondListenerRan === true, 'subsequent listener runs after exception');
    check(event.eventPhase === 0 && event.currentTarget === null,
        'dispatch phase and currentTarget reset after listener exception');

    let rejectionEvent;
    const onUnhandled = event => {
        rejectionEvent = event;
        event.preventDefault();
    };
    addEventListener('unhandledrejection', onUnhandled, { once: true });
    const reason = new Error('unhandled-by-contract');
    const rejectedPromise = Promise.reject(reason);
    await new Promise(resolve => setTimeout(resolve, 0));
    check(
        rejectionEvent instanceof PromiseRejectionEvent,
        'unhandledrejection event',
    );
    check(rejectionEvent?.reason === reason, 'unhandledrejection reason');
    check(rejectionEvent?.promise === rejectedPromise, 'unhandledrejection exact promise identity');
    check(rejectionEvent?.promise instanceof Promise,
        'unhandledrejection promise');

    let handledEvent;
    addEventListener('rejectionhandled', event => {
        handledEvent = event;
    }, { once: true });
    rejectionEvent?.promise.catch(() => {});
    await new Promise(resolve => setTimeout(resolve, 0));
    check(
        handledEvent instanceof PromiseRejectionEvent,
        'rejectionhandled event',
    );
    check(handledEvent?.promise === rejectionEvent?.promise,
        'rejectionhandled promise');
    // HTML Standard: rejectionhandled preserves the original rejection reason.
    check(handledEvent?.reason === reason, 'rejectionhandled preserves original reason');
}

async function testTimers() {
    const order = [];
    const canceled = setTimeout(() => order.push('canceled'), 0);
    clearTimeout(canceled);
    queueMicrotask(() => order.push('microtask'));
    await new Promise(resolve => {
        setTimeout(() => {
            order.push('timeout');
            resolve();
        }, 0);
    });
    check(order.join(',') === 'microtask,timeout',
        `timer/microtask order: ${order.join(',')}`);

    let ticks = 0;
    await new Promise(resolve => {
        const interval = setInterval(() => {
            ticks += 1;
            if (ticks === 2) {
                clearInterval(interval);
                resolve();
            }
        }, 0);
    });
    await new Promise(resolve => setTimeout(resolve, 1));
    check(ticks === 2, `clearInterval: ${ticks}`);
}

async function testEncodingAndUrl() {
    const encoder = new TextEncoder();
    const bytes = encoder.encode('A😀');
    check(
        Array.from(bytes).join(',') === '65,240,159,152,128',
        'TextEncoder UTF-8',
    );
    const destination = new Uint8Array(5);
    const encoded = encoder.encodeInto('éx', destination);
    check(encoded.read === 2 && encoded.written === 3,
        'TextEncoder.encodeInto result');
    check(new TextDecoder().decode(destination.subarray(0, 3)) === 'éx',
        'TextDecoder round trip');
    let fatalThrew = false;
    try {
        new TextDecoder('utf-8', { fatal: true }).decode(
            new Uint8Array([ 0xff ]),
        );
    } catch (error) {
        fatalThrew = error instanceof TypeError;
    }
    check(fatalThrew, 'TextDecoder fatal error');
    const latin2 = new TextDecoder(' \tISO-8859-2\r\n');
    check(latin2.encoding === 'iso-8859-2',
        'TextDecoder single-byte label normalization');
    check(latin2.decode(new Uint8Array([ 0x41, 0xA1 ])) === 'AĄ',
        'TextDecoder single-byte index');
    check(
        new TextDecoder('windows-1252').decode(
            new Uint8Array([ 0x80, 0x81 ])) === '€\u0081',
        'TextDecoder windows-1252 undefined compatibility code point');
    const gbStream = new TextDecoder('gb18030');
    check(
        gbStream.decode(
            new Uint8Array([ 0x41, 0x81 ]), { stream: true }) === 'A',
        'TextDecoder GB18030 stream emits complete prefix');
    check(
        gbStream.decode(
            new Uint8Array([ 0x35, 0xF4 ]), { stream: true }) === '',
        'TextDecoder GB18030 stream retains partial sequence');
    check(
        gbStream.decode(
            new Uint8Array([ 0x37 ]), { stream: true }) === '\uE7C7',
        'TextDecoder GB18030 stream emits completed sequence');
    check(gbStream.decode() === '',
        'TextDecoder GB18030 stream clean EOF');

    const gbEof = new TextDecoder('gbk');
    check(
        gbEof.decode(
            new Uint8Array([ 0x81 ]), { stream: true }) === '',
        'TextDecoder GBK retains lead byte');
    check(gbEof.decode() === '\uFFFD',
        'TextDecoder GBK emits replacement at EOF');
    check(gbEof.decode(new Uint8Array([ 0x41 ])) === 'A',
        'TextDecoder GBK resets after EOF');

    const gbFatal = new TextDecoder('gb18030', { fatal: true });
    let gbFatalThrew = false;
    try {
        gbFatal.decode(new Uint8Array([ 0x81, 0xFF ]));
    } catch (error) {
        gbFatalThrew = error instanceof TypeError;
    }
    check(gbFatalThrew, 'TextDecoder GB18030 fatal error');
    check(gbFatal.decode(new Uint8Array([ 0x41 ])) === 'A',
        'TextDecoder GB18030 resets after fatal error');

    const url = new URL('../c?x=1&x=2#d', 'https://example.test/a/b');
    check(url.href === 'https://example.test/c?x=1&x=2#d', 'URL resolution');
    check(url.searchParams.getAll('x').join(',') === '1,2',
        'URLSearchParams duplicate values');
    url.searchParams.append('space', 'a b');
    check(url.search.includes('space=a+b'), 'URLSearchParams encoding');
    const pattern = new URLPattern({ pathname: '/users/:id' });
    check(pattern.exec('https://example.test/users/42')?.pathname.groups.id === '42',
        'URLPattern named group');
}

async function testStreamsAndBodies() {
    const source = new ReadableStream({
        start(controller) {
            controller.enqueue(new Uint8Array([ 1, 2 ]));
            controller.enqueue(new Uint8Array([ 3 ]));
            controller.close();
        },
    });
    const transform = new TransformStream({
        transform(chunk, controller) {
            controller.enqueue(Uint8Array.from(chunk, value => value + 1));
        },
    });
    const reader = source.pipeThrough(transform).getReader();
    const output = [];
    for (;;) {
        const result = await reader.read();
        if (result.done) {
            break;
        }
        output.push(...result.value);
    }
    check(output.join(',') === '2,3,4', 'TransformStream pipeline');

    const blob = new Blob([ 'workerlet', new Uint8Array([ 33 ]) ], {
        type: 'Text/Plain',
    });
    check(blob.size === 10 && blob.type === 'text/plain', 'Blob metadata');
    check(await blob.text() === 'workerlet!', 'Blob.text');
    const file = new File([ blob ], 'workerlet.txt', {
        type: 'text/plain',
        lastModified: 123,
    });
    check(
        file.name === 'workerlet.txt' && file.lastModified === 123 &&
            await file.text() === 'workerlet!',
        'File behavior',
    );

    const form = new FormData();
    form.append('name', 'workerlet');
    form.append('file', file);
    check(form.get('name') === 'workerlet', 'FormData string entry');
    check(form.get('file') instanceof File, 'FormData file entry');

    const multipartPrefix = new TextEncoder().encode(
        '--workerlet-boundary\r\n' +
        'Content-Disposition: form-data; name="upload"; ' +
        'filename="binary.bin"\r\n' +
        'Content-Type: application/octet-stream\r\n\r\n',
    );
    const multipartFileBytes = new Uint8Array([ 0x00, 0xff, 0x80, 0x41 ]);
    const multipartSuffix =
        new TextEncoder().encode('\r\n--workerlet-boundary--\r\n');
    const multipartBody = new Uint8Array(
        multipartPrefix.length +
        multipartFileBytes.length +
        multipartSuffix.length,
    );
    multipartBody.set(multipartPrefix, 0);
    multipartBody.set(multipartFileBytes, multipartPrefix.length);
    multipartBody.set(
        multipartSuffix,
        multipartPrefix.length + multipartFileBytes.length,
    );
    const multipartRequest = new Request('https://example.test/upload', {
        method: 'POST',
        headers: {
            'content-type':
                'multipart/form-data; boundary=workerlet-boundary',
        },
        body: multipartBody,
    });
    const parsedMultipart = await multipartRequest.formData();
    const parsedFile = parsedMultipart.get('upload');
    check(
        parsedFile !== null &&
            typeof parsedFile.arrayBuffer === 'function',
        'multipart binary file entry',
    );
    if (parsedFile !== null &&
        typeof parsedFile.arrayBuffer === 'function') {
        const parsedBytes =
            new Uint8Array(await parsedFile.arrayBuffer());
        check(
            parsedBytes.length === multipartFileBytes.length &&
                parsedBytes.every(
                    (value, index) =>
                        value === multipartFileBytes[index]),
            `multipart binary bytes: ${Array.from(parsedBytes).join(',')}`,
        );
    }
    check(multipartRequest.bodyUsed,
        'Request.formData marks the body as used');
    let multipartSecondReadRejected = false;
    try {
        await multipartRequest.arrayBuffer();
    } catch (error) {
        multipartSecondReadRejected = error instanceof TypeError;
    }
    check(multipartSecondReadRejected,
        'Request.formData prevents a second body read');

    const multipartResponse = new Response(multipartBody.slice(), {
        headers: {
            'content-type':
                'multipart/form-data; boundary=workerlet-boundary',
        },
    });
    const responseMultipart = await multipartResponse.formData();
    const responseMultipartFile = responseMultipart.get('upload');
    check(
        responseMultipartFile !== null &&
            typeof responseMultipartFile.arrayBuffer === 'function',
        'Response multipart binary file entry',
    );
    if (responseMultipartFile !== null &&
        typeof responseMultipartFile.arrayBuffer === 'function') {
        const responseMultipartBytes =
            new Uint8Array(await responseMultipartFile.arrayBuffer());
        check(
            responseMultipartBytes.length === multipartFileBytes.length &&
                responseMultipartBytes.every(
                    (value, index) =>
                        value === multipartFileBytes[index]),
            'Response multipart preserves binary bytes: ' +
                `${Array.from(responseMultipartBytes).join(',')}`,
        );
    }

    const mixedCaseMultipartRequest =
        new Request('https://example.test/upload', {
            method: 'POST',
            headers: {
                'content-type':
                    'Multipart/Form-Data; Boundary="workerlet-boundary"',
            },
            body: multipartBody.slice(),
        });
    const mixedCaseMultipart =
        await mixedCaseMultipartRequest.formData();
    const mixedCaseMultipartFile = mixedCaseMultipart.get('upload');
    check(
        mixedCaseMultipartFile !== null &&
            typeof mixedCaseMultipartFile.arrayBuffer === 'function',
        'multipart media type and boundary parameter are case-insensitive',
    );
    if (mixedCaseMultipartFile !== null &&
        typeof mixedCaseMultipartFile.arrayBuffer === 'function') {
        const mixedCaseMultipartBytes =
            new Uint8Array(await mixedCaseMultipartFile.arrayBuffer());
        check(
            mixedCaseMultipartBytes.length === multipartFileBytes.length &&
                mixedCaseMultipartBytes.every(
                    (value, index) =>
                        value === multipartFileBytes[index]),
            'mixed-case multipart preserves binary bytes: ' +
                `${Array.from(mixedCaseMultipartBytes).join(',')}`,
        );
    }

    /*
     * A boundary token inside a file is ordinary payload unless it appears as
     * a complete delimiter line. Searching for the token alone truncates valid
     * binary data.
     */
    const collisionFileBytes = new Uint8Array([
        0x41, 0x2d, 0x2d, 0x77, 0x69, 0x6e, 0x74, 0x65, 0x72, 0x2d,
        0x62, 0x6f, 0x75, 0x6e, 0x64, 0x61, 0x72, 0x79, 0x2d, 0x58,
        0xff,
    ]);
    const collisionBody = new Uint8Array(
        multipartPrefix.length +
        collisionFileBytes.length +
        multipartSuffix.length,
    );
    collisionBody.set(multipartPrefix, 0);
    collisionBody.set(collisionFileBytes, multipartPrefix.length);
    collisionBody.set(
        multipartSuffix,
        multipartPrefix.length + collisionFileBytes.length,
    );
    const collisionRequest =
        new Request('https://example.test/upload', {
            method: 'POST',
            headers: {
                'content-type':
                    'multipart/form-data; boundary=workerlet-boundary',
            },
            body: collisionBody,
        });
    const collisionMultipart = await collisionRequest.formData();
    const collisionFile = collisionMultipart.get('upload');
    check(
        collisionFile !== null &&
            typeof collisionFile.arrayBuffer === 'function',
        'multipart file containing a boundary-like byte sequence',
    );
    if (collisionFile !== null &&
        typeof collisionFile.arrayBuffer === 'function') {
        const collisionParsedBytes =
            new Uint8Array(await collisionFile.arrayBuffer());
        check(
            collisionParsedBytes.length === collisionFileBytes.length &&
                collisionParsedBytes.every(
                    (value, index) =>
                        value === collisionFileBytes[index]),
            'multipart ignores boundary-like bytes inside file payload: ' +
                `${Array.from(collisionParsedBytes).join(',')}`,
        );
    }

    const response = new Response(blob, {
        status: 201,
        headers: { 'x-workerlet': 'yes' },
    });
    const clone = response.clone();
    check(response.status === 201 && response.headers.get('x-workerlet') === 'yes',
        'Response metadata');
    check(await response.text() === 'workerlet!' && await clone.text() === 'workerlet!',
        'Response clone body');
    check(clone instanceof Response, 'Response.clone result brand');
    check(clone.headers instanceof Headers, 'Response.clone Headers brand');

    try {
        const errorClone = Response.error().clone();
        check(errorClone instanceof Response,
            'Response.error clone result brand');
        check(
            errorClone.status === 0 &&
                errorClone.type === 'error' &&
                !errorClone.ok,
            'Response.error clone metadata',
        );
        check(errorClone.headers instanceof Headers,
            'Response.error clone Headers brand');
    } catch (error) {
        failures.push(
            'Response.error clone must not throw:' +
            `${error?.constructor?.name ?? error}`,
        );
    }

    const request = new Request('https://example.test/clone', {
        method: 'POST',
        headers: { 'x-workerlet': 'yes' },
        body: 'request-body',
    });
    const requestClone = request.clone();
    check(requestClone instanceof Request, 'Request.clone result brand');
    check(requestClone.headers instanceof Headers,
        'Request.clone Headers brand');
    check(
        await request.text() === 'request-body' &&
            await requestClone.text() === 'request-body',
        'Request clone body',
    );
}

async function testCompressionAndCrypto() {
    const input = new TextEncoder().encode('workerlet-'.repeat(128));
    const compressed = new Blob([ input ])
        .stream()
        .pipeThrough(new CompressionStream('gzip'));
    const decompressed = compressed.pipeThrough(
        new DecompressionStream('gzip'),
    );
    const output = new Uint8Array(await new Response(decompressed).arrayBuffer());
    check(output.length === input.length, 'compression length');
    check(output.every((value, index) => value === input[index]),
        'compression round trip');

    const digest = new Uint8Array(
        await crypto.subtle.digest(
            'SHA-256',
            new TextEncoder().encode('abc'),
        ),
    );
    const hex = Array.from(digest, value => value.toString(16).padStart(2, '0'))
        .join('');
    check(
        hex === 'ba7816bf8f01cfea414140de5dae2223' +
            'b00361a396177a9cb410ff61f20015ad',
        'SubtleCrypto.digest',
    );
    check(
        /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/
            .test(crypto.randomUUID()),
        'crypto.randomUUID v4',
    );
    const random = new Uint8Array(32);
    crypto.getRandomValues(random);
    check(random.some(value => value !== 0), 'crypto.getRandomValues');

    const quotaErr = new QuotaExceededError('x', { quota: 10, requested: 20 });
    const clonedQuota = structuredClone(quotaErr);
    check(
        clonedQuota !== quotaErr &&
            clonedQuota.constructor === QuotaExceededError &&
            clonedQuota.name === 'QuotaExceededError' &&
            clonedQuota.message === 'x' &&
            clonedQuota.code === 22 &&
            clonedQuota.quota === 10 &&
            clonedQuota.requested === 20,
        'structuredClone preserves QuotaExceededError top-level',
    );
    const defaultQuota = structuredClone(new QuotaExceededError('d'));
    check(
        defaultQuota.constructor === QuotaExceededError &&
            defaultQuota.quota === null &&
            defaultQuota.requested === null,
        'structuredClone preserves default null QuotaExceededError fields',
    );
    const graph = { a: quotaErr, b: quotaErr, list: [quotaErr] };
    graph.self = graph;
    const clonedGraph = structuredClone(graph);
    check(
        clonedGraph.self === clonedGraph &&
            clonedGraph.a === clonedGraph.b &&
            clonedGraph.a === clonedGraph.list[0] &&
            clonedGraph.a !== quotaErr &&
            clonedGraph.a.constructor === QuotaExceededError &&
            clonedGraph.a.quota === 10 &&
            clonedGraph.a.requested === 20,
        'structuredClone preserves nested, cyclic and shared QuotaExceededError refs',
    );
    check(
        Object.is(new QuotaExceededError('', { quota: -0 }).quota, -0) &&
            Object.is(structuredClone(new QuotaExceededError('', { quota: -0 })).quota, -0),
        'QuotaExceededError preserves signed negative zero',
    );
    for (const [label, fn, expectedName] of [
        ['missing arg', () => crypto.getRandomValues(), 'TypeError'],
        ['plain object', () => crypto.getRandomValues({}), 'TypeError'],
        ['Float32Array', () => crypto.getRandomValues(new Float32Array(1)), 'TypeMismatchError'],
        ['DataView', () => crypto.getRandomValues(new DataView(new ArrayBuffer(4))), 'TypeMismatchError'],
    ]) {
        let actualName = 'no-throw';
        try {
            fn();
        } catch (err) {
            actualName = err?.name ?? String(err);
        }
        check(
            actualName === expectedName,
            `crypto.getRandomValues(${label}) expected ${expectedName}, got ${actualName}`,
        );
    }
    const shadowedView = new Uint8Array(1);
    Object.defineProperty(shadowedView, 'byteLength', { value: 65537 });
    check(
        crypto.getRandomValues(shadowedView) === shadowedView,
        'crypto.getRandomValues uses internal [[ByteLength]] slot',
    );
    let oversizedOk = false;
    try {
        crypto.getRandomValues(new Uint8Array(65537));
    } catch (err) {
        oversizedOk =
            err.constructor === QuotaExceededError &&
            err.name === 'QuotaExceededError' &&
            err.code === 22 &&
            err.quota === null &&
            err.requested === null;
    }
    check(oversizedOk, 'crypto.getRandomValues oversized throws QuotaExceededError');
}

function checkCase(label, run) {
    try {
        check(run() === true, label);
    } catch (error) {
        failures.push(`${label}: threw ${error.name} (${error.message})`);
    }
}

function testQuotaCloneAndTransfer() {
    const quota = new QuotaExceededError('limit', { quota: 10, requested: 20 });
    function isClonedQuota(value) {
        return value !== quota && value instanceof QuotaExceededError &&
            value.message === 'limit' && value.quota === 10 && value.requested === 20;
    }
    function throwsDataCloneError(run) {
        try {
            run();
        } catch (error) {
            return error instanceof DOMException && error.name === 'DataCloneError';
        }
        return false;
    }
    checkCase('clone keeps enumerable array properties and aliases', () => {
        const source = [quota];
        source.detail = quota;
        const copy = structuredClone(source);
        return Array.isArray(copy) && Object.hasOwn(copy, 'detail') &&
            isClonedQuota(copy[0]) && copy.detail === copy[0];
    });
    checkCase('clone preserves sparse array holes and trailing length', () => {
        const source = new Array(5);
        source[2] = quota;
        const copy = structuredClone(source);
        return Array.isArray(copy) && copy.length === 5 &&
            Object.keys(copy).join(',') === '2' && isClonedQuota(copy[2]);
    });
    checkCase('clone copies own data on a class instance containing a quota error', () => {
        class Record {
            constructor() {
                this.error = quota;
                this.label = 'batch';
            }
        }
        const copy = structuredClone(new Record());
        return Object.getPrototypeOf(copy) === Object.prototype && copy.label === 'batch' &&
            Object.hasOwn(copy, 'error') && isClonedQuota(copy.error);
    });
    checkCase('clone rejects duplicate transfers before detaching the buffer', () => {
        const bytes = Uint8Array.of(3, 17, 5);
        const buffer = bytes.buffer;
        const rejected = throwsDataCloneError(() =>
            structuredClone(quota, { transfer: [buffer, buffer] }));
        return rejected && buffer.byteLength === 3 && bytes.join(',') === '3,17,5';
    });
    checkCase('clone rejects an already detached transfer', () => {
        const buffer = new ArrayBuffer(3);
        const first = structuredClone(buffer, { transfer: [buffer] });
        return first.byteLength === 3 && buffer.byteLength === 0 &&
            throwsDataCloneError(() => structuredClone(quota, { transfer: [buffer] }));
    });
    checkCase('clone reads transfer once and preserves transferred buffer identity and bytes', () => {
        const buffer = Uint8Array.of(3, 17, 5).buffer;
        let reads = 0;
        const copy = structuredClone({ error: quota, buffer, alias: buffer }, {
            get transfer() {
                ++reads;
                return [buffer];
            },
        });
        return reads === 1 && buffer.byteLength === 0 && isClonedQuota(copy.error) &&
            copy.buffer !== buffer && copy.buffer === copy.alias && copy.buffer.byteLength === 3 &&
            new Uint8Array(copy.buffer).join(',') === '3,17,5';
    });
    checkCase('transfer snapshots bytes after getters and preserves both view backings', () => {
        const data = Uint8Array.of(4, 8, 12, 16);
        const view = new DataView(data.buffer, 1, 2);
        const source = { data, view, buffer: data.buffer, get last() {
            data[1] = 51;
            return quota;
        } };
        const copy = structuredClone(source, { transfer: [data.buffer] });
        return data.buffer.byteLength === 0 && copy.buffer === copy.data.buffer &&
            copy.buffer === copy.view.buffer && copy.view.byteOffset === 1 &&
            copy.view.byteLength === 2 && copy.view.getUint8(0) === 51 &&
            copy.data.join(',') === '4,51,12,16' && isClonedQuota(copy.last);
    });
    checkCase('clone propagates the original getter exception before transferring', () => {
        const buffer = Uint8Array.of(29).buffer;
        const failure = new RangeError('stop');
        let calls = 0;
        try {
            structuredClone({ error: quota, get next() { ++calls; throw failure; } },
                { transfer: [buffer] });
        } catch (error) {
            return error === failure && calls === 1 && new Uint8Array(buffer)[0] === 29;
        }
        return false;
    });
}

function testRandomValueViews() {
    checkCase('getRandomValues returns an attached empty integer view', () => {
        const view = new Uint8Array(0);
        return crypto.getRandomValues(view) === view;
    });
    for (const length of [0, 1]) {
        checkCase(`getRandomValues returns the detached integer view (original length ${length})`, () => {
            const buffer = new ArrayBuffer(length);
            const view = new Uint8Array(buffer);
            const transferred = structuredClone(buffer, { transfer: [buffer] });
            // Even a buffer originally of length zero must actually have detached.
            let detached = false;
            try {
                new Uint8Array(buffer);
            } catch (error) {
                detached = error instanceof TypeError;
            }
            return detached && transferred.byteLength === length && view.byteLength === 0 &&
                crypto.getRandomValues(view) === view;
        });
    }
    checkCase('getRandomValues rejects a shared integer view with TypeError', () => {
        const view = new Uint8Array(new SharedArrayBuffer(1));
        try {
            crypto.getRandomValues(view);
        } catch (error) {
            return error instanceof TypeError;
        }
        return false;
    });
}

function testConsoleAndPerformance() {
    const required = [
        'assert', 'clear', 'count', 'countReset', 'debug', 'dir', 'dirxml',
        'error', 'group', 'groupCollapsed', 'groupEnd', 'info', 'log', 'table',
        'time', 'timeEnd', 'timeLog', 'trace', 'warn',
    ];
    check(
        required.every(name => typeof console[name] === 'function'),
        'Console Standard method surface',
    );

    for (const operation of [
        () => console.count('contract'),
        () => console.countReset('contract'),
        () => console.group('contract'),
        () => console.groupEnd(),
        () => console.time('contract'),
        () => console.timeLog('contract'),
        () => console.timeEnd('contract'),
        () => console.dir({ contract: true }),
        () => console.table([ { contract: true } ]),
        () => console.trace('contract'),
        () => console.clear(),
    ]) {
        try {
            operation();
        } catch (error) {
            failures.push(`console operation threw: ${error}`);
        }
    }

    let illegalConstructor = false;
    try {
        new Performance();
    } catch (error) {
        illegalConstructor = error instanceof TypeError;
    }
    check(illegalConstructor, 'Performance illegal constructor');
    const first = performance.now();
    const second = performance.now();
    check(Number.isFinite(performance.timeOrigin) && performance.timeOrigin > 0,
        'Performance.timeOrigin');
    check(Number.isFinite(first) && second >= first, 'Performance.now monotonic');
    check(performance instanceof Performance, 'Performance brand');
    check(performance.toJSON().timeOrigin === performance.timeOrigin,
        'Performance.toJSON');
}

async function testHeadersInitAndRequestReferrer() {
    // 1. HeadersInit consistency across Headers, Request, and Response constructors:
    //    a genuine Headers instance with own Symbol.iterator must invoke it exactly
    //    once and deliver only the yielded entries across all three constructors.
    for (const kind of ['Headers', 'Request', 'Response']) {
        let calls = 0;
        const src = new Headers([['original', 'one']]);
        src[Symbol.iterator] = function* () {
            calls += 1;
            yield ['custom', 'two'];
        };
        let out;
        if (kind === 'Headers') {
            out = new Headers(src);
        } else if (kind === 'Request') {
            out = new Request('https://example.test/headers-init', { headers: src }).headers;
        } else {
            out = new Response(null, { headers: src }).headers;
        }
        const entries = [...out.entries()];
        check(
            calls === 1 &&
                entries.length === 1 &&
                entries[0][0] === 'custom' &&
                entries[0][1] === 'two',
            `${kind} HeadersInit custom Symbol.iterator calls=${calls} entries=${JSON.stringify(entries)}`,
        );

        const plain = new Headers([['original', 'one']]);
        const plainOut =
            kind === 'Headers'
                ? new Headers(plain)
                : kind === 'Request'
                  ? new Request('https://example.test/headers-plain', { headers: plain }).headers
                  : new Response(null, { headers: plain }).headers;
        const plainEntries = [...plainOut.entries()];
        check(
            plainEntries.length === 1 &&
                plainEntries[0][0] === 'original' &&
                plainEntries[0][1] === 'one',
            `${kind} HeadersInit plain Headers copy`,
        );

        const throwing = new Headers([['original', 'one']]);
        const expectedError = new RangeError(`${kind}-iter-boom`);
        throwing[Symbol.iterator] = function () {
            throw expectedError;
        };
        let caught = null;
        try {
            if (kind === 'Headers') new Headers(throwing);
            else if (kind === 'Request') new Request('https://example.test/', { headers: throwing });
            else new Response(null, { headers: throwing });
        } catch (err) {
            caught = err;
        }
        check(
            caught === expectedError,
            `${kind} HeadersInit propagates exact custom Symbol.iterator exception`,
        );
    }

    // 2. RequestInit.referrer Web IDL dictionary lookup:
    //    omitted -> "about:client"; explicit "" (enumerable or non-enumerable) -> "";
    //    getter invoked exactly once; valid URL and clone() preserved.
    check(
        new Request('https://example.test/ref').referrer === 'about:client',
        'Request.referrer defaults to about:client',
    );
    check(
        new Request('https://example.test/ref', { referrer: '' }).referrer === '',
        'Request.referrer preserves enumerable empty string',
    );
    const nonEnumEmpty = Object.defineProperty({}, 'referrer', {
        value: '',
        enumerable: false,
    });
    const reqNonEnum = new Request('https://example.test/ref', nonEnumEmpty);
    check(
        reqNonEnum.referrer === '' && reqNonEnum.clone().referrer === '',
        `Request.referrer preserves non-enumerable empty string (got ${JSON.stringify(reqNonEnum.referrer)})`,
    );
    let getterCalls = 0;
    const nonEnumGetter = Object.defineProperty({}, 'referrer', {
        get() {
            getterCalls += 1;
            return '';
        },
        enumerable: false,
    });
    const reqGetter = new Request('https://example.test/ref', nonEnumGetter);
    check(
        reqGetter.referrer === '' && getterCalls === 1,
        `Request.referrer non-enumerable getter value=${JSON.stringify(reqGetter.referrer)} calls=${getterCalls}`,
    );
    const reqUrl = new Request('https://example.test/ref', {
        referrer: 'https://ref.example.test/origin',
    });
    check(
        reqUrl.referrer === 'https://ref.example.test/origin' &&
            reqUrl.clone().referrer === 'https://ref.example.test/origin',
        'Request.referrer preserves valid https URL across clone',
    );

    // 3. RequestInit Web IDL dictionary member conversion order:
    //    each member must be read AND converted before reading the next member.
    {
        const trace = [];
        let marker = 'before';
        const orderedInit = {
            get headers() {
                trace.push('get-headers');
                return {
                    *[Symbol.iterator]() {
                        trace.push('iterate-headers');
                        marker = 'after';
                        yield ['x-test', 'ok'];
                    },
                };
            },
            get referrer() {
                trace.push('get-referrer');
                return `https://unit.test/${marker}`;
            },
        };
        const orderedReq = new Request('https://unit.test/', orderedInit);
        check(
            trace.join(',') === 'get-headers,iterate-headers,get-referrer' &&
                orderedReq.referrer === 'https://unit.test/after' &&
                orderedReq.headers.get('x-test') === 'ok',
            `RequestInit converts headers before reading referrer (trace=${trace.join(',')}, referrer=${orderedReq.referrer})`,
        );

        const errTrace = [];
        let laterReferrerReads = 0;
        const headersErr = new RangeError('headers-first');
        const dualThrowInit = {
            get headers() {
                errTrace.push('get-headers');
                return {
                    *[Symbol.iterator]() {
                        errTrace.push('iterate-headers');
                        throw headersErr;
                    },
                };
            },
            get referrer() {
                laterReferrerReads += 1;
                errTrace.push('get-referrer');
                throw new TypeError('referrer-later');
            },
        };
        let caughtErr = null;
        try {
            new Request('https://unit.test/', dualThrowInit);
        } catch (err) {
            caughtErr = err;
        }
        check(
            caughtErr === headersErr &&
                laterReferrerReads === 0 &&
                errTrace.join(',') === 'get-headers,iterate-headers',
            `RequestInit throws earlier headers exception before reading referrer (err=${caughtErr}, reads=${laterReferrerReads}, trace=${errTrace.join(',')})`,
        );

        const ordinaryReq = new Request('https://unit.test/', {
            headers: { 'x-plain': 'yes' },
            referrer: 'https://unit.test/plain',
        });
        check(
            ordinaryReq.headers.get('x-plain') === 'yes' &&
                ordinaryReq.referrer === 'https://unit.test/plain',
            'RequestInit ordinary headers + referrer preserved',
        );

        // Additional RequestInit member conversion-order checks across body, cache,
        // credentials, integrity, method, mode, referrer, referrerPolicy, and signal.
        {
            const t = [];
            let m = 'before';
            const r = new Request('https://unit.test/', {
                get method() {
                    t.push('get-method');
                    return {
                        toString() {
                            t.push('conv-method');
                            m = 'after';
                            return 'POST';
                        },
                    };
                },
                get referrer() {
                    t.push('get-referrer');
                    return `https://unit.test/${m}`;
                },
            });
            check(
                t.join(',') === 'get-method,conv-method,get-referrer' &&
                    r.method === 'POST' &&
                    r.referrer === 'https://unit.test/after',
                `RequestInit converts method before reading referrer (${t.join(',')}, ${r.referrer})`,
            );
        }
        {
            const t = [];
            let refReads = 0;
            const err = new RangeError('method-first');
            let caught = null;
            try {
                new Request('https://unit.test/', {
                    get method() {
                        t.push('get-method');
                        return { toString() { t.push('conv-method'); throw err; } };
                    },
                    get referrer() {
                        refReads += 1;
                        t.push('get-referrer');
                        throw new TypeError('referrer-later');
                    },
                });
            } catch (e) {
                caught = e;
            }
            check(
                caught === err && refReads === 0 && t.join(',') === 'get-method,conv-method',
                'RequestInit method conversion error prevents reading referrer',
            );
        }
        {
            let refReads = 0;
            let caught = null;
            try {
                new Request('https://unit.test/', {
                    get method() { return 'G\u0100T'; },
                    get referrer() { refReads += 1; return 'https://unit.test/'; },
                });
            } catch (e) {
                caught = e;
            }
            check(
                caught instanceof TypeError && refReads === 0,
                'RequestInit non-ByteString method throws TypeError before reading referrer',
            );
        }
        {
            const t = [];
            let m = 'before';
            const r = new Request('https://unit.test/', {
                get credentials() {
                    t.push('get-credentials');
                    return {
                        toString() {
                            t.push('conv-credentials');
                            m = 'after';
                            return 'include';
                        },
                    };
                },
                get headers() {
                    t.push('get-headers');
                    return [['x-mark', m]];
                },
            });
            check(
                t.join(',') === 'get-credentials,conv-credentials,get-headers' &&
                    r.credentials === 'include' &&
                    r.headers.get('x-mark') === 'after',
                `RequestInit converts credentials before reading headers (${t.join(',')})`,
            );
        }
        {
            const t = [];
            let m = 'before';
            const r = new Request('https://unit.test/', {
                get mode() {
                    t.push('get-mode');
                    return {
                        toString() {
                            t.push('conv-mode');
                            m = 'after';
                            return 'cors';
                        },
                    };
                },
                get referrer() {
                    t.push('get-referrer');
                    return `https://unit.test/${m}`;
                },
            });
            check(
                t.join(',') === 'get-mode,conv-mode,get-referrer' &&
                    r.mode === 'cors' &&
                    r.referrer === 'https://unit.test/after',
                `RequestInit converts mode before reading referrer (${t.join(',')})`,
            );
        }
        {
            const t = [];
            let m = 'before';
            const r = new Request('https://unit.test/', {
                get cache() {
                    t.push('get-cache');
                    return {
                        toString() {
                            t.push('conv-cache');
                            m = 'after';
                            return 'default';
                        },
                    };
                },
                get headers() {
                    t.push('get-headers');
                    return [['x-mark', m]];
                },
            });
            check(
                t.join(',') === 'get-cache,conv-cache,get-headers' &&
                    r.headers.get('x-mark') === 'after',
                'RequestInit converts cache before reading headers',
            );
        }
        {
            const t = [];
            let windowReads = 0;
            let caught = null;
            try {
                new Request('https://unit.test/', {
                    get signal() { t.push('get-signal'); return {}; },
                    get window() { windowReads += 1; t.push('get-window'); return null; },
                });
            } catch (e) {
                caught = e;
            }
            check(
                caught instanceof TypeError && windowReads === 0,
                'RequestInit invalid signal throws TypeError before reading window',
            );
        }
        {
            const t = [];
            const r = new Request('https://unit.test/', {
                credentials: { toString() { t.push('conv-credentials'); return 'omit'; } },
                mode: { toString() { t.push('conv-mode'); return 'no-cors'; } },
            });
            check(
                t.join(',') === 'conv-credentials,conv-mode' &&
                    r.credentials === 'omit' &&
                    r.mode === 'no-cors',
                'RequestInit plain data objects for credentials and mode convert in order',
            );
        }
        {
            const t = [];
            let statusVal = 200;
            const res = new Response(null, {
                get headers() {
                    t.push('get-headers');
                    return {
                        *[Symbol.iterator]() {
                            t.push('iterate-headers');
                            statusVal = 201;
                            yield ['x-res', 'ok'];
                        },
                    };
                },
                get status() {
                    t.push('get-status');
                    return statusVal;
                },
                get statusText() {
                    t.push('get-statusText');
                    return 'Created';
                },
            });
            check(
                t.join(',') === 'get-headers,iterate-headers,get-status,get-statusText' &&
                    res.status === 201 &&
                    res.headers.get('x-res') === 'ok',
                `ResponseInit converts headers before reading status (${t.join(',')})`,
            );
        }
        // 4. RequestInit.duplex & priority enum validation, ResponseInit unsigned short / ByteString,
        //    and deferred HTTP header field-name validation after dictionary conversion.
        {
            check(
                new Request('https://unit.test/', { duplex: 'half' }).method === 'GET',
                'RequestInit accepts duplex: "half"',
            );
            let duplexInvalidErr = null;
            try {
                new Request('https://unit.test/', { duplex: 'full' });
            } catch (e) {
                duplexInvalidErr = e;
            }
            check(
                duplexInvalidErr instanceof TypeError,
                'RequestInit rejects invalid duplex: "full" with TypeError',
            );

            for (const api of ['Request', 'fetch']) {
                let laterReads = 0;
                let caught = null;
                const init = {
                    duplex: 'full',
                    get headers() {
                        laterReads += 1;
                        throw new RangeError('later');
                    },
                };
                try {
                    if (api === 'Request') new Request('https://unit.test/', init);
                    else await fetch('https://unit.test/', init);
                } catch (e) {
                    caught = e;
                }
                check(
                    caught instanceof TypeError && laterReads === 0,
                    `${api} rejects invalid duplex before reading headers (laterReads=${laterReads})`,
                );
            }

            check(
                new Request('https://unit.test/', { priority: 'high' }).method === 'GET' &&
                    new Request('https://unit.test/', { priority: 'low' }).method === 'GET' &&
                    new Request('https://unit.test/', { priority: 'auto' }).method === 'GET',
                'RequestInit accepts standard priority enum values',
            );
            {
                let redirectReads = 0;
                let caught = null;
                try {
                    new Request('https://unit.test/', {
                        priority: 'urgent',
                        get redirect() {
                            redirectReads += 1;
                            return 'follow';
                        },
                    });
                } catch (e) {
                    caught = e;
                }
                check(
                    caught instanceof TypeError && redirectReads === 0,
                    'RequestInit rejects invalid priority before reading redirect',
                );
            }

            // ResponseInit.status unsigned short (ToUint16) and statusText ByteString.
            check(
                new Response(null, { status: 65736 }).status === 200,
                'ResponseInit.status wraps unsigned short (65736 -> 200)',
            );
            check(
                new Response(null, { status: 200.75 }).status === 200,
                'ResponseInit.status truncates unsigned short (200.75 -> 200)',
            );
            check(
                new Response(null, { statusText: '\u00ff' }).statusText.charCodeAt(0) === 255,
                'ResponseInit.statusText accepts Latin-1 U+00FF ByteString',
            );
            {
                let wsReads = 0;
                let caught = null;
                try {
                    new Response(null, {
                        statusText: '\u0100',
                        get webSocket() {
                            wsReads += 1;
                            throw new RangeError('later');
                        },
                    });
                } catch (e) {
                    caught = e;
                }
                check(
                    caught instanceof TypeError && wsReads === 0,
                    `ResponseInit.statusText rejects U+0100 ByteString before reading webSocket (wsReads=${wsReads})`,
                );
            }

            // Deferred HTTP header field-name validation vs early ByteString validation.
            for (const which of ['Request', 'Response']) {
                const sentinel = new RangeError('later');
                let laterReads = 0;
                const initBadName = { headers: [['bad name', 'yes']] };
                Object.defineProperty(initBadName, which === 'Request' ? 'referrer' : 'status', {
                    get() {
                        laterReads += 1;
                        throw sentinel;
                    },
                });
                let caught = null;
                try {
                    if (which === 'Request') new Request('https://unit.test/', initBadName);
                    else new Response(null, initBadName);
                } catch (e) {
                    caught = e;
                }
                check(
                    caught === sentinel && laterReads === 1,
                    `${which} defers HTTP header-name validation until after dictionary conversion (reads=${laterReads})`,
                );

                // Control: non-ByteString header value MUST still fail early during dictionary conversion.
                let byteLaterReads = 0;
                const initNonByte = { headers: [['x-test', '\u0100']] };
                Object.defineProperty(initNonByte, which === 'Request' ? 'referrer' : 'status', {
                    get() {
                        byteLaterReads += 1;
                        throw sentinel;
                    },
                });
                let byteCaught = null;
                try {
                    if (which === 'Request') new Request('https://unit.test/', initNonByte);
                    else new Response(null, initNonByte);
                } catch (e) {
                    byteCaught = e;
                }
                check(
                    byteCaught instanceof TypeError && byteLaterReads === 0,
                    `${which} rejects non-ByteString header value during dictionary conversion (reads=${byteLaterReads})`,
                );

                // Control: invalid header name still throws TypeError when later members succeed.
                let fillCaught = null;
                try {
                    if (which === 'Request') {
                        new Request('https://unit.test/', { headers: [['bad name', 'yes']] });
                    } else {
                        new Response(null, { headers: [['bad name', 'yes']] });
                    }
                } catch (e) {
                    fillCaught = e;
                }
                check(
                    fillCaught instanceof TypeError,
                    `${which} rejects invalid HTTP header name during header fill`,
                );
            }

            // 5. HeadersInit snapshot isolation when mutable Headers or pair arrays are
            //    mutated in later init getters or Response.json data.toJSON().
            for (const kind of ['Request', 'Response', 'Response.json']) {
                for (const asList of [false, true]) {
                    const srcHeaders = new Headers([['x-value', 'before']]);
                    const inputHeaders = asList ? [...srcHeaders] : srcHeaders;
                    let laterReads = 0;
                    function mutateSource() {
                        laterReads += 1;
                        srcHeaders.set('x-value', 'after');
                        if (asList) inputHeaders[0][1] = 'after';
                    }
                    let obj;
                    if (kind === 'Request') {
                        obj = new Request('https://unit.test/', {
                            headers: inputHeaders,
                            get referrer() {
                                mutateSource();
                                return '';
                            },
                        });
                    } else if (kind === 'Response') {
                        obj = new Response(null, {
                            headers: inputHeaders,
                            get status() {
                                mutateSource();
                                return 201;
                            },
                        });
                    } else {
                        obj = Response.json(1, {
                            headers: inputHeaders,
                            get status() {
                                mutateSource();
                                return 201;
                            },
                        });
                    }
                    check(
                        obj.headers.get('x-value') === 'before' &&
                            srcHeaders.get('x-value') === 'after' &&
                            laterReads === 1,
                        `${kind} (${asList ? 'list' : 'Headers'}) snapshots headers during conversion`,
                    );
                }
            }

            // 6. Response.json stage order: Web IDL init conversion -> JSON.stringify ->
            //    status range check -> header fill.
            {
                const initErr = new RangeError('init-first');
                const dataErr = new Error('data-later');
                const errTrace = [];
                let caught = null;
                try {
                    Response.json(
                        {
                            toJSON() {
                                errTrace.push('data');
                                throw dataErr;
                            },
                        },
                        {
                            get headers() {
                                errTrace.push('headers');
                                throw initErr;
                            },
                        },
                    );
                } catch (e) {
                    caught = e;
                }
                check(
                    caught === initErr && errTrace.join(',') === 'headers',
                    `Response.json converts init before serializing data (trace=${errTrace.join(',')})`,
                );

                const okTrace = [];
                const mutable = new Headers([['x-phase', 'before']]);
                const r = Response.json(
                    {
                        toJSON() {
                            okTrace.push('data');
                            mutable.set('x-phase', 'after');
                            return { ok: true };
                        },
                    },
                    {
                        get headers() {
                            okTrace.push('headers');
                            return mutable;
                        },
                    },
                );
                check(
                    okTrace.join(',') === 'headers,data' &&
                        r.headers.get('x-phase') === 'before' &&
                        r.headers.get('content-type') === 'application/json',
                    `Response.json snapshots headers before data.toJSON (trace=${okTrace.join(',')}, val=${r.headers.get('x-phase')})`,
                );

                for (const kind of ['Response', 'Response.json']) {
                    let statusErr = null;
                    try {
                        const init = { headers: [['bad name', 'ok']], status: 700 };
                        if (kind === 'Response') new Response(null, init);
                        else Response.json(1, init);
                    } catch (e) {
                        statusErr = e;
                    }
                    check(
                        statusErr instanceof RangeError,
                        `${kind} checks status range before filling headers (got ${statusErr?.name})`,
                    );
                }
            }
        }
    }
}

export default {
    async fetch() {
        testIntrinsicStreamConstructors();
        await testLazyEventSourceAndWasmIntrinsics();
        await testEventsAndReporting();
        await testTimers();
        await testEncodingAndUrl();
        await testStreamsAndBodies();
        await testCompressionAndCrypto();
        testQuotaCloneAndTransfer();
        testRandomValueViews();
        testConsoleAndPerformance();
        await testHeadersInitAndRequestReferrer();
        return Response.json({
            profile: 'WORKERLET-MIN-2025-subset-v1',
            passed: failures.length === 0,
            failures,
        });
    },
};

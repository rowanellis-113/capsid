const results = [];
const pending = new Set();
let promiseQueue = Promise.resolve();
let sealed = false;
let implicitTest = null;
let resolveCompletion;

const completion = new Promise(resolve => {
    resolveCompletion = resolve;
});

class AssertionError extends Error {
    constructor(message) {
        super(message);
        this.name = 'AssertionError';
    }
}

globalThis.AssertionError = AssertionError;

const format = value => {
    if (typeof value === 'string') {
        return JSON.stringify(value);
    }
    try {
        return JSON.stringify(value);
    } catch {
        return String(value);
    }
};

globalThis.format_value = format;

const assertionMessage = (description, detail) =>
    description ? `${description}: ${detail}` : detail;

const maybeComplete = () => {
    if (sealed && pending.size === 0) {
        resolveCompletion(Object.freeze(results.slice()));
    }
};

class HarnessTest {
    constructor(name, asynchronous, promiseTest = false) {
        this.name = name || 'Untitled test';
        this.promiseTest = promiseTest;
        this.completed = false;
        this.cleanups = [];
        if (asynchronous) {
            pending.add(this);
            if (promiseTest) {
                this.finished = new Promise(resolve => { this.resolveFinished = resolve; });
            } else {
                this.startTimeout();
            }
        }
    }

    startTimeout() {
        this.timeout = setTimeout(() => {
            if (this.completed) {
                this.publish('TIMEOUT', 'cleanup timed out', 'TimeoutError', 'cleanup');
            } else {
                this.finish('TIMEOUT', 'test timed out', 'TimeoutError', 'timeout');
            }
        }, 10000);
    }

    step(callback, thisValue, args = []) {
        if (this.completed) {
            return undefined;
        }
        try {
            return callback.apply(thisValue ?? this, args);
        } catch (error) {
            this.fail(error);
            return undefined;
        }
    }

    step_func(callback, thisValue) {
        return (...args) => this.step(callback, thisValue, args);
    }

    step_func_done(callback = () => {}, thisValue) {
        return (...args) => {
            if (this.completed) {
                return;
            }
            this.step(callback, thisValue, args);
            if (!this.completed) {
                this.done();
            }
        };
    }

    step_timeout(callback, delay, ...args) {
        return setTimeout(this.step_func(callback), delay, ...args);
    }

    unreached_func(description = 'reached unreachable code') {
        return this.step_func(() => {
            throw new AssertionError(description);
        });
    }

    add_cleanup(callback) {
        this.cleanups.push(callback);
    }

    fail(error) {
        if (this.completed) {
            return;
        }
        const summary = error?.message ?? String(error);
        const detail = error?.stack
            ? `${summary}\n${error.stack}`
            : summary;
        this.finish('FAIL', detail, error?.name ?? 'Error');
    }

    done() {
        if (!this.completed) {
            this.finish('PASS', '');
        }
    }

    finish(status, message, errorName = null, phase = 'test') {
        this.completed = true;
        const waits = [];
        const cleanupFailed = error => {
            status = 'FAIL';
            phase = 'cleanup';
            errorName = error?.name ?? 'Error';
            const summary = error?.message ?? String(error);
            const detail = error?.stack ? `${summary}\n${error.stack}` : summary;
            message += `${message ? '\n' : ''}cleanup failed: ${detail}`;
        };
        for (const cleanup of this.cleanups) {
            try {
                const value = cleanup();
                if (value === undefined) continue;
                if (this.promiseTest && value && typeof value.then === 'function') {
                    waits.push(Promise.resolve(value).catch(cleanupFailed));
                } else {
                    throw new TypeError('invalid cleanup return value');
                }
            } catch (error) {
                cleanupFailed(error);
            }
        }
        const publish = () => this.publish(status, message, errorName, phase);
        if (waits.length && phase !== 'timeout') {
            Promise.all(waits).then(publish);
        } else {
            publish();
        }
    }

    publish(status, message, errorName, phase) {
        if (this.published) return;
        this.published = true;
        clearTimeout(this.timeout);
        results.push({ name: this.name, status, message, errorName, phase });
        pending.delete(this);
        this.resolveFinished?.();
        maybeComplete();
    }
}

globalThis.setup = options => {
    if (typeof options === 'function') {
        options();
        return;
    }
    if (options?.single_test && !implicitTest) {
        implicitTest = new HarnessTest('single test', true);
    }
};

globalThis.test = (callback, name) => {
    const testCase = new HarnessTest(name, false);
    testCase.step(callback, testCase, [ testCase ]);
    if (!testCase.completed) {
        testCase.done();
    }
    return testCase;
};

globalThis.async_test = (callback, name) => {
    if (typeof callback !== 'function') {
        return new HarnessTest(callback, true);
    }
    const testCase = new HarnessTest(name, true);
    testCase.step(callback, testCase, [ testCase ]);
    return testCase;
};

globalThis.promise_test = (callback, name) => {
    const testCase = new HarnessTest(name, true, true);
    promiseQueue = promiseQueue.then(() => {
        testCase.startTimeout();
        try {
            const promise = callback.call(testCase, testCase);
            if (!promise || typeof promise.then !== 'function') {
                throw new AssertionError('promise_test callback must return a thenable');
            }
            Promise.resolve(promise).then(() => testCase.done(), error => testCase.fail(error));
        } catch (error) {
            testCase.fail(error);
        }
        return testCase.finished;
    });
    return testCase;
};

globalThis.step_timeout = (callback, delay, ...args) =>
    setTimeout(callback, delay, ...args);

globalThis.done = () => {
    if (implicitTest) {
        implicitTest.done();
        return;
    }
    sealed = true;
    maybeComplete();
};

globalThis.assert_true = (actual, description) => {
    if (actual !== true) {
        throw new AssertionError(
            assertionMessage(description, `expected true, got ${format(actual)}`),
        );
    }
};

globalThis.assert_false = (actual, description) => {
    if (actual !== false) {
        throw new AssertionError(
            assertionMessage(description, `expected false, got ${format(actual)}`),
        );
    }
};

globalThis.assert_equals = (actual, expected, description) => {
    if (!Object.is(actual, expected)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(expected)}, got ${format(actual)}`,
        ));
    }
};

globalThis.assert_not_equals = (actual, expected, description) => {
    if (Object.is(actual, expected)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected values to differ, both were ${format(actual)}`,
        ));
    }
};

globalThis.assert_array_equals = (actual, expected, description) => {
    if (typeof actual !== 'object' || actual === null ||
        !('length' in actual) || expected == null ||
        actual.length !== expected.length) {
        throw new AssertionError(assertionMessage(
            description,
            `array lengths differ: ${format(actual)} vs ${format(expected)}`,
        ));
    }
    for (let index = 0; index < expected.length; ++index) {
        if (Object.prototype.hasOwnProperty.call(actual, index) !==
                Object.prototype.hasOwnProperty.call(expected, index) ||
            !Object.is(actual[index], expected[index])) {
            throw new AssertionError(assertionMessage(
                description,
                `arrays differ at ${index}: ` +
                    `${format(actual[index])} vs ${format(expected[index])}`,
            ));
        }
    }
};

globalThis.assert_object_equals = (actual, expected, description) => {
    if (typeof actual !== 'object' || actual === null) {
        throw new AssertionError(assertionMessage(
            description,
            `value is ${format(actual)}, expected object`,
        ));
    }
    const checkEqual = (lhs, rhs, stack) => {
        stack.push(lhs);
        for (const prop in lhs) {
            if (!rhs.hasOwnProperty(prop)) {
                throw new AssertionError(assertionMessage(
                    description,
                    `unexpected property ${format(prop)}`,
                ));
            }
            if (typeof lhs[prop] === 'object' && lhs[prop] !== null) {
                if (stack.indexOf(lhs[prop]) === -1) {
                    checkEqual(lhs[prop], rhs[prop], stack);
                }
            } else if (!Object.is(lhs[prop], rhs[prop])) {
                throw new AssertionError(assertionMessage(
                    description,
                    `property ${format(prop)} expected ` +
                        `${format(rhs[prop])} got ${format(lhs[prop])}`,
                ));
            }
        }
        for (const prop in rhs) {
            if (!lhs.hasOwnProperty(prop)) {
                throw new AssertionError(assertionMessage(
                    description,
                    `expected property ${format(prop)} missing`,
                ));
            }
        }
        stack.pop();
    };
    checkEqual(actual, expected, []);
};

globalThis.assert_own_property = (object, property, description) => {
    if (!Object.prototype.hasOwnProperty.call(object, property)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected own property ${format(property)}`,
        ));
    }
};

globalThis.assert_not_own_property = (object, property, description) => {
    if (object.hasOwnProperty(property)) {
        throw new AssertionError(assertionMessage(
            description,
            `unexpected own property ${format(property)}`,
        ));
    }
};

globalThis.assert_readonly = (object, property, description) => {
    if (!(property in object)) {
        throw new AssertionError(assertionMessage(
            description,
            `property ${format(property)} not found`,
        ));
    }
    let current = object;
    let desc;
    while (
        current &&
        (desc = Object.getOwnPropertyDescriptor(current, property)) === undefined
    ) {
        current = Object.getPrototypeOf(current);
    }
    if (desc === undefined) {
        throw new AssertionError(assertionMessage(
            description,
            `could not find a descriptor for property ${format(property)}`,
        ));
    }
    if (Object.prototype.hasOwnProperty.call(desc, 'value')) {
        if (desc.writable !== false) {
            throw new AssertionError(assertionMessage(
                description,
                `descriptor [[Writable]] expected false, got ${format(desc.writable)}`,
            ));
        }
    } else if (
        Object.prototype.hasOwnProperty.call(desc, 'get') ||
        Object.prototype.hasOwnProperty.call(desc, 'set')
    ) {
        if (desc.set !== undefined) {
            throw new AssertionError(assertionMessage(
                description,
                `property ${format(property)} has a setter`,
            ));
        }
    } else {
        throw new AssertionError(assertionMessage(
            description,
            'invalid property descriptor',
        ));
    }
};

globalThis.assert_implements = (condition, description) => {
    if (!condition) {
        throw new AssertionError(
            assertionMessage(description, 'assert_implements failed'),
        );
    }
};

globalThis.assert_inherits = (object, property, description) => {
    if (!(property in object) ||
        Object.prototype.hasOwnProperty.call(object, property)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected inherited property ${format(property)}`,
        ));
    }
};

globalThis.assert_in_array = (actual, expected, description) => {
    if (expected.indexOf(actual) === -1) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(actual)} to be in ${format(expected)}`,
        ));
    }
};

globalThis.assert_regexp_match = (actual, expected, description) => {
    if (!expected.test(actual)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(actual)} to match ${expected}`,
        ));
    }
};

globalThis.assert_class_string = (object, expected, description) => {
    const actual = Object.prototype.toString.call(object);
    const classString = `[object ${expected}]`;
    if (actual !== classString) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${classString}, got ${actual}`,
        ));
    }
};

globalThis.assert_approx_equals =
    (actual, expected, epsilon, description) => {
        const matches = typeof actual === 'number' &&
            (isFinite(actual) || isFinite(expected)
                ? Math.abs(actual - expected) <= epsilon
                : Object.is(actual, expected));
        if (!matches) {
            throw new AssertionError(assertionMessage(
                description,
                `expected ${format(actual)} to be within ${epsilon} of ` +
                    format(expected),
            ));
        }
    };

globalThis.assert_greater_than = (actual, expected, description) => {
    if ((typeof actual !== 'number' && typeof actual !== 'bigint') ||
        typeof actual !== typeof expected || !(actual > expected)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(actual)} to be greater than ${format(expected)}`,
        ));
    }
};

globalThis.assert_greater_than_equal = (actual, expected, description) => {
    if ((typeof actual !== 'number' && typeof actual !== 'bigint') ||
        typeof actual !== typeof expected || !(actual >= expected)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(actual)} to be greater than or equal to ${format(expected)}`,
        ));
    }
};

globalThis.assert_less_than = (actual, expected, description) => {
    if ((typeof actual !== 'number' && typeof actual !== 'bigint') ||
        typeof actual !== typeof expected || !(actual < expected)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(actual)} to be less than ${format(expected)}`,
        ));
    }
};

globalThis.assert_less_than_equal = (actual, expected, description) => {
    if ((typeof actual !== 'number' && typeof actual !== 'bigint') ||
        typeof actual !== typeof expected || !(actual <= expected)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(actual)} to be less than or equal to ${format(expected)}`,
        ));
    }
};

globalThis.assert_between_inclusive = (actual, lower, upper, description) => {
    if ((typeof actual !== 'number' && typeof actual !== 'bigint') ||
        typeof lower !== typeof upper ||
        typeof actual !== typeof lower ||
        !(actual >= lower && actual <= upper)) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(actual)} to be between ${format(lower)} and ${format(upper)}`,
        ));
    }
};

globalThis.assert_throws_js = (constructor, callback, description) => {
    let thrown = false;
    try {
        callback();
    } catch (error) {
        thrown = true;
        assertErrorConstructor(error, constructor, description);
    }
    if (!thrown) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${constructor?.name} to be thrown`,
        ));
    }
};

const assertErrorConstructor = (error, constructor, description) => {
    if (error instanceof AssertionError) {
        throw error;
    }
    let ancestor = constructor;
    while (ancestor &&
           !(typeof ancestor === 'function' && ancestor.name === 'Error')) {
        ancestor = Object.getPrototypeOf(ancestor);
    }
    if (typeof constructor !== 'function' || !ancestor ||
        typeof error !== 'object' || error === null ||
        error.constructor !== constructor || error.name !== constructor.name) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${constructor?.name}, got ${error?.constructor?.name}`,
        ));
    }
};

globalThis.assert_throws_exactly = (expected, callback, description) => {
    let thrown = false;
    try {
        callback();
    } catch (error) {
        thrown = true;
        if (error instanceof AssertionError) {
            throw error;
        }
        if (!Object.is(error, expected)) {
            throw new AssertionError(assertionMessage(
                description,
                `expected ${format(expected)}, got ${format(error)}`,
            ));
        }
    }
    if (!thrown) {
        throw new AssertionError(assertionMessage(
            description,
            `expected ${format(expected)} to be thrown`,
        ));
    }
};

const domCodenameMap = {
    INDEX_SIZE_ERR: 'IndexSizeError',
    HIERARCHY_REQUEST_ERR: 'HierarchyRequestError',
    WRONG_DOCUMENT_ERR: 'WrongDocumentError',
    INVALID_CHARACTER_ERR: 'InvalidCharacterError',
    NO_MODIFICATION_ALLOWED_ERR: 'NoModificationAllowedError',
    NOT_FOUND_ERR: 'NotFoundError',
    NOT_SUPPORTED_ERR: 'NotSupportedError',
    INUSE_ATTRIBUTE_ERR: 'InUseAttributeError',
    INVALID_STATE_ERR: 'InvalidStateError',
    SYNTAX_ERR: 'SyntaxError',
    INVALID_MODIFICATION_ERR: 'InvalidModificationError',
    NAMESPACE_ERR: 'NamespaceError',
    INVALID_ACCESS_ERR: 'InvalidAccessError',
    TYPE_MISMATCH_ERR: 'TypeMismatchError',
    SECURITY_ERR: 'SecurityError',
    NETWORK_ERR: 'NetworkError',
    ABORT_ERR: 'AbortError',
    URL_MISMATCH_ERR: 'URLMismatchError',
    TIMEOUT_ERR: 'TimeoutError',
    INVALID_NODE_TYPE_ERR: 'InvalidNodeTypeError',
    DATA_CLONE_ERR: 'DataCloneError',
};

const domNameCodeMap = {
    IndexSizeError: 1,
    HierarchyRequestError: 3,
    WrongDocumentError: 4,
    InvalidCharacterError: 5,
    NoModificationAllowedError: 7,
    NotFoundError: 8,
    NotSupportedError: 9,
    InUseAttributeError: 10,
    InvalidStateError: 11,
    SyntaxError: 12,
    InvalidModificationError: 13,
    NamespaceError: 14,
    InvalidAccessError: 15,
    TypeMismatchError: 17,
    SecurityError: 18,
    NetworkError: 19,
    AbortError: 20,
    URLMismatchError: 21,
    TimeoutError: 23,
    InvalidNodeTypeError: 24,
    DataCloneError: 25,
    EncodingError: 0,
    NotReadableError: 0,
    UnknownError: 0,
    ConstraintError: 0,
    DataError: 0,
    TransactionInactiveError: 0,
    ReadOnlyError: 0,
    VersionError: 0,
    OperationError: 0,
    NotAllowedError: 0,
    OptOutError: 0,
};

const domCodeNameMap = {};
for (const [key, code] of Object.entries(domNameCodeMap)) {
    if (code > 0) {
        domCodeNameMap[code] = key;
    }
}

const checkDomException = (error, type, constructor, description) => {
    if (error instanceof AssertionError) {
        throw error;
    }
    if (typeof error !== 'object' || error === null) {
        throw new AssertionError(
            assertionMessage(description, `expected DOMException object, got ${format(error)}`),
        );
    }
    if (typeof type !== 'number' && typeof type !== 'string') {
        throw new AssertionError(
            assertionMessage(description, `invalid DOMException type ${format(type)}`),
        );
    }
    const requiredProps = {};
    let name;
    if (typeof type === 'number') {
        if (type === 0 || type === 22 || !(type in domCodeNameMap)) {
            throw new AssertionError(
                assertionMessage(description, `invalid DOMException code ${type}`),
            );
        }
        name = domCodeNameMap[type];
        requiredProps.code = type;
    } else {
        name = Object.prototype.hasOwnProperty.call(domCodenameMap, type)
            ? domCodenameMap[type]
            : type;
        if (
            name === 'QuotaExceededError' ||
            !Object.prototype.hasOwnProperty.call(domNameCodeMap, name)
        ) {
            throw new AssertionError(
                assertionMessage(description, `unrecognized DOMException name ${format(type)}`),
            );
        }
        requiredProps.code = domNameCodeMap[name];
    }
    if (
        requiredProps.code === 0 ||
        ('name' in error &&
            error.name !== error.name.toUpperCase() &&
            error.name !== 'DOMException')
    ) {
        requiredProps.name = name;
    }
    for (const [prop, expected] of Object.entries(requiredProps)) {
        if (!(prop in error) || error[prop] != expected) {
            throw new AssertionError(assertionMessage(
                description,
                `expected ${prop} ${format(expected)}, got ${format(error[prop])}`,
            ));
        }
    }
    if (error.constructor !== constructor) {
        throw new AssertionError(assertionMessage(
            description,
            `expected constructor ${constructor?.name}, got ${error.constructor?.name}`,
        ));
    }
};

globalThis.assert_throws_dom =
    (type, constructorOrCallback, callbackOrDescription, maybeDescription) => {
        const hasConstructor =
            typeof constructorOrCallback === 'function' &&
            constructorOrCallback.name === 'DOMException';
        const constructor =
            hasConstructor ? constructorOrCallback : DOMException;
        const callback =
            hasConstructor ? callbackOrDescription : constructorOrCallback;
        const description =
            hasConstructor ? maybeDescription : callbackOrDescription;
        if (!hasConstructor && maybeDescription !== undefined) {
            throw new AssertionError('Too many args passed to assert_throws_dom');
        }
        let thrown = false;
        try {
            callback();
        } catch (caught) {
            thrown = true;
            checkDomException(caught, type, constructor, description);
        }
        if (!thrown) {
            throw new AssertionError(
                assertionMessage(description, `expected ${type}, got no exception`),
            );
        }
    };

globalThis.promise_rejects_dom =
    async (_test, type, promiseOrConstructor, descriptionOrPromise, maybeDescription) => {
        const hasConstructor =
            typeof promiseOrConstructor === 'function' &&
            promiseOrConstructor.name === 'DOMException';
        const constructor =
            hasConstructor ? promiseOrConstructor : DOMException;
        const promise =
            hasConstructor ? descriptionOrPromise : promiseOrConstructor;
        const description =
            hasConstructor ? maybeDescription : descriptionOrPromise;
        if (!hasConstructor && maybeDescription !== undefined) {
            throw new AssertionError('Too many args passed to promise_rejects_dom');
        }
        try {
            await promise;
        } catch (caught) {
            checkDomException(caught, type, constructor, description);
            return caught;
        }
        throw new AssertionError(
            assertionMessage(description, `expected rejection with ${type}`),
        );
    };

globalThis.assert_throws_quotaexceedederror =
    (...args) => {
        const explicit = args[0]?.name === 'QuotaExceededError';
        const constructor = explicit ? args.shift() : globalThis.QuotaExceededError;
        const [callback, requested, quota, description] = args;
        const check = (ok, detail) => {
            if (!ok) throw new AssertionError(assertionMessage(description, detail));
        };
        check(args.length <= 4, 'unexpected extra argument');
        let error;
        try {
            callback();
        } catch (caught) {
            if (caught instanceof AssertionError) throw caught;
            error = caught;
        }
        check(error !== null && typeof error === 'object', 'expected a thrown exception object');
        check(error.name === 'QuotaExceededError' && error.code == 22, 'incorrect exception name or code');
        for (const [key, expected] of Object.entries({ requested, quota })) {
            if (typeof expected === 'function') {
                check(expected(error[key]), 'failed predicate for ' + key);
            } else {
                check(expected === null || typeof expected === 'number', 'invalid expectation for ' + key);
                check(key in error && error[key] == expected, 'incorrect or missing ' + key);
            }
        }
        check(error.constructor === constructor, 'wrong QuotaExceededError constructor');
    };

globalThis.promise_rejects_js =
    async (_test, constructor, promise, description) => {
        try {
            await promise;
        } catch (error) {
            assertErrorConstructor(error, constructor, description);
            return error;
        }
        throw new AssertionError(assertionMessage(
            description,
            `expected rejection with ${constructor.name}`,
        ));
    };

globalThis.promise_rejects_exactly =
    async (_test, expected, promise, description) => {
        try {
            await promise;
        } catch (error) {
            if (error instanceof AssertionError) {
                throw error;
            }
            if (Object.is(error, expected)) {
                return error;
            }
            throw new AssertionError(assertionMessage(
                description,
                `expected rejection with ${format(expected)}, got ` +
                    format(error),
            ));
        }
        throw new AssertionError(assertionMessage(
            description,
            `expected rejection with ${format(expected)}`,
        ));
    };

globalThis.assert_unreached = (description = 'reached unreachable code') => {
    throw new AssertionError(description);
};

globalThis.__wptSeal = () => {
    sealed = true;
    maybeComplete();
};

globalThis.__wptCompletion = completion;

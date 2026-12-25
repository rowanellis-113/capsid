import core from 'tjs:internal/core';

const intrinsicPromise = Promise;
const intrinsicPromiseReject = Promise.reject.bind(Promise);
const intrinsicSetTimeout = core.setTimeout;
const intrinsicClearTimeout = core.clearTimeout;
const intrinsicInTopLevelEval = core.workerletInTopLevelEval;
const abortSignalAbortedGet = Object.getOwnPropertyDescriptor(AbortSignal.prototype, 'aborted').get;
const abortSignalReasonGet = Object.getOwnPropertyDescriptor(AbortSignal.prototype, 'reason').get;
const eventTargetAddListener = EventTarget.prototype.addEventListener;
const eventTargetRemoveListener = EventTarget.prototype.removeEventListener;
const abortOnceListenerOptions = Object.freeze(Object.assign(Object.create(null), { once: true }));

let schedulerObject;

class Scheduler {
  constructor() {
    throw new TypeError('Illegal constructor');
  }

  wait(delay = 0, options = undefined) {
    let ms = 0;
    let signal;
    let aborted = false;
    try {
      if (this !== schedulerObject) {
        throw new TypeError('Illegal invocation');
      }
      if (delay !== undefined) {
        const num = Number(delay);
        if (Number.isNaN(num) || num <= 0) {
          ms = 0;
        } else if (!Number.isFinite(num) || num >= Number.MAX_SAFE_INTEGER) {
          ms = Number.MAX_SAFE_INTEGER;
        } else {
          ms = Math.trunc(num);
        }
      }
      if (
        options !== undefined &&
        options !== null &&
        typeof options !== 'object' &&
        typeof options !== 'function'
      ) {
        throw new TypeError(
          "Failed to execute 'wait' on 'Scheduler': parameter 2 ('options') is not an object.",
        );
      }
      signal = options != null ? options.signal : undefined;
      if (signal !== undefined) {
        if (typeof signal !== 'object' || signal === null) {
          throw new TypeError(
            "Failed to execute 'wait' on 'Scheduler': Failed to read the 'signal' property from 'SchedulerWaitOptions': Failed to convert value to 'AbortSignal'.",
          );
        }
        aborted = abortSignalAbortedGet.call(signal);
      }
      if (typeof intrinsicInTopLevelEval === 'function' && intrinsicInTopLevelEval()) {
        throw new TypeError(
          'WORKERLET_TOP_LEVEL_IO_DENIED: Timers are not allowed during top-level module evaluation',
        );
      }
      if (aborted) {
        return intrinsicPromiseReject(abortSignalReasonGet.call(signal));
      }
    } catch (error) {
      return intrinsicPromiseReject(error);
    }

    return new intrinsicPromise((resolve, reject) => {
      let onAbort = null;
      const timerId = intrinsicSetTimeout(() => {
        if (onAbort !== null) {
          eventTargetRemoveListener.call(signal, 'abort', onAbort);
        }
        resolve(undefined);
      }, ms);
      if (signal !== undefined) {
        onAbort = () => {
          intrinsicClearTimeout(timerId);
          reject(abortSignalReasonGet.call(signal));
        };
        eventTargetAddListener.call(signal, 'abort', onAbort, abortOnceListenerOptions);
      }
    });
  }
}

Object.defineProperty(Scheduler.prototype, Symbol.toStringTag, {
  configurable: true,
  enumerable: false,
  writable: false,
  value: 'Scheduler',
});

schedulerObject = Object.freeze(Object.create(Scheduler.prototype));

Object.defineProperties(globalThis, {
  Scheduler: {
    configurable: true,
    enumerable: false,
    writable: true,
    value: Scheduler,
  },
  scheduler: {
    configurable: true,
    enumerable: true,
    writable: true,
    value: schedulerObject,
  },
});

export { Scheduler, schedulerObject as scheduler };

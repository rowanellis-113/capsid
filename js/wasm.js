import core from 'tjs:internal/core';
import { nativeWebAssembly as NativeWebAssembly } from 'txiki-polyfills/wasm.js';
import { runtimeIntrinsics } from './runtime-intrinsics.js';
export { NativeWebAssembly as WebAssembly };

if (NativeWebAssembly) {
  const objectDefineProperty = runtimeIntrinsics.objectDefineProperty;
  const objectGetOwnPropertyDescriptor = runtimeIntrinsics.objectGetOwnPropertyDescriptor;
  const objectGetPrototypeOf = runtimeIntrinsics.objectGetPrototypeOf;
  const objectSetPrototypeOf = runtimeIntrinsics.objectSetPrototypeOf;
  const objectIsPrototypeOf = runtimeIntrinsics.objectIsPrototypeOf;
  const reflectConstruct = runtimeIntrinsics.reflectConstruct;
  const reflectOwnKeys = runtimeIntrinsics.reflectOwnKeys;
  const NativeWebAssemblyProto = objectGetPrototypeOf(NativeWebAssembly);
  const NativeModule = NativeWebAssembly.Module;
  const NativeInstance = NativeWebAssembly.Instance;
  const NativeMemory = NativeWebAssembly.Memory;
  const NativeCompileError = NativeWebAssembly.CompileError;
  const getNativeMemoryBuffer = objectGetOwnPropertyDescriptor(
    NativeMemory.prototype,
    'buffer',
  ).get;
  const nativeValidate = NativeWebAssembly.validate;
  const nativeCompileStreaming = NativeWebAssembly.compileStreaming;
  const wasmDynamicCompileAllowed = core.workerletWasmDynamicCompileAllowed;
  const isNativeArrayBuffer = core.isArrayBuffer;
  const detachArrayBuffer = core.detachArrayBuffer;
  const arrayBufferSlice = runtimeIntrinsics.arrayBufferSlice;
  const arrayBufferByteLengthGet = runtimeIntrinsics.arrayBufferByteLengthGet;
  const arrayBufferIsView = runtimeIntrinsics.arrayBufferIsView;
  const typedArrayToStringTagGet = runtimeIntrinsics.typedArrayToStringTagGet;
  const typedArrayBufferGet = runtimeIntrinsics.typedArrayBufferGet;
  const typedArrayByteOffsetGet = runtimeIntrinsics.typedArrayByteOffsetGet;
  const typedArrayByteLengthGet = runtimeIntrinsics.typedArrayByteLengthGet;
  const dataViewBufferGet = runtimeIntrinsics.dataViewBufferGet;
  const dataViewByteOffsetGet = runtimeIntrinsics.dataViewByteOffsetGet;
  const dataViewByteLengthGet = runtimeIntrinsics.dataViewByteLengthGet;
  const Uint8ArrayCtor = runtimeIntrinsics.Uint8Array;
  const IntrinsicTypeError = runtimeIntrinsics.TypeError;
  const intrinsicTypeErrorProto = IntrinsicTypeError.prototype;
  const uint8ArraySlice = runtimeIntrinsics.uint8ArraySlice;
  const promiseResolve = runtimeIntrinsics.promiseResolve;
  const promiseReject = runtimeIntrinsics.promiseReject;
  const promiseThen = runtimeIntrinsics.promiseThen;
  const intrinsicResponse = runtimeIntrinsics.Response;
  const intrinsicResponseProto = runtimeIntrinsics.responsePrototype;
  const responseOkGet = runtimeIntrinsics.responseOkGet;
  const responseStatusGet = runtimeIntrinsics.responseStatusGet;
  const responseHeadersGet = runtimeIntrinsics.responseHeadersGet;
  const responseArrayBuffer = runtimeIntrinsics.responseArrayBuffer;
  const headersGet = runtimeIntrinsics.headersGet;
  const stringTrim = runtimeIntrinsics.stringTrim;
  const stringToLowerCase = runtimeIntrinsics.stringToLowerCase;

  function ensureWasmDynamicCompileAllowed() {
    if (typeof wasmDynamicCompileAllowed === 'function' && !wasmDynamicCompileAllowed()) {
      throw new NativeCompileError('Wasm code generation disallowed by embedder');
    }
  }

  function copyBufferSource(source) {
    if (isNativeArrayBuffer(source)) {
      return new Uint8ArrayCtor(arrayBufferSlice.call(source, 0));
    }
    if (arrayBufferIsView(source)) {
      const isTyped = typedArrayToStringTagGet.call(source) !== undefined;
      const buffer = isTyped ? typedArrayBufferGet.call(source) : dataViewBufferGet.call(source);
      const byteOffset = isTyped
        ? typedArrayByteOffsetGet.call(source)
        : dataViewByteOffsetGet.call(source);
      const byteLength = isTyped
        ? typedArrayByteLengthGet.call(source)
        : dataViewByteLengthGet.call(source);
      const view = new Uint8ArrayCtor(buffer, byteOffset, byteLength);
      return uint8ArraySlice.call(view, 0);
    }
    throw new IntrinsicTypeError('Argument 0 must be a BufferSource');
  }

  function toU32(value, label) {
    const number = Number(value);
    const integer = Math.trunc(number);

    if (!Number.isFinite(number) || integer < 0 || integer > 0xffffffff) {
      throw new IntrinsicTypeError(`${label} must be an unsigned long`);
    }
    return integer;
  }

  const Module = function Module(source) {
    if (new.target === undefined) {
      throw new IntrinsicTypeError("WebAssembly.Module(): must be invoked with 'new'");
    }
    const bytes = copyBufferSource(source);
    ensureWasmDynamicCompileAllowed();
    return reflectConstruct(NativeModule, [bytes], new.target);
  };
  Module.prototype = NativeModule.prototype;
  objectDefineProperty(Module.prototype, 'constructor', {
    configurable: true,
    enumerable: false,
    writable: true,
    value: Module,
  });
  for (const key of reflectOwnKeys(NativeModule)) {
    if (key === 'length' || key === 'name' || key === 'prototype') {
      continue;
    }
    const desc = objectGetOwnPropertyDescriptor(NativeModule, key);
    if (desc !== undefined) {
      objectDefineProperty(Module, key, desc);
    }
  }

  class Memory extends NativeMemory {
    constructor(descriptor) {
      if (
        (typeof descriptor !== 'object' && typeof descriptor !== 'function') ||
        descriptor === null
      ) {
        throw new IntrinsicTypeError(
          'WebAssembly.Memory(): Argument 0 must be a memory descriptor',
        );
      }

      const initialValue = descriptor.initial;
      if (initialValue === undefined) {
        throw new IntrinsicTypeError("WebAssembly.Memory(): Property 'initial' is required");
      }
      const initial = toU32(initialValue, 'initial');
      const maximumValue = descriptor.maximum;
      const normalized = { initial };

      if (maximumValue !== undefined) {
        normalized.maximum = toU32(maximumValue, 'maximum');
      }
      if (descriptor.shared !== undefined) {
        normalized.shared = Boolean(descriptor.shared);
      }
      super(normalized);
    }

    grow(delta) {
      // Perform the native/private brand check before coercing delta.
      // The WebAssembly API must not touch the argument for an
      // incompatible receiver.
      getNativeMemoryBuffer.call(this);
      const oldBuffer = this.buffer;
      const result = super.grow(toU32(delta, 'delta'));
      const newBuffer = this.buffer;

      if (
        oldBuffer !== newBuffer &&
        isNativeArrayBuffer(oldBuffer) &&
        arrayBufferByteLengthGet.call(oldBuffer) !== 0
      ) {
        detachArrayBuffer(oldBuffer);
      }
      return result;
    }
  }

  function validate(source) {
    return nativeValidate.call(NativeWebAssembly, copyBufferSource(source));
  }

  function compile(source) {
    let bytes;

    try {
      bytes = copyBufferSource(source);
    } catch (error) {
      return promiseReject(error);
    }

    return promiseThen.call(promiseResolve(), () => {
      try {
        return new Module(bytes);
      } catch (error) {
        if (
          error !== null &&
          typeof error === 'object' &&
          objectIsPrototypeOf.call(intrinsicTypeErrorProto, error)
        ) {
          throw new NativeCompileError(error.message);
        }
        throw error;
      }
    });
  }

  function instantiate(source, imports = undefined) {
    const importsProvided = arguments.length >= 2 && imports !== undefined;

    if (source instanceof NativeModule) {
      try {
        return promiseResolve(
          importsProvided ? new NativeInstance(source, imports) : new NativeInstance(source),
        );
      } catch (error) {
        return promiseReject(error);
      }
    }

    let bytes;
    try {
      bytes = copyBufferSource(source);
      ensureWasmDynamicCompileAllowed();
    } catch (error) {
      return promiseReject(error);
    }

    return promiseThen.call(compile(bytes), (module) => {
      const instance = importsProvided
        ? new NativeInstance(module, imports)
        : new NativeInstance(module);
      return { module, instance };
    });
  }

  async function compileStreaming(source) {
    const response = await source;

    if (
      !intrinsicResponse ||
      !intrinsicResponseProto ||
      response === null ||
      typeof response !== 'object' ||
      !objectIsPrototypeOf.call(intrinsicResponseProto, response)
    ) {
      throw new IntrinsicTypeError(
        'WebAssembly.compileStreaming requires a Response object or a promise resolving to one',
      );
    }

    const ok = responseOkGet ? responseOkGet.call(response) : response.ok;
    if (!ok) {
      const status = responseStatusGet ? responseStatusGet.call(response) : response.status;
      throw new IntrinsicTypeError(
        `WebAssembly.compileStreaming failed: HTTP status code ${status}`,
      );
    }

    const headers = responseHeadersGet ? responseHeadersGet.call(response) : response.headers;
    const contentType = headersGet
      ? headersGet.call(headers, 'content-type')
      : headers.get('content-type');
    const normalizedContentType =
      typeof contentType === 'string' ? stringToLowerCase.call(stringTrim.call(contentType)) : '';
    if (normalizedContentType !== 'application/wasm') {
      throw new IntrinsicTypeError(
        `WebAssembly.compileStreaming requires content type application/wasm, got ${contentType}`,
      );
    }

    const bytes = responseArrayBuffer
      ? await responseArrayBuffer.call(response)
      : await response.arrayBuffer();
    return compile(bytes);
  }

  async function instantiateStreaming(source, imports = undefined) {
    const importsProvided = arguments.length >= 2 && imports !== undefined;
    const module = await compileStreaming(source);
    const instance = importsProvided
      ? new NativeInstance(module, imports)
      : new NativeInstance(module);
    return { module, instance };
  }

  if (NativeWebAssemblyProto && NativeWebAssemblyProto !== Object.prototype) {
    NativeWebAssemblyProto.validate = validate;
    NativeWebAssemblyProto.compile = compile;
    NativeWebAssemblyProto.instantiate = instantiate;
    if (typeof nativeCompileStreaming === 'function') {
      NativeWebAssemblyProto.compileStreaming = compileStreaming;
      NativeWebAssemblyProto.instantiateStreaming = instantiateStreaming;
    }
    objectSetPrototypeOf(NativeWebAssembly, Object.prototype);
  }

  if (!objectGetOwnPropertyDescriptor(NativeWebAssembly, Symbol.toStringTag)) {
    objectDefineProperty(NativeWebAssembly, Symbol.toStringTag, {
      configurable: true,
      enumerable: false,
      writable: false,
      value: 'WebAssembly',
    });
  }

  NativeWebAssembly.Module = Module;
  NativeWebAssembly.Memory = Memory;
  NativeWebAssembly.validate = validate;
  NativeWebAssembly.compile = compile;
  NativeWebAssembly.instantiate = instantiate;
  if (typeof nativeCompileStreaming === 'function') {
    NativeWebAssembly.compileStreaming = compileStreaming;
    NativeWebAssembly.instantiateStreaming = instantiateStreaming;
  }
}

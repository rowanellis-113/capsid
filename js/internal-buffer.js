// Internal BufferSource normalization helpers shared across encoding decoders.

export function isSharedArrayBuffer(value) {
  return typeof SharedArrayBuffer !== 'undefined' && value instanceof SharedArrayBuffer;
}

export function bytesFromBufferSource(input) {
  if (input === undefined) {
    return new Uint8Array(0);
  }
  if (isSharedArrayBuffer(input)) {
    return new Uint8Array(new Uint8Array(input));
  }
  if (input instanceof ArrayBuffer) {
    if (input.byteLength === 0) {
      return new Uint8Array(0);
    }
    return new Uint8Array(input);
  }
  if (ArrayBuffer.isView(input)) {
    if (input.byteLength === 0) {
      return new Uint8Array(0);
    }
    const bytes = new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
    return isSharedArrayBuffer(input.buffer) ? new Uint8Array(bytes) : bytes;
  }
  throw new TypeError('Expected an ArrayBuffer or ArrayBufferView');
}

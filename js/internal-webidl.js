// Internal WebIDL conversion helpers using startup-captured intrinsics so
// application mutations of String.prototype / TypeError cannot interfere.

const reflectApply = Reflect.apply;
const IntrinsicTypeError = TypeError;
const strToWellFormed =
  typeof String.prototype.toWellFormed === 'function' ? String.prototype.toWellFormed : null;

export function isObject(value) {
  return value !== null && (typeof value === 'object' || typeof value === 'function');
}

export function toDOMString(value) {
  if (typeof value === 'symbol') {
    throw new IntrinsicTypeError('Cannot convert a Symbol value to a string');
  }
  return typeof value === 'string' ? value : `${value}`;
}

export function toUSVString(value) {
  const str = toDOMString(value);
  return strToWellFormed !== null ? reflectApply(strToWellFormed, str, []) : str;
}

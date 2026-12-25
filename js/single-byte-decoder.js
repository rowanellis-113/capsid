import core from 'tjs:internal/core';
import { encodingGroups } from './encoding-data/encodings.js';
import { bytesFromBufferSource } from './internal-buffer.js';

const legacySingleByteGroup = encodingGroups.find(
  (group) => group.heading === 'Legacy single-byte encodings',
);

if (!legacySingleByteGroup) {
  throw new TypeError('Encoding Standard single-byte data is missing');
}

const definitionsByLabel = new Map();

for (const definition of legacySingleByteGroup.encodings) {
  const indexName = definition.name === 'ISO-8859-8-I' ? 'ISO-8859-8' : definition.name;
  const tableId = core.workerletSingleByteIndexId(indexName);
  if (tableId < 0) {
    throw new TypeError(`Encoding Standard index is missing: ${indexName}`);
  }
  const normalized = Object.freeze({
    encoding: definition.name.toLowerCase(),
    tableId,
  });
  for (const label of definition.labels) {
    definitionsByLabel.set(label, normalized);
  }
}

export function singleByteDefinition(label) {
  return definitionsByLabel.get(label);
}

export class SingleByteDecoder {
  #definition;
  #fatal;
  #ignoreBOM;

  constructor(definition, options) {
    options = options == null ? {} : Object(options);
    this.#definition = definition;
    this.#fatal = Boolean(options.fatal);
    this.#ignoreBOM = Boolean(options.ignoreBOM);
  }

  get encoding() {
    return this.#definition.encoding;
  }

  get fatal() {
    return this.#fatal;
  }

  get ignoreBOM() {
    return this.#ignoreBOM;
  }

  decode(input, options = {}) {
    options = options == null ? {} : Object(options);
    Boolean(options.stream);
    const bytes = bytesFromBufferSource(input);

    const output = [];
    const tableId = this.#definition.tableId;
    for (const byte of bytes) {
      if (byte < 0x80) {
        output.push(String.fromCharCode(byte));
        continue;
      }
      const codePoint = core.workerletSingleByteCodePoint(tableId, byte - 0x80);
      if (codePoint === null) {
        if (this.#fatal) {
          throw new TypeError('decoding error');
        }
        output.push('\uFFFD');
      } else {
        output.push(String.fromCodePoint(codePoint));
      }
    }
    return output.join('');
  }
}

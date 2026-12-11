// Trusted Binding mounted under its raw hyphenated ID: env["kv-store"].
export default function createKvStoreBinding({ config }) {
  const namespace = config.namespace || 'default';
  const store = new Map();

  return {
    put(entry) {
      const key = String(entry?.key || '');
      if (!key) {
        throw new TypeError('kv put requires non-empty key');
      }
      store.set(`${namespace}:${key}`, String(entry?.value ?? ''));
      return true;
    },

    get(key) {
      const fullKey = `${namespace}:${String(key)}`;
      return store.has(fullKey) ? store.get(fullKey) : null;
    },
  };
}

import { createHash } from 'capsid:hashing';

// Trusted Binding mounted onto env.AUDIT via bindings.audit-log.envName.
// Demonstrates secret isolation inside the Binding Runtime and durable state
// updated from ctx.waitUntil() background tail tasks.
export default function createAuditLogBinding({ config, secrets }) {
  const service = config.service || 'audit-log';
  const hmacKey = secrets.hmacKey || '';
  const entries = new Map();

  function sign(text) {
    return createHash('sha256').update(`${hmacKey}:${service}:${text}`).digest();
  }

  return {
    signCheck(text) {
      return {
        service,
        secretConfigured: hmacKey.length > 0,
        digest: sign(String(text)),
      };
    },

    record(item) {
      const id = String(item?.id || '');
      if (!id) {
        throw new TypeError('audit entry requires non-empty id');
      }
      const kind = String(item?.kind || 'unknown');
      const webhookStatus = Number(item?.webhookStatus || 0);
      const saved = {
        id,
        service,
        kind,
        webhookStatus,
        digest: sign(`${id}:${kind}:${webhookStatus}`),
      };
      entries.set(id, saved);
      return saved;
    },

    get(id) {
      return entries.get(String(id)) ?? null;
    },
  };
}
